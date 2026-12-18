// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/link_rescue.h"

#include <unicode/uidna.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

namespace nudglet::diagnostics {
namespace {

struct UrlParts {
    std::string scheme;
    std::string host;
    std::optional<std::string> port;
    std::string path;
    std::string query;
    std::string fragment;
    bool has_query{};
    bool has_fragment{};
};

[[nodiscard]] char lower_ascii(char value) noexcept {
    if (value >= 'A' && value <= 'Z') {
        return static_cast<char>(value + ('a' - 'A'));
    }
    return value;
}

[[nodiscard]] std::string lowercase_ascii(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), lower_ascii);
    return result;
}

[[nodiscard]] std::string_view trim_ascii(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' || value.front() == '\r' ||
                              value.front() == '\n' || value.front() == '\f')) {
        value.remove_prefix(1U);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r' ||
                              value.back() == '\n' || value.back() == '\f')) {
        value.remove_suffix(1U);
    }
    return value;
}

[[nodiscard]] bool valid_utf8(std::string_view value) noexcept {
    for (std::size_t index = 0U; index < value.size();) {
        const auto first = static_cast<unsigned char>(value[index]);
        if (first <= 0x7fU) {
            ++index;
            continue;
        }
        if (first >= 0xc2U && first <= 0xdfU && index + 1U < value.size() &&
            (static_cast<unsigned char>(value[index + 1U]) & 0xc0U) == 0x80U) {
            index += 2U;
            continue;
        }
        if (first >= 0xe0U && first <= 0xefU && index + 2U < value.size()) {
            const auto second = static_cast<unsigned char>(value[index + 1U]);
            const auto third = static_cast<unsigned char>(value[index + 2U]);
            if ((second & 0xc0U) != 0x80U || (third & 0xc0U) != 0x80U ||
                (first == 0xe0U && second < 0xa0U) || (first == 0xedU && second >= 0xa0U)) {
                return false;
            }
            index += 3U;
            continue;
        }
        if (first >= 0xf0U && first <= 0xf4U && index + 3U < value.size()) {
            const auto second = static_cast<unsigned char>(value[index + 1U]);
            if ((second & 0xc0U) != 0x80U ||
                (static_cast<unsigned char>(value[index + 2U]) & 0xc0U) != 0x80U ||
                (static_cast<unsigned char>(value[index + 3U]) & 0xc0U) != 0x80U ||
                (first == 0xf0U && second < 0x90U) || (first == 0xf4U && second >= 0x90U)) {
                return false;
            }
            index += 4U;
            continue;
        }
        return false;
    }
    return true;
}

[[nodiscard]] int hex_value(char value) noexcept {
    if (value >= '0' && value <= '9') {
        return value - '0';
    }
    if (value >= 'a' && value <= 'f') {
        return value - 'a' + 10;
    }
    if (value >= 'A' && value <= 'F') {
        return value - 'A' + 10;
    }
    return -1;
}

[[nodiscard]] bool is_unreserved(unsigned char value) noexcept {
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
           (value >= '0' && value <= '9') || value == '-' || value == '.' || value == '_' || value == '~';
}

[[nodiscard]] bool is_forbidden_url_byte(unsigned char value) noexcept {
    return value == 0U || value <= 0x20U || value == 0x7fU || value == '\\';
}

// Decoded components are ordinary text: printable bytes such as space are legal once unescaped.
[[nodiscard]] bool is_forbidden_decoded_byte(unsigned char value) noexcept {
    return value == 0U || value < 0x20U || value == 0x7fU;
}

[[nodiscard]] bool is_allowed_component_byte(unsigned char value, bool path, bool query_or_fragment) noexcept {
    if (is_unreserved(value)) {
        return true;
    }
    constexpr std::string_view kSubDelimiters = "!$&'()*+,;=";
    if (kSubDelimiters.find(static_cast<char>(value)) != std::string_view::npos || value == ':' || value == '@') {
        return true;
    }
    if (path && value == '/') {
        return true;
    }
    return query_or_fragment && (value == '/' || value == '?');
}

[[nodiscard]] std::optional<std::string> normalize_component(std::string_view value, bool path,
                                                             bool query_or_fragment) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(value.size());
    for (std::size_t index = 0U; index < value.size(); ++index) {
        const auto byte = static_cast<unsigned char>(value[index]);
        if (byte == '%') {
            if (index + 2U >= value.size()) {
                return std::nullopt;
            }
            const auto high = hex_value(value[index + 1U]);
            const auto low = hex_value(value[index + 2U]);
            if (high < 0 || low < 0) {
                return std::nullopt;
            }
            const auto decoded = static_cast<unsigned char>((high << 4) | low);
            if (is_forbidden_url_byte(decoded)) {
                return std::nullopt;
            }
            if (is_unreserved(decoded)) {
                result.push_back(static_cast<char>(decoded));
            } else {
                result.push_back('%');
                result.push_back(kHex[decoded >> 4U]);
                result.push_back(kHex[decoded & 0x0fU]);
            }
            index += 2U;
        } else if (byte < 0x80U && is_allowed_component_byte(byte, path, query_or_fragment)) {
            result.push_back(static_cast<char>(byte));
        } else {
            result.push_back('%');
            result.push_back(kHex[byte >> 4U]);
            result.push_back(kHex[byte & 0x0fU]);
        }
    }
    return result;
}

