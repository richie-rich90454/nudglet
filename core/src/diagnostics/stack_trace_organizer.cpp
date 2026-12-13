// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/stack_trace_organizer.h"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <map>
#include <new>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

struct Cancelled final {};

struct ParsedTrace {
    StackTraceReportPreview preview;
    std::vector<std::string> exact_frame_keys;
    std::vector<std::string> similarity_frame_keys;
    std::string fingerprint;
    bool invalid_utf8{};
};

struct ParsedLocation {
    std::string path;
    std::optional<std::size_t> line;
    std::optional<std::size_t> column;
};

struct UnionFind {
    explicit UnionFind(std::size_t size) : parent(size), rank(size, 0U) {
        for (std::size_t index = 0U; index < size; ++index)
            parent[index] = index;
    }

    std::size_t find(std::size_t value) {
        if (parent[value] != value)
            parent[value] = find(parent[value]);
        return parent[value];
    }

    void unite(std::size_t first, std::size_t second) {
        first = find(first);
        second = find(second);
        if (first == second)
            return;
        if (rank[first] < rank[second])
            std::swap(first, second);
        parent[second] = first;
        if (rank[first] == rank[second])
            ++rank[first];
    }

    std::vector<std::size_t> parent;
    std::vector<unsigned char> rank;
};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] bool is_ascii_space(char value) noexcept {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\f';
}

[[nodiscard]] std::string_view trim(std::string_view value) noexcept {
    while (!value.empty() && is_ascii_space(value.front()))
        value.remove_prefix(1U);
    while (!value.empty() && is_ascii_space(value.back()))
        value.remove_suffix(1U);
    return value;
}

[[nodiscard]] char ascii_lower(char value) noexcept {
    if (value >= 'A' && value <= 'Z')
        return static_cast<char>(value - 'A' + 'a');
    return value;
}

[[nodiscard]] bool ascii_iequals(std::string_view first, std::string_view second) noexcept {
    if (first.size() != second.size())
        return false;
    for (std::size_t index = 0U; index < first.size(); ++index) {
        if (ascii_lower(first[index]) != ascii_lower(second[index]))
            return false;
    }
    return true;
}

[[nodiscard]] bool is_word_character(char character) noexcept {
    return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
           (character >= '0' && character <= '9') || character == '_' || character == '-';
}

[[nodiscard]] bool is_token_character(char character) noexcept {
    return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
           (character >= '0' && character <= '9') || character == '_' || character == '-' ||
           character == '.' || character == '~' || character == '+' || character == '/' || character == '=';
}

[[nodiscard]] bool is_secret_key(std::string_view key) {
    std::string normalized;
    normalized.reserve(key.size());
    for (const char character : key) {
        if (character == '_' || character == '-')
            continue;
        normalized.push_back(ascii_lower(character));
    }
    return normalized == "password" || normalized == "passwd" || normalized == "pwd" ||
           normalized == "secret" || normalized == "token" || normalized == "apikey" ||
           normalized == "authorization" || normalized == "accesskey" || normalized == "privatekey" ||
           normalized == "clientsecret" || normalized == "credential" || normalized == "credentials" ||
           normalized == "authheader";
}

[[nodiscard]] bool has_prefix_ci(std::string_view text, std::size_t offset,
                                 std::string_view prefix) noexcept {
    return offset <= text.size() && prefix.size() <= text.size() - offset &&
           ascii_iequals(text.substr(offset, prefix.size()), prefix);
}

