// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/har_timeline_explorer.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

using Json = nlohmann::json;

constexpr double kMaximumTimingValueMs = 1.0e12;
constexpr std::size_t kResourceTypeCount =
    static_cast<std::size_t>(HarTimelineResourceType::unknown) + 1U;
constexpr std::size_t kTimingPhaseCount = static_cast<std::size_t>(HarTimelineTimingPhase::ssl) + 1U;
constexpr std::size_t kTopLevelTimingPhaseCount = 6U;

struct HarInputError final : std::exception {
    explicit HarInputError(std::string detail) : message(std::move(detail)) {}
    [[nodiscard]] const char* what() const noexcept override { return message.c_str(); }
    std::string message;
};

struct HarCancelled final {};

struct TimingValues {
    std::array<std::optional<double>, kTimingPhaseCount> values;
};

struct RepeatGroupState {
    std::size_t id{};
    std::size_t first_request_index{};
    std::size_t count{};
};

struct UrlParts {
    std::string scheme;
    std::string authority;
    std::string path;
    std::string query;
    bool has_query{};
};

[[nodiscard]] bool is_parse_event_string(Json::parse_event_t event, const Json& value) {
    return (event == Json::parse_event_t::key || event == Json::parse_event_t::value) && value.is_string();
}

[[nodiscard]] const Json& require_object_member(const Json& object, std::string_view key,
                                                std::string_view description) {
    const auto it = object.find(std::string(key));
    if (it == object.end() || !it->is_object()) {
        throw HarInputError(std::string(description) + " must be an object.");
    }
    return *it;
}

[[nodiscard]] const Json* optional_member(const Json& object, std::string_view key) {
    const auto it = object.find(std::string(key));
    return it == object.end() ? nullptr : &*it;
}

[[nodiscard]] std::string_view require_string_member(const Json& object, std::string_view key,
                                                     std::string_view description) {
    const auto* value = optional_member(object, key);
    if (value == nullptr || !value->is_string()) {
        throw HarInputError(std::string(description) + " must be a string.");
    }
    return value->get_ref<const std::string&>();
}

[[nodiscard]] std::optional<std::string_view> optional_string_member(const Json& object, std::string_view key,
                                                                      std::string_view description) {
    const auto* value = optional_member(object, key);
    if (value == nullptr || value->is_null()) {
        return std::nullopt;
    }
    if (!value->is_string()) {
        throw HarInputError(std::string(description) + " must be a string or null.");
    }
    return value->get_ref<const std::string&>();
}

void validate_optional_object(const Json& object, std::string_view key, std::string_view description) {
    const auto* value = optional_member(object, key);
    if (value != nullptr && !value->is_null() && !value->is_object()) {
        throw HarInputError(std::string(description) + " must be an object or null.");
    }
}

void validate_name_value_array(const Json& owner, std::string_view key, std::string_view description,
                               std::stop_token cancellation) {
    const auto* collection = optional_member(owner, key);
    if (collection == nullptr) {
        return;
    }
    if (!collection->is_array()) {
        throw HarInputError(std::string(description) + " must be an array or null.");
    }
    for (const auto& item : *collection) {
        if (cancellation.stop_requested()) {
            throw HarCancelled{};
        }
        if (!item.is_object()) {
            throw HarInputError(std::string(description) + " items must be objects.");
        }
        (void)require_string_member(item, "name", description);
        (void)require_string_member(item, "value", description);
    }
}

[[nodiscard]] std::optional<std::int64_t> read_integer_member(const Json& owner, std::string_view key,
                                                              std::string_view description) {
    const auto* value = optional_member(owner, key);
    if (value == nullptr || value->is_null()) {
        return std::nullopt;
    }
    if (value->is_number_unsigned()) {
        const auto unsigned_value = value->get<std::uint64_t>();
        if (unsigned_value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            throw HarInputError(std::string(description) + " is outside the supported integer range.");
        }
        return static_cast<std::int64_t>(unsigned_value);
    }
    if (!value->is_number_integer()) {
        throw HarInputError(std::string(description) + " must be an integer or null.");
    }
    return value->get<std::int64_t>();
}

[[nodiscard]] std::optional<std::uint64_t> read_har_size(const Json& owner, std::string_view key,
                                                         std::string_view description) {
    const auto value = read_integer_member(owner, key, description);
    if (!value.has_value() || *value == -1) {
        return std::nullopt;
    }
    if (*value < 0) {
        throw HarInputError(std::string(description) + " cannot be less than -1.");
    }
    return static_cast<std::uint64_t>(*value);
}

[[nodiscard]] std::optional<std::int64_t> read_optional_signed_integer(const Json& owner, std::string_view key,
                                                                       std::string_view description) {
    const auto value = read_integer_member(owner, key, description);
    return value;
}

[[nodiscard]] std::optional<double> read_har_timing(const Json& owner, std::string_view key,
                                                    std::string_view description) {
    const auto* value = optional_member(owner, key);
    if (value == nullptr || value->is_null()) {
        return std::nullopt;
    }
    if (!value->is_number()) {
        throw HarInputError(std::string(description) + " must be a number or null.");
    }
    const double number = value->get<double>();
    if (!std::isfinite(number)) {
        throw HarInputError(std::string(description) + " must be finite.");
    }
    if (number == -1.0) {
        return std::nullopt;
    }
    if (number < 0.0 || number > kMaximumTimingValueMs) {
        throw HarInputError(std::string(description) + " must be -1 or between 0 and 1e12 milliseconds.");
    }
    return number;
}

[[nodiscard]] int read_status_code(const Json& response) {
    const auto value = read_integer_member(response, "status", "response.status");
    if (!value.has_value() || (*value != 0 && (*value < 100 || *value > 599))) {
        throw HarInputError("Every HAR response must have status 0 or an integer HTTP status from 100 through 599.");
    }
    return static_cast<int>(*value);
}

[[nodiscard]] bool is_http_token_character(unsigned char character) {
    if ((character >= '0' && character <= '9') || (character >= 'A' && character <= 'Z') ||
        (character >= 'a' && character <= 'z')) {
        return true;
    }
    constexpr std::string_view punctuation{"!#$%&'*+-.^_`|~"};
    return punctuation.find(static_cast<char>(character)) != std::string_view::npos;
}

[[nodiscard]] std::string ascii_lower(std::string_view text);

void validate_request_method(std::string_view method) {
    if (method.empty() || method.size() > 64U ||
        !std::all_of(method.begin(), method.end(), [](char character) {
            return is_http_token_character(static_cast<unsigned char>(character));
        })) {
        throw HarInputError("request.method must be a non-empty HTTP token of at most 64 bytes.");
    }
}