[[nodiscard]] std::optional<std::string> decode_component_bytes(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (std::size_t index = 0U; index < value.size(); ++index) {
        auto byte = static_cast<unsigned char>(value[index]);
        if (byte == '%') {
            if (index + 2U >= value.size()) {
                return std::nullopt;
            }
            const auto high = hex_value(value[index + 1U]);
            const auto low = hex_value(value[index + 2U]);
            if (high < 0 || low < 0) {
                return std::nullopt;
            }
            byte = static_cast<unsigned char>((high << 4) | low);
            index += 2U;
        }
        if (is_forbidden_decoded_byte(byte)) {
            return std::nullopt;
        }
        result.push_back(static_cast<char>(byte));
    }
    return result;
}

[[nodiscard]] std::optional<std::string> host_to_ascii(std::string_view host) {
    if (host.empty() || host.size() > kLinkRescueMaximumUrlBytes || host.find('%') != std::string_view::npos ||
        host.find('@') != std::string_view::npos) {
        return std::nullopt;
    }
    UErrorCode status = U_ZERO_ERROR;
    constexpr std::uint32_t flags = UIDNA_USE_STD3_RULES | UIDNA_CHECK_BIDI | UIDNA_CHECK_CONTEXTJ |
                                    UIDNA_NONTRANSITIONAL_TO_ASCII;
    UIDNA* raw_idna = uidna_openUTS46(flags, &status);
    if (U_FAILURE(status) || raw_idna == nullptr) {
        return std::nullopt;
    }
    struct UidnaCloser {
        void operator()(UIDNA* value) const noexcept { uidna_close(value); }
    };
    const auto idna = std::unique_ptr<UIDNA, UidnaCloser>(raw_idna);
    const auto capacity = host.size() * 4U + 64U;
    if (capacity > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        return std::nullopt;
    }
    std::vector<char> output(capacity);
    UIDNAInfo info = UIDNA_INFO_INITIALIZER;
    const auto written = uidna_nameToASCII_UTF8(idna.get(), host.data(), static_cast<std::int32_t>(host.size()),
                                                 output.data(), static_cast<std::int32_t>(output.size()), &info,
                                                 &status);
    if (U_FAILURE(status) || info.errors != 0U || written <= 0) {
        return std::nullopt;
    }
    std::string ascii(output.data(), static_cast<std::size_t>(written));
    std::transform(ascii.begin(), ascii.end(), ascii.begin(), lower_ascii);
    const auto effective_size = !ascii.empty() && ascii.back() == '.' ? ascii.size() - 1U : ascii.size();
    if (effective_size == 0U || effective_size > 253U) {
        return std::nullopt;
    }
    std::size_t label_start = 0U;
    while (label_start < effective_size) {
        const auto dot = ascii.find('.', label_start);
        const auto label_end = dot == std::string::npos || dot >= effective_size ? effective_size : dot;
        const auto label_size = label_end - label_start;
        if (label_size == 0U || label_size > 63U || ascii[label_start] == '-' || ascii[label_end - 1U] == '-') {
            return std::nullopt;
        }
        label_start = label_end + 1U;
    }
    return ascii;
}

[[nodiscard]] std::optional<std::string> normalize_port(std::string_view raw_port, std::string_view scheme) {
    if (raw_port.empty()) {
        return std::nullopt;
    }
    unsigned int port = 0U;
    for (const auto character : raw_port) {
        if (character < '0' || character > '9') {
            return std::nullopt;
        }
        const auto digit = static_cast<unsigned int>(character - '0');
        if (port > (65535U - digit) / 10U) {
            return std::nullopt;
        }
        port = port * 10U + digit;
    }
    if ((scheme == "http" && port == 80U) || (scheme == "https" && port == 443U)) {
        return std::string{};
    }
    return std::to_string(port);
}

[[nodiscard]] bool valid_ipv6(std::string_view host) {
    if (host.size() < 3U || host.find(':') == std::string_view::npos || host.find('%') != std::string_view::npos) {
        return false;
    }
    const std::string owned(host);
    std::array<unsigned char, 16> address{};
#ifdef _WIN32
    return InetPtonA(AF_INET6, owned.c_str(), address.data()) == 1;
#else
    return inet_pton(AF_INET6, owned.c_str(), address.data()) == 1;
#endif
}