[[nodiscard]] std::string redact_sensitive(std::string_view input) {
    std::string output;
    output.reserve(input.size());
    for (std::size_t offset = 0U; offset < input.size();) {
        // URL user information is never useful in a stack frame or exception preview.
        if (has_prefix_ci(input, offset, "://")) {
            output.append(input.substr(offset, 3U));
            offset += 3U;
            const auto authority_end = input.find_first_of("/?# \t\r\n", offset);
            const auto end = authority_end == std::string_view::npos ? input.size() : authority_end;
            const auto at = input.substr(offset, end - offset).find('@');
            if (at != std::string_view::npos) {
                output += "[REDACTED]@";
                offset += at + 1U;
            }
            continue;
        }

        if ((offset == 0U || !is_word_character(input[offset - 1U])) &&
            has_prefix_ci(input, offset, "Bearer")) {
            auto value_start = offset + 6U;
            if (value_start < input.size() && is_ascii_space(input[value_start])) {
                while (value_start < input.size() && is_ascii_space(input[value_start]))
                    ++value_start;
                auto value_end = value_start;
                while (value_end < input.size() && is_token_character(input[value_end]))
                    ++value_end;
                if (value_end > value_start) {
                    output += "Bearer [REDACTED]";
                    offset = value_end;
                    continue;
                }
            }
        }

        if ((offset == 0U || !is_word_character(input[offset - 1U])) && is_word_character(input[offset])) {
            auto key_end = offset;
            while (key_end < input.size() && is_word_character(input[key_end]))
                ++key_end;
            auto delimiter = key_end;
            if (delimiter < input.size() && (input[delimiter] == '\'' || input[delimiter] == '"')) {
                // The word scan stops immediately before a quoted key's closing quote.
                // Advance over that quote so JSON object keys reach their colon delimiter.
                ++delimiter;
            }
            while (delimiter < input.size() && (input[delimiter] == ' ' || input[delimiter] == '\t'))
                ++delimiter;
            const auto key = input.substr(offset, key_end - offset);
            if (delimiter < input.size() && (input[delimiter] == '=' || input[delimiter] == ':') &&
                is_secret_key(key)) {
                auto value_start = delimiter + 1U;
                while (value_start < input.size() &&
                       (input[value_start] == ' ' || input[value_start] == '\t')) {
                    ++value_start;
                }
                bool quoted =
                    value_start < input.size() && (input[value_start] == '\'' || input[value_start] == '"');
                char quote = '\0';
                if (quoted)
                    quote = input[value_start++];
                output.append(input.substr(offset, value_start - offset));
                auto value_end = value_start;
                if (quoted) {
                    while (value_end < input.size() && input[value_end] != quote &&
                           input[value_end] != '\r' && input[value_end] != '\n') {
                        if (input[value_end] == '\\' && value_end + 1U < input.size())
                            value_end += 2U;
                        else
                            ++value_end;
                    }
                } else {
                    const bool authorization_value =
                        ascii_iequals(key, "authorization") || ascii_iequals(key, "authheader");
                    while (value_end < input.size() &&
                           (authorization_value
                                ? input[value_end] != '\r' && input[value_end] != '\n' &&
                                      input[value_end] != ',' && input[value_end] != ';'
                                : !is_ascii_space(input[value_end]) && input[value_end] != ',' &&
                                      input[value_end] != ';' && input[value_end] != '&')) {
                        ++value_end;
                    }
                }
                output += "[REDACTED]";
                if (quoted && value_end < input.size() && input[value_end] == quote) {
                    output.push_back(quote);
                    ++value_end;
                }
                offset = value_end;
                continue;
            }
        }

        // Redact compact JWTs and common provider token prefixes even when not in key=value text.
        const bool token_boundary = offset == 0U || !is_word_character(input[offset - 1U]);
        std::size_t token_end = offset;
        while (token_end < input.size() &&
               (is_token_character(input[token_end]) || input[token_end] == '.')) {
            ++token_end;
        }
        if (token_boundary && token_end > offset) {
            const auto token = input.substr(offset, token_end - offset);
            const auto first_dot = token.find('.');
            const auto second_dot = first_dot == std::string_view::npos ? std::string_view::npos
                                                                        : token.find('.', first_dot + 1U);
            const bool jwt_like = first_dot != std::string_view::npos && first_dot >= 12U &&
                                  second_dot != std::string_view::npos && second_dot - first_dot > 8U &&
                                  token.size() - second_dot > 8U;
            constexpr std::string_view token_prefixes[] = {"AKIA",  "ASIA", "ghp_",        "gho_",  "ghu_",
                                                           "ghs_",  "ghr_", "github_pat_", "xoxb-", "xoxp-",
                                                           "xoxs-", "sk-",  "sk_"};
            bool provider_token = false;
            for (const auto prefix : token_prefixes) {
                if (token.size() >= prefix.size() && ascii_iequals(token.substr(0U, prefix.size()), prefix)) {
                    provider_token = true;
                    break;
                }
            }
            if (jwt_like || provider_token) {
                output += "[REDACTED]";
                offset = token_end;
                continue;
            }
        }

        output.push_back(input[offset]);
        ++offset;
    }
    return output;
}

