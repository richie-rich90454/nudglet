// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/text_secret_scrubber.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::string_view kRedactionMarker = "[REDACTED]";
constexpr std::size_t kCancellationCheckInterval = 4096U;

struct Candidate {
    std::size_t start{};
    std::size_t end{};
    SecretKind kind{};
};

enum class ScanStatus { complete, cancelled, too_many_matches };

[[nodiscard]] bool is_ascii_digit(unsigned char value) noexcept { return value >= '0' && value <= '9'; }

[[nodiscard]] bool is_ascii_alpha(unsigned char value) noexcept {
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
}

[[nodiscard]] bool is_ascii_alphanumeric(unsigned char value) noexcept {
    return is_ascii_alpha(value) || is_ascii_digit(value);
}

[[nodiscard]] unsigned char ascii_lower(unsigned char value) noexcept {
    return value >= 'A' && value <= 'Z' ? static_cast<unsigned char>(value + ('a' - 'A')) : value;
}

[[nodiscard]] bool is_identifier_byte(unsigned char value) noexcept {
    return is_ascii_alphanumeric(value) || value == '_';
}

[[nodiscard]] bool equals_ascii_case_insensitive(std::string_view text, std::size_t start,
                                                 std::string_view expected) noexcept {
    if (start > text.size() || expected.size() > text.size() - start) {
        return false;
    }
    for (std::size_t offset = 0; offset < expected.size(); ++offset) {
        if (ascii_lower(static_cast<unsigned char>(text[start + offset])) !=
            ascii_lower(static_cast<unsigned char>(expected[offset]))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool is_valid_utf8(std::string_view text, std::size_t& invalid_offset,
                                 std::stop_token cancellation) noexcept {
    std::size_t index = 0;
    while (index < text.size()) {
        if ((index & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
            return false;
        }

        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7FU) {
            ++index;
            continue;
        }

        std::size_t length = 0;
        unsigned char second_min = 0x80U;
        unsigned char second_max = 0xBFU;
        if (first >= 0xC2U && first <= 0xDFU) {
            length = 2U;
        } else if (first == 0xE0U) {
            length = 3U;
            second_min = 0xA0U;
        } else if ((first >= 0xE1U && first <= 0xECU) || (first >= 0xEEU && first <= 0xEFU)) {
            length = 3U;
        } else if (first == 0xEDU) {
            length = 3U;
            second_max = 0x9FU;
        } else if (first == 0xF0U) {
            length = 4U;
            second_min = 0x90U;
        } else if (first >= 0xF1U && first <= 0xF3U) {
            length = 4U;
        } else if (first == 0xF4U) {
            length = 4U;
            second_max = 0x8FU;
        } else {
            invalid_offset = index;
            return false;
        }

        if (length > text.size() - index) {
            invalid_offset = index;
            return false;
        }
        const auto second = static_cast<unsigned char>(text[index + 1U]);
        if (second < second_min || second > second_max) {
            invalid_offset = index;
            return false;
        }
        for (std::size_t offset = 2U; offset < length; ++offset) {
            const auto continuation = static_cast<unsigned char>(text[index + offset]);
            if (continuation < 0x80U || continuation > 0xBFU) {
                invalid_offset = index + offset;
                return false;
            }
        }
        index += length;
    }
    return true;
}

[[nodiscard]] bool add_candidate(std::vector<Candidate>& candidates, std::size_t start, std::size_t end,
                                 SecretKind kind) {
    if (start >= end) {
        return true;
    }
    if (candidates.size() >= kTextSecretScrubberMaximumMatches) {
        return false;
    }
    candidates.push_back({start, end, kind});
    return true;
}

struct LiteralSearch {
    std::size_t position{};
    bool cancelled{};
};

[[nodiscard]] LiteralSearch find_literal(std::string_view text, std::string_view literal, std::size_t from,
                                         std::stop_token cancellation) noexcept {
    if (literal.empty() || literal.size() > text.size()) {
        return {text.size(), false};
    }
    const auto last_start = text.size() - literal.size();
    for (std::size_t start = from; start <= last_start; ++start) {
        if ((start & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
            return {text.size(), true};
        }
        if (text[start] == literal.front() && text.substr(start, literal.size()) == literal) {
            return {start, false};
        }
    }
    return {text.size(), false};
}

struct PemMarker {
    std::string_view begin;
    std::string_view end;
};

[[nodiscard]] ScanStatus scan_private_keys(std::string_view text, std::vector<Candidate>& candidates,
                                           std::stop_token cancellation) {
    constexpr std::array<PemMarker, 6> markers{{
        {"-----BEGIN ENCRYPTED PRIVATE KEY-----", "-----END ENCRYPTED PRIVATE KEY-----"},
        {"-----BEGIN OPENSSH PRIVATE KEY-----", "-----END OPENSSH PRIVATE KEY-----"},
        {"-----BEGIN RSA PRIVATE KEY-----", "-----END RSA PRIVATE KEY-----"},
        {"-----BEGIN EC PRIVATE KEY-----", "-----END EC PRIVATE KEY-----"},
        {"-----BEGIN DSA PRIVATE KEY-----", "-----END DSA PRIVATE KEY-----"},
        {"-----BEGIN PRIVATE KEY-----", "-----END PRIVATE KEY-----"},
    }};

    for (const auto& marker : markers) {
        std::size_t cursor = 0;
        while (cursor < text.size()) {
            if (cancellation.stop_requested()) {
                return ScanStatus::cancelled;
            }
            const auto begin = find_literal(text, marker.begin, cursor, cancellation);
            if (begin.cancelled) {
                return ScanStatus::cancelled;
            }
            if (begin.position == text.size()) {
                break;
            }
            const auto end =
                find_literal(text, marker.end, begin.position + marker.begin.size(), cancellation);
            if (end.cancelled) {
                return ScanStatus::cancelled;
            }
            const auto after = end.position == text.size() ? text.size() : end.position + marker.end.size();
            if (!add_candidate(candidates, begin.position, after, SecretKind::private_key)) {
                return ScanStatus::too_many_matches;
            }
            cursor = after > begin.position ? after : begin.position + 1U;
        }
    }
    return ScanStatus::complete;
}

struct LabelPattern {
    std::string_view label;
    SecretKind kind;
};

[[nodiscard]] bool is_placeholder(std::string_view value) {
    if (value.empty()) {
        return true;
    }
    if (value.size() > 64U) {
        return false;
    }
    std::string normalized;
    normalized.reserve(value.size());
    for (const auto character : value) {
        normalized.push_back(static_cast<char>(ascii_lower(static_cast<unsigned char>(character))));
    }
    constexpr std::array<std::string_view, 34> placeholders{
        "example",
        "placeholder",
        "your_api_key",
        "your-api-key",
        "your-token",
        "your-secret",
        "your-password",
        "your_secret_key",
        "your-secret-key",
        "changeme",
        "change-me",
        "change_me",
        "replace-me",
        "replace_me",
        "redacted",
        "none",
        "null",
        "undefined",
        "password",
        "secret",
        "sample",
        "demo",
        "test",
        "xxx",
        "xxxxxxxx",
        "<hidden>",
        "<example>",
        "<placeholder>",
        "<redacted>",
        "<your_api_key>",
        "<your-api-key>",
        "<your-token>",
        "<your-secret>",
        "<your-password>",
    };
    if (std::find(placeholders.begin(), placeholders.end(), normalized) != placeholders.end()) {
        return true;
    }
    return std::all_of(normalized.begin(), normalized.end(), [](char value_byte) {
        return value_byte == '*' || value_byte == 'x' || value_byte == 'X' || value_byte == '-';
    });
}

struct AssignmentValue {
    std::size_t start{};
    std::size_t end{};
    bool cancelled{};
};

[[nodiscard]] AssignmentValue assignment_value_span(std::string_view text, std::size_t start,
                                                    std::stop_token cancellation) noexcept {
    while (start < text.size() && (text[start] == ' ' || text[start] == '\t')) {
        if ((start & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
            return {start, start, true};
        }
        ++start;
    }
    if (start >= text.size() || text[start] == '\r' || text[start] == '\n') {
        return {start, start, false};
    }
    const char quote = text[start] == '"' || text[start] == '\'' ? text[start] : '\0';
    if (quote != '\0') {
        const auto value_start = start + 1U;
        for (std::size_t cursor = value_start;
             cursor < text.size() && text[cursor] != '\r' && text[cursor] != '\n'; ++cursor) {
            if ((cursor & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                return {value_start, cursor, true};
            }
            if (text[cursor] != quote) {
                continue;
            }
            std::size_t slash_count = 0;
            for (auto back = cursor; back > value_start && text[back - 1U] == '\\'; --back) {
                if ((back & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                    return {value_start, cursor, true};
                }
                ++slash_count;
            }
            if ((slash_count & 1U) == 0U) {
                return {value_start, cursor, false};
            }
        }
        // An unterminated quoted value is still secret-like; redact its full line.
        auto line_end = value_start;
        while (line_end < text.size() && text[line_end] != '\r' && text[line_end] != '\n') {
            if ((line_end & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                return {value_start, line_end, true};
            }
            ++line_end;
        }
        return {value_start, line_end, false};
    }

    auto end = start;
    while (end < text.size() && text[end] != '\r' && text[end] != '\n' && text[end] != ' ' &&
           text[end] != '\t' && text[end] != ',' && text[end] != ';' && text[end] != '}' &&
           text[end] != ']') {
        if ((end & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
            return {start, end, true};
        }
        ++end;
    }
    return {start, end, false};
}

[[nodiscard]] ScanStatus scan_labeled_values(std::string_view text, std::vector<Candidate>& candidates,
                                             std::stop_token cancellation) {
    constexpr std::array<LabelPattern, 33> labels{{
        {"api_key", SecretKind::api_key},
        {"apikey", SecretKind::api_key},
        {"api-key", SecretKind::api_key},
        {"api_token", SecretKind::api_key},
        {"api-token", SecretKind::api_key},
        {"apitoken", SecretKind::api_key},
        {"access_token", SecretKind::access_token},
        {"access-token", SecretKind::access_token},
        {"accesstoken", SecretKind::access_token},
        {"refresh_token", SecretKind::access_token},
        {"refresh-token", SecretKind::access_token},
        {"refreshtoken", SecretKind::access_token},
        {"auth_token", SecretKind::access_token},
        {"auth-token", SecretKind::access_token},
        {"authtoken", SecretKind::access_token},
        {"client_secret", SecretKind::credential},
        {"client-secret", SecretKind::credential},
        {"clientsecret", SecretKind::credential},
        {"credential", SecretKind::credential},
        {"credentials", SecretKind::credential},
        {"secret", SecretKind::credential},
        {"secret_key", SecretKind::credential},
        {"secret-key", SecretKind::credential},
        {"secretkey", SecretKind::credential},
        {"secret_access_key", SecretKind::credential},
        {"private_key", SecretKind::private_key},
        {"private-key", SecretKind::private_key},
        {"privatekey", SecretKind::private_key},
        {"password", SecretKind::password},
        {"passwd", SecretKind::password},
        {"passphrase", SecretKind::password},
        {"pwd", SecretKind::password},
        {"token", SecretKind::access_token},
    }};

    for (std::size_t index = 0; index < text.size(); ++index) {
        if ((index & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
            return ScanStatus::cancelled;
        }
        const auto current = static_cast<unsigned char>(text[index]);
        if (!is_ascii_alpha(current)) {
            continue;
        }
        if (index > 0U && is_identifier_byte(static_cast<unsigned char>(text[index - 1U]))) {
            continue;
        }

        for (const auto& label : labels) {
            if (!equals_ascii_case_insensitive(text, index, label.label)) {
                continue;
            }
            const auto label_end = index + label.label.size();
            if (label_end < text.size() && is_identifier_byte(static_cast<unsigned char>(text[label_end]))) {
                continue;
            }
            auto separator = label_end;
            while (separator < text.size() && (text[separator] == ' ' || text[separator] == '\t')) {
                if ((separator & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                    return ScanStatus::cancelled;
                }
                ++separator;
            }
            if (separator >= text.size() || (text[separator] != '=' && text[separator] != ':')) {
                continue;
            }
            auto value_start = separator + 1U;
            while (value_start < text.size() && (text[value_start] == ' ' || text[value_start] == '\t')) {
                if ((value_start & (kCancellationCheckInterval - 1U)) == 0U &&
                    cancellation.stop_requested()) {
                    return ScanStatus::cancelled;
                }
                ++value_start;
            }
            const auto value = assignment_value_span(text, value_start, cancellation);
            if (value.cancelled) {
                return ScanStatus::cancelled;
            }
            const std::size_t minimum_value_bytes =
                label.kind == SecretKind::api_key || label.kind == SecretKind::access_token ? 8U : 4U;
            if (value.end - value.start < minimum_value_bytes ||
                is_placeholder(text.substr(value.start, value.end - value.start))) {
                continue;
            }
            if (!add_candidate(candidates, value.start, value.end, label.kind)) {
                return ScanStatus::too_many_matches;
            }
            // The consumed assignment value may contain text that resembles more labels.
            // Continue after it instead of rescanning the same suffix at each nested label.
            if (value.end > index) {
                index = value.end - 1U;
            }
            break;
        }
    }
    return ScanStatus::complete;
}

[[nodiscard]] bool is_token_byte(unsigned char value) noexcept {
    return is_ascii_alphanumeric(value) || value == '_' || value == '-';
}

[[nodiscard]] bool has_prefix(std::string_view text, std::size_t start, std::string_view prefix) noexcept {
    return start <= text.size() && prefix.size() <= text.size() - start &&
           text.substr(start, prefix.size()) == prefix;
}

[[nodiscard]] ScanStatus scan_prefixed_keys(std::string_view text, std::vector<Candidate>& candidates,
                                            std::stop_token cancellation) {
    struct Prefix {
        std::string_view value;
        std::size_t minimum_suffix;
        SecretKind kind;
    };
    constexpr std::array<Prefix, 7> prefixes{{
        {"sk-", 20U, SecretKind::api_key},
        {"ghp_", 20U, SecretKind::access_token},
        {"gho_", 20U, SecretKind::access_token},
        {"ghu_", 20U, SecretKind::access_token},
        {"ghs_", 20U, SecretKind::access_token},
        {"ghr_", 20U, SecretKind::access_token},
        {"github_pat_", 20U, SecretKind::access_token},
    }};
    struct FixedFormat {
        std::string_view prefix;
        std::size_t suffix_bytes;
        SecretKind kind;
    };
    // These formats have stable, vendor-documented lengths. Keep them separate from
    // minimum-length token families so a truncated or extended lookalike is not redacted.
    constexpr std::array<FixedFormat, 5> fixed_formats{{
        {"glpat-", 20U, SecretKind::access_token},
        {"sk_test_", 24U, SecretKind::api_key},
        {"sk_live_", 24U, SecretKind::api_key},
        {"rk_test_", 24U, SecretKind::api_key},
        {"rk_live_", 24U, SecretKind::api_key},
    }};

    for (std::size_t index = 0; index < text.size(); ++index) {
        if ((index & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
            return ScanStatus::cancelled;
        }
        const auto current = static_cast<unsigned char>(text[index]);
        if (index > 0U && is_token_byte(static_cast<unsigned char>(text[index - 1U]))) {
            continue;
        }

        bool matched = false;
        for (const auto& prefix : prefixes) {
            if (!has_prefix(text, index, prefix.value)) {
                continue;
            }
            auto end = index + prefix.value.size();
            while (end < text.size() && is_token_byte(static_cast<unsigned char>(text[end]))) {
                if ((end & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                    return ScanStatus::cancelled;
                }
                ++end;
            }
            if (end - index >= prefix.value.size() + prefix.minimum_suffix &&
                (end == text.size() || !is_token_byte(static_cast<unsigned char>(text[end])))) {
                if (!add_candidate(candidates, index, end, prefix.kind)) {
                    return ScanStatus::too_many_matches;
                }
                index = end - 1U;
                matched = true;
                break;
            }
        }
        if (matched) {
            continue;
        }

        for (const auto& format : fixed_formats) {
            if (!has_prefix(text, index, format.prefix)) {
                continue;
            }
            const auto suffix_start = index + format.prefix.size();
            const auto token_end = suffix_start + format.suffix_bytes;
            if (token_end > text.size()) {
                continue;
            }
            bool valid_suffix = true;
            for (auto cursor = suffix_start; cursor < token_end; ++cursor) {
                if ((cursor & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                    return ScanStatus::cancelled;
                }
                if (!is_ascii_alphanumeric(static_cast<unsigned char>(text[cursor]))) {
                    valid_suffix = false;
                    break;
                }
            }
            if (valid_suffix && (token_end == text.size() ||
                                 !is_token_byte(static_cast<unsigned char>(text[token_end])))) {
                if (!add_candidate(candidates, index, token_end, format.kind)) {
                    return ScanStatus::too_many_matches;
                }
                index = token_end - 1U;
                matched = true;
                break;
            }
        }
        if (matched) {
            continue;
        }

        if (current == 'x' && has_prefix(text, index, "xox")) {
            const auto next = index + 3U;
            if (next + 1U < text.size() &&
                (text[next] == 'b' || text[next] == 'p' || text[next] == 'a' || text[next] == 'r' ||
                 text[next] == 's') &&
                text[next + 1U] == '-') {
                auto end = next + 2U;
                while (end < text.size() && is_token_byte(static_cast<unsigned char>(text[end]))) {
                    if ((end & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                        return ScanStatus::cancelled;
                    }
                    ++end;
                }
                if (end - (next + 2U) >= 10U &&
                    (end == text.size() || !is_token_byte(static_cast<unsigned char>(text[end])))) {
                    if (!add_candidate(candidates, index, end, SecretKind::access_token)) {
                        return ScanStatus::too_many_matches;
                    }
                    index = end - 1U;
                    continue;
                }
            }
        }

        if (current == 'A' && has_prefix(text, index, "AKIA") && index + 20U <= text.size()) {
            bool valid_suffix = true;
            for (std::size_t offset = index + 4U; offset < index + 20U; ++offset) {
                if ((offset & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                    return ScanStatus::cancelled;
                }
                const auto byte = static_cast<unsigned char>(text[offset]);
                if (!((byte >= 'A' && byte <= 'Z') || is_ascii_digit(byte))) {
                    valid_suffix = false;
                    break;
                }
            }
            if (valid_suffix &&
                (index == 0U || !is_token_byte(static_cast<unsigned char>(text[index - 1U]))) &&
                (index + 20U == text.size() ||
                 !is_token_byte(static_cast<unsigned char>(text[index + 20U])))) {
                if (!add_candidate(candidates, index, index + 20U, SecretKind::api_key)) {
                    return ScanStatus::too_many_matches;
                }
                index += 19U;
                continue;
            }
        }

        if (current == 'A' && has_prefix(text, index, "AIza")) {
            auto end = index + 4U;
            while (end < text.size()) {
                if ((end & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                    return ScanStatus::cancelled;
                }
                const auto byte = static_cast<unsigned char>(text[end]);
                if (!is_ascii_alphanumeric(byte) && byte != '_' && byte != '-') {
                    break;
                }
                ++end;
            }
            if (end - index >= 34U &&
                (end == text.size() || !is_token_byte(static_cast<unsigned char>(text[end])))) {
                if (!add_candidate(candidates, index, end, SecretKind::api_key)) {
                    return ScanStatus::too_many_matches;
                }
                index = end - 1U;
            }
        }

        if (current == 'S' && has_prefix(text, index, "SG.")) {
            const auto first_dot_search = find_literal(text, ".", index + 3U, cancellation);
            if (first_dot_search.cancelled) {
                return ScanStatus::cancelled;
            }
            const auto first_dot = first_dot_search.position;
            if (first_dot != text.size() && first_dot - (index + 3U) >= 20U) {
                bool valid_first_segment = true;
                for (auto cursor = index + 3U; cursor < first_dot; ++cursor) {
                    if ((cursor & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                        return ScanStatus::cancelled;
                    }
                    const auto byte = static_cast<unsigned char>(text[cursor]);
                    if (!is_ascii_alphanumeric(byte) && byte != '_' && byte != '-') {
                        valid_first_segment = false;
                        break;
                    }
                }
                auto end = first_dot + 1U;
                while (end < text.size()) {
                    if ((end & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                        return ScanStatus::cancelled;
                    }
                    const auto byte = static_cast<unsigned char>(text[end]);
                    if (!is_ascii_alphanumeric(byte) && byte != '_' && byte != '-') {
                        break;
                    }
                    ++end;
                }
                if (valid_first_segment && end - (first_dot + 1U) >= 20U &&
                    (end == text.size() || !is_token_byte(static_cast<unsigned char>(text[end])))) {
                    if (!add_candidate(candidates, index, end, SecretKind::api_key)) {
                        return ScanStatus::too_many_matches;
                    }
                    index = end - 1U;
                }
            }
        }
    }
    return ScanStatus::complete;
}

[[nodiscard]] bool is_auth_token_byte(unsigned char value) noexcept {
    return is_ascii_alphanumeric(value) || value == '_' || value == '-' || value == '.' || value == '~' ||
           value == '+' || value == '/' || value == '=';
}

[[nodiscard]] ScanStatus scan_auth_schemes(std::string_view text, std::vector<Candidate>& candidates,
                                           std::stop_token cancellation) {
    struct Scheme {
        std::string_view name;
        std::size_t minimum_token_bytes;
        SecretKind kind;
    };
    constexpr std::array<Scheme, 3> schemes{{
        {"Bearer", 8U, SecretKind::access_token},
        {"Token", 12U, SecretKind::access_token},
        {"Basic", 12U, SecretKind::credential},
    }};

    for (std::size_t index = 0; index < text.size(); ++index) {
        if ((index & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
            return ScanStatus::cancelled;
        }
        if (index > 0U && is_identifier_byte(static_cast<unsigned char>(text[index - 1U]))) {
            continue;
        }
        for (const auto& scheme : schemes) {
            if (!equals_ascii_case_insensitive(text, index, scheme.name)) {
                continue;
            }
            auto token_start = index + scheme.name.size();
            if (token_start < text.size() &&
                is_identifier_byte(static_cast<unsigned char>(text[token_start]))) {
                continue;
            }
            if (token_start >= text.size() || (text[token_start] != ' ' && text[token_start] != '\t')) {
                continue;
            }
            while (token_start < text.size() && (text[token_start] == ' ' || text[token_start] == '\t')) {
                if ((token_start & (kCancellationCheckInterval - 1U)) == 0U &&
                    cancellation.stop_requested()) {
                    return ScanStatus::cancelled;
                }
                ++token_start;
            }
            auto end = token_start;
            while (end < text.size() && is_auth_token_byte(static_cast<unsigned char>(text[end]))) {
                if ((end & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                    return ScanStatus::cancelled;
                }
                ++end;
            }
            if (end - token_start >= scheme.minimum_token_bytes) {
                if (!add_candidate(candidates, token_start, end, scheme.kind)) {
                    return ScanStatus::too_many_matches;
                }
                index = end > index ? end - 1U : index;
                break;
            }
        }
    }
    return ScanStatus::complete;
}

[[nodiscard]] ScanStatus scan_url_credentials(std::string_view text, std::vector<Candidate>& candidates,
                                              std::stop_token cancellation) {
    for (std::size_t index = 0; index + 2U < text.size(); ++index) {
        if ((index & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
            return ScanStatus::cancelled;
        }
        if (!has_prefix(text, index, "://")) {
            continue;
        }
        const auto authority_start = index + 3U;
        auto authority_end = authority_start;
        auto last_at = std::string_view::npos;
        while (authority_end < text.size()) {
            if ((authority_end & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                return ScanStatus::cancelled;
            }
            const char character = text[authority_end];
            if (character == '/' || character == '?' || character == '#' || character == ' ' ||
                character == '\t' || character == '\r' || character == '\n') {
                break;
            }
            if (character == '@') {
                last_at = authority_end;
            }
            ++authority_end;
        }
        if (last_at != std::string_view::npos && last_at > authority_start) {
            auto colon = std::string_view::npos;
            for (auto cursor = authority_start; cursor < last_at; ++cursor) {
                if ((cursor & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                    return ScanStatus::cancelled;
                }
                if (text[cursor] == ':') {
                    colon = cursor;
                    break;
                }
            }
            if (colon != std::string_view::npos && colon > authority_start && colon + 1U < last_at) {
                if (!add_candidate(candidates, authority_start, last_at, SecretKind::credential)) {
                    return ScanStatus::too_many_matches;
                }
            }
        }
        index = authority_end > index ? authority_end - 1U : index;
    }
    return ScanStatus::complete;
}

[[nodiscard]] bool is_email_token_byte(unsigned char value) noexcept {
    return is_ascii_alphanumeric(value) || value == '.' || value == '_' || value == '%' || value == '+' ||
           value == '-' || value == '@';
}

[[nodiscard]] bool is_valid_ascii_email(std::string_view candidate) noexcept {
    if (candidate.empty() || candidate.size() > 254U) {
        return false;
    }
    const auto at = candidate.find('@');
    if (at == std::string_view::npos || at == 0U || at != candidate.rfind('@') || at > 64U ||
        at + 1U >= candidate.size()) {
        return false;
    }
    const auto local = candidate.substr(0U, at);
    if (local.front() == '.' || local.back() == '.' || local.find("..") != std::string_view::npos) {
        return false;
    }
    for (const auto byte : local) {
        const auto value = static_cast<unsigned char>(byte);
        if (!is_ascii_alphanumeric(value) && value != '.' && value != '_' && value != '%' && value != '+' &&
            value != '-') {
            return false;
        }
    }

    const auto domain = candidate.substr(at + 1U);
    if (domain.size() < 4U || domain.front() == '.' || domain.back() == '.' ||
        domain.find('.') == std::string_view::npos) {
        return false;
    }
    std::size_t label_start = 0;
    std::size_t last_label_start = 0;
    while (label_start < domain.size()) {
        const auto dot = domain.find('.', label_start);
        const auto label_end = dot == std::string_view::npos ? domain.size() : dot;
        if (label_end == label_start || label_end - label_start > 63U || domain[label_start] == '-' ||
            domain[label_end - 1U] == '-') {
            return false;
        }
        for (std::size_t index = label_start; index < label_end; ++index) {
            const auto value = static_cast<unsigned char>(domain[index]);
            if (!is_ascii_alphanumeric(value) && value != '-') {
                return false;
            }
        }
        last_label_start = label_start;
        if (dot == std::string_view::npos) {
            break;
        }
        label_start = dot + 1U;
    }
    const auto tld = domain.substr(last_label_start);
    return tld.size() >= 2U && std::all_of(tld.begin(), tld.end(), [](char byte) {
               return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z');
           });
}

[[nodiscard]] ScanStatus scan_emails(std::string_view text, std::vector<Candidate>& candidates,
                                     std::stop_token cancellation) {
    std::size_t index = 0;
    while (index < text.size()) {
        if ((index & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
            return ScanStatus::cancelled;
        }
        const auto current = static_cast<unsigned char>(text[index]);
        if (!is_email_token_byte(current) ||
            (index > 0U && is_email_token_byte(static_cast<unsigned char>(text[index - 1U])))) {
            ++index;
            continue;
        }
        auto end = index;
        while (end < text.size() && is_email_token_byte(static_cast<unsigned char>(text[end]))) {
            if ((end & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                return ScanStatus::cancelled;
            }
            ++end;
        }
        auto candidate_end = end;
        while (candidate_end > index && text[candidate_end - 1U] == '.') {
            --candidate_end;
        }
        const auto token = text.substr(index, candidate_end - index);
        if (is_valid_ascii_email(token) &&
            !add_candidate(candidates, index, candidate_end, SecretKind::email_address)) {
            return ScanStatus::too_many_matches;
        }
        index = end;
    }
    return ScanStatus::complete;
}

[[nodiscard]] bool valid_phone_groups(const std::vector<std::size_t>& groups, std::size_t total_digits,
                                      bool leading_plus, bool parenthesized) noexcept {
    if (groups.empty() || total_digits < 8U || total_digits > 15U) {
        return false;
    }
    if (leading_plus) {
        if (groups.size() == 1U) {
            return total_digits >= 8U;
        }
        if (groups.front() == 0U || groups.front() > 3U) {
            return false;
        }
        return std::all_of(groups.begin() + 1, groups.end(),
                           [](std::size_t group) { return group >= 2U && group <= 4U; });
    }
    if (total_digits == 10U && groups.size() == 1U) {
        return true;
    }
    if (total_digits == 10U && groups.size() == 3U && groups[0] == 3U && groups[1] == 3U && groups[2] == 4U) {
        return true;
    }
    if (total_digits == 10U && parenthesized && groups.size() == 2U && groups[0] == 3U && groups[1] == 7U) {
        return true;
    }
    return total_digits == 11U && groups.size() == 4U && groups[0] == 1U && groups[1] == 3U &&
           groups[2] == 3U && groups[3] == 4U;
}

struct PhoneCandidate {
    std::size_t end{};
    bool valid{};
    bool cancelled{};
};

[[nodiscard]] PhoneCandidate parse_phone_at(std::string_view text, std::size_t start,
                                            std::stop_token cancellation) {
    auto cursor = start;
    const bool leading_plus = text[cursor] == '+';
    if (leading_plus) {
        ++cursor;
        while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == '\t')) {
            if ((cursor & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                return {0U, false, true};
            }
            ++cursor;
        }
    }

    std::vector<std::size_t> groups;
    groups.reserve(4U);
    std::size_t total_digits = 0;
    bool parenthesized = false;
    std::size_t best_end = 0;
    while (cursor < text.size() && groups.size() < 4U && total_digits <= 15U) {
        bool group_parenthesized = false;
        if (text[cursor] == '(') {
            group_parenthesized = true;
            parenthesized = true;
            ++cursor;
        }
        const auto digits_start = cursor;
        while (cursor < text.size() && is_ascii_digit(static_cast<unsigned char>(text[cursor]))) {
            if ((cursor & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                return {0U, false, true};
            }
            ++cursor;
            if (cursor - digits_start > 15U) {
                return {0U, false, false};
            }
        }
        const auto group_size = cursor - digits_start;
        if (group_size == 0U || (group_parenthesized && (cursor >= text.size() || text[cursor] != ')'))) {
            break;
        }
        if (group_parenthesized) {
            ++cursor;
        }
        groups.push_back(group_size);
        total_digits += group_size;

        const bool right_boundary =
            cursor == text.size() || !is_ascii_alphanumeric(static_cast<unsigned char>(text[cursor]));
        if (right_boundary && valid_phone_groups(groups, total_digits, leading_plus, parenthesized)) {
            bool repeated = true;
            unsigned char first_digit = 0;
            for (auto digit = start; digit < cursor; ++digit) {
                if (!is_ascii_digit(static_cast<unsigned char>(text[digit]))) {
                    continue;
                }
                if (first_digit == 0U) {
                    first_digit = static_cast<unsigned char>(text[digit]);
                } else if (static_cast<unsigned char>(text[digit]) != first_digit) {
                    repeated = false;
                    break;
                }
            }
            const bool valid_initial_digit =
                leading_plus || first_digit >= '2' ||
                (!leading_plus && total_digits == 11U && !groups.empty() && groups[0] == 1U);
            if (!repeated && valid_initial_digit) {
                best_end = cursor;
            }
        }

        const auto separator_start = cursor;
        while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == '\t' || text[cursor] == '-')) {
            if ((cursor & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
                return {0U, false, true};
            }
            ++cursor;
        }
        if (cursor == separator_start) {
            const bool adjacent_parentheses = group_parenthesized && cursor < text.size() &&
                                              is_ascii_digit(static_cast<unsigned char>(text[cursor]));
            const bool adjacent_country_group =
                leading_plus && groups.size() == 1U && cursor < text.size() && text[cursor] == '(';
            if (!adjacent_parentheses && !adjacent_country_group) {
                break;
            }
        } else if (cursor >= text.size() ||
                   (!is_ascii_digit(static_cast<unsigned char>(text[cursor])) && text[cursor] != '(') ||
                   (text[cursor] == '(' && parenthesized)) {
            break;
        }
        if (total_digits >= 15U) {
            break;
        }
    }
    return {best_end, best_end != 0U, false};
}

[[nodiscard]] ScanStatus scan_phone_numbers(std::string_view text, std::vector<Candidate>& candidates,
                                            std::stop_token cancellation) {
    for (std::size_t index = 0; index < text.size(); ++index) {
        if ((index & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
            return ScanStatus::cancelled;
        }
        const auto current = static_cast<unsigned char>(text[index]);
        if (!is_ascii_digit(current) && current != '+') {
            continue;
        }
        if (index > 0U && is_identifier_byte(static_cast<unsigned char>(text[index - 1U]))) {
            continue;
        }
        const auto phone = parse_phone_at(text, index, cancellation);
        if (phone.cancelled) {
            return ScanStatus::cancelled;
        }
        if (phone.valid) {
            if (!add_candidate(candidates, index, phone.end, SecretKind::telephone_number)) {
                return ScanStatus::too_many_matches;
            }
            index = phone.end - 1U;
        }
    }
    return ScanStatus::complete;
}

struct TrieNode {
    std::map<unsigned char, std::size_t> transitions;
    std::size_t failure{};
    std::vector<std::size_t> output_lengths;
};

[[nodiscard]] ScanStatus scan_custom_patterns(std::string_view text,
                                              const std::vector<SecretScrubberPattern>& patterns,
                                              std::vector<Candidate>& candidates,
                                              std::stop_token cancellation) {
    if (patterns.empty()) {
        return ScanStatus::complete;
    }
    std::vector<TrieNode> trie(1U);
    for (const auto& pattern : patterns) {
        std::size_t node = 0;
        for (const auto character : pattern.literal) {
            const auto byte = static_cast<unsigned char>(character);
            auto transition = trie[node].transitions.find(byte);
            if (transition == trie[node].transitions.end()) {
                const auto next = trie.size();
                trie[node].transitions.emplace(byte, next);
                trie.emplace_back();
                node = next;
            } else {
                node = transition->second;
            }
        }
        trie[node].output_lengths.push_back(pattern.literal.size());
    }

    std::deque<std::size_t> pending;
    for (const auto& [unused_byte, child] : trie.front().transitions) {
        static_cast<void>(unused_byte);
        trie[child].failure = 0U;
        pending.push_back(child);
    }
    while (!pending.empty()) {
        if (cancellation.stop_requested()) {
            return ScanStatus::cancelled;
        }
        const auto node = pending.front();
        pending.pop_front();
        for (const auto& [byte, child] : trie[node].transitions) {
            auto failure = trie[node].failure;
            while (failure != 0U && trie[failure].transitions.find(byte) == trie[failure].transitions.end()) {
                failure = trie[failure].failure;
            }
            const auto fallback = trie[failure].transitions.find(byte);
            if (fallback != trie[failure].transitions.end() && fallback->second != child) {
                failure = fallback->second;
            }
            trie[child].failure = failure;
            const auto& inherited = trie[failure].output_lengths;
            trie[child].output_lengths.insert(trie[child].output_lengths.end(), inherited.begin(),
                                              inherited.end());
            pending.push_back(child);
        }
    }

    std::size_t node = 0;
    for (std::size_t index = 0; index < text.size(); ++index) {
        if ((index & (kCancellationCheckInterval - 1U)) == 0U && cancellation.stop_requested()) {
            return ScanStatus::cancelled;
        }
        const auto byte = static_cast<unsigned char>(text[index]);
        while (node != 0U && trie[node].transitions.find(byte) == trie[node].transitions.end()) {
            node = trie[node].failure;
        }
        const auto transition = trie[node].transitions.find(byte);
        if (transition != trie[node].transitions.end()) {
            node = transition->second;
        }
        for (const auto length : trie[node].output_lengths) {
            if (length <= index + 1U &&
                !add_candidate(candidates, index + 1U - length, index + 1U, SecretKind::custom_pattern)) {
                return ScanStatus::too_many_matches;
            }
        }
    }
    return ScanStatus::complete;
}

[[nodiscard]] OperationError scan_error(ScanStatus status) {
    if (status == ScanStatus::cancelled) {
        return {OperationErrorCode::cancelled, "Text Secret Scrubber operation was cancelled."};
    }
    return {OperationErrorCode::invalid_input, "Text Secret Scrubber found more than the supported number of "
                                               "matches; reduce the input or custom patterns."};
}

} // namespace

std::string_view to_string(SecretKind kind) noexcept {
    switch (kind) {
    case SecretKind::api_key:
        return "api_key";
    case SecretKind::access_token:
        return "access_token";
    case SecretKind::credential:
        return "credential";
    case SecretKind::private_key:
        return "private_key";
    case SecretKind::password:
        return "password";
    case SecretKind::email_address:
        return "email_address";
    case SecretKind::telephone_number:
        return "telephone_number";
    case SecretKind::custom_pattern:
        return "custom_pattern";
    }
    return "unknown";
}

OperationResult<TextSecretScrubberReport> scrub_text_secrets(std::string_view text,
                                                             const TextSecretScrubberOptions& options,
                                                             std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Text Secret Scrubber operation was cancelled."};
    }
    if (text.size() > kTextSecretScrubberMaximumInputBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Text Secret Scrubber accepts up to 1 MiB of UTF-8 text per operation."};
    }
    if (options.custom_patterns.size() > kTextSecretScrubberMaximumCustomPatterns) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Text Secret Scrubber accepts at most 32 custom literal patterns."};
    }

    std::size_t invalid_offset = 0U;
    if (!is_valid_utf8(text, invalid_offset, cancellation)) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled,
                                  "Text Secret Scrubber operation was cancelled."};
        }
        return OperationError{OperationErrorCode::invalid_input,
                              "Text Secret Scrubber requires valid UTF-8 text; invalid byte at offset " +
                                  std::to_string(invalid_offset) + "."};
    }

    std::size_t total_pattern_bytes = 0U;
    std::vector<SecretScrubberPattern> unique_patterns;
    unique_patterns.reserve(options.custom_patterns.size());
    for (const auto& pattern : options.custom_patterns) {
        if (pattern.literal.size() < kTextSecretScrubberMinimumPatternBytes ||
            pattern.literal.size() > kTextSecretScrubberMaximumPatternBytes ||
            pattern.literal.size() > kTextSecretScrubberMaximumTotalPatternBytes - total_pattern_bytes) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Custom identifiers must be 1-256 UTF-8 bytes, with at most 4 KiB total."};
        }
        std::size_t pattern_invalid_offset = 0U;
        if (!is_valid_utf8(pattern.literal, pattern_invalid_offset, cancellation)) {
            if (cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled,
                                      "Text Secret Scrubber operation was cancelled."};
            }
            return OperationError{OperationErrorCode::invalid_input,
                                  "Custom identifiers must contain valid UTF-8."};
        }
        total_pattern_bytes += pattern.literal.size();
        if (std::none_of(unique_patterns.begin(), unique_patterns.end(),
                         [&](const auto& existing) { return existing.literal == pattern.literal; })) {
            unique_patterns.push_back(pattern);
        }
    }

    std::vector<Candidate> candidates;
    const auto run_scan = [&](ScanStatus status) -> std::optional<OperationError> {
        if (status == ScanStatus::complete) {
            return std::nullopt;
        }
        return scan_error(status);
    };

    if (const auto error = run_scan(scan_private_keys(text, candidates, cancellation))) {
        return *error;
    }
    if (const auto error = run_scan(scan_labeled_values(text, candidates, cancellation))) {
        return *error;
    }
    if (const auto error = run_scan(scan_prefixed_keys(text, candidates, cancellation))) {
        return *error;
    }
    if (const auto error = run_scan(scan_auth_schemes(text, candidates, cancellation))) {
        return *error;
    }
    if (const auto error = run_scan(scan_url_credentials(text, candidates, cancellation))) {
        return *error;
    }
    if (const auto error = run_scan(scan_emails(text, candidates, cancellation))) {
        return *error;
    }
    if (const auto error = run_scan(scan_phone_numbers(text, candidates, cancellation))) {
        return *error;
    }
    if (const auto error = run_scan(scan_custom_patterns(text, unique_patterns, candidates, cancellation))) {
        return *error;
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Text Secret Scrubber operation was cancelled."};
    }

    std::sort(candidates.begin(), candidates.end(), [](const Candidate& left, const Candidate& right) {
        if (left.start != right.start) {
            return left.start < right.start;
        }
        if (left.end != right.end) {
            return left.end > right.end;
        }
        return left.kind < right.kind;
    });

    std::vector<SecretFinding> findings;
    findings.reserve(candidates.size());
    for (const auto& candidate : candidates) {
        if (findings.empty() || candidate.start >= findings.back().end_byte) {
            findings.push_back({candidate.start, candidate.end, {candidate.kind}});
            continue;
        }
        auto& finding = findings.back();
        finding.end_byte = std::max(finding.end_byte, candidate.end);
        if (std::find(finding.kinds.begin(), finding.kinds.end(), candidate.kind) == finding.kinds.end()) {
            finding.kinds.push_back(candidate.kind);
            std::sort(finding.kinds.begin(), finding.kinds.end());
        }
    }

    TextSecretScrubberReport report;
    report.input_bytes = text.size();
    report.findings = std::move(findings);
    report.redacted_preview.reserve(text.size() + report.findings.size() * kRedactionMarker.size());
    std::size_t source_cursor = 0U;
    for (const auto& finding : report.findings) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled,
                                  "Text Secret Scrubber operation was cancelled."};
        }
        if (finding.start_byte > source_cursor) {
            report.redacted_preview.append(text.substr(source_cursor, finding.start_byte - source_cursor));
        }
        report.redacted_preview.append(kRedactionMarker);
        source_cursor = finding.end_byte;
    }
    if (source_cursor < text.size()) {
        report.redacted_preview.append(text.substr(source_cursor));
    }
    report.preview_bytes = report.redacted_preview.size();
    return report;
}

} // namespace nudglet::diagnostics