[[nodiscard]] bool valid_scheme(std::string_view scheme) noexcept {
    if (scheme.empty() || !((scheme.front() >= 'a' && scheme.front() <= 'z') ||
                            (scheme.front() >= 'A' && scheme.front() <= 'Z'))) {
        return false;
    }
    for (const auto character : scheme.substr(1U)) {
        const auto byte = static_cast<unsigned char>(character);
        if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
              (byte >= '0' && byte <= '9') || byte == '+' || byte == '-' || byte == '.')) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] OperationResult<UrlParts> parse_url(std::string_view input) {
    const auto value = trim_ascii(input);
    if (value.empty() || value.size() > kLinkRescueMaximumUrlBytes || !valid_utf8(value)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The URL is empty, malformed, or exceeds the 8 KiB limit."};
    }
    for (const auto character : value) {
        if (is_forbidden_url_byte(static_cast<unsigned char>(character))) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "The URL contains whitespace, a control byte, or a backslash."};
        }
    }
    const auto colon = value.find(':');
    if (colon == std::string_view::npos || !valid_scheme(value.substr(0U, colon))) {
        return OperationError{OperationErrorCode::invalid_input, "The URL must have an absolute HTTP(S) scheme."};
    }
    UrlParts parts;
    parts.scheme = lowercase_ascii(value.substr(0U, colon));
    if (parts.scheme != "http" && parts.scheme != "https") {
        return OperationError{OperationErrorCode::unsupported, "Only absolute HTTP and HTTPS URLs are supported."};
    }
    auto remainder = value.substr(colon + 1U);
    if (!remainder.starts_with("//")) {
        return OperationError{OperationErrorCode::invalid_input, "The HTTP(S) URL has no authority."};
    }
    remainder.remove_prefix(2U);
    const auto authority_end = remainder.find_first_of("/?#");
    auto authority = remainder.substr(0U, authority_end);
    remainder = authority_end == std::string_view::npos ? std::string_view{} : remainder.substr(authority_end);
    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The URL authority is empty or contains user credentials."};
    }

    std::string_view raw_host;
    std::optional<std::string> port;
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string_view::npos || !valid_ipv6(authority.substr(1U, close - 1U))) {
            return OperationError{OperationErrorCode::invalid_input, "The URL contains an invalid IPv6 host."};
        }
        raw_host = authority.substr(0U, close + 1U);
        const auto suffix = authority.substr(close + 1U);
        if (!suffix.empty()) {
            if (suffix.front() != ':') {
                return OperationError{OperationErrorCode::invalid_input, "The URL authority is malformed."};
            }
            auto normalized = normalize_port(suffix.substr(1U), parts.scheme);
            if (!normalized.has_value()) {
                return OperationError{OperationErrorCode::invalid_input, "The URL port is invalid."};
            }
            if (!normalized->empty()) {
                port = std::move(*normalized);
            }
        }
        parts.host = lowercase_ascii(raw_host);
    } else {
        const auto host_colon = authority.rfind(':');
        if (host_colon != std::string_view::npos) {
            if (authority.find(':') != host_colon) {
                return OperationError{OperationErrorCode::invalid_input,
                                      "IPv6 URL hosts must be enclosed in brackets."};
            }
            raw_host = authority.substr(0U, host_colon);
            auto normalized = normalize_port(authority.substr(host_colon + 1U), parts.scheme);
            if (!normalized.has_value()) {
                return OperationError{OperationErrorCode::invalid_input, "The URL port is invalid."};
            }
            if (!normalized->empty()) {
                port = std::move(*normalized);
            }
        } else {
            raw_host = authority;
        }
        const auto ascii_host = host_to_ascii(raw_host);
        if (!ascii_host.has_value()) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "The URL host is not a valid internationalized DNS name."};
        }
        parts.host = *ascii_host;
    }
    parts.port = std::move(port);

    auto fragment_start = remainder.find('#');
    auto before_fragment = fragment_start == std::string_view::npos ? remainder : remainder.substr(0U, fragment_start);
    if (fragment_start != std::string_view::npos) {
        parts.has_fragment = true;
        parts.fragment = std::string(remainder.substr(fragment_start + 1U));
    }
    const auto query_start = before_fragment.find('?');
    auto raw_path = query_start == std::string_view::npos ? before_fragment : before_fragment.substr(0U, query_start);
    if (query_start != std::string_view::npos) {
        parts.has_query = true;
        parts.query = std::string(before_fragment.substr(query_start + 1U));
    }
    if (!raw_path.empty() && raw_path.front() != '/') {
        return OperationError{OperationErrorCode::invalid_input, "The URL path is not absolute."};
    }
    parts.path = std::string(raw_path);
    return parts;
}