[[nodiscard]] std::optional<std::size_t> invalid_utf8_offset(std::string_view text,
                                                             std::stop_token cancellation) {
    for (std::size_t offset = 0U; offset < text.size();) {
        if ((offset & 0xFFFU) == 0U && cancellation.stop_requested())
            throw Cancelled{};
        const auto first = static_cast<unsigned char>(text[offset]);
        if (first <= 0x7FU) {
            ++offset;
            continue;
        }
        std::size_t width = 0U;
        if (first >= 0xC2U && first <= 0xDFU)
            width = 2U;
        else if (first >= 0xE0U && first <= 0xEFU)
            width = 3U;
        else if (first >= 0xF0U && first <= 0xF4U)
            width = 4U;
        else
            return offset;
        if (width > text.size() - offset)
            return offset;
        const auto second = static_cast<unsigned char>(text[offset + 1U]);
        if (second < 0x80U || second > 0xBFU || (first == 0xE0U && second < 0xA0U) ||
            (first == 0xEDU && second > 0x9FU) || (first == 0xF0U && second < 0x90U) ||
            (first == 0xF4U && second > 0x8FU)) {
            return offset;
        }
        for (std::size_t index = 2U; index < width; ++index) {
            const auto byte = static_cast<unsigned char>(text[offset + index]);
            if (byte < 0x80U || byte > 0xBFU)
                return offset + index;
        }
        offset += width;
    }
    return std::nullopt;
}

[[nodiscard]] std::string normalize_path(std::string_view input) {
    std::string path = redact_sensitive(input);
    for (auto& character : path) {
        if (character == '\\')
            character = '/';
    }
    std::string lower = path;
    std::transform(lower.begin(), lower.end(), lower.begin(), ascii_lower);

    const auto replace_home = [&path, &lower](std::string_view marker, std::size_t user_start) {
        const auto position = lower.find(marker);
        if (position == std::string::npos)
            return;
        auto end = path.find('/', user_start);
        if (end == std::string::npos)
            end = path.size();
        const std::string replacement = position == 0U ? "~" : "/~";
        path.replace(position, end - position, replacement);
        lower = path;
        std::transform(lower.begin(), lower.end(), lower.begin(), ascii_lower);
    };
    if (lower.starts_with("/home/")) {
        replace_home("/home/", 6U);
    } else if (lower.starts_with("/users/")) {
        replace_home("/users/", 7U);
    } else {
        const auto users = lower.find("/users/");
        if (users != std::string::npos)
            replace_home("/users/", users + 7U);
    }
    while (path.size() > 1U && path.back() == '/')
        path.pop_back();
    return redact_sensitive(path);
}

[[nodiscard]] std::optional<std::size_t> parse_number(std::string_view text) noexcept {
    if (text.empty())
        return std::nullopt;
    std::size_t value = 0U;
    for (const char character : text) {
        if (character < '0' || character > '9')
            return std::nullopt;
        const auto digit = static_cast<std::size_t>(character - '0');
        if (value > (std::numeric_limits<std::size_t>::max() - digit) / 10U)
            return std::nullopt;
        value = value * 10U + digit;
    }
    return value;
}

[[nodiscard]] ParsedLocation parse_location(std::string_view input) {
    input = trim(input);
    if (input.size() >= 2U &&
        ((input.front() == '(' && input.back() == ')') || (input.front() == '"' && input.back() == '"'))) {
        input.remove_prefix(1U);
        input.remove_suffix(1U);
    }
    ParsedLocation result;
    const auto line_marker = input.rfind(":line ");
    if (line_marker != std::string_view::npos) {
        result.path = normalize_path(input.substr(0U, line_marker));
        result.line = parse_number(trim(input.substr(line_marker + 6U)));
        return result;
    }

    const auto last_colon = input.rfind(':');
    if (last_colon != std::string_view::npos) {
        const auto final_number = parse_number(input.substr(last_colon + 1U));
        if (final_number) {
            const auto prior_colon =
                last_colon == 0U ? std::string_view::npos : input.rfind(':', last_colon - 1U);
            if (prior_colon != std::string_view::npos) {
                const auto possible_line =
                    parse_number(input.substr(prior_colon + 1U, last_colon - prior_colon - 1U));
                if (possible_line) {
                    result.path = normalize_path(input.substr(0U, prior_colon));
                    result.line = possible_line;
                    result.column = final_number;
                    return result;
                }
            }
            result.path = normalize_path(input.substr(0U, last_colon));
            result.line = final_number;
            return result;
        }
    }
    result.path = normalize_path(input);
    return result;
}