void validate_url_string(std::string_view url, std::string_view description) {
    if (url.empty()) {
        throw HarInputError(std::string(description) + " cannot be empty.");
    }
    for (const unsigned char character : url) {
        if (character <= 0x20U || character == 0x7fU) {
            throw HarInputError(std::string(description) + " cannot contain ASCII control characters or spaces.");
        }
    }
    const auto colon = url.find(':');
    if (colon == std::string_view::npos || colon == 0U || colon + 1U == url.size()) {
        throw HarInputError(std::string(description) + " must be an absolute URI.");
    }
    for (std::size_t index = 0U; index < colon; ++index) {
        const unsigned char character = static_cast<unsigned char>(url[index]);
        const bool alpha = (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z');
        const bool later_character = (character >= '0' && character <= '9') || character == '+' ||
                                     character == '-' || character == '.';
        if ((index == 0U && !alpha) || (index != 0U && !alpha && !later_character)) {
            throw HarInputError(std::string(description) + " must have a valid absolute URI scheme.");
        }
    }
    const std::string scheme = ascii_lower(url.substr(0U, colon));
    if (scheme == "http" || scheme == "https") {
        if (url.substr(colon + 1U, 2U) != "//") {
            throw HarInputError(std::string(description) + " must have an HTTP authority.");
        }
        const std::size_t authority_start = colon + 3U;
        const std::size_t authority_end = url.find_first_of("/?#", authority_start);
        if (authority_start == url.size() || authority_end == authority_start) {
            throw HarInputError(std::string(description) + " must have a non-empty HTTP authority.");
        }
    }
}

[[nodiscard]] std::optional<unsigned> parse_fixed_digits(std::string_view text, std::size_t offset,
                                                         std::size_t count) {
    if (offset > text.size() || count > text.size() - offset) {
        return std::nullopt;
    }
    unsigned value = 0U;
    for (std::size_t index = offset; index < offset + count; ++index) {
        const char character = text[index];
        if (character < '0' || character > '9') {
            return std::nullopt;
        }
        value = value * 10U + static_cast<unsigned>(character - '0');
    }
    return value;
}

[[nodiscard]] std::optional<std::int64_t> parse_har_timestamp(std::string_view text) {
    // HAR 1.2 uses ISO 8601 timestamps. Accept the RFC 3339 calendar form with a required zone;
    // fractional seconds beyond milliseconds are valid and intentionally truncated.
    if (text.size() < 20U || text[4] != '-' || text[7] != '-' || (text[10] != 'T' && text[10] != 't') ||
        text[13] != ':' || text[16] != ':') {
        return std::nullopt;
    }
    const auto year_value = parse_fixed_digits(text, 0U, 4U);
    const auto month_value = parse_fixed_digits(text, 5U, 2U);
    const auto day_value = parse_fixed_digits(text, 8U, 2U);
    const auto hour_value = parse_fixed_digits(text, 11U, 2U);
    const auto minute_value = parse_fixed_digits(text, 14U, 2U);
    const auto second_value = parse_fixed_digits(text, 17U, 2U);
    if (!year_value || !month_value || !day_value || !hour_value || !minute_value || !second_value ||
        *year_value == 0U || *hour_value > 23U || *minute_value > 59U || *second_value > 59U) {
        return std::nullopt;
    }
    const std::chrono::year_month_day date{std::chrono::year{static_cast<int>(*year_value)},
                                           std::chrono::month{*month_value}, std::chrono::day{*day_value}};
    if (!date.ok()) {
        return std::nullopt;
    }

    std::size_t index = 19U;
    unsigned milliseconds = 0U;
    if (index < text.size() && text[index] == '.') {
        ++index;
        std::size_t fractional_digits = 0U;
        while (index < text.size() && text[index] >= '0' && text[index] <= '9') {
            if (fractional_digits < 3U) {
                milliseconds = milliseconds * 10U + static_cast<unsigned>(text[index] - '0');
            }
            ++fractional_digits;
            ++index;
        }
        if (fractional_digits == 0U) {
            return std::nullopt;
        }
        while (fractional_digits < 3U) {
            milliseconds *= 10U;
            ++fractional_digits;
        }
    }

    int offset_minutes = 0;
    if (index < text.size() && (text[index] == 'Z' || text[index] == 'z')) {
        ++index;
    } else if (index + 6U == text.size() && (text[index] == '+' || text[index] == '-') && text[index + 3U] == ':') {
        const auto offset_hour = parse_fixed_digits(text, index + 1U, 2U);
        const auto offset_minute = parse_fixed_digits(text, index + 4U, 2U);
        if (!offset_hour || !offset_minute || *offset_hour > 23U || *offset_minute > 59U) {
            return std::nullopt;
        }
        offset_minutes = static_cast<int>(*offset_hour * 60U + *offset_minute);
        if (text[index] == '-') {
            offset_minutes = -offset_minutes;
        }
        index += 6U;
    } else {
        return std::nullopt;
    }
    if (index != text.size()) {
        return std::nullopt;
    }

    const auto days_since_epoch = std::chrono::sys_days{date}.time_since_epoch().count();
    const std::int64_t seconds = static_cast<std::int64_t>(days_since_epoch) * 86'400LL +
                                 static_cast<std::int64_t>(*hour_value) * 3'600LL +
                                 static_cast<std::int64_t>(*minute_value) * 60LL +
                                 static_cast<std::int64_t>(*second_value) -
                                 static_cast<std::int64_t>(offset_minutes) * 60LL;
    return seconds * 1'000LL + static_cast<std::int64_t>(milliseconds);
}

[[nodiscard]] std::string ascii_lower(std::string_view text) {
    std::string result{text};
    for (char& character : result) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte >= 'A' && byte <= 'Z') {
            character = static_cast<char>(byte + ('a' - 'A'));
        }
    }
    return result;
}