[[nodiscard]] std::string remove_dot_segments(std::string_view path) {
    std::string input(path);
    std::string output;
    while (!input.empty()) {
        if (input.starts_with("../")) {
            input.erase(0U, 3U);
        } else if (input.starts_with("./")) {
            input.erase(0U, 2U);
        } else if (input.starts_with("/./")) {
            input.erase(0U, 2U);
        } else if (input == "/.") {
            input = "/";
        } else if (input.starts_with("/../")) {
            input.erase(0U, 3U);
            const auto last_slash = output.rfind('/');
            if (last_slash == std::string::npos) {
                output.clear();
            } else {
                output.erase(last_slash);
            }
        } else if (input == "/..") {
            input = "/";
            const auto last_slash = output.rfind('/');
            if (last_slash == std::string::npos) {
                output.clear();
            } else {
                output.erase(last_slash);
            }
        } else if (input == "." || input == "..") {
            input.clear();
        } else {
            std::size_t segment_end = 0U;
            if (input.front() == '/') {
                segment_end = input.find('/', 1U);
            } else {
                segment_end = input.find('/');
            }
            if (segment_end == std::string::npos) {
                output.append(input);
                input.clear();
            } else {
                output.append(input, 0U, segment_end);
                input.erase(0U, segment_end);
            }
        }
    }
    return output.empty() ? "/" : output;
}

[[nodiscard]] std::optional<std::string> render_url(const UrlParts& parts) {
    auto normalized_path = normalize_component(parts.path.empty() ? std::string_view("/")
                                                                  : std::string_view(parts.path),
                                               true, false);
    if (!normalized_path.has_value()) {
        return std::nullopt;
    }
    auto path = remove_dot_segments(*normalized_path);
    auto query = normalize_component(parts.query, false, true);
    auto fragment = normalize_component(parts.fragment, false, true);
    if (!query.has_value() || !fragment.has_value()) {
        return std::nullopt;
    }
    std::string result;
    result.reserve(parts.scheme.size() + parts.host.size() + path.size() + query->size() + fragment->size() + 16U);
    result.append(parts.scheme).append("://").append(parts.host);
    if (parts.port.has_value()) {
        result.push_back(':');
        result.append(*parts.port);
    }
    result.append(path);
    if (parts.has_query) {
        result.push_back('?');
        result.append(*query);
    }
    if (parts.has_fragment) {
        result.push_back('#');
        result.append(*fragment);
    }
    if (result.size() > kLinkRescueMaximumUrlBytes) {
        return std::nullopt;
    }
    return result;
}

[[nodiscard]] OperationResult<std::string> normalize_url(std::string_view url) {
    auto parsed = parse_url(url);
    if (const auto* error = std::get_if<OperationError>(&parsed)) {
        return *error;
    }
    const auto normalized = render_url(std::get<UrlParts>(parsed));
    if (!normalized.has_value()) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The normalized URL is malformed or exceeds the 8 KiB limit."};
    }
    return *normalized;
}

[[nodiscard]] bool is_tracking_parameter(std::string_view decoded_key) {
    const auto key = lowercase_ascii(decoded_key);
    constexpr std::array<std::string_view, 21> kExact{
        "fbclid", "gclid", "dclid", "gbraid", "wbraid", "msclkid", "twclid", "igshid", "mc_cid",
        "mc_eid", "mkt_tok", "yclid", "wickedid", "oly_anon_id", "oly_enc_id", "vero_id", "vero_conv",
        "_ga", "_gl", "s_cid", "ef_id"};
    if (std::find(kExact.begin(), kExact.end(), key) != kExact.end()) {
        return true;
    }
    constexpr std::array<std::string_view, 8> kPrefixes{
        "utm_", "vero_", "oly_", "pk_", "matomo_", "elqtrack", "ga_", "mc_"};
    return std::any_of(kPrefixes.begin(), kPrefixes.end(), [&key](std::string_view prefix) {
        return key.starts_with(prefix);
    });
}

struct QueryParameter {
    std::string_view raw;
    std::string_view key;
    std::size_t occurrence{};
};

[[nodiscard]] std::vector<QueryParameter> split_query(std::string_view query) {
    std::vector<QueryParameter> parameters;
    std::size_t start = 0U;
    std::size_t occurrence = 1U;
    for (;;) {
        const auto separator = query.find('&', start);
        const auto end = separator == std::string_view::npos ? query.size() : separator;
        const auto raw = query.substr(start, end - start);
        const auto equals = raw.find('=');
        parameters.push_back(QueryParameter{raw, raw.substr(0U, equals), occurrence});
        if (separator == std::string_view::npos) {
            break;
        }
        start = separator + 1U;
        ++occurrence;
    }
    return parameters;
}