[[nodiscard]] std::optional<StackTraceFramePreview> parse_frame(std::string_view raw_line,
                                                                std::size_t frame_index) {
    const auto line = trim(raw_line);
    std::string_view function;
    std::string_view location;

    const auto python_file = line.find("File \"");
    if (python_file != std::string_view::npos) {
        const auto path_start = python_file + 6U;
        const auto path_end = line.find('"', path_start);
        if (path_end == std::string_view::npos)
            return std::nullopt;
        auto line_marker = line.find(", line ", path_end + 1U);
        if (line_marker == std::string_view::npos)
            return std::nullopt;
        const auto number_start = line_marker + 7U;
        const auto number_end = line.find(',', number_start);
        if (number_end == std::string_view::npos)
            return std::nullopt;
        auto parsed_line = parse_number(line.substr(number_start, number_end - number_start));
        const auto in_marker = line.find(", in ", number_end);
        function = in_marker == std::string_view::npos ? "<unknown>" : trim(line.substr(in_marker + 5U));
        auto parsed = parse_location(line.substr(path_start, path_end - path_start));
        parsed.line = parsed_line;
        StackTraceFramePreview frame;
        frame.frame_index = frame_index;
        frame.function = redact_sensitive(function);
        frame.source_path = std::move(parsed.path);
        frame.line_number = parsed.line;
        return frame;
    }

    if (line.starts_with("#")) {
        const auto in_marker = line.find(" in ");
        if (in_marker != std::string_view::npos) {
            const auto at_marker = line.find(" at ", in_marker + 4U);
            function = trim(line.substr(in_marker + 4U, at_marker == std::string_view::npos
                                                            ? line.size() - in_marker - 4U
                                                            : at_marker - in_marker - 4U));
            if (at_marker != std::string_view::npos)
                location = trim(line.substr(at_marker + 4U));
            if (!location.empty()) {
                auto parsed = parse_location(location);
                return StackTraceFramePreview{frame_index, redact_sensitive(function), std::move(parsed.path),
                                              parsed.line, parsed.column};
            }
        }
    }

    std::string_view content = line;
    if (content.starts_with("at ")) {
        content.remove_prefix(3U);
        const auto in_marker = content.find(" in ");
        if (in_marker != std::string_view::npos) {
            function = trim(content.substr(0U, in_marker));
            location = trim(content.substr(in_marker + 4U));
        } else {
            auto close = content.size();
            while (close > 0U && is_ascii_space(content[close - 1U]))
                --close;
            if (close > 0U && content[close - 1U] == ')') {
                const auto open = content.rfind('(', close - 1U);
                if (open != std::string_view::npos) {
                    function = trim(content.substr(0U, open));
                    location = content.substr(open + 1U, close - open - 2U);
                }
            }
            if (location.empty())
                location = content;
        }
    } else {
        return std::nullopt;
    }

    auto parsed = parse_location(location);
    StackTraceFramePreview frame;
    frame.frame_index = frame_index;
    frame.function = redact_sensitive(function.empty() ? "<unknown>" : function);
    frame.source_path = std::move(parsed.path);
    frame.line_number = parsed.line;
    frame.column_number = parsed.column;
    return frame;
}

