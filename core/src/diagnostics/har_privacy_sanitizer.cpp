// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/har_privacy_sanitizer.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

using Json = nlohmann::ordered_json;

constexpr std::string_view kRedactionMarker = "[REDACTED]";
constexpr std::size_t kCancellationInterval = 4'096U;

struct ResourceLimit final {};
struct Cancelled final {};
struct InvalidHar final {};

struct Candidate {
    std::size_t begin{};
    std::size_t end{};
    HarPrivacyCategory category{HarPrivacyCategory::token_like};
};

void append_candidate(std::vector<Candidate>& candidates, Candidate candidate) {
    if (candidates.size() >= kHarPrivacySanitizerMaximumFindings) {
        throw ResourceLimit{};
    }
    candidates.push_back(candidate);
}

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError resource_error(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] unsigned char ascii_lower(unsigned char value) noexcept {
    return value >= 'A' && value <= 'Z' ? static_cast<unsigned char>(value + ('a' - 'A')) : value;
}

[[nodiscard]] bool ascii_alpha(unsigned char value) noexcept {
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
}

[[nodiscard]] bool ascii_digit(unsigned char value) noexcept { return value >= '0' && value <= '9'; }

[[nodiscard]] bool ascii_alphanumeric(unsigned char value) noexcept {
    return ascii_alpha(value) || ascii_digit(value);
}

[[nodiscard]] bool identifier_character(unsigned char value) noexcept {
    return ascii_alphanumeric(value) || value == '_' || value == '-';
}

[[nodiscard]] bool token_character(unsigned char value) noexcept {
    return ascii_alphanumeric(value) || value == '_' || value == '-' || value == '.' || value == '~' ||
           value == '+' || value == '/' || value == '=';
}