[[nodiscard]] OperationResult<LinkRescueResult> clean_normalized_url(std::string normalized,
                                                                     const LinkRescueOptions& options,
                                                                     std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Link cleanup was cancelled."};
    }
    auto parsed = parse_url(normalized);
    if (const auto* error = std::get_if<OperationError>(&parsed)) {
        return *error;
    }
    auto parts = std::get<UrlParts>(std::move(parsed));
    LinkRescueResult result;
    const auto parameters = parts.has_query ? split_query(parts.query) : std::vector<QueryParameter>{};

    if (options.detect_duplicate_parameters && !parameters.empty()) {
        std::map<std::string, std::pair<std::string, std::size_t>, std::less<>> first_by_key;
        for (const auto& parameter : parameters) {
            if (parameter.key.empty()) {
                continue;
            }
            if (cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "Link cleanup was cancelled."};
            }
            const auto decoded = decode_component_bytes(parameter.key);
            const auto comparison_key = decoded.value_or(std::string(parameter.key));
            const auto display_name = decoded.has_value() && valid_utf8(*decoded) ? *decoded
                                                                                   : std::string(parameter.key);
            const auto [found, inserted] = first_by_key.emplace(comparison_key,
                                                                 std::pair<std::string, std::size_t>{
                                                                     display_name, parameter.occurrence});
            if (!inserted) {
                result.duplicate_parameters.push_back(
                    LinkRescueDuplicateParameter{found->second.first, found->second.second, parameter.occurrence});
            }
        }
    }

    if (parts.has_query && options.remove_tracking_parameters && !parameters.empty()) {
        std::vector<std::string_view> kept;
        kept.reserve(parameters.size());
        for (const auto& parameter : parameters) {
            const auto decoded = decode_component_bytes(parameter.key);
            if (!parameter.key.empty() && decoded.has_value() && is_tracking_parameter(*decoded)) {
                ++result.removed_tracking_parameters;
            } else {
                kept.push_back(parameter.raw);
            }
        }
        if (result.removed_tracking_parameters > 0U) {
            parts.query.clear();
            for (std::size_t index = 0U; index < kept.size(); ++index) {
                if (index > 0U) {
                    parts.query.push_back('&');
                }
                parts.query.append(kept[index]);
            }
            if (kept.empty()) {
                parts.has_query = false;
            }
        }
    }

    const auto cleaned = render_url(parts);
    if (!cleaned.has_value()) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The cleaned URL exceeds the 8 KiB output limit."};
    }
    result.url = *cleaned;
    return result;
}

[[nodiscard]] bool ascii_space(char value) noexcept {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\f';
}