[[nodiscard]] bool is_exception_type(std::string_view type) {
    if (type.empty() || type.size() > 512U)
        return false;
    for (const char character : type) {
        if (!((character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
              (character >= '0' && character <= '9') || character == '.' || character == '$' ||
              character == '_' || character == '+' || character == '<' || character == '>')) {
            return false;
        }
    }
    std::string lower(type);
    std::transform(lower.begin(), lower.end(), lower.begin(), ascii_lower);
    constexpr std::string_view suffixes[] = {"error",      "exception",         "fault",
                                             "panic",      "assertion",         "stopiteration",
                                             "systemexit", "keyboardinterrupt", "generatorExit"};
    for (auto suffix : suffixes) {
        std::string normalized(suffix);
        std::transform(normalized.begin(), normalized.end(), normalized.begin(), ascii_lower);
        if (lower.ends_with(normalized))
            return true;
    }
    return lower == "panic" || lower == "error";
}

[[nodiscard]] std::optional<std::pair<std::string_view, std::string_view>>
parse_exception(std::string_view raw_line) {
    auto line = trim(raw_line);
    if (line.starts_with("Exception in thread ")) {
        const auto quote = line.find('"');
        const auto end_quote = quote == std::string_view::npos ? quote : line.find('"', quote + 1U);
        if (end_quote != std::string_view::npos)
            line = trim(line.substr(end_quote + 1U));
    }
    if (line.starts_with("Caused by:"))
        line = trim(line.substr(10U));
    else if (line.starts_with("Suppressed:"))
        line = trim(line.substr(11U));
    else if (line.starts_with("--->"))
        line = trim(line.substr(4U));

    const auto separator = line.find(':');
    const auto type = trim(line.substr(0U, separator));
    if (!is_exception_type(type))
        return std::nullopt;
    const auto message =
        separator == std::string_view::npos ? std::string_view{} : trim(line.substr(separator + 1U));
    return std::pair{type, message};
}

[[nodiscard]] std::string collapse_spaces(std::string_view text) {
    std::string result;
    bool pending_space = false;
    for (const char character : text) {
        if (is_ascii_space(character)) {
            pending_space = !result.empty();
        } else {
            if (pending_space)
                result.push_back(' ');
            result.push_back(character);
            pending_space = false;
        }
    }
    return result;
}

[[nodiscard]] std::string bounded_preview(std::string_view text, bool& truncated) {
    auto safe = collapse_spaces(redact_sensitive(text));
    if (safe.size() <= kStackTraceOrganizerMaximumPreviewFieldBytes)
        return safe;
    truncated = true;
    std::size_t end = kStackTraceOrganizerMaximumPreviewFieldBytes;
    while (end > 0U && (static_cast<unsigned char>(safe[end]) & 0xC0U) == 0x80U)
        --end;
    safe.resize(end);
    safe += "…";
    return safe;
}

void add_finding(StackTraceOrganizerReport& report, StackTraceFindingKind kind, std::size_t report_index,
                 std::size_t line_number, std::size_t byte_offset, std::size_t byte_length,
                 std::string explanation) {
    if (report.findings.size() >= kStackTraceOrganizerMaximumFindings) {
        report.findings_truncated = true;
        return;
    }
    report.findings.push_back(
        StackTraceFinding{kind, report_index, line_number, byte_offset, byte_length, std::move(explanation)});
}

void append_component(std::string& output, std::string_view component) {
    output += std::to_string(component.size());
    output.push_back(':');
    output.append(component);
    output.push_back('|');
}

[[nodiscard]] std::string lower_ascii(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), ascii_lower);
    return result;
}

[[nodiscard]] std::string exact_frame_key(const StackTraceFramePreview& frame) {
    std::string key;
    append_component(key, frame.function);
    append_component(key, frame.source_path);
    append_component(key, frame.line_number ? std::to_string(*frame.line_number) : "-");
    append_component(key, frame.column_number ? std::to_string(*frame.column_number) : "-");
    return key;
}

[[nodiscard]] std::string similar_frame_key(const StackTraceFramePreview& frame) {
    std::string key;
    append_component(key, frame.function);
    append_component(key, lower_ascii(frame.source_path));
    return key;
}