[[nodiscard]] bool equals_ascii_case_insensitive(std::string_view text, std::size_t offset,
                                                 std::string_view expected) noexcept {
    if (offset > text.size() || expected.size() > text.size() - offset) {
        return false;
    }
    for (std::size_t index = 0; index < expected.size(); ++index) {
        if (ascii_lower(static_cast<unsigned char>(text[offset + index])) !=
            ascii_lower(static_cast<unsigned char>(expected[index]))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string normalize_name(std::string_view name) {
    std::string normalized;
    normalized.reserve(name.size());
    for (const char character : name) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte == '_' || byte == '-' || byte == ' ' || byte == '\t') {
            continue;
        }
        normalized.push_back(static_cast<char>(ascii_lower(byte)));
    }
    return normalized;
}

[[nodiscard]] bool ends_with(std::string_view value, std::string_view suffix) noexcept {
    return value.size() >= suffix.size() && value.substr(value.size() - suffix.size()) == suffix;
}

[[nodiscard]] bool is_builtin_sensitive_name(std::string_view name) {
    const std::string normalized = normalize_name(name);
    constexpr std::array<std::string_view, 25> exact_names = {
        "token",          "auth",           "authorization", "proxyauthorization", "secret",
        "password",       "passwd",         "credential",    "privatekey",         "apikey",
        "session",        "sessionid",      "sessionkey",    "csrf",               "csrftoken",
        "xsrf",           "xsrftoken",      "signature",     "clientsecret",       "clientcredential",
        "accesskey",      "cookie",         "setcookie",     "jwt",                "sid"};
    if (std::find(exact_names.begin(), exact_names.end(), normalized) != exact_names.end()) {
        return true;
    }
    return ends_with(normalized, "token") || ends_with(normalized, "secret") ||
           ends_with(normalized, "password") || ends_with(normalized, "passwd") ||
           ends_with(normalized, "credential") || ends_with(normalized, "sessionid") ||
           ends_with(normalized, "apikey");
}

[[nodiscard]] std::optional<HarPrivacyCategory> personal_information_name(std::string_view name) {
    const std::string normalized = normalize_name(name);
    if (normalized == "email" || normalized == "emailaddress" || normalized == "e-mail") {
        return HarPrivacyCategory::email_address;
    }
    if (normalized == "phone" || normalized == "phonenumber" || normalized == "telephone" ||
        normalized == "mobile" || normalized == "cellphone" || normalized == "tel") {
        return HarPrivacyCategory::telephone_number;
    }
    return std::nullopt;
}

[[nodiscard]] std::string bounded_path(std::string_view path) {
    if (path.size() <= kHarPrivacySanitizerMaximumFindingPathBytes) {
        return std::string(path);
    }
    constexpr std::string_view kTruncationMarker = "...";
    std::string result(path.substr(0, kHarPrivacySanitizerMaximumFindingPathBytes - kTruncationMarker.size()));
    result.append(kTruncationMarker);
    return result;
}

[[nodiscard]] bool path_is_truncated(std::string_view path) noexcept {
    return path.size() == kHarPrivacySanitizerMaximumFindingPathBytes && ends_with(path, "...");
}

[[nodiscard]] std::string key_path(std::string_view base, std::string_view key) {
    if (path_is_truncated(base)) {
        return std::string(base);
    }
    bool safe = !key.empty() && key.size() <= 64U;
    for (const char character : key) {
        const auto byte = static_cast<unsigned char>(character);
        if (!ascii_alphanumeric(byte) && byte != '_' && byte != '-' && byte != '.') {
            safe = false;
            break;
        }
    }
    std::string path(base);
    if (!safe) {
        path += ".*";
    } else {
        path.push_back('.');
        path.append(key);
    }
    return bounded_path(path);
}

[[nodiscard]] std::string index_path(std::string_view base, std::size_t index) {
    if (path_is_truncated(base)) {
        return std::string(base);
    }
    std::string path(base);
    path.push_back('[');
    path += std::to_string(index);
    path.push_back(']');
    return bounded_path(path);
}

[[nodiscard]] Json parse_bounded(std::string_view text, std::stop_token cancellation) {
    // One entry per open object: nlohmann reports key events one level deeper than
    // object_start/object_end, so a depth-keyed map would never clear between siblings.
    std::vector<std::set<std::string, std::less<>>> object_keys;
    std::size_t parsed_nodes = 0U;
    const auto callback = [cancellation, &object_keys, &parsed_nodes](int depth, Json::parse_event_t event,
                                                                      Json& parsed) {
        if (cancellation.stop_requested()) {
            throw Cancelled{};
        }
        if (depth < 0 || static_cast<std::size_t>(depth) > kHarPrivacySanitizerMaximumDepth) {
            throw ResourceLimit{};
        }
        if (event == Json::parse_event_t::object_start || event == Json::parse_event_t::array_start ||
            event == Json::parse_event_t::value || event == Json::parse_event_t::key) {
            if (++parsed_nodes > kHarPrivacySanitizerMaximumNodes) {
                throw ResourceLimit{};
            }
        }
        if (event == Json::parse_event_t::object_start) {
            object_keys.emplace_back();
        } else if (event == Json::parse_event_t::key) {
            if (object_keys.empty() || !object_keys.back().insert(parsed.get<std::string>()).second) {
                throw InvalidHar{};
            }
        } else if (event == Json::parse_event_t::object_end) {
            if (!object_keys.empty()) {
                object_keys.pop_back();
            }
        }
        return true;
    };
    return Json::parse(text.begin(), text.end(), callback, true, false);
}

void validate_json_tree(const Json& root, std::stop_token cancellation) {
    std::vector<std::pair<const Json*, std::size_t>> pending;
    pending.emplace_back(&root, 0U);
    std::size_t nodes = 0;
    while (!pending.empty()) {
        if ((nodes & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const auto [node, depth] = pending.back();
        pending.pop_back();
        if (++nodes > kHarPrivacySanitizerMaximumNodes || depth > kHarPrivacySanitizerMaximumDepth) {
            throw ResourceLimit{};
        }
        if (node->is_string()) {
            if (node->get_ref<const std::string&>().size() > kHarPrivacySanitizerMaximumStringBytes) {
                throw ResourceLimit{};
            }
        } else if (node->is_array()) {
            if (node->size() > kHarPrivacySanitizerMaximumArrayItems) {
                throw ResourceLimit{};
            }
            for (const Json& child : *node) {
                pending.emplace_back(&child, depth + 1U);
            }
        } else if (node->is_object()) {
            for (auto iterator = node->begin(); iterator != node->end(); ++iterator) {
                if (iterator.key().size() > kHarPrivacySanitizerMaximumStringBytes) {
                    throw ResourceLimit{};
                }
                ++nodes; // Object member names also consume bounded parser/storage work.
                if (nodes > kHarPrivacySanitizerMaximumNodes) {
                    throw ResourceLimit{};
                }
                pending.emplace_back(&iterator.value(), depth + 1U);
            }
        }
    }
}

[[nodiscard]] bool is_email_local_character(unsigned char value) noexcept {
    return ascii_alphanumeric(value) || value == '.' || value == '_' || value == '%' || value == '+' ||
           value == '-';
}

[[nodiscard]] bool is_email_domain_character(unsigned char value) noexcept {
    return ascii_alphanumeric(value) || value == '.' || value == '-';
}

void append_email_candidates(std::string_view text, std::vector<Candidate>& candidates,
                             std::stop_token cancellation) {
    std::size_t index = 0;
    while (index < text.size()) {
        if ((index & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        if (!is_email_local_character(static_cast<unsigned char>(text[index])) ||
            (index > 0U && is_email_local_character(static_cast<unsigned char>(text[index - 1U])))) {
            ++index;
            continue;
        }
        std::size_t at = index;
        while (at < text.size() && is_email_local_character(static_cast<unsigned char>(text[at])) &&
               at - index <= 64U) {
            ++at;
        }
        if (at == index || at >= text.size() || text[at] != '@' || at - index > 64U || text[index] == '.' ||
            text[at - 1U] == '.') {
            ++index;
            continue;
        }
        std::size_t domain_end = at + 1U;
        std::size_t last_dot = std::string_view::npos;
        while (domain_end < text.size() &&
               is_email_domain_character(static_cast<unsigned char>(text[domain_end])) && domain_end - at <= 254U) {
            if (text[domain_end] == '.') {
                last_dot = domain_end;
            }
            ++domain_end;
        }
        const std::size_t top_level_length = last_dot == std::string_view::npos ? 0U : domain_end - last_dot - 1U;
        const bool valid_domain = domain_end > at + 1U && domain_end - at <= 254U &&
                                  last_dot != std::string_view::npos && last_dot > at + 1U &&
                                  top_level_length >= 2U && text[at + 1U] != '.' &&
                                  text[domain_end - 1U] != '.' &&
                                  (domain_end == text.size() ||
                                   (!ascii_alphanumeric(static_cast<unsigned char>(text[domain_end])) &&
                                    text[domain_end] != '-'));
        if (valid_domain) {
            append_candidate(candidates, Candidate{index, domain_end, HarPrivacyCategory::email_address});
            index = domain_end;
        } else {
            ++index;
        }
    }
}

[[nodiscard]] bool is_phone_separator(char value) noexcept {
    return value == '+' || value == ' ' || value == '\t' || value == '-' || value == '(' || value == ')' ||
           value == '.';
}

[[nodiscard]] bool resembles_iso_date(std::string_view candidate) noexcept {
    if (candidate.size() < 10U || !ascii_digit(static_cast<unsigned char>(candidate[0])) ||
        !ascii_digit(static_cast<unsigned char>(candidate[1])) ||
        !ascii_digit(static_cast<unsigned char>(candidate[2])) ||
        !ascii_digit(static_cast<unsigned char>(candidate[3])) || candidate[4] != '-') {
        return false;
    }
    return (candidate[0] == '1' || candidate[0] == '2') && ascii_digit(static_cast<unsigned char>(candidate[5])) &&
           ascii_digit(static_cast<unsigned char>(candidate[6])) && candidate[7] == '-' &&
           ascii_digit(static_cast<unsigned char>(candidate[8])) && ascii_digit(static_cast<unsigned char>(candidate[9]));
}

void append_phone_candidates(std::string_view text, std::vector<Candidate>& candidates,
                             std::stop_token cancellation) {
    std::size_t index = 0;
    while (index < text.size()) {
        if ((index & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const auto first = static_cast<unsigned char>(text[index]);
        if ((!ascii_digit(first) && first != '+') ||
            (index > 0U && (ascii_alphanumeric(static_cast<unsigned char>(text[index - 1U])) ||
                            text[index - 1U] == '+'))) {
            ++index;
            continue;
        }
        std::size_t end = index;
        std::size_t digit_count = 0;
        bool has_separator = false;
        while (end < text.size() && end - index < 32U && is_phone_separator(text[end])) {
            has_separator = has_separator || text[end] != ' ';
            ++end;
        }
        while (end < text.size() && end - index < 32U &&
               (ascii_digit(static_cast<unsigned char>(text[end])) || is_phone_separator(text[end]))) {
            if (ascii_digit(static_cast<unsigned char>(text[end]))) {
                ++digit_count;
            } else {
                has_separator = true;
            }
            ++end;
        }
        while (end > index && (text[end - 1U] == ' ' || text[end - 1U] == '\t' || text[end - 1U] == '.')) {
            --end;
        }
        const bool bounded = end == text.size() ||
                             (!ascii_alphanumeric(static_cast<unsigned char>(text[end])) && text[end] != '_');
        const std::string_view candidate = text.substr(index, end - index);
        const bool formatted = digit_count >= 10U && digit_count <= 15U && has_separator &&
                               !resembles_iso_date(candidate);
        if (end > index && bounded && formatted) {
            append_candidate(candidates, Candidate{index, end, HarPrivacyCategory::telephone_number});
            index = end;
        } else {
            ++index;
        }
    }
}

[[nodiscard]] bool is_key_boundary(std::string_view text, std::size_t offset) noexcept {
    return offset == 0U ||
           (!identifier_character(static_cast<unsigned char>(text[offset - 1U])) && text[offset - 1U] != '.');
}

[[nodiscard]] std::size_t assignment_value_end(std::string_view text, std::size_t start, char quote) noexcept {
    if (quote == '\'' || quote == '"') {
        bool escaped = false;
        for (std::size_t index = start; index < text.size(); ++index) {
            if (escaped) {
                escaped = false;
            } else if (text[index] == '\\') {
                escaped = true;
            } else if (text[index] == quote) {
                return index;
            }
        }
        return text.size();
    }
    std::size_t end = start;
    while (end < text.size() && text[end] != '&' && text[end] != ';' && text[end] != ',' && text[end] != '\r' &&
           text[end] != '\n' && text[end] != ' ' && text[end] != '\t' && text[end] != '}' && text[end] != ']' &&
           text[end] != '>' && text[end] != '\'' && text[end] != '"') {
        ++end;
    }
    return end;
}

void append_assignment_candidates(std::string_view text, std::vector<Candidate>& candidates,
                                  std::stop_token cancellation) {
    std::size_t index = 0;
    while (index < text.size()) {
        if ((index & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const auto byte = static_cast<unsigned char>(text[index]);
        if (!ascii_alpha(byte) && byte != '_') {
            ++index;
            continue;
        }
        if (!is_key_boundary(text, index)) {
            ++index;
            continue;
        }
        const std::size_t key_begin = index;
        std::size_t key_end = index + 1U;
        while (key_end < text.size()) {
            const auto next = static_cast<unsigned char>(text[key_end]);
            if (!ascii_alphanumeric(next) && next != '_' && next != '-' && next != '.') {
                break;
            }
            ++key_end;
        }
        std::size_t separator = key_end;
        while (separator < text.size() && (text[separator] == ' ' || text[separator] == '\t')) {
            ++separator;
        }
        if (separator >= text.size() || (text[separator] != '=' && text[separator] != ':') ||
            !is_builtin_sensitive_name(text.substr(key_begin, key_end - key_begin))) {
            index = key_end;
            continue;
        }
        std::size_t value_begin = separator + 1U;
        while (value_begin < text.size() && (text[value_begin] == ' ' || text[value_begin] == '\t')) {
            ++value_begin;
        }
        char quote = 0;
        if (value_begin < text.size() && (text[value_begin] == '\'' || text[value_begin] == '"')) {
            quote = text[value_begin++];
        }
        const std::size_t value_end = assignment_value_end(text, value_begin, quote);
        if (value_end > value_begin) {
            append_candidate(candidates, Candidate{value_begin, value_end, HarPrivacyCategory::sensitive_field});
        }
        index = std::max(key_end, value_end);
    }
}

void append_bearer_candidates(std::string_view text, std::vector<Candidate>& candidates,
                              std::stop_token cancellation) {
    struct Scheme {
        std::string_view name;
        std::size_t minimum_token_bytes;
    };
    constexpr std::array<Scheme, 3> schemes{{{"Bearer", 6U}, {"Basic", 8U}, {"Token", 12U}}};
    for (std::size_t index = 0; index < text.size();) {
        if ((index & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const Scheme* matched_scheme = nullptr;
        for (const Scheme& scheme : schemes) {
            if (equals_ascii_case_insensitive(text, index, scheme.name)) {
                matched_scheme = &scheme;
                break;
            }
        }
        const std::size_t scheme_length = matched_scheme == nullptr ? 0U : matched_scheme->name.size();
        if (scheme_length == 0U ||
            (index > 0U && identifier_character(static_cast<unsigned char>(text[index - 1U]))) ||
            index + scheme_length >= text.size() ||
            (text[index + scheme_length] != ' ' && text[index + scheme_length] != '\t')) {
            ++index;
            continue;
        }
        std::size_t value_begin = index + scheme_length;
        while (value_begin < text.size() && (text[value_begin] == ' ' || text[value_begin] == '\t')) {
            ++value_begin;
        }
        std::size_t value_end = value_begin;
        while (value_end < text.size() && token_character(static_cast<unsigned char>(text[value_end]))) {
            ++value_end;
        }
        while (value_end > value_begin && (text[value_end - 1U] == '.' || text[value_end - 1U] == ',')) {
            --value_end;
        }
        if (value_end - value_begin >= matched_scheme->minimum_token_bytes) {
            append_candidate(candidates, Candidate{value_begin, value_end, HarPrivacyCategory::token_like});
            index = value_end;
        } else {
            ++index;
        }
    }
}

void append_prefixed_token_candidates(std::string_view text, std::vector<Candidate>& candidates,
                                      std::stop_token cancellation) {
    struct Prefix {
        std::string_view text;
        std::size_t minimum_length;
    };
    constexpr std::array<Prefix, 11> prefixes = {{{"sk-", 20U}, {"ghp_", 24U}, {"gho_", 24U}, {"ghu_", 24U},
                                                  {"ghs_", 24U}, {"ghr_", 24U}, {"github_pat_", 28U},
                                                  {"xoxb-", 20U}, {"xoxp-", 20U}, {"xoxa-", 20U},
                                                  {"xoxr-", 20U}}};
    for (std::size_t index = 0; index < text.size();) {
        if ((index & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        if (index > 0U && identifier_character(static_cast<unsigned char>(text[index - 1U]))) {
            ++index;
            continue;
        }
        std::size_t prefix_size = 0;
        std::size_t minimum_length = 0;
        for (const Prefix& prefix : prefixes) {
            if (text.compare(index, prefix.text.size(), prefix.text) == 0) {
                prefix_size = prefix.text.size();
                minimum_length = prefix.minimum_length;
                break;
            }
        }
        if (prefix_size == 0U && text.compare(index, 4U, "AKIA") == 0) {
            prefix_size = 4U;
            minimum_length = 20U;
        } else if (prefix_size == 0U && text.compare(index, 4U, "AIza") == 0) {
            prefix_size = 4U;
            minimum_length = 30U;
        } else if (prefix_size == 0U && text.compare(index, 5U, "ya29.") == 0) {
            prefix_size = 5U;
            minimum_length = 20U;
        }
        if (prefix_size == 0U && text.compare(index, 3U, "eyJ") == 0) {
            std::size_t end = index;
            std::size_t dots = 0;
            std::size_t last_dot = index;
            while (end < text.size() && token_character(static_cast<unsigned char>(text[end]))) {
                if (text[end] == '.') {
                    ++dots;
                    last_dot = end;
                }
                ++end;
            }
            while (end > index && text[end - 1U] == '.') {
                --end;
                if (dots > 0U) {
                    --dots;
                }
            }
            if (dots == 2U && end - index >= 32U && last_dot > index + 8U && end - last_dot > 8U &&
                (end == text.size() || !identifier_character(static_cast<unsigned char>(text[end])))) {
                append_candidate(candidates, Candidate{index, end, HarPrivacyCategory::token_like});
                index = end;
            } else {
                ++index;
            }
            continue;
        }
        if (prefix_size == 0U) {
            ++index;
            continue;
        }
        std::size_t end = index + prefix_size;
        while (end < text.size() && token_character(static_cast<unsigned char>(text[end]))) {
            ++end;
        }
        while (end > index && (text[end - 1U] == '.' || text[end - 1U] == ',')) {
            --end;
        }
        if (end - index >= minimum_length &&
            (end == text.size() || !identifier_character(static_cast<unsigned char>(text[end])))) {
            append_candidate(candidates, Candidate{index, end, HarPrivacyCategory::token_like});
            index = end;
        } else {
            ++index;
        }
    }
}

void append_private_key_candidates(std::string_view text, std::vector<Candidate>& candidates,
                                   std::stop_token cancellation) {
    struct Marker {
        std::string_view begin;
        std::string_view end;
    };
    constexpr std::array<Marker, 6> markers{{
        {"-----BEGIN ENCRYPTED PRIVATE KEY-----", "-----END ENCRYPTED PRIVATE KEY-----"},
        {"-----BEGIN OPENSSH PRIVATE KEY-----", "-----END OPENSSH PRIVATE KEY-----"},
        {"-----BEGIN RSA PRIVATE KEY-----", "-----END RSA PRIVATE KEY-----"},
        {"-----BEGIN EC PRIVATE KEY-----", "-----END EC PRIVATE KEY-----"},
        {"-----BEGIN DSA PRIVATE KEY-----", "-----END DSA PRIVATE KEY-----"},
        {"-----BEGIN PRIVATE KEY-----", "-----END PRIVATE KEY-----"},
    }};
    for (const Marker& marker : markers) {
        std::size_t cursor = 0U;
        while (cursor < text.size()) {
            if ((cursor & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
                throw Cancelled{};
            }
            const std::size_t begin = text.find(marker.begin, cursor);
            if (begin == std::string_view::npos) {
                break;
            }
            const std::size_t end_marker = text.find(marker.end, begin + marker.begin.size());
            const std::size_t end = end_marker == std::string_view::npos ? text.size()
                                                                          : end_marker + marker.end.size();
            append_candidate(candidates, Candidate{begin, end, HarPrivacyCategory::token_like});
            cursor = std::max(end, begin + 1U);
        }
    }
}

[[nodiscard]] std::vector<Candidate> find_text_candidates(std::string_view text,
                                                          const HarPrivacySanitizerOptions& options,
                                                          std::stop_token cancellation) {
    std::vector<Candidate> candidates;
    append_assignment_candidates(text, candidates, cancellation);
    append_bearer_candidates(text, candidates, cancellation);
    append_prefixed_token_candidates(text, candidates, cancellation);
    append_private_key_candidates(text, candidates, cancellation);
    if (options.redact_email_addresses) {
        append_email_candidates(text, candidates, cancellation);
    }
    if (options.redact_telephone_numbers) {
        append_phone_candidates(text, candidates, cancellation);
    }
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& left, const Candidate& right) {
        if (left.begin != right.begin) {
            return left.begin < right.begin;
        }
        if (left.end != right.end) {
            return left.end > right.end;
        }
        return static_cast<int>(left.category) < static_cast<int>(right.category);
    });
    std::vector<Candidate> non_overlapping;
    non_overlapping.reserve(candidates.size());
    std::size_t previous_end = 0;
    bool has_previous = false;
    for (const Candidate& candidate : candidates) {
        if (candidate.begin >= candidate.end || candidate.end > text.size() ||
            (has_previous && candidate.begin < previous_end)) {
            continue;
        }
        non_overlapping.push_back(candidate);
        previous_end = candidate.end;
        has_previous = true;
    }
    return non_overlapping;
}

[[nodiscard]] std::optional<std::string> percent_decode(std::string_view value, bool plus_as_space) {
    std::string decoded;
    decoded.reserve(value.size());
    for (std::size_t index = 0; index < value.size(); ++index) {
        if (value[index] == '+' && plus_as_space) {
            decoded.push_back(' ');
            continue;
        }
        if (value[index] != '%') {
            decoded.push_back(value[index]);
            continue;
        }
        if (value.size() - index < 3U) {
            return std::nullopt;
        }
        const auto hex_value = [](char character) -> int {
            if (character >= '0' && character <= '9') {
                return character - '0';
            }
            if (character >= 'a' && character <= 'f') {
                return character - 'a' + 10;
            }
            if (character >= 'A' && character <= 'F') {
                return character - 'A' + 10;
            }
            return -1;
        };
        const int high = hex_value(value[index + 1U]);
        const int low = hex_value(value[index + 2U]);
        if (high < 0 || low < 0) {
            return std::nullopt;
        }
        decoded.push_back(static_cast<char>((high << 4) | low));
        index += 2U;
    }
    return decoded;
}

[[nodiscard]] std::string_view trim_ascii_ows(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1U);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
        value.remove_suffix(1U);
    }
    return value;
}

[[nodiscard]] bool is_json_mime(std::string_view mime) {
    const std::size_t parameters = mime.find(';');
    mime = trim_ascii_ows(mime.substr(0, parameters));
    if (mime.size() < 5U) {
        return false;
    }
    std::string lower;
    lower.reserve(mime.size());
    for (char character : mime) {
        lower.push_back(static_cast<char>(ascii_lower(static_cast<unsigned char>(character))));
    }
    return lower == "application/json" || ends_with(lower, "+json");
}

[[nodiscard]] bool is_form_mime(std::string_view mime) {
    const std::size_t parameters = mime.find(';');
    mime = trim_ascii_ows(mime.substr(0, parameters));
    constexpr std::string_view expected = "application/x-www-form-urlencoded";
    return mime.size() == expected.size() && equals_ascii_case_insensitive(mime, 0U, expected);
}

[[nodiscard]] bool is_text_mime(std::string_view mime) {
    if (mime.empty()) {
        return true;
    }
    if (is_json_mime(mime) || is_form_mime(mime)) {
        return true;
    }
    const std::size_t parameters = mime.find(';');
    mime = trim_ascii_ows(mime.substr(0, parameters));
    if (mime.size() >= 5U && equals_ascii_case_insensitive(mime, 0U, "text/")) {
        return true;
    }
    std::string lower;
    lower.reserve(mime.size());
    for (char character : mime) {
        lower.push_back(static_cast<char>(ascii_lower(static_cast<unsigned char>(character))));
    }
    return lower == "application/xml" || ends_with(lower, "+xml") || lower == "application/javascript" ||
           lower == "application/ecmascript" || lower == "application/graphql";
}

[[nodiscard]] int base64_value(char character) noexcept {
    if (character >= 'A' && character <= 'Z') {
        return character - 'A';
    }
    if (character >= 'a' && character <= 'z') {
        return character - 'a' + 26;
    }
    if (character >= '0' && character <= '9') {
        return character - '0' + 52;
    }
    if (character == '+') {
        return 62;
    }
    if (character == '/') {
        return 63;
    }
    return -1;
}

[[nodiscard]] std::optional<std::string> decode_base64(std::string_view encoded) {
    std::string compact;
    compact.reserve(encoded.size());
    for (const char character : encoded) {
        if (character == ' ' || character == '\t' || character == '\r' || character == '\n') {
            continue;
        }
        compact.push_back(character);
    }
    if ((compact.size() & 3U) != 0U) {
        return std::nullopt;
    }
    std::string decoded;
    decoded.reserve((compact.size() / 4U) * 3U);
    for (std::size_t index = 0; index < compact.size(); index += 4U) {
        const bool last = index + 4U == compact.size();
        const int first = base64_value(compact[index]);
        const int second = base64_value(compact[index + 1U]);
        const bool third_padding = compact[index + 2U] == '=';
        const bool fourth_padding = compact[index + 3U] == '=';
        if (first < 0 || second < 0 || (!last && (third_padding || fourth_padding)) ||
            (third_padding && !fourth_padding)) {
            return std::nullopt;
        }
        const int third = third_padding ? 0 : base64_value(compact[index + 2U]);
        const int fourth = fourth_padding ? 0 : base64_value(compact[index + 3U]);
        if (third < 0 || fourth < 0 || (third_padding && (second & 0x0F) != 0) ||
            (fourth_padding && !third_padding && (third & 0x03) != 0)) {
            return std::nullopt;
        }
        const std::uint32_t block = (static_cast<std::uint32_t>(first) << 18U) |
                                    (static_cast<std::uint32_t>(second) << 12U) |
                                    (static_cast<std::uint32_t>(third) << 6U) |
                                    static_cast<std::uint32_t>(fourth);
        decoded.push_back(static_cast<char>((block >> 16U) & 0xFFU));
        if (!third_padding) {
            decoded.push_back(static_cast<char>((block >> 8U) & 0xFFU));
        }
        if (!fourth_padding) {
            decoded.push_back(static_cast<char>(block & 0xFFU));
        }
    }
    return decoded;
}

[[nodiscard]] std::string encode_base64(std::string_view decoded) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string encoded;
    encoded.reserve(((decoded.size() + 2U) / 3U) * 4U);
    for (std::size_t index = 0; index < decoded.size(); index += 3U) {
        const auto first = static_cast<unsigned char>(decoded[index]);
        const auto second = index + 1U < decoded.size() ? static_cast<unsigned char>(decoded[index + 1U]) : 0U;
        const auto third = index + 2U < decoded.size() ? static_cast<unsigned char>(decoded[index + 2U]) : 0U;
        const std::uint32_t block = (static_cast<std::uint32_t>(first) << 16U) |
                                    (static_cast<std::uint32_t>(second) << 8U) |
                                    static_cast<std::uint32_t>(third);
        encoded.push_back(alphabet[(block >> 18U) & 0x3FU]);
        encoded.push_back(alphabet[(block >> 12U) & 0x3FU]);
        encoded.push_back(index + 1U < decoded.size() ? alphabet[(block >> 6U) & 0x3FU] : '=');
        encoded.push_back(index + 2U < decoded.size() ? alphabet[block & 0x3FU] : '=');
    }
    return encoded;
}

[[nodiscard]] bool valid_utf8(std::string_view text) noexcept {
    for (std::size_t index = 0; index < text.size();) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7FU) {
            ++index;
            continue;
        }
        std::size_t width = 0;
        std::uint32_t codepoint = 0;
        if (first >= 0xC2U && first <= 0xDFU) {
            width = 2U;
            codepoint = first & 0x1FU;
        } else if (first >= 0xE0U && first <= 0xEFU) {
            width = 3U;
            codepoint = first & 0x0FU;
        } else if (first >= 0xF0U && first <= 0xF4U) {
            width = 4U;
            codepoint = first & 0x07U;
        } else {
            return false;
        }
        if (width > text.size() - index) {
            return false;
        }
        for (std::size_t offset = 1U; offset < width; ++offset) {
            const auto continuation = static_cast<unsigned char>(text[index + offset]);
            if ((continuation & 0xC0U) != 0x80U) {
                return false;
            }
            codepoint = (codepoint << 6U) | (continuation & 0x3FU);
        }
        if ((width == 2U && codepoint < 0x80U) || (width == 3U && codepoint < 0x800U) ||
            (width == 4U && codepoint < 0x10000U) || codepoint > 0x10FFFFU ||
            (codepoint >= 0xD800U && codepoint <= 0xDFFFU)) {
            return false;
        }
        index += width;
    }
    return true;
}

[[nodiscard]] std::size_t escaped_string_size(std::string_view value, std::size_t maximum) {
    std::size_t result = 2U;
    for (const unsigned char byte : value) {
        std::size_t addition = 1U;
        if (byte == '"' || byte == '\\' || byte == '\b' || byte == '\f' || byte == '\n' || byte == '\r' ||
            byte == '\t') {
            addition = 2U;
        } else if (byte < 0x20U) {
            addition = 6U;
        }
        if (result > maximum - std::min(addition, maximum)) {
            throw ResourceLimit{};
        }
        result += addition;
        if (result > maximum) {
            throw ResourceLimit{};
        }
    }
    return result;
}

[[nodiscard]] std::size_t serialized_size(const Json& value, std::size_t maximum) {
    if (value.is_string()) {
        return escaped_string_size(value.get_ref<const std::string&>(), maximum);
    }
    if (value.is_array()) {
        std::size_t result = 2U;
        bool first = true;
        for (const Json& child : value) {
            const std::size_t child_size = serialized_size(child, maximum);
            const std::size_t addition = child_size + (first ? 0U : 1U);
            if (addition > maximum || result > maximum - addition) {
                throw ResourceLimit{};
            }
            result += addition;
            first = false;
        }
        return result;
    }
    if (value.is_object()) {
        std::size_t result = 2U;
        bool first = true;
        for (auto iterator = value.begin(); iterator != value.end(); ++iterator) {
            const std::size_t key_size = escaped_string_size(iterator.key(), maximum);
            const std::size_t child_size = serialized_size(iterator.value(), maximum);
            const std::size_t addition = key_size + 1U + child_size + (first ? 0U : 1U);
            if (addition > maximum || result > maximum - addition) {
                throw ResourceLimit{};
            }
            result += addition;
            first = false;
        }
        return result;
    }
    const std::string scalar = value.dump(-1, ' ', false, Json::error_handler_t::strict);
    if (scalar.size() > maximum) {
        throw ResourceLimit{};
    }
    return scalar.size();
}

class Sanitizer final {
  public:
    Sanitizer(const HarPrivacySanitizerOptions& options, std::stop_token cancellation)
        : options_(options), cancellation_(cancellation) {
        custom_query_names_.reserve(options.sensitive_query_names.size());
        for (const std::string& name : options.sensitive_query_names) {
            custom_query_names_.push_back(normalize_name(name));
        }
        std::sort(custom_query_names_.begin(), custom_query_names_.end());
        custom_query_names_.erase(std::unique(custom_query_names_.begin(), custom_query_names_.end()),
                                  custom_query_names_.end());
    }

    void sanitize_har(Json& root) {
        check_cancelled();
        if (!root.is_object()) {
            throw InvalidHar{};
        }
        const auto log = root.find("log");
        if (log == root.end() || !log->is_object()) {
            throw InvalidHar{};
        }
        auto entries = log->find("entries");
        if (entries == log->end() || !entries->is_array()) {
            throw InvalidHar{};
        }
        if (entries->size() > kHarPrivacySanitizerMaximumEntries) {
            throw ResourceLimit{};
        }
        report_.entries_scanned = entries->size();
        for (std::size_t index = 0; index < entries->size(); ++index) {
            check_cancelled();
            Json& entry = (*entries)[index];
            if (!entry.is_object()) {
                throw InvalidHar{};
            }
            const std::string entry_path = "$.log.entries[" + std::to_string(index) + "]";
            auto request = entry.find("request");
            if (request == entry.end() || !request->is_object()) {
                throw InvalidHar{};
            }
            sanitize_request(*request, entry_path + ".request");
            auto response = entry.find("response");
            if (response == entry.end() || !response->is_object()) {
                throw InvalidHar{};
            }
            sanitize_response(*response, entry_path + ".response");
        }
    }

    [[nodiscard]] HarPrivacySanitizerReport&& take_report() && { return std::move(report_); }

  private:
    const HarPrivacySanitizerOptions& options_;
    std::stop_token cancellation_;
    HarPrivacySanitizerReport report_;
    std::vector<std::string> custom_query_names_;
    std::size_t embedded_json_bodies_{};
    std::size_t work_counter_{};
    std::size_t finding_path_bytes_{};

    void check_cancelled() {
        if ((work_counter_++ & (kCancellationInterval - 1U)) == 0U && cancellation_.stop_requested()) {
            throw Cancelled{};
        }
    }

    [[nodiscard]] std::optional<HarPrivacyCategory> enabled_personal_information_name(std::string_view name) const {
        const auto category = personal_information_name(name);
        if (!category.has_value()) {
            return std::nullopt;
        }
        if ((*category == HarPrivacyCategory::email_address && !options_.redact_email_addresses) ||
            (*category == HarPrivacyCategory::telephone_number && !options_.redact_telephone_numbers)) {
            return std::nullopt;
        }
        return category;
    }

    [[nodiscard]] bool is_sensitive_query_name(std::string_view name) const {
        if (is_builtin_sensitive_name(name)) {
            return true;
        }
        const std::string normalized = normalize_name(name);
        return std::binary_search(custom_query_names_.begin(), custom_query_names_.end(), normalized);
    }

    void add_finding(std::string_view path, HarPrivacyCategory category) {
        if (report_.findings.size() >= kHarPrivacySanitizerMaximumFindings) {
            throw ResourceLimit{};
        }
        std::string safe_path = bounded_path(path);
        if (safe_path.size() > kHarPrivacySanitizerMaximumTotalFindingPathBytes - finding_path_bytes_) {
            throw ResourceLimit{};
        }
        finding_path_bytes_ += safe_path.size();
        report_.findings.push_back(HarPrivacyFinding{std::move(safe_path), category});
        ++report_.redactions_by_category[category];
        ++report_.redaction_count;
    }

    void redact_value(Json& value, std::string_view path, HarPrivacyCategory category) {
        if (value.is_string() && value.get_ref<const std::string&>() == kRedactionMarker) {
            return;
        }
        value = std::string(kRedactionMarker);
        add_finding(path, category);
    }

    [[nodiscard]] bool sanitize_text(std::string& value, std::string_view path,
                                    const HarPrivacySanitizerOptions* scan_options = nullptr) {
        check_cancelled();
        if (value.empty() || value == kRedactionMarker) {
            return false;
        }
        const std::vector<Candidate> candidates =
            find_text_candidates(value, scan_options == nullptr ? options_ : *scan_options, cancellation_);
        if (candidates.empty()) {
            return false;
        }
        if (candidates.size() > kHarPrivacySanitizerMaximumFindings - report_.findings.size()) {
            throw ResourceLimit{};
        }
        for (const Candidate& candidate : candidates) {
            add_finding(path, candidate.category);
        }
        for (auto iterator = candidates.rbegin(); iterator != candidates.rend(); ++iterator) {
            value.replace(iterator->begin, iterator->end - iterator->begin, kRedactionMarker);
        }
        return true;
    }

    void sanitize_value(Json& value, std::string_view path, std::string_view field_name = {},
                        std::optional<HarPrivacyCategory> forced_category = std::nullopt) {
        if (forced_category.has_value()) {
            redact_value(value, path, *forced_category);
            return;
        }
        if (const auto personal = enabled_personal_information_name(field_name); personal.has_value()) {
            redact_value(value, path, *personal);
            return;
        }
        if (is_builtin_sensitive_name(field_name)) {
            redact_value(value, path, HarPrivacyCategory::sensitive_field);
            return;
        }
        if (value.is_string()) {
            (void)sanitize_text(value.get_ref<std::string&>(), path);
        }
    }

    void sanitize_headers(Json& headers, std::string_view path) {
        if (!headers.is_array()) {
            throw InvalidHar{};
        }
        for (std::size_t index = 0; index < headers.size(); ++index) {
            check_cancelled();
            Json& header = headers[index];
            if (!header.is_object()) {
                throw InvalidHar{};
            }
            const auto name = header.find("name");
            const auto value = header.find("value");
            if (name == header.end() || !name->is_string() || value == header.end() || !value->is_string()) {
                throw InvalidHar{};
            }
            const std::string header_name = name->get<std::string>();
            const std::string normalized = normalize_name(header_name);
            const std::string value_path = key_path(index_path(path, index), "value");
            if (normalized == "cookie" || normalized == "setcookie") {
                redact_value(*value, value_path, HarPrivacyCategory::cookie);
            } else if (normalized == "authorization" || normalized == "proxyauthorization") {
                redact_value(*value, value_path, HarPrivacyCategory::authorization);
            } else {
                sanitize_value(*value, value_path, header_name);
            }
        }
    }

    void sanitize_cookies(Json& cookies, std::string_view path) {
        if (!cookies.is_array()) {
            throw InvalidHar{};
        }
        for (std::size_t index = 0; index < cookies.size(); ++index) {
            check_cancelled();
            Json& cookie = cookies[index];
            if (!cookie.is_object()) {
                throw InvalidHar{};
            }
            const auto name = cookie.find("name");
            auto value = cookie.find("value");
            if (name == cookie.end() || !name->is_string() || value == cookie.end() || !value->is_string()) {
                throw InvalidHar{};
            }
            redact_value(*value, key_path(index_path(path, index), "value"), HarPrivacyCategory::cookie);
        }
    }

    void sanitize_query_pairs(Json& pairs, std::string_view path) {
        if (!pairs.is_array()) {
            throw InvalidHar{};
        }
        for (std::size_t index = 0; index < pairs.size(); ++index) {
            check_cancelled();
            Json& pair = pairs[index];
            if (!pair.is_object()) {
                throw InvalidHar{};
            }
            const auto name = pair.find("name");
            auto value = pair.find("value");
            if (name == pair.end() || !name->is_string() || value == pair.end() || !value->is_string()) {
                throw InvalidHar{};
            }
            const std::string parameter_name = name->get<std::string>();
            const std::string value_path = key_path(index_path(path, index), "value");
            if (const auto personal = enabled_personal_information_name(parameter_name); personal.has_value()) {
                redact_value(*value, value_path, *personal);
            } else if (is_sensitive_query_name(parameter_name)) {
                redact_value(*value, value_path, HarPrivacyCategory::sensitive_query);
            } else {
                sanitize_value(*value, value_path, parameter_name);
            }
        }
    }

    void sanitize_form_body(std::string& text, std::string_view path) {
        std::size_t pair_index = 0;
        std::size_t pair_begin = 0;
        while (pair_begin <= text.size()) {
            check_cancelled();
            std::size_t pair_end = text.find('&', pair_begin);
            if (pair_end == std::string::npos) {
                pair_end = text.size();
            }
            const std::size_t equals = text.find('=', pair_begin);
            const std::size_t name_end = equals == std::string::npos || equals >= pair_end ? pair_end : equals;
            const auto decoded_name = percent_decode(std::string_view(text).substr(pair_begin, name_end - pair_begin), true);
            const std::string name = decoded_name.value_or(text.substr(pair_begin, name_end - pair_begin));
            const std::size_t value_begin = name_end < pair_end ? name_end + 1U : pair_end;
            if (value_begin < pair_end) {
                const std::string value_path = index_path(path, pair_index);
                if (const auto personal = enabled_personal_information_name(name); personal.has_value()) {
                    const std::string_view old_value(text.data() + value_begin, pair_end - value_begin);
                    if (old_value != kRedactionMarker) {
                        text.replace(value_begin, pair_end - value_begin, kRedactionMarker);
                        add_finding(value_path, *personal);
                    }
                    pair_end = value_begin + kRedactionMarker.size();
                } else if (is_sensitive_query_name(name)) {
                    const std::string_view old_value(text.data() + value_begin, pair_end - value_begin);
                    if (old_value != kRedactionMarker) {
                        text.replace(value_begin, pair_end - value_begin, kRedactionMarker);
                        add_finding(value_path, HarPrivacyCategory::sensitive_field);
                    }
                    pair_end = value_begin + kRedactionMarker.size();
                } else {
                    const std::string_view encoded_value(text.data() + value_begin, pair_end - value_begin);
                    const auto decoded_value = percent_decode(encoded_value, true);
                    if (decoded_value.has_value()) {
                        const auto candidates = find_text_candidates(*decoded_value, options_, cancellation_);
                        if (!candidates.empty()) {
                            text.replace(value_begin, pair_end - value_begin, kRedactionMarker);
                            add_finding(value_path, candidates.front().category);
                            pair_end = value_begin + kRedactionMarker.size();
                        }
                    } else {
                        std::string raw_value(encoded_value);
                        if (sanitize_text(raw_value, value_path)) {
                            text.replace(value_begin, pair_end - value_begin, raw_value);
                            pair_end = value_begin + raw_value.size();
                        }
                    }
                }
            }
            if (pair_end == text.size()) {
                break;
            }
            pair_begin = pair_end + 1U;
            ++pair_index;
        }
    }

    void sanitize_embedded_json_node(Json& node, std::string_view path) {
        check_cancelled();
        if (node.is_object()) {
            for (auto iterator = node.begin(); iterator != node.end(); ++iterator) {
                const std::string child_path = key_path(path, iterator.key());
                if (const auto personal = enabled_personal_information_name(iterator.key()); personal.has_value()) {
                    redact_value(iterator.value(), child_path, *personal);
                } else if (is_builtin_sensitive_name(iterator.key())) {
                    redact_value(iterator.value(), child_path, HarPrivacyCategory::sensitive_field);
                } else {
                    sanitize_embedded_json_node(iterator.value(), child_path);
                }
            }
        } else if (node.is_array()) {
            for (std::size_t index = 0; index < node.size(); ++index) {
                sanitize_embedded_json_node(node[index], index_path(path, index));
            }
        } else if (node.is_string()) {
            (void)sanitize_text(node.get_ref<std::string&>(), path);
        }
    }

    [[nodiscard]] bool sanitize_body_text(std::string& text, std::string_view mime, std::string_view path) {
        if (text.empty()) {
            return false;
        }
        if (is_json_mime(mime)) {
            if (++embedded_json_bodies_ > kHarPrivacySanitizerMaximumEmbeddedJsonBodies) {
                throw ResourceLimit{};
            }
            try {
                Json embedded = parse_bounded(text, cancellation_);
                validate_json_tree(embedded, cancellation_);
                const std::size_t findings_before = report_.findings.size();
                sanitize_embedded_json_node(embedded, path);
                if (report_.findings.size() == findings_before) {
                    return false;
                }
                const std::size_t output_size = serialized_size(embedded, kHarPrivacySanitizerMaximumOutputBytes);
                if (output_size > kHarPrivacySanitizerMaximumOutputBytes) {
                    throw ResourceLimit{};
                }
                text = embedded.dump(-1, ' ', false, Json::error_handler_t::strict);
                if (text.size() > kHarPrivacySanitizerMaximumStringBytes) {
                    throw ResourceLimit{};
                }
                return true;
            } catch (const nlohmann::json::exception&) {
                // A captured body need not itself be valid JSON; retain it and still scan
                // recognizable inline credential patterns as ordinary text.
            }
        }
        if (is_form_mime(mime)) {
            const std::size_t findings_before = report_.findings.size();
            sanitize_form_body(text, path);
            return report_.findings.size() != findings_before;
        }
        if (is_text_mime(mime)) {
            return sanitize_text(text, path);
        }
        // Retain personal-looking numeric/text fragments in opaque payloads, but still mask
        // explicit credential assignments, bearer values, and strongly token-shaped strings.
        HarPrivacySanitizerOptions token_options = options_;
        token_options.redact_email_addresses = false;
        token_options.redact_telephone_numbers = false;
        return sanitize_text(text, path, &token_options);
    }

    void sanitize_request_body(Json& post_data, std::string_view path) {
        if (!post_data.is_object()) {
            throw InvalidHar{};
        }
        const auto mime_member = post_data.find("mimeType");
        if (mime_member != post_data.end() && !mime_member->is_string()) {
            throw InvalidHar{};
        }
        const std::string mime = mime_member != post_data.end() && mime_member->is_string()
                                     ? mime_member->get<std::string>()
                                     : std::string{};
        auto params = post_data.find("params");
        if (params != post_data.end()) {
            if (!params->is_array()) {
                throw InvalidHar{};
            }
            for (std::size_t index = 0; index < params->size(); ++index) {
                Json& parameter = (*params)[index];
                if (!parameter.is_object()) {
                    throw InvalidHar{};
                }
                const auto name = parameter.find("name");
                auto value = parameter.find("value");
                if (name == parameter.end() || !name->is_string() ||
                    (value != parameter.end() && !value->is_string())) {
                    throw InvalidHar{};
                }
                if (value == parameter.end()) {
                    auto file_name = parameter.find("fileName");
                    if (file_name != parameter.end()) {
                        if (!file_name->is_string()) {
                            throw InvalidHar{};
                        }
                        (void)sanitize_text(file_name->get_ref<std::string&>(),
                                            key_path(index_path(key_path(path, "params"), index), "fileName"));
                    }
                    continue;
                }
                const std::string parameter_name = name->get<std::string>();
                const std::string value_path = key_path(index_path(key_path(path, "params"), index), "value");
                if (const auto personal = enabled_personal_information_name(parameter_name); personal.has_value()) {
                    redact_value(*value, value_path, *personal);
                } else if (is_builtin_sensitive_name(parameter_name) || is_sensitive_query_name(parameter_name)) {
                    redact_value(*value, value_path, HarPrivacyCategory::sensitive_field);
                } else {
                    sanitize_value(*value, value_path, parameter_name);
                }
            }
        }
        auto text_member = post_data.find("text");
        if (text_member != post_data.end()) {
            if (!text_member->is_string()) {
                throw InvalidHar{};
            }
            (void)sanitize_body_text(text_member->get_ref<std::string&>(), mime, key_path(path, "text"));
        }
    }

    void sanitize_response_content(Json& content, std::string_view path) {
        if (!content.is_object()) {
            throw InvalidHar{};
        }
        const auto mime_member = content.find("mimeType");
        if (mime_member != content.end() && !mime_member->is_string()) {
            throw InvalidHar{};
        }
        const std::string mime = mime_member != content.end() && mime_member->is_string()
                                     ? mime_member->get<std::string>()
                                     : std::string{};
        auto text_member = content.find("text");
        if (text_member != content.end()) {
            if (!text_member->is_string()) {
                throw InvalidHar{};
            }
            const auto encoding_member = content.find("encoding");
            if (encoding_member != content.end() && !encoding_member->is_string()) {
                throw InvalidHar{};
            }
            const bool is_base64 = encoding_member != content.end() && encoding_member->is_string() &&
                                   encoding_member->get_ref<const std::string&>().size() == 6U &&
                                   equals_ascii_case_insensitive(encoding_member->get_ref<const std::string&>(), 0U,
                                                                 "base64");
            if (is_base64 && is_text_mime(mime)) {
                std::string& text = text_member->get_ref<std::string&>();
                const auto decoded = decode_base64(text);
                if (!decoded.has_value()) {
                    throw InvalidHar{};
                }
                if (valid_utf8(*decoded)) {
                    std::string sanitized = *decoded;
                    if (sanitize_body_text(sanitized, mime, key_path(path, "text"))) {
                        text = encode_base64(sanitized);
                        if (text.size() > kHarPrivacySanitizerMaximumStringBytes) {
                            throw ResourceLimit{};
                        }
                    }
                }
            } else if (!is_base64) {
                (void)sanitize_body_text(text_member->get_ref<std::string&>(), mime, key_path(path, "text"));
            }
        }
    }

    void sanitize_url(std::string& url, std::string_view path) {
        if (url.empty()) {
            return;
        }
        const std::size_t scheme_separator = url.find("://");
        const bool has_scheme_authority = scheme_separator != std::string::npos;
        const bool has_relative_authority = !has_scheme_authority && url.starts_with("//");
        if (has_scheme_authority || has_relative_authority) {
            const std::size_t authority_begin = has_scheme_authority ? scheme_separator + 3U : 2U;
            const std::size_t authority_end = url.find_first_of("/?#", authority_begin);
            const std::size_t end = authority_end == std::string::npos ? url.size() : authority_end;
            const std::size_t at = url.rfind('@', end);
            if (at != std::string::npos && at >= authority_begin) {
                const std::string_view user_info(url.data() + authority_begin, at - authority_begin);
                if (user_info != kRedactionMarker) {
                    url.replace(authority_begin, at - authority_begin, kRedactionMarker);
                    add_finding(path, HarPrivacyCategory::authorization);
                }
            }
        }
        const std::size_t query = url.find('?');
        if (query == std::string::npos) {
            const std::size_t fragment = url.find('#');
            if (fragment != std::string::npos && fragment + 1U < url.size()) {
                std::string fragment_text = url.substr(fragment + 1U);
                if (sanitize_text(fragment_text, path)) {
                    url.replace(fragment + 1U, std::string::npos, fragment_text);
                }
            }
            return;
        }
        std::size_t pair_begin = query + 1U;
        std::size_t pair_index = 0;
        while (pair_begin <= url.size()) {
            check_cancelled();
            const std::size_t current_fragment = url.find('#', query + 1U);
            const std::size_t query_end = current_fragment == std::string::npos ? url.size() : current_fragment;
            if (pair_begin > query_end) {
                break;
            }
            std::size_t pair_end = url.find('&', pair_begin);
            if (pair_end == std::string::npos || pair_end > query_end) {
                pair_end = query_end;
            }
            const std::size_t equals = url.find('=', pair_begin);
            const std::size_t name_end = equals == std::string::npos || equals >= pair_end ? pair_end : equals;
            const auto decoded_name = percent_decode(std::string_view(url).substr(pair_begin, name_end - pair_begin), true);
            const std::string name = decoded_name.value_or(url.substr(pair_begin, name_end - pair_begin));
            const std::size_t value_begin = name_end < pair_end ? name_end + 1U : pair_end;
            if (value_begin < pair_end) {
                const std::string value_path = std::string(path) + ".query[" + std::to_string(pair_index) + "]";
                if (const auto personal = enabled_personal_information_name(name); personal.has_value()) {
                    const std::string_view old_value(url.data() + value_begin, pair_end - value_begin);
                    if (old_value != kRedactionMarker) {
                        url.replace(value_begin, pair_end - value_begin, kRedactionMarker);
                        add_finding(value_path, *personal);
                    }
                    pair_end = value_begin + kRedactionMarker.size();
                } else if (is_sensitive_query_name(name)) {
                    const std::string_view old_value(url.data() + value_begin, pair_end - value_begin);
                    if (old_value != kRedactionMarker) {
                        url.replace(value_begin, pair_end - value_begin, kRedactionMarker);
                        add_finding(value_path, HarPrivacyCategory::sensitive_query);
                    }
                    pair_end = value_begin + kRedactionMarker.size();
                } else {
                    const std::string_view raw_value(url.data() + value_begin, pair_end - value_begin);
                    const auto decoded_value = percent_decode(raw_value, true);
                    if (decoded_value.has_value()) {
                        const auto candidates = find_text_candidates(*decoded_value, options_, cancellation_);
                        if (!candidates.empty()) {
                            const std::string_view old_value(url.data() + value_begin, pair_end - value_begin);
                            if (old_value != kRedactionMarker) {
                                url.replace(value_begin, pair_end - value_begin, kRedactionMarker);
                                add_finding(value_path, candidates.front().category);
                            }
                            pair_end = value_begin + kRedactionMarker.size();
                        }
                    } else {
                        std::string raw_value(url.data() + value_begin, pair_end - value_begin);
                        if (sanitize_text(raw_value, value_path)) {
                            url.replace(value_begin, pair_end - value_begin, raw_value);
                            pair_end = value_begin + raw_value.size();
                        }
                    }
                }
            }
            if (pair_end >= query_end) {
                break;
            }
            pair_begin = pair_end + 1U;
            ++pair_index;
        }
        // Re-find the fragment after query replacements have changed the string length.
        const std::size_t current_fragment = url.find('#', query);
        if (current_fragment != std::string::npos && current_fragment + 1U < url.size()) {
            std::string fragment_text = url.substr(current_fragment + 1U);
            if (sanitize_text(fragment_text, path)) {
                url.replace(current_fragment + 1U, std::string::npos, fragment_text);
            }
        }
    }

    void sanitize_request(Json& request, std::string_view path) {
        for (const std::string_view field : {"headers", "cookies", "queryString"}) {
            auto value = request.find(std::string(field));
            if (value == request.end()) {
                continue;
            }
            const std::string child_path = key_path(path, field);
            if (field == "headers") {
                sanitize_headers(*value, child_path);
            } else if (field == "cookies") {
                sanitize_cookies(*value, child_path);
            } else {
                sanitize_query_pairs(*value, child_path);
            }
        }
        auto url = request.find("url");
        if (url != request.end()) {
            if (!url->is_string()) {
                throw InvalidHar{};
            }
            sanitize_url(url->get_ref<std::string&>(), key_path(path, "url"));
        }
        auto post_data = request.find("postData");
        if (post_data != request.end()) {
            sanitize_request_body(*post_data, key_path(path, "postData"));
        }
    }

    void sanitize_response(Json& response, std::string_view path) {
        auto headers = response.find("headers");
        if (headers != response.end()) {
            sanitize_headers(*headers, key_path(path, "headers"));
        }
        auto cookies = response.find("cookies");
        if (cookies != response.end()) {
            sanitize_cookies(*cookies, key_path(path, "cookies"));
        }
        auto content = response.find("content");
        if (content != response.end()) {
            sanitize_response_content(*content, key_path(path, "content"));
        }
        auto redirect_url = response.find("redirectURL");
        if (redirect_url != response.end()) {
            if (!redirect_url->is_string()) {
                throw InvalidHar{};
            }
            sanitize_url(redirect_url->get_ref<std::string&>(), key_path(path, "redirectURL"));
        }
    }
};

} // namespace

OperationResult<HarPrivacySanitizerReport> sanitize_har_privacy(std::string_view har_json,
                                                                const HarPrivacySanitizerOptions& options,
                                                                std::stop_token cancellation) {
    if (har_json.size() > kHarPrivacySanitizerMaximumInputBytes) {
        return resource_error("HAR input exceeds the configured size limit.");
    }
    if (options.sensitive_query_names.size() > kHarPrivacySanitizerMaximumCustomQueryNames) {
        return invalid_input("No more than 256 custom sensitive query names may be configured.");
    }
    std::size_t custom_name_bytes = 0;
    for (const std::string& name : options.sensitive_query_names) {
        if (name.empty() || name.size() > 128U) {
            return invalid_input("Configured sensitive query names must contain 1 to 128 bytes.");
        }
        if (name.size() > 16U * 1024U - custom_name_bytes) {
            return invalid_input("Configured sensitive query names exceed the total size limit.");
        }
        custom_name_bytes += name.size();
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "HAR sanitization was cancelled."};
    }
    try {
        Json root = parse_bounded(har_json, cancellation);
        validate_json_tree(root, cancellation);
        Sanitizer sanitizer(options, cancellation);
        sanitizer.sanitize_har(root);
        validate_json_tree(root, cancellation);
        if (cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const std::size_t output_size = serialized_size(root, kHarPrivacySanitizerMaximumOutputBytes);
        if (output_size > kHarPrivacySanitizerMaximumOutputBytes) {
            throw ResourceLimit{};
        }
        HarPrivacySanitizerReport report = std::move(sanitizer).take_report();
        report.input_bytes = har_json.size();
        report.output_bytes = output_size;
        report.sanitized_har_json = root.dump(-1, ' ', false, Json::error_handler_t::strict);
        return report;
    } catch (const Cancelled&) {
        return OperationError{OperationErrorCode::cancelled, "HAR sanitization was cancelled."};
    } catch (const ResourceLimit&) {
        return resource_error("HAR input or sanitized output exceeds a processing limit.");
    } catch (const InvalidHar&) {
        return invalid_input("HAR must contain a log.entries array of entries with request and response objects.");
    } catch (const nlohmann::json::exception&) {
        return invalid_input("HAR input is not valid strict UTF-8 JSON.");
    } catch (const std::bad_alloc&) {
        return resource_error("Insufficient memory to sanitize this HAR within the configured limits.");
    }
}

std::string_view to_string(HarPrivacyCategory category) noexcept {
    switch (category) {
    case HarPrivacyCategory::cookie:
        return "cookie";
    case HarPrivacyCategory::authorization:
        return "authorization";
    case HarPrivacyCategory::sensitive_query:
        return "sensitive_query";
    case HarPrivacyCategory::sensitive_field:
        return "sensitive_field";
    case HarPrivacyCategory::token_like:
        return "token_like";
    case HarPrivacyCategory::email_address:
        return "email_address";
    case HarPrivacyCategory::telephone_number:
        return "telephone_number";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