[[nodiscard]] bool contains_rel_canonical(std::string_view rel) {
    std::size_t position = 0U;
    while (position < rel.size()) {
        while (position < rel.size() && ascii_space(rel[position])) {
            ++position;
        }
        const auto start = position;
        while (position < rel.size() && !ascii_space(rel[position])) {
            ++position;
        }
        if (lowercase_ascii(rel.substr(start, position - start)) == "canonical") {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::size_t find_case_insensitive(std::string_view value, std::string_view needle,
                                                std::size_t start) {
    if (needle.empty() || start > value.size() || needle.size() > value.size() - start) {
        return std::string_view::npos;
    }
    for (std::size_t index = start; index + needle.size() <= value.size(); ++index) {
        bool match = true;
        for (std::size_t offset = 0U; offset < needle.size(); ++offset) {
            if (lower_ascii(value[index + offset]) != lower_ascii(needle[offset])) {
                match = false;
                break;
            }
        }
        if (match) {
            return index;
        }
    }
    return std::string_view::npos;
}

[[nodiscard]] std::optional<std::string> utf8_from_codepoint(std::uint32_t value) {
    if (value == 0U || value > 0x10ffffU || (value >= 0xd800U && value <= 0xdfffU)) {
        return std::nullopt;
    }
    std::string result;
    if (value <= 0x7fU) {
        result.push_back(static_cast<char>(value));
    } else if (value <= 0x7ffU) {
        result.push_back(static_cast<char>(0xc0U | (value >> 6U)));
        result.push_back(static_cast<char>(0x80U | (value & 0x3fU)));
    } else if (value <= 0xffffU) {
        result.push_back(static_cast<char>(0xe0U | (value >> 12U)));
        result.push_back(static_cast<char>(0x80U | ((value >> 6U) & 0x3fU)));
        result.push_back(static_cast<char>(0x80U | (value & 0x3fU)));
    } else {
        result.push_back(static_cast<char>(0xf0U | (value >> 18U)));
        result.push_back(static_cast<char>(0x80U | ((value >> 12U) & 0x3fU)));
        result.push_back(static_cast<char>(0x80U | ((value >> 6U) & 0x3fU)));
        result.push_back(static_cast<char>(0x80U | (value & 0x3fU)));
    }
    return result;
}

[[nodiscard]] std::optional<std::string> decode_html_entities(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (std::size_t index = 0U; index < value.size();) {
        if (value[index] != '&') {
            result.push_back(value[index++]);
            continue;
        }
        const auto semicolon = value.find(';', index + 1U);
        if (semicolon == std::string_view::npos || semicolon - index > 16U) {
            result.push_back(value[index++]);
            continue;
        }
        const auto name = value.substr(index + 1U, semicolon - index - 1U);
        std::optional<std::string> replacement;
        if (name == "amp") {
            replacement = "&";
        } else if (name == "quot") {
            replacement = "\"";
        } else if (name == "apos") {
            replacement = "'";
        } else if (name == "lt") {
            replacement = "<";
        } else if (name == "gt") {
            replacement = ">";
        } else if (name.size() >= 2U && name.front() == '#') {
            std::uint32_t codepoint = 0U;
            std::size_t digit_start = 1U;
            unsigned int base = 10U;
            if (digit_start < name.size() && (name[digit_start] == 'x' || name[digit_start] == 'X')) {
                ++digit_start;
                base = 16U;
            }
            if (digit_start == name.size()) {
                return std::nullopt;
            }
            bool valid = true;
            for (std::size_t digit_index = digit_start; digit_index < name.size(); ++digit_index) {
                const auto digit = base == 16U ? hex_value(name[digit_index])
                                               : (name[digit_index] >= '0' && name[digit_index] <= '9'
                                                      ? name[digit_index] - '0'
                                                      : -1);
                if (digit < 0 || static_cast<unsigned int>(digit) >= base ||
                    codepoint > (0x10ffffU - static_cast<unsigned int>(digit)) / base) {
                    valid = false;
                    break;
                }
                codepoint = codepoint * base + static_cast<unsigned int>(digit);
            }
            if (!valid) {
                return std::nullopt;
            }
            replacement = utf8_from_codepoint(codepoint);
            if (!replacement.has_value()) {
                return std::nullopt;
            }
        }
        if (replacement.has_value()) {
            result.append(*replacement);
            index = semicolon + 1U;
        } else {
            result.append(value.substr(index, semicolon - index + 1U));
            index = semicolon + 1U;
        }
        if (result.size() > kLinkRescueMaximumUrlBytes) {
            return std::nullopt;
        }
    }
    return result;
}

struct LinkAttributes {
    std::optional<std::string> rel;
    std::optional<std::string> href;
};

[[nodiscard]] LinkAttributes parse_link_attributes(std::string_view tag, std::size_t position) {
    LinkAttributes attributes;
    while (position < tag.size()) {
        while (position < tag.size() && (ascii_space(tag[position]) || tag[position] == '/')) {
            ++position;
        }
        if (position >= tag.size() || tag[position] == '>') {
            break;
        }
        const auto name_start = position;
        while (position < tag.size() && !ascii_space(tag[position]) && tag[position] != '=' && tag[position] != '/' &&
               tag[position] != '>') {
            ++position;
        }
        if (position == name_start) {
            ++position;
            continue;
        }
        const auto name = lowercase_ascii(tag.substr(name_start, position - name_start));
        while (position < tag.size() && ascii_space(tag[position])) {
            ++position;
        }
        std::string value;
        if (position < tag.size() && tag[position] == '=') {
            ++position;
            while (position < tag.size() && ascii_space(tag[position])) {
                ++position;
            }
            if (position < tag.size() && (tag[position] == '\'' || tag[position] == '"')) {
                const auto quote = tag[position++];
                const auto value_start = position;
                while (position < tag.size() && tag[position] != quote) {
                    ++position;
                }
                value.assign(tag.substr(value_start, position - value_start));
                if (position < tag.size()) {
                    ++position;
                }
            } else {
                const auto value_start = position;
                while (position < tag.size() && !ascii_space(tag[position]) && tag[position] != '>') {
                    ++position;
                }
                value.assign(tag.substr(value_start, position - value_start));
            }
        }
        if (name == "rel" && !attributes.rel.has_value()) {
            attributes.rel = std::move(value);
        } else if (name == "href" && !attributes.href.has_value()) {
            attributes.href = std::move(value);
        }
    }
    return attributes;
}

[[nodiscard]] bool looks_like_absolute_reference(std::string_view reference) {
    const auto colon = reference.find(':');
    const auto delimiter = reference.find_first_of("/?#");
    return colon != std::string_view::npos && (delimiter == std::string_view::npos || colon < delimiter) &&
           valid_scheme(reference.substr(0U, colon));
}

[[nodiscard]] std::string authority_of(const UrlParts& parts) {
    std::string authority = parts.host;
    if (parts.port.has_value()) {
        authority.push_back(':');
        authority.append(*parts.port);
    }
    return authority;
}

[[nodiscard]] OperationResult<std::string> resolve_location(std::string_view base_url,
                                                            std::string_view location) {
    location = trim_ascii(location);
    if (location.empty() || location.size() > kLinkRescueMaximumUrlBytes || !valid_utf8(location)) {
        return OperationError{OperationErrorCode::invalid_input, "The redirect destination is empty or oversized."};
    }
    if (looks_like_absolute_reference(location)) {
        return normalize_url(location);
    }
    auto parsed_base = parse_url(base_url);
    if (const auto* error = std::get_if<OperationError>(&parsed_base)) {
        return *error;
    }
    const auto& base = std::get<UrlParts>(parsed_base);
    const auto origin = base.scheme + "://" + authority_of(base);
    if (location.starts_with("//")) {
        return normalize_url(base.scheme + ":" + std::string(location));
    }
    const auto current = render_url(base);
    if (!current.has_value()) {
        return OperationError{OperationErrorCode::invalid_input, "The current redirect URL is invalid."};
    }
    const auto fragment = current->find('#');
    const auto current_without_fragment = current->substr(0U, fragment);
    if (location.front() == '#') {
        return normalize_url(current_without_fragment + std::string(location));
    }
    const auto query = current_without_fragment.find('?');
    const auto current_without_query = current_without_fragment.substr(0U, query);
    if (location.front() == '?') {
        return normalize_url(current_without_query + std::string(location));
    }
    if (location.front() == '/') {
        return normalize_url(origin + std::string(location));
    }
    const auto path_end = current_without_query.rfind('/');
    const auto base_directory = path_end == std::string::npos
                                    ? origin + "/"
                                    : current_without_query.substr(0U, path_end + 1U);
    return normalize_url(base_directory + std::string(location));
}

} // namespace

OperationResult<LinkRescueResult> clean_link_url(std::string_view url, const LinkRescueOptions& options,
                                                 std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Link cleanup was cancelled."};
    }
    auto normalized = normalize_url(url);
    if (const auto* error = std::get_if<OperationError>(&normalized)) {
        return *error;
    }
    return clean_normalized_url(std::get<std::string>(std::move(normalized)), options, cancellation);
}

OperationResult<std::vector<LinkRescueResult>> clean_link_urls(std::span<const std::string> urls,
                                                               const LinkRescueOptions& options,
                                                               std::stop_token cancellation) {
    if (urls.size() > kLinkRescueMaximumBatchTargets) {
        return OperationError{OperationErrorCode::invalid_input, "A cleanup batch may contain at most 1,000 URLs."};
    }
    std::size_t total_bytes = 0U;
    for (const auto& url : urls) {
        if (url.size() > kLinkRescueMaximumBatchBytes - total_bytes) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "A cleanup batch may contain at most 1 MiB of URL text."};
        }
        total_bytes += url.size();
    }
    std::vector<LinkRescueResult> results;
    results.reserve(urls.size());
    std::size_t duplicate_parameter_count = 0U;
    for (const auto& url : urls) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Link cleanup was cancelled."};
        }
        auto result = clean_link_url(url, options, cancellation);
        if (const auto* error = std::get_if<OperationError>(&result)) {
            return *error;
        }
        auto cleaned = std::get<LinkRescueResult>(std::move(result));
        if (cleaned.duplicate_parameters.size() >
            kLinkRescueMaximumBatchDuplicateParameters - duplicate_parameter_count) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "A cleanup batch may report at most 20,000 duplicate query parameters."};
        }
        duplicate_parameter_count += cleaned.duplicate_parameters.size();
        results.push_back(std::move(cleaned));
    }
    return results;
}