[[nodiscard]] ParsedTrace parse_report(std::string_view input, std::size_t report_index,
                                       StackTraceOrganizerReport& output, std::stop_token cancellation) {
    ParsedTrace parsed;
    parsed.preview.report_index = report_index;
    parsed.preview.input_bytes = input.size();
    if (input.empty()) {
        add_finding(output, StackTraceFindingKind::empty_report, report_index, 1U, 0U, 0U,
                    "Crash report is empty.");
        parsed.fingerprint = "empty:" + std::to_string(report_index);
        return parsed;
    }
    if (const auto invalid = invalid_utf8_offset(input, cancellation)) {
        std::size_t line = 1U;
        for (std::size_t index = 0U; index < *invalid; ++index) {
            if (input[index] == '\n')
                ++line;
        }
        add_finding(output, StackTraceFindingKind::invalid_utf8, report_index, line, *invalid, 1U,
                    "Crash report contains invalid UTF-8 and was skipped.");
        parsed.invalid_utf8 = true;
        parsed.fingerprint = "invalid-utf8:" + std::to_string(report_index);
        return parsed;
    }

    std::vector<std::string> exception_fingerprint_messages;
    std::size_t offset = 0U;
    std::size_t line_number = 1U;
    while (offset < input.size()) {
        if ((line_number & 0x3FU) == 0U && cancellation.stop_requested())
            throw Cancelled{};
        const auto newline = input.find('\n', offset);
        const auto end = newline == std::string_view::npos ? input.size() : newline;
        auto content_end = end;
        if (content_end > offset && input[content_end - 1U] == '\r')
            --content_end;
        const auto line = input.substr(offset, content_end - offset);
        if (end - offset > kStackTraceOrganizerMaximumLineBytes) {
            parsed.preview.lines_truncated = true;
            add_finding(output, StackTraceFindingKind::oversized_line, report_index, line_number, offset,
                        end - offset, "Stack-trace line exceeds the configured byte limit and was skipped.");
        } else {
            if (const auto frame = parse_frame(line, parsed.preview.frames.size())) {
                if (parsed.preview.frames.size() < kStackTraceOrganizerMaximumFramesPerReport) {
                    auto safe_frame = *frame;
                    bool field_truncated = false;
                    safe_frame.function = bounded_preview(safe_frame.function, field_truncated);
                    safe_frame.source_path = bounded_preview(safe_frame.source_path, field_truncated);
                    if (field_truncated) {
                        add_finding(output, StackTraceFindingKind::preview_limit, report_index, line_number,
                                    offset, end - offset,
                                    "A frame preview was shortened to its display limit.");
                    }
                    parsed.exact_frame_keys.push_back(exact_frame_key(safe_frame));
                    parsed.similarity_frame_keys.push_back(similar_frame_key(safe_frame));
                    parsed.preview.frames.push_back(std::move(safe_frame));
                } else if (!parsed.preview.frames_truncated) {
                    parsed.preview.frames_truncated = true;
                    add_finding(output, StackTraceFindingKind::frame_limit, report_index, line_number, offset,
                                end - offset, "Frame count exceeds the configured per-report limit.");
                }
            } else if (const auto exception = parse_exception(line)) {
                if (parsed.preview.exception_chain.size() < kStackTraceOrganizerMaximumExceptionsPerReport) {
                    bool truncated = false;
                    StackTraceExceptionPreview item;
                    item.type = bounded_preview(exception->first, truncated);
                    const auto message = collapse_spaces(redact_sensitive(exception->second));
                    item.message_preview = bounded_preview(message, item.message_truncated);
                    if (truncated || item.message_truncated) {
                        add_finding(output, StackTraceFindingKind::preview_limit, report_index, line_number,
                                    offset, end - offset,
                                    "An exception preview was shortened to its display limit.");
                    }
                    parsed.preview.exception_chain.push_back(std::move(item));
                    exception_fingerprint_messages.push_back(message);
                } else if (!parsed.preview.exceptions_truncated) {
                    parsed.preview.exceptions_truncated = true;
                    add_finding(output, StackTraceFindingKind::exception_limit, report_index, line_number,
                                offset, end - offset, "Exception-chain count exceeds the configured limit.");
                }
            }
        }
        if (newline == std::string_view::npos)
            break;
        offset = newline + 1U;
        ++line_number;
    }

    if (parsed.preview.frames.empty() && parsed.preview.exception_chain.empty()) {
        add_finding(output, StackTraceFindingKind::unrecognized_report, report_index, 1U, 0U, input.size(),
                    "No supported exception headers or stack-frame lines were recognized.");
    }

    if (parsed.invalid_utf8)
        return parsed;
    for (std::size_t index = 0U; index < parsed.preview.exception_chain.size(); ++index) {
        append_component(parsed.fingerprint, parsed.preview.exception_chain[index].type);
        append_component(parsed.fingerprint, index < exception_fingerprint_messages.size()
                                                 ? exception_fingerprint_messages[index]
                                                 : std::string_view{});
    }
    for (const auto& frame : parsed.exact_frame_keys)
        append_component(parsed.fingerprint, frame);
    if (parsed.preview.frames.empty() && parsed.preview.exception_chain.empty()) {
        parsed.fingerprint = "unrecognized:";
        append_component(parsed.fingerprint, input);
    }
    if (parsed.preview.frames_truncated || parsed.preview.exceptions_truncated ||
        parsed.preview.lines_truncated) {
        append_component(parsed.fingerprint, input);
    }
    return parsed;
}

} // namespace