[[nodiscard]] bool valid_scheme_character(char character, bool first) {
    const unsigned char byte = static_cast<unsigned char>(character);
    if ((byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z')) {
        return true;
    }
    return !first && ((byte >= '0' && byte <= '9') || character == '+' || character == '-' || character == '.');
}

[[nodiscard]] std::string remove_dot_segments(std::string_view path) {
    if (path.empty()) {
        return "/";
    }
    const bool trailing_slash = path.back() == '/' || path.ends_with("/.") || path.ends_with("/..");
    std::vector<std::string_view> segments;
    const bool absolute = path.front() == '/';
    std::size_t cursor = absolute ? 1U : 0U;
    while (cursor <= path.size()) {
        const std::size_t slash = path.find('/', cursor);
        const std::size_t end = slash == std::string_view::npos ? path.size() : slash;
        const auto segment = path.substr(cursor, end - cursor);
        if (segment == "..") {
            if (!segments.empty()) {
                segments.pop_back();
            }
        } else if (segment == ".") {
            // A trailing dot segment is represented by the trailing slash below.
        } else {
            segments.push_back(segment);
        }
        if (slash == std::string_view::npos) {
            break;
        }
        cursor = slash + 1U;
    }
    std::string result = absolute ? "/" : std::string{};
    for (std::size_t index = 0U; index < segments.size(); ++index) {
        if (index != 0U) {
            result.push_back('/');
        }
        result.append(segments[index]);
    }
    if (result.empty()) {
        result = "/";
    }
    if (trailing_slash && result.back() != '/') {
        result.push_back('/');
    }
    return result;
}

[[nodiscard]] std::optional<UrlParts> parse_http_absolute_url(std::string_view url) {
    const auto fragment = url.find('#');
    if (fragment != std::string_view::npos) {
        url = url.substr(0U, fragment);
    }
    const auto colon = url.find(':');
    if (colon == std::string_view::npos || colon == 0U || colon + 2U >= url.size() || url.substr(colon + 1U, 2U) != "//") {
        return std::nullopt;
    }
    for (std::size_t i = 0U; i < colon; ++i) {
        if (!valid_scheme_character(url[i], i == 0U)) {
            return std::nullopt;
        }
    }
    UrlParts parts;
    parts.scheme = ascii_lower(url.substr(0U, colon));
    if (parts.scheme != "http" && parts.scheme != "https") {
        return std::nullopt;
    }
    const std::size_t authority_start = colon + 3U;
    const std::size_t authority_end = url.find_first_of("/?", authority_start);
    auto authority = url.substr(authority_start,
                                authority_end == std::string_view::npos ? url.size() - authority_start
                                                                       : authority_end - authority_start);
    if (authority.empty()) {
        return std::nullopt;
    }
    const auto user_info = authority.rfind('@');
    if (user_info != std::string_view::npos) {
        authority.remove_prefix(user_info + 1U);
    }
    if (authority.empty() || authority.find_first_of(" \t\r\n") != std::string_view::npos) {
        return std::nullopt;
    }
    std::string normalized_authority = ascii_lower(authority);
    std::string host;
    std::optional<unsigned> port;
    if (normalized_authority.starts_with('[')) {
        const std::size_t closing_bracket = normalized_authority.find(']');
        if (closing_bracket == std::string::npos || closing_bracket == 1U ||
            normalized_authority.substr(1U, closing_bracket - 1U).find(':') == std::string::npos) {
            return std::nullopt;
        }
        host = normalized_authority.substr(0U, closing_bracket + 1U);
        const std::string_view port_suffix{normalized_authority.data() + closing_bracket + 1U,
                                           normalized_authority.size() - closing_bracket - 1U};
        if (!port_suffix.empty()) {
            if (port_suffix.front() != ':' || port_suffix.size() == 1U) {
                return std::nullopt;
            }
            unsigned parsed_port = 0U;
            for (const char digit : port_suffix.substr(1U)) {
                if (digit < '0' || digit > '9' || parsed_port > 65'535U) {
                    return std::nullopt;
                }
                parsed_port = parsed_port * 10U + static_cast<unsigned>(digit - '0');
            }
            if (parsed_port > 65'535U) {
                return std::nullopt;
            }
            port = parsed_port;
        }
    } else {
        const std::size_t first_colon = normalized_authority.find(':');
        const std::size_t last_colon = normalized_authority.rfind(':');
        if (first_colon != std::string::npos && first_colon != last_colon) {
            return std::nullopt;
        }
        if (last_colon != std::string::npos) {
            host = normalized_authority.substr(0U, last_colon);
            const std::string_view port_text{normalized_authority.data() + last_colon + 1U,
                                             normalized_authority.size() - last_colon - 1U};
            if (port_text.empty()) {
                return std::nullopt;
            }
            unsigned parsed_port = 0U;
            for (const char digit : port_text) {
                if (digit < '0' || digit > '9' || parsed_port > 65'535U) {
                    return std::nullopt;
                }
                parsed_port = parsed_port * 10U + static_cast<unsigned>(digit - '0');
            }
            if (parsed_port > 65'535U) {
                return std::nullopt;
            }
            port = parsed_port;
        } else {
            host = normalized_authority;
        }
    }
    if (host.empty()) {
        return std::nullopt;
    }
    parts.authority = host;
    if (port.has_value() && !((parts.scheme == "http" && *port == 80U) ||
                              (parts.scheme == "https" && *port == 443U))) {
        parts.authority.push_back(':');
        parts.authority += std::to_string(*port);
    }
    const std::size_t suffix_start = authority_end == std::string_view::npos ? url.size() : authority_end;
    std::string_view suffix = url.substr(suffix_start);
    const auto query_position = suffix.find('?');
    std::string_view path = query_position == std::string_view::npos ? suffix : suffix.substr(0U, query_position);
    if (query_position != std::string_view::npos) {
        parts.has_query = true;
        parts.query.assign(suffix.substr(query_position + 1U));
    }
    parts.path = remove_dot_segments(path.empty() ? std::string_view{"/"} : path);
    return parts;
}

[[nodiscard]] std::string serialize_url_parts(const UrlParts& parts) {
    std::string result = parts.scheme + "://" + parts.authority + parts.path;
    if (parts.has_query) {
        result.push_back('?');
        result += parts.query;
    }
    return result;
}

[[nodiscard]] std::optional<std::string> resolve_http_reference(std::string_view base, std::string_view reference) {
    if (const auto absolute = parse_http_absolute_url(reference); absolute.has_value()) {
        return serialize_url_parts(*absolute);
    }
    const auto base_parts = parse_http_absolute_url(base);
    if (!base_parts.has_value()) {
        return std::nullopt;
    }
    const auto fragment = reference.find('#');
    if (fragment != std::string_view::npos) {
        reference = reference.substr(0U, fragment);
    }
    UrlParts result = *base_parts;
    if (reference.starts_with("//")) {
        const auto network_path = parse_http_absolute_url(base_parts->scheme + ":" + std::string(reference));
        if (!network_path.has_value()) {
            return std::nullopt;
        }
        return serialize_url_parts(*network_path);
    }
    if (reference.empty()) {
        return serialize_url_parts(result);
    }
    if (reference.front() == '?') {
        result.has_query = true;
        result.query.assign(reference.substr(1U));
        return serialize_url_parts(result);
    }
    const auto query_position = reference.find('?');
    const std::string_view reference_path =
        query_position == std::string_view::npos ? reference : reference.substr(0U, query_position);
    result.has_query = query_position != std::string_view::npos;
    result.query = result.has_query ? std::string(reference.substr(query_position + 1U)) : std::string{};
    if (reference_path.starts_with('/')) {
        result.path = remove_dot_segments(reference_path);
    } else {
        const auto last_slash = result.path.rfind('/');
        const std::string_view directory = last_slash == std::string::npos
                                               ? std::string_view{"/"}
                                               : std::string_view{result.path}.substr(0U, last_slash + 1U);
        result.path = remove_dot_segments(std::string(directory) + std::string(reference_path));
    }
    return serialize_url_parts(result);
}

[[nodiscard]] std::optional<std::string> canonical_request_url(std::string_view url) {
    const auto parts = parse_http_absolute_url(url);
    if (!parts.has_value()) {
        return std::nullopt;
    }
    return serialize_url_parts(*parts);
}

[[nodiscard]] std::string sanitize_request_url(std::string_view url, bool include_query_values) {
    std::string result{url};
    const auto fragment = result.find('#');
    if (fragment != std::string::npos) {
        result.erase(fragment);
    }
    if (!include_query_values) {
        const auto query = result.find('?');
        if (query != std::string::npos) {
            result.erase(query);
        }
    }
    const auto scheme_separator = result.find("://");
    if (scheme_separator != std::string::npos) {
        const std::size_t authority_start = scheme_separator + 3U;
        const std::size_t authority_end = result.find_first_of("/?", authority_start);
        const std::size_t boundary = authority_end == std::string::npos ? result.size() : authority_end;
        const auto user_info = boundary == 0U ? std::string::npos : result.rfind('@', boundary - 1U);
        if (user_info != std::string::npos && user_info < boundary) {
            result.erase(authority_start, user_info + 1U - authority_start);
        }
    }
    return result;
}

[[nodiscard]] HarTimelineResourceType resource_type_from_token(std::string_view token) {
    const std::string normalized = ascii_lower(token);
    if (normalized == "document") return HarTimelineResourceType::document;
    if (normalized == "stylesheet" || normalized == "style") return HarTimelineResourceType::stylesheet;
    if (normalized == "script") return HarTimelineResourceType::script;
    if (normalized == "image") return HarTimelineResourceType::image;
    if (normalized == "media" || normalized == "audio" || normalized == "video") return HarTimelineResourceType::media;
    if (normalized == "font") return HarTimelineResourceType::font;
    if (normalized == "xhr" || normalized == "xmlhttprequest") return HarTimelineResourceType::xhr;
    if (normalized == "fetch") return HarTimelineResourceType::fetch;
    if (normalized == "websocket") return HarTimelineResourceType::websocket;
    if (normalized == "other" || normalized == "eventsource" || normalized == "ping") {
        return HarTimelineResourceType::other;
    }
    return HarTimelineResourceType::unknown;
}

[[nodiscard]] HarTimelineResourceType resource_type_from_mime(std::string_view mime) {
    const auto semicolon = mime.find(';');
    auto media_type = mime.substr(0U, semicolon);
    while (!media_type.empty() && (media_type.front() == ' ' || media_type.front() == '\t')) {
        media_type.remove_prefix(1U);
    }
    while (!media_type.empty() && (media_type.back() == ' ' || media_type.back() == '\t')) {
        media_type.remove_suffix(1U);
    }
    const std::string normalized = ascii_lower(media_type);
    if (normalized == "text/html" || normalized == "application/xhtml+xml") {
        return HarTimelineResourceType::document;
    }
    if (normalized == "text/css") return HarTimelineResourceType::stylesheet;
    if (normalized == "application/javascript" || normalized == "text/javascript" ||
        normalized == "application/x-javascript" || normalized == "text/ecmascript" ||
        normalized == "application/ecmascript") {
        return HarTimelineResourceType::script;
    }
    if (normalized.starts_with("image/")) return HarTimelineResourceType::image;
    if (normalized.starts_with("audio/") || normalized.starts_with("video/")) {
        return HarTimelineResourceType::media;
    }
    if (normalized.starts_with("font/") || normalized.starts_with("application/font") ||
        normalized == "application/vnd.ms-fontobject" || normalized == "application/x-font-ttf" ||
        normalized == "application/x-font-otf") {
        return HarTimelineResourceType::font;
    }
    return HarTimelineResourceType::unknown;
}

[[nodiscard]] bool is_redirect_status(int status) { return status >= 300 && status <= 399 && status != 304; }

[[nodiscard]] std::optional<HarTimelineTimingPhase> dominant_timing_phase(const HarTimelineTimings& timings) {
    const std::array<std::optional<double>, kTopLevelTimingPhaseCount> values{
        timings.blocked_ms, timings.dns_ms, timings.connect_ms,
        timings.send_ms, timings.wait_ms, timings.receive_ms};
    constexpr std::array<HarTimelineTimingPhase, kTopLevelTimingPhaseCount> phases{
        HarTimelineTimingPhase::blocked, HarTimelineTimingPhase::dns, HarTimelineTimingPhase::connect,
        HarTimelineTimingPhase::send, HarTimelineTimingPhase::wait, HarTimelineTimingPhase::receive};
    std::optional<HarTimelineTimingPhase> phase;
    double maximum = -1.0;
    for (std::size_t index = 0U; index < values.size(); ++index) {
        if (values[index].has_value() && *values[index] > maximum) {
            maximum = *values[index];
            phase = phases[index];
        }
    }
    return phase;
}

[[nodiscard]] bool add_size_checked(std::uint64_t& total, std::uint64_t value) {
    if (value > std::numeric_limits<std::uint64_t>::max() - total) {
        return false;
    }
    total += value;
    return true;
}

[[nodiscard]] bool add_signed_checked(std::int64_t& total, std::int64_t value) {
    if ((value > 0 && total > std::numeric_limits<std::int64_t>::max() - value) ||
        (value < 0 && total < std::numeric_limits<std::int64_t>::min() - value)) {
        return false;
    }
    total += value;
    return true;
}

[[nodiscard]] bool add_report_bytes(std::size_t& total, std::size_t amount, std::size_t limit) {
    if (amount > limit || total > limit - amount) {
        return false;
    }
    total += amount;
    return true;
}

[[nodiscard]] bool add_report_array_bytes(std::size_t& total, std::size_t count, std::size_t item_size,
                                          std::size_t limit) {
    if (item_size != 0U && count > limit / item_size) {
        return false;
    }
    return add_report_bytes(total, count * item_size, limit);
}

[[nodiscard]] std::size_t resource_index(HarTimelineResourceType type) {
    return static_cast<std::size_t>(type);
}

[[nodiscard]] std::size_t timing_index(HarTimelineTimingPhase phase) {
    return static_cast<std::size_t>(phase);
}

[[nodiscard]] std::optional<double> percentile(std::vector<double> sorted_values, double fraction) {
    if (sorted_values.empty()) {
        return std::nullopt;
    }
    std::sort(sorted_values.begin(), sorted_values.end());
    const auto rank = static_cast<std::size_t>(std::ceil(fraction * static_cast<double>(sorted_values.size())));
    const std::size_t index = std::clamp(rank, std::size_t{1U}, sorted_values.size()) - 1U;
    return sorted_values[index];
}

void validate_options(const HarTimelineOptions& options) {
    if (options.maximum_input_bytes == 0U || options.maximum_input_bytes > kHarTimelineHardMaximumInputBytes ||
        options.maximum_entries == 0U || options.maximum_entries > kHarTimelineHardMaximumEntries ||
        options.maximum_string_bytes == 0U || options.maximum_string_bytes > kHarTimelineHardMaximumStringBytes ||
        options.maximum_json_depth == 0U || options.maximum_json_depth > kHarTimelineHardMaximumJsonDepth ||
        options.maximum_json_events == 0U || options.maximum_json_events > kHarTimelineHardMaximumJsonEvents ||
        options.maximum_result_bytes < 1'024U ||
        options.maximum_result_bytes > kHarTimelineHardMaximumResultBytes) {
        throw HarInputError("HAR timeline limits are outside their supported ranges.");
    }
    if (options.include_query_values && !options.include_source_metadata) {
        throw HarInputError("Including query values requires source metadata to be enabled.");
    }
}

[[nodiscard]] Json parse_bounded_json(std::string_view input, const HarTimelineOptions& options,
                                     std::stop_token cancellation) {
    std::size_t event_count = 0U;
    std::vector<std::set<std::string, std::less<>>> open_object_keys;
    auto callback = [&](int depth, Json::parse_event_t event, Json& parsed) -> bool {
        if (cancellation.stop_requested()) {
            throw HarCancelled{};
        }
        if (depth < 0 || static_cast<std::size_t>(depth) > options.maximum_json_depth) {
            throw HarInputError("HAR JSON exceeds the configured nesting limit.");
        }
        ++event_count;
        if (event_count > options.maximum_json_events) {
            throw HarInputError("HAR JSON exceeds the configured structural event limit.");
        }
        if (is_parse_event_string(event, parsed)) {
            const auto& value = parsed.get_ref<const std::string&>();
            if (value.size() > options.maximum_string_bytes) {
                throw HarInputError("HAR JSON contains a string longer than the configured limit.");
            }
            if (event == Json::parse_event_t::key) {
                if (open_object_keys.empty()) {
                    throw HarInputError("HAR JSON object structure is malformed.");
                }
                if (!open_object_keys.back().insert(value).second) {
                    throw HarInputError("HAR JSON contains a duplicate object key.");
                }
            }
        }
        if (event == Json::parse_event_t::object_start) {
            open_object_keys.emplace_back();
        } else if (event == Json::parse_event_t::object_end) {
            if (open_object_keys.empty()) {
                throw HarInputError("HAR JSON object structure is malformed.");
            }
            open_object_keys.pop_back();
        }
        return true;
    };
    return Json::parse(input.begin(), input.end(), callback, true, false);
}

[[nodiscard]] HarTimelineReport analyze_parsed_har(const Json& document, std::size_t input_bytes,
                                                   const HarTimelineOptions& options,
                                                   std::stop_token cancellation) {
    if (!document.is_object()) {
        throw HarInputError("HAR document must be a JSON object.");
    }
    const Json& log = require_object_member(document, "log", "HAR log");
    const auto version = require_string_member(log, "version", "HAR log.version");
    if (version != "1.2") {
        throw HarInputError("Only HAR version 1.2 is supported.");
    }
    const auto* entries_json = optional_member(log, "entries");
    if (entries_json == nullptr || !entries_json->is_array()) {
        throw HarInputError("HAR log.entries must be an array.");
    }
    if (entries_json->size() > options.maximum_entries) {
        throw HarInputError("HAR entry count exceeds the configured limit.");
    }

    HarTimelineReport report;
    report.input_bytes = input_bytes;
    report.entry_count = entries_json->size();

    std::size_t result_bytes = sizeof(HarTimelineReport);
    if (!add_report_array_bytes(result_bytes, report.entry_count, sizeof(HarTimelineEntry),
                                options.maximum_result_bytes) ||
        !add_report_array_bytes(result_bytes, report.entry_count, sizeof(std::size_t),
                                options.maximum_result_bytes) ||
        !add_report_array_bytes(result_bytes, kResourceTypeCount, sizeof(HarTimelineResourceSummary),
                                options.maximum_result_bytes) ||
        !add_report_array_bytes(result_bytes, kTimingPhaseCount, sizeof(HarTimelineTimingSummary),
                                options.maximum_result_bytes)) {
        throw HarInputError("HAR analysis result would exceed the configured output limit.");
    }

    report.entries.reserve(report.entry_count);
    report.chronological_request_order.reserve(report.entry_count);
    std::vector<std::optional<std::size_t>> redirect_edges(report.entry_count);
    std::vector<RepeatGroupState> repeat_groups;
    std::map<std::string, std::size_t, std::less<>> repeat_lookup;
    std::vector<std::size_t> entry_group_ids;
    entry_group_ids.reserve(report.entry_count);
    std::vector<double> duration_samples;
    duration_samples.reserve(report.entry_count);
    std::map<int, std::size_t> status_counts;
    std::array<std::size_t, kResourceTypeCount> resource_counts{};
    std::array<std::size_t, kTimingPhaseCount> timing_counts{};
    std::array<std::size_t, kTimingPhaseCount> bottleneck_counts{};
    std::array<double, kTimingPhaseCount> timing_totals{};
    std::array<std::optional<double>, kTimingPhaseCount> timing_maxima{};
    HarTimelineTransferSummary transfer_summary;
    std::vector<std::optional<std::string>> canonical_request_urls;
    std::vector<std::optional<std::string>> redirect_targets;
    canonical_request_urls.reserve(report.entry_count);
    redirect_targets.reserve(report.entry_count);

    std::size_t index = 0U;
    for (const auto& entry_json : *entries_json) {
        if (cancellation.stop_requested()) {
            throw HarCancelled{};
        }
        if (!entry_json.is_object()) {
            throw HarInputError("Every HAR log.entries item must be an object.");
        }
        const std::string_view started_text = require_string_member(entry_json, "startedDateTime", "entry.startedDateTime");
        const auto started_at = parse_har_timestamp(started_text);
        if (!started_at.has_value()) {
            throw HarInputError("entry.startedDateTime must be a valid ISO 8601 timestamp with a time zone.");
        }

        const Json& request = require_object_member(entry_json, "request", "entry.request");
        const Json& response = require_object_member(entry_json, "response", "entry.response");
        const Json& content = require_object_member(response, "content", "response.content");
        const Json empty_timings = Json::object();
        const auto* timings_member = optional_member(entry_json, "timings");
        if (timings_member != nullptr && !timings_member->is_null() && !timings_member->is_object()) {
            throw HarInputError("entry.timings must be an object or null.");
        }
        const Json& timings_json = timings_member == nullptr || timings_member->is_null() ? empty_timings : *timings_member;
        const std::string_view method = require_string_member(request, "method", "request.method");
        validate_request_method(method);
        const std::string_view request_url = require_string_member(request, "url", "request.url");
        validate_url_string(request_url, "request.url");

        validate_name_value_array(request, "headers", "request.headers", cancellation);
        validate_name_value_array(request, "cookies", "request.cookies", cancellation);
        validate_name_value_array(request, "queryString", "request.queryString", cancellation);
        validate_name_value_array(response, "headers", "response.headers", cancellation);
        validate_name_value_array(response, "cookies", "response.cookies", cancellation);
        validate_optional_object(request, "postData", "request.postData");
        validate_optional_object(entry_json, "cache", "entry.cache");

        // Validate optional string fields even though their values are not retained by default.
        (void)optional_string_member(request, "httpVersion", "request.httpVersion");
        (void)optional_string_member(response, "httpVersion", "response.httpVersion");
        (void)optional_string_member(response, "statusText", "response.statusText");
        (void)optional_string_member(content, "mimeType", "response.content.mimeType");
        (void)optional_string_member(content, "encoding", "response.content.encoding");
        const auto redirect_url = optional_string_member(response, "redirectURL", "response.redirectURL");
        const auto resource_token = optional_string_member(entry_json, "_resourceType", "entry._resourceType");
        const auto mime = optional_string_member(content, "mimeType", "response.content.mimeType");

        const auto status = read_status_code(response);
        const auto total_duration = read_har_timing(entry_json, "time", "entry.time");
        TimingValues parsed_timings{};
        constexpr std::array<std::string_view, kTimingPhaseCount> timing_names{
            "blocked", "dns", "connect", "send", "wait", "receive", "ssl"};
        constexpr std::array<std::string_view, kTimingPhaseCount> timing_labels{
            "timings.blocked", "timings.dns", "timings.connect", "timings.send", "timings.wait",
            "timings.receive", "timings.ssl"};
        for (std::size_t phase = 0U; phase < timing_names.size(); ++phase) {
            parsed_timings.values[phase] = read_har_timing(timings_json, timing_names[phase], timing_labels[phase]);
        }

        const auto request_headers_size = read_har_size(request, "headersSize", "request.headersSize");
        const auto request_body_size = read_har_size(request, "bodySize", "request.bodySize");
        const auto response_headers_size = read_har_size(response, "headersSize", "response.headersSize");
        const auto response_body_size = read_har_size(response, "bodySize", "response.bodySize");
        const auto content_size = read_har_size(content, "size", "response.content.size");
        const auto compression = read_optional_signed_integer(content, "compression", "response.content.compression");

        HarTimelineEntry entry;
        entry.request_index = index;
        entry.started_at_unix_milliseconds = *started_at;
        entry.total_duration_ms = total_duration;
        entry.status_code = status;
        entry.redirect_response = is_redirect_status(status);
        entry.header_size_bytes = response_headers_size;
        entry.body_size_bytes = response_body_size;
        entry.content_size_bytes = content_size;
        entry.compression_delta_bytes = compression;
        if (response_headers_size.has_value() && response_body_size.has_value()) {
            if (*response_headers_size > std::numeric_limits<std::uint64_t>::max() - *response_body_size) {
                throw HarInputError("HAR response transfer size exceeds the supported range.");
            }
            entry.wire_size_bytes = *response_headers_size + *response_body_size;
        }
        entry.timings.blocked_ms = parsed_timings.values[0U];
        entry.timings.dns_ms = parsed_timings.values[1U];
        entry.timings.connect_ms = parsed_timings.values[2U];
        entry.timings.send_ms = parsed_timings.values[3U];
        entry.timings.wait_ms = parsed_timings.values[4U];
        entry.timings.receive_ms = parsed_timings.values[5U];
        entry.timings.ssl_ms = parsed_timings.values[6U];
        const std::array<std::optional<double>, kTopLevelTimingPhaseCount> top_level_timings{
            entry.timings.blocked_ms, entry.timings.dns_ms, entry.timings.connect_ms,
            entry.timings.send_ms, entry.timings.wait_ms, entry.timings.receive_ms};
        double phase_sum = 0.0;
        for (const auto& phase_value : top_level_timings) {
            if (phase_value.has_value()) {
                phase_sum += *phase_value;
                ++entry.timings.available_phase_count;
            }
        }
        if (entry.timings.available_phase_count != 0U) {
            entry.timings.available_phase_sum_ms = phase_sum;
        }
        entry.timings.all_top_level_phases_available =
            entry.timings.available_phase_count == kTopLevelTimingPhaseCount;
        entry.dominant_timing_phase = dominant_timing_phase(entry.timings);

        HarTimelineResourceType resource_type = HarTimelineResourceType::unknown;
        if (resource_token.has_value()) {
            resource_type = resource_type_from_token(*resource_token);
        }
        if (resource_type == HarTimelineResourceType::unknown && mime.has_value()) {
            resource_type = resource_type_from_mime(*mime);
        }
        entry.resource_type = resource_type;
        entry.request_header_size_bytes = request_headers_size;
        entry.request_body_size_bytes = request_body_size;
        if (request_headers_size.has_value() && request_body_size.has_value()) {
            if (*request_headers_size > std::numeric_limits<std::uint64_t>::max() - *request_body_size) {
                throw HarInputError("HAR request transfer size exceeds the supported range.");
            }
            entry.request_size_bytes = *request_headers_size + *request_body_size;
        }

        if (options.include_source_metadata) {
            entry.request_url = sanitize_request_url(request_url, options.include_query_values);
            entry.request_method = std::string(method);
            if (mime.has_value()) {
                entry.mime_type = ascii_lower(*mime);
            }
            if (entry.request_url.has_value() &&
                !add_report_bytes(result_bytes, entry.request_url->size() + 1U, options.maximum_result_bytes)) {
                throw HarInputError("HAR analysis result would exceed the configured output limit.");
            }
            if (entry.request_method.has_value() &&
                !add_report_bytes(result_bytes, entry.request_method->size() + 1U, options.maximum_result_bytes)) {
                throw HarInputError("HAR analysis result would exceed the configured output limit.");
            }
            if (entry.mime_type.has_value() &&
                !add_report_bytes(result_bytes, entry.mime_type->size() + 1U, options.maximum_result_bytes)) {
                throw HarInputError("HAR analysis result would exceed the configured output limit.");
            }
        }

        if (request_headers_size.has_value()) {
            ++transfer_summary.request_header_size_count;
            if (!add_size_checked(transfer_summary.known_request_header_bytes, *request_headers_size)) {
                throw HarInputError("HAR aggregate request header sizes exceed the supported range.");
            }
        }
        if (request_body_size.has_value()) {
            ++transfer_summary.request_body_size_count;
            if (!add_size_checked(transfer_summary.known_request_body_bytes, *request_body_size)) {
                throw HarInputError("HAR aggregate request body sizes exceed the supported range.");
            }
        }
        if (entry.request_size_bytes.has_value()) {
            ++transfer_summary.request_size_count;
            if (!add_size_checked(transfer_summary.known_request_bytes, *entry.request_size_bytes)) {
                throw HarInputError("HAR aggregate request transfer sizes exceed the supported range.");
            }
        }
        if (response_headers_size.has_value()) {
            ++transfer_summary.header_size_count;
            if (!add_size_checked(transfer_summary.known_header_bytes, *response_headers_size)) {
                throw HarInputError("HAR aggregate header sizes exceed the supported range.");
            }
        }
        if (response_body_size.has_value()) {
            ++transfer_summary.body_size_count;
            if (!add_size_checked(transfer_summary.known_body_bytes, *response_body_size)) {
                throw HarInputError("HAR aggregate body sizes exceed the supported range.");
            }
        }
        if (entry.wire_size_bytes.has_value()) {
            ++transfer_summary.wire_size_count;
            if (!add_size_checked(transfer_summary.known_wire_bytes, *entry.wire_size_bytes)) {
                throw HarInputError("HAR aggregate transfer sizes exceed the supported range.");
            }
        }
        if (content_size.has_value()) {
            ++transfer_summary.content_size_count;
            if (!add_size_checked(transfer_summary.known_content_bytes, *content_size)) {
                throw HarInputError("HAR aggregate content sizes exceed the supported range.");
            }
        }
        if (compression.has_value()) {
            ++transfer_summary.compression_delta_count;
            if (!add_signed_checked(transfer_summary.known_compression_delta_bytes, *compression)) {
                throw HarInputError("HAR aggregate compression deltas exceed the supported range.");
            }
        }

        ++status_counts[status];
        ++resource_counts[resource_index(resource_type)];
        for (std::size_t phase = 0U; phase < parsed_timings.values.size(); ++phase) {
            const auto& phase_value = parsed_timings.values[phase];
            if (!phase_value.has_value()) {
                continue;
            }
            ++timing_counts[phase];
            timing_totals[phase] += *phase_value;
            if (!timing_maxima[phase].has_value() || *phase_value > *timing_maxima[phase]) {
                timing_maxima[phase] = *phase_value;
            }
        }
        if (entry.dominant_timing_phase.has_value()) {
            ++bottleneck_counts[timing_index(*entry.dominant_timing_phase)];
        }

        if (total_duration.has_value()) {
            ++report.available_duration_count;
            report.known_duration_sum_ms += *total_duration;
            duration_samples.push_back(*total_duration);
        }
        if (entry.redirect_response) {
            ++report.redirect_response_count;
        }

        std::string repeat_key;
        repeat_key.reserve(method.size() + request_url.size() + 1U);
        repeat_key.append(method);
        repeat_key.push_back('\n');
        repeat_key.append(request_url);
        auto [repeat_it, inserted] = repeat_lookup.emplace(std::move(repeat_key), repeat_groups.size() + 1U);
        if (inserted) {
            repeat_groups.push_back(RepeatGroupState{repeat_it->second, index, 1U});
        } else {
            ++repeat_groups[repeat_it->second - 1U].count;
        }
        entry_group_ids.push_back(repeat_it->second);

        auto current_canonical_url = canonical_request_url(request_url);
        std::optional<std::string> current_redirect_target;
        if (entry.redirect_response && redirect_url.has_value() && !redirect_url->empty()) {
            const auto target = resolve_http_reference(request_url, *redirect_url);
            if (target.has_value()) {
                current_redirect_target = *target;
            }
        }
        canonical_request_urls.push_back(std::move(current_canonical_url));
        redirect_targets.push_back(std::move(current_redirect_target));

        report.entries.push_back(std::move(entry));
        report.chronological_request_order.push_back(index);
        ++index;
    }

    // Match each redirect Location to the earliest later request with the same normalized HTTP
    // URL. Other concurrent requests may appear between a redirect response and its destination.
    std::map<std::string, std::vector<std::size_t>, std::less<>> requests_by_canonical_url;
    for (std::size_t request_index = 0U; request_index < canonical_request_urls.size(); ++request_index) {
        if (cancellation.stop_requested()) {
            throw HarCancelled{};
        }
        if (canonical_request_urls[request_index].has_value()) {
            requests_by_canonical_url[*canonical_request_urls[request_index]].push_back(request_index);
        }
    }
    std::map<std::string, std::size_t, std::less<>> redirect_target_cursors;
    std::vector<bool> used_redirect_targets(report.entry_count, false);
    for (std::size_t redirect_index = 0U; redirect_index < redirect_targets.size(); ++redirect_index) {
        if (cancellation.stop_requested()) {
            throw HarCancelled{};
        }
        if (!redirect_targets[redirect_index].has_value()) {
            continue;
        }
        const std::string& target = *redirect_targets[redirect_index];
        const auto candidates = requests_by_canonical_url.find(target);
        if (candidates == requests_by_canonical_url.end()) {
            continue;
        }
        std::size_t& cursor = redirect_target_cursors[target];
        while (cursor < candidates->second.size() &&
               (candidates->second[cursor] <= redirect_index || used_redirect_targets[candidates->second[cursor]])) {
            ++cursor;
        }
        if (cursor < candidates->second.size()) {
            const std::size_t target_index = candidates->second[cursor++];
            redirect_edges[redirect_index] = target_index;
            used_redirect_targets[target_index] = true;
        }
    }

    report.unavailable_duration_count = report.entry_count - report.available_duration_count;
    report.mean_duration_ms = report.available_duration_count == 0U
                                  ? std::nullopt
                                  : std::optional<double>{report.known_duration_sum_ms /
                                                          static_cast<double>(report.available_duration_count)};
    if (!duration_samples.empty()) {
        auto sorted_durations = duration_samples;
        std::sort(sorted_durations.begin(), sorted_durations.end());
        const std::size_t middle = sorted_durations.size() / 2U;
        report.median_duration_ms = sorted_durations.size() % 2U == 0U
                                        ? (sorted_durations[middle - 1U] + sorted_durations[middle]) / 2.0
                                        : sorted_durations[middle];
        report.maximum_duration_ms = sorted_durations.back();
        report.p95_duration_ms = percentile(std::move(duration_samples), 0.95);
    }

    std::stable_sort(report.chronological_request_order.begin(), report.chronological_request_order.end(),
                     [&](std::size_t left, std::size_t right) {
                         const auto left_time = report.entries[left].started_at_unix_milliseconds;
                         const auto right_time = report.entries[right].started_at_unix_milliseconds;
                         if (left_time != right_time) {
                             return left_time < right_time;
                         }
                         return left < right;
                     });

    std::vector<std::size_t> report_group_ids(repeat_groups.size(), 0U);
    for (const auto& group : repeat_groups) {
        if (group.count <= 1U) {
            continue;
        }
        ++report.repeated_request_group_count;
        report.repeated_request_count += group.count - 1U;
        const std::size_t report_group_id = report.repeated_request_groups.size() + 1U;
        report_group_ids[group.id - 1U] = report_group_id;
        report.repeated_request_groups.push_back(
            HarTimelineRepeatedRequestGroup{report_group_id, group.first_request_index, group.count});
    }
    for (std::size_t entry_index = 0U; entry_index < report.entries.size(); ++entry_index) {
        const std::size_t internal_group_id = entry_group_ids[entry_index];
        const std::size_t report_group_id = report_group_ids[internal_group_id - 1U];
        if (report_group_id != 0U) {
            report.entries[entry_index].repeated_request_group_id = report_group_id;
            report.entries[entry_index].repeated_request_count = repeat_groups[internal_group_id - 1U].count;
        }
    }

    std::vector<bool> assigned_to_redirect_chain(report.entry_count, false);
    for (std::size_t start = 0U; start < redirect_edges.size(); ++start) {
        if (assigned_to_redirect_chain[start] || !redirect_edges[start].has_value()) {
            continue;
        }
        if (start > 0U && redirect_edges[start - 1U].has_value() && *redirect_edges[start - 1U] == start) {
            continue;
        }
        std::size_t end = start;
        std::size_t hops = 0U;
        double total_duration = 0.0;
        bool all_durations_available = true;
        while (end < redirect_edges.size() && redirect_edges[end].has_value()) {
            if (cancellation.stop_requested()) {
                throw HarCancelled{};
            }
            assigned_to_redirect_chain[end] = true;
            ++hops;
            const auto& duration = report.entries[end].total_duration_ms;
            if (duration.has_value()) {
                total_duration += *duration;
            } else {
                all_durations_available = false;
            }
            end = *redirect_edges[end];
            if (end >= report.entry_count || assigned_to_redirect_chain[end]) {
                break;
            }
            assigned_to_redirect_chain[end] = true;
        }
        if (hops == 0U) {
            continue;
        }
        const std::size_t chain_id = report.redirect_chains.size() + 1U;
        for (std::size_t hop = 0U, current = start; hop < hops; ++hop) {
            auto& chain_entry = report.entries[current];
            chain_entry.redirect_chain_id = chain_id;
            chain_entry.redirect_hop_index = hop;
            chain_entry.redirect_target_request_index = redirect_edges[current];
            current = *redirect_edges[current];
        }
        if (end < report.entries.size()) {
            report.entries[end].redirect_chain_id = chain_id;
            report.entries[end].redirect_hop_index = hops;
        }
        report.redirect_chains.push_back(HarTimelineRedirectChain{
            chain_id, start, end, hops,
            all_durations_available ? std::optional<double>{total_duration} : std::nullopt});
    }
    report.redirect_chain_count = report.redirect_chains.size();

    report.status_summary.reserve(status_counts.size());
    for (const auto& [code, count] : status_counts) {
        report.status_summary.push_back(HarTimelineStatusSummary{code, count});
    }
    report.resource_summary.reserve(kResourceTypeCount);
    for (std::size_t resource = 0U; resource < resource_counts.size(); ++resource) {
        report.resource_summary.push_back(HarTimelineResourceSummary{
            static_cast<HarTimelineResourceType>(resource), resource_counts[resource]});
    }
    report.timing_summary.reserve(kTimingPhaseCount);
    for (std::size_t phase = 0U; phase < kTimingPhaseCount; ++phase) {
        report.timing_summary.push_back(HarTimelineTimingSummary{
            static_cast<HarTimelineTimingPhase>(phase), timing_counts[phase],
            report.entry_count - timing_counts[phase], timing_totals[phase], timing_maxima[phase],
            bottleneck_counts[phase]});
    }
    transfer_summary.request_header_size_unavailable_count =
        report.entry_count - transfer_summary.request_header_size_count;
    transfer_summary.request_body_size_unavailable_count =
        report.entry_count - transfer_summary.request_body_size_count;
    transfer_summary.request_size_unavailable_count = report.entry_count - transfer_summary.request_size_count;
    transfer_summary.header_size_unavailable_count = report.entry_count - transfer_summary.header_size_count;
    transfer_summary.body_size_unavailable_count = report.entry_count - transfer_summary.body_size_count;
    transfer_summary.wire_size_unavailable_count = report.entry_count - transfer_summary.wire_size_count;
    transfer_summary.content_size_unavailable_count = report.entry_count - transfer_summary.content_size_count;
    transfer_summary.compression_delta_unavailable_count =
        report.entry_count - transfer_summary.compression_delta_count;
    report.transfer_summary = transfer_summary;

    if (!add_report_array_bytes(result_bytes, report.redirect_chains.size(), sizeof(HarTimelineRedirectChain),
                                options.maximum_result_bytes) ||
        !add_report_array_bytes(result_bytes, report.repeated_request_groups.size(),
                                sizeof(HarTimelineRepeatedRequestGroup), options.maximum_result_bytes) ||
        !add_report_array_bytes(result_bytes, status_counts.size(), sizeof(HarTimelineStatusSummary),
                                options.maximum_result_bytes)) {
        throw HarInputError("HAR analysis result would exceed the configured output limit.");
    }
    report.result_bytes = result_bytes;
    return report;
}

} // namespace