OperationResult<std::string> percent_decode_url_component(std::string_view component) {
    if (component.size() > kLinkRescueMaximumUrlBytes) {
        return OperationError{OperationErrorCode::invalid_input, "The URL component exceeds the 8 KiB limit."};
    }
    const auto decoded = decode_component_bytes(component);
    if (!decoded.has_value() || !valid_utf8(*decoded)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The URL component has an invalid escape, control byte, or UTF-8 sequence."};
    }
    return *decoded;
}

OperationResult<CanonicalLinkExtraction> extract_canonical_url(std::string_view html,
                                                                const LinkRescueOptions& options,
                                                                std::stop_token cancellation) {
    if (html.size() > kLinkRescueMaximumHtmlBytes || !valid_utf8(html)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The HTML input is invalid UTF-8 or exceeds the 1 MiB limit."};
    }
    CanonicalLinkExtraction extraction;
    std::size_t position = 0U;
    while (position < html.size()) {
        if ((position & 0x0fffU) == 0U && cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Canonical URL extraction was cancelled."};
        }
        const auto open = html.find('<', position);
        if (open == std::string_view::npos) {
            break;
        }
        if (html.substr(open).starts_with("<!--")) {
            const auto close = html.find("-->", open + 4U);
            position = close == std::string_view::npos ? html.size() : close + 3U;
            continue;
        }
        std::size_t tag_position = open + 1U;
        bool closing_tag = false;
        if (tag_position < html.size() && html[tag_position] == '/') {
            closing_tag = true;
            ++tag_position;
        }
        while (tag_position < html.size() && ascii_space(html[tag_position])) {
            ++tag_position;
        }
        const auto name_start = tag_position;
        while (tag_position < html.size() &&
               ((html[tag_position] >= 'a' && html[tag_position] <= 'z') ||
                (html[tag_position] >= 'A' && html[tag_position] <= 'Z') ||
                (html[tag_position] >= '0' && html[tag_position] <= '9') || html[tag_position] == '-' ||
                html[tag_position] == ':')) {
            ++tag_position;
        }
        if (tag_position == name_start) {
            position = open + 1U;
            continue;
        }
        const auto name = lowercase_ascii(html.substr(name_start, tag_position - name_start));
        char quote = 0;
        auto close = tag_position;
        for (; close < html.size(); ++close) {
            const auto byte = html[close];
            if (quote != 0) {
                if (byte == quote) {
                    quote = 0;
                }
            } else if (byte == '\'' || byte == '"') {
                quote = byte;
            } else if (byte == '>') {
                break;
            }
        }
        if (close == html.size()) {
            break;
        }
        const auto tag = html.substr(open, close - open + 1U);
        position = close + 1U;
        if (!closing_tag && (name == "script" || name == "style")) {
            const auto closing_marker = "</" + name;
            const auto closing = find_case_insensitive(html, closing_marker, position);
            if (closing != std::string_view::npos) {
                const auto closing_end = html.find('>', closing + closing_marker.size());
                position = closing_end == std::string_view::npos ? html.size() : closing_end + 1U;
            }
            continue;
        }
        if (closing_tag || name != "link") {
            continue;
        }
        const auto attributes = parse_link_attributes(tag, tag_position - open);
        if (!attributes.rel.has_value() || !attributes.href.has_value() ||
            !contains_rel_canonical(*attributes.rel) || attributes.href->empty()) {
            continue;
        }
        if (extraction.canonical_link_count >= kLinkRescueMaximumCanonicalLinks) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "The HTML contains more than 1,000 canonical link elements."};
        }
        const auto decoded_href = decode_html_entities(*attributes.href);
        if (!decoded_href.has_value()) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "A canonical link contains an invalid HTML character reference."};
        }
        auto cleaned = clean_link_url(*decoded_href, options, cancellation);
        if (const auto* error = std::get_if<OperationError>(&cleaned)) {
            return *error;
        }
        const auto& canonical = std::get<LinkRescueResult>(cleaned).url;
        if (!extraction.url.has_value()) {
            extraction.url = canonical;
        } else if (*extraction.url != canonical) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "The HTML contains conflicting canonical URL destinations."};
        }
        ++extraction.canonical_link_count;
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Canonical URL extraction was cancelled."};
    }
    return extraction;
}