OperationResult<StackTraceOrganizerReport>
organize_stack_traces(std::span<const std::string_view> crash_reports,
                      const StackTraceOrganizerOptions& options, std::stop_token cancellation) {
    if (crash_reports.empty())
        return invalid_input("At least one crash report is required.");
    if (crash_reports.size() > kStackTraceOrganizerMaximumReports) {
        return invalid_input("Crash-report count exceeds the configured limit.");
    }
    if (options.minimum_similarity_percent == 0U || options.minimum_similarity_percent > 100U ||
        options.minimum_common_frame_prefix == 0U ||
        options.minimum_common_frame_prefix > kStackTraceOrganizerMaximumFramesPerReport) {
        return invalid_input("Similarity options are outside the supported range.");
    }

    StackTraceOrganizerReport report;
    std::vector<ParsedTrace> parsed;
    std::size_t total_bytes = 0U;
    try {
        for (const auto input : crash_reports) {
            if (input.size() > kStackTraceOrganizerMaximumReportBytes ||
                input.size() > kStackTraceOrganizerMaximumTotalInputBytes - total_bytes) {
                return invalid_input("Crash-report input exceeds the configured byte limit.");
            }
            total_bytes += input.size();
        }
        report.input_bytes = total_bytes;
        parsed.reserve(crash_reports.size());
        report.reports.reserve(crash_reports.size());
        for (std::size_t index = 0U; index < crash_reports.size(); ++index) {
            if (cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled,
                                      "Stack-trace organization was cancelled."};
            }
            auto trace = parse_report(crash_reports[index], index, report, cancellation);
            report.reports.push_back(trace.preview);
            parsed.push_back(std::move(trace));
        }

        std::map<std::string, std::size_t> fingerprint_to_group;
        for (std::size_t index = 0U; index < parsed.size(); ++index) {
            if (parsed[index].invalid_utf8)
                continue;
            const auto found = fingerprint_to_group.find(parsed[index].fingerprint);
            if (found == fingerprint_to_group.end()) {
                const auto group_id = report.identical_failure_groups.size();
                fingerprint_to_group.emplace(parsed[index].fingerprint, group_id);
                StackTraceFailureGroup group;
                group.group_id = group_id;
                group.representative_report_index = index;
                group.report_indices.push_back(index);
                report.identical_failure_groups.push_back(std::move(group));
                report.reports[index].failure_group_id = group_id;
            } else {
                auto& group = report.identical_failure_groups[found->second];
                group.report_indices.push_back(index);
                group.exact_duplicate_count = group.report_indices.size() - 1U;
                report.reports[index].failure_group_id = group.group_id;
            }
        }

        UnionFind clusters(report.identical_failure_groups.size());
        std::size_t link_count = 0U;
        for (std::size_t first = 0U; first < report.identical_failure_groups.size(); ++first) {
            for (std::size_t second = first + 1U; second < report.identical_failure_groups.size(); ++second) {
                if (cancellation.stop_requested()) {
                    return OperationError{OperationErrorCode::cancelled,
                                          "Stack-trace organization was cancelled."};
                }
                const auto& first_trace =
                    parsed[report.identical_failure_groups[first].representative_report_index];
                const auto& second_trace =
                    parsed[report.identical_failure_groups[second].representative_report_index];
                std::size_t common_prefix = 0U;
                const auto prefix_limit = std::min(first_trace.similarity_frame_keys.size(),
                                                   second_trace.similarity_frame_keys.size());
                while (common_prefix < prefix_limit &&
                       first_trace.similarity_frame_keys[common_prefix] ==
                           second_trace.similarity_frame_keys[common_prefix]) {
                    ++common_prefix;
                }
                const auto longest = std::max(first_trace.similarity_frame_keys.size(),
                                              second_trace.similarity_frame_keys.size());
                const auto percent = longest == 0U ? 0U : (common_prefix * 100U) / longest;
                if (common_prefix < options.minimum_common_frame_prefix ||
                    percent < options.minimum_similarity_percent) {
                    continue;
                }
                clusters.unite(first, second);
                if (link_count < kStackTraceOrganizerMaximumSimilarityLinks) {
                    report.similar_trace_links.push_back(
                        StackTraceSimilarityLink{first, second, common_prefix, percent});
                    ++link_count;
                } else {
                    report.similarities_truncated = true;
                }
            }
        }

        std::map<std::size_t, std::size_t> root_to_cluster;
        for (std::size_t group = 0U; group < report.identical_failure_groups.size(); ++group) {
            const auto root = clusters.find(group);
            std::size_t members = 0U;
            for (std::size_t candidate = 0U; candidate < report.identical_failure_groups.size();
                 ++candidate) {
                if (clusters.find(candidate) == root)
                    ++members;
            }
            if (members < 2U)
                continue;
            auto found = root_to_cluster.find(root);
            if (found == root_to_cluster.end()) {
                const auto cluster_id = report.similar_trace_clusters.size();
                root_to_cluster.emplace(root, cluster_id);
                report.similar_trace_clusters.push_back(StackTraceSimilarCluster{cluster_id, {}});
                found = root_to_cluster.find(root);
            }
            report.similar_trace_clusters[found->second].failure_group_ids.push_back(group);
        }

        using LocationKey = std::pair<std::string, std::optional<std::size_t>>;
        struct LocationCount {
            std::size_t occurrences{};
            std::vector<std::size_t> report_indices;
        };
        std::map<LocationKey, LocationCount> locations;
        for (const auto& trace : parsed) {
            if (trace.invalid_utf8)
                continue;
            std::set<LocationKey> locations_in_report;
            for (const auto& frame : trace.preview.frames) {
                if (frame.source_path.empty())
                    continue;
                const LocationKey key{frame.source_path, frame.line_number};
                auto& count = locations[key];
                ++count.occurrences;
                locations_in_report.insert(key);
            }
            for (const auto& key : locations_in_report) {
                auto& count = locations[key];
                count.report_indices.push_back(trace.preview.report_index);
            }
        }
        for (const auto& [key, count] : locations) {
            if (count.report_indices.size() < 2U)
                continue;
            if (report.common_source_locations.size() >= kStackTraceOrganizerMaximumCommonLocations) {
                report.common_locations_truncated = true;
                continue;
            }
            report.common_source_locations.push_back(StackTraceCommonSourceLocation{
                key.first, key.second, count.occurrences, count.report_indices});
        }
        return report;
    } catch (const Cancelled&) {
        return OperationError{OperationErrorCode::cancelled, "Stack-trace organization was cancelled."};
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error,
                              "Stack-trace organization ran out of memory."};
    } catch (...) {
        return OperationError{OperationErrorCode::internal_error, "Stack-trace organization failed safely."};
    }
}

std::string_view to_string(StackTraceFindingKind kind) noexcept {
    switch (kind) {
    case StackTraceFindingKind::empty_report:
        return "empty_report";
    case StackTraceFindingKind::invalid_utf8:
        return "invalid_utf8";
    case StackTraceFindingKind::oversized_line:
        return "oversized_line";
    case StackTraceFindingKind::frame_limit:
        return "frame_limit";
    case StackTraceFindingKind::exception_limit:
        return "exception_limit";
    case StackTraceFindingKind::preview_limit:
        return "preview_limit";
    case StackTraceFindingKind::unrecognized_report:
        return "unrecognized_report";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