OperationResult<HarTimelineReport> analyze_har_timeline(std::string_view input, const HarTimelineOptions& options,
                                                        std::stop_token cancellation) {
    try {
        validate_options(options);
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "HAR timeline analysis was cancelled."};
        }
        if (input.size() > options.maximum_input_bytes) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "HAR document exceeds the configured input size limit."};
        }
        const Json document = parse_bounded_json(input, options, cancellation);
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "HAR timeline analysis was cancelled."};
        }
        return analyze_parsed_har(document, input.size(), options, cancellation);
    } catch (const HarCancelled&) {
        return OperationError{OperationErrorCode::cancelled, "HAR timeline analysis was cancelled."};
    } catch (const HarInputError& error) {
        return OperationError{OperationErrorCode::invalid_input, error.what()};
    } catch (const Json::exception&) {
        // Parser diagnostics can contain excerpts of the HAR, including private URLs and values.
        return OperationError{OperationErrorCode::invalid_input, "HAR document is not valid bounded JSON."};
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error, "Insufficient memory to analyze the HAR document."};
    } catch (const std::exception&) {
        return OperationError{OperationErrorCode::internal_error, "HAR timeline analysis failed unexpectedly."};
    }
}

std::string to_string(HarTimelineResourceType type) {
    switch (type) {
    case HarTimelineResourceType::document: return "document";
    case HarTimelineResourceType::stylesheet: return "stylesheet";
    case HarTimelineResourceType::script: return "script";
    case HarTimelineResourceType::image: return "image";
    case HarTimelineResourceType::media: return "media";
    case HarTimelineResourceType::font: return "font";
    case HarTimelineResourceType::xhr: return "xhr";
    case HarTimelineResourceType::fetch: return "fetch";
    case HarTimelineResourceType::websocket: return "websocket";
    case HarTimelineResourceType::other: return "other";
    case HarTimelineResourceType::unknown: return "unknown";
    }
    return "unknown";
}

std::string to_string(HarTimelineTimingPhase phase) {
    switch (phase) {
    case HarTimelineTimingPhase::blocked: return "blocked";
    case HarTimelineTimingPhase::dns: return "dns";
    case HarTimelineTimingPhase::connect: return "connect";
    case HarTimelineTimingPhase::send: return "send";
    case HarTimelineTimingPhase::wait: return "wait";
    case HarTimelineTimingPhase::receive: return "receive";
    case HarTimelineTimingPhase::ssl: return "ssl";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