OperationResult<std::vector<LinkRescueResolvedUrl>>
resolve_short_links(std::span<const std::string> urls, const LinkRescueHopResolver& resolver,
                    const LinkRescueResolutionOptions& options, std::stop_token cancellation) {
    if (urls.empty()) {
        return std::vector<LinkRescueResolvedUrl>{};
    }
    if (!options.user_confirmed_network_access) {
        return OperationError{OperationErrorCode::permission_denied,
                              "Short-link resolution requires explicit user confirmation of network access."};
    }
    if (!resolver) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Short-link resolution requires a caller-provided one-hop network resolver."};
    }
    if (options.maximum_targets == 0U || options.maximum_targets > kLinkRescueMaximumNetworkTargets ||
        urls.size() > options.maximum_targets || options.maximum_redirects > kLinkRescueMaximumRedirects) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Resolution is limited to 20 targets and five redirects per target."};
    }
    std::size_t total_bytes = 0U;
    constexpr std::size_t kMaximumResolutionBytes = 64U * 1'024U;
    for (const auto& url : urls) {
        if (url.size() > kMaximumResolutionBytes - total_bytes) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Resolution accepts at most 64 KiB of URL text per operation."};
        }
        total_bytes += url.size();
    }
    std::vector<LinkRescueResolvedUrl> results;
    results.reserve(urls.size());
    for (const auto& input : urls) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Short-link resolution was cancelled."};
        }
        auto normalized = normalize_url(input);
        if (const auto* error = std::get_if<OperationError>(&normalized)) {
            return *error;
        }
        std::string current = std::get<std::string>(std::move(normalized));
        std::set<std::string, std::less<>> visited;
        visited.insert(current);
        std::size_t redirects = 0U;
        for (;;) {
            if (cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "Short-link resolution was cancelled."};
            }
            OperationResult<std::optional<std::string>> response =
                OperationError{OperationErrorCode::internal_error, "The one-hop network resolver failed."};
            try {
                response = resolver(current, cancellation);
            } catch (...) {
                return OperationError{OperationErrorCode::internal_error,
                                      "The one-hop network resolver failed unexpectedly."};
            }
            if (const auto* error = std::get_if<OperationError>(&response)) {
                if (error->code == OperationErrorCode::cancelled || cancellation.stop_requested()) {
                    return OperationError{OperationErrorCode::cancelled, "Short-link resolution was cancelled."};
                }
                return OperationError{error->code, "The one-hop network resolver could not resolve a destination."};
            }
            const auto& location = std::get<std::optional<std::string>>(response);
            if (!location.has_value()) {
                results.push_back(LinkRescueResolvedUrl{std::move(current), redirects});
                break;
            }
            if (redirects >= options.maximum_redirects) {
                return OperationError{OperationErrorCode::unsupported,
                                      "The destination exceeded the configured redirect limit."};
            }
            auto next = resolve_location(current, *location);
            if (const auto* error = std::get_if<OperationError>(&next)) {
                return OperationError{error->code, "The server returned an invalid redirect destination."};
            }
            auto next_url = std::get<std::string>(std::move(next));
            if (!visited.insert(next_url).second) {
                return OperationError{OperationErrorCode::invalid_input,
                                      "The redirect chain contains a loop."};
            }
            current = std::move(next_url);
            ++redirects;
        }
    }
    return results;
}

} // namespace nudglet::diagnostics
