// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/broken_link_checker.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

using Clock = std::chrono::steady_clock;

struct ExtractedLink {
    std::string target;
    std::size_t line{};
};

struct Document {
    std::filesystem::path path;
    std::string text;
    BrokenLinkSourceKind kind{BrokenLinkSourceKind::markdown};
};

struct RemoteReference {
    std::string url;
    std::vector<std::size_t> finding_indexes;
};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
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

[[nodiscard]] bool is_ascii_alpha(char value) noexcept {
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
}

[[nodiscard]] bool is_ascii_alphanumeric(char value) noexcept {
    return is_ascii_alpha(value) || (value >= '0' && value <= '9');
}

[[nodiscard]] bool is_markdown_extension(const std::filesystem::path& path) {
    const auto extension = lowercase_ascii(path.extension().string());
    return extension == ".md" || extension == ".markdown" || extension == ".mdown" || extension == ".mdx";
}

[[nodiscard]] bool is_html_extension(const std::filesystem::path& path) {
    const auto extension = lowercase_ascii(path.extension().string());
    return extension == ".html" || extension == ".htm" || extension == ".xhtml";
}

[[nodiscard]] std::optional<BrokenLinkSourceKind> document_kind(const std::filesystem::path& path) {
    if (is_markdown_extension(path)) {
        return BrokenLinkSourceKind::markdown;
    }
    if (is_html_extension(path)) {
        return BrokenLinkSourceKind::html;
    }
    return std::nullopt;
}

[[nodiscard]] std::string path_key(const std::filesystem::path& path) {
    auto key = path.generic_string();
#ifdef _WIN32
    key = lowercase_ascii(key);
#endif
    return key;
}

void add_limitation(BrokenLinkCheckerReport& report, std::string message) {
    if (std::find(report.limitations.begin(), report.limitations.end(), message) ==
        report.limitations.end()) {
        report.limitations.push_back(std::move(message));
    }
}

[[nodiscard]] bool append_finding(BrokenLinkCheckerReport& report, BrokenLinkFinding finding,
                                  std::size_t maximum_findings) {
    if (report.findings.size() >= maximum_findings) {
        report.findings_truncated = true;
        return false;
    }
    report.findings.push_back(std::move(finding));
    return true;
}

[[nodiscard]] bool has_scheme(std::string_view target, std::size_t& colon_index) noexcept {
    const auto colon = target.find(':');
    const auto delimiter = target.find_first_of("/?#");
    if (colon == std::string_view::npos || (delimiter != std::string_view::npos && colon > delimiter) ||
        colon == 0U) {
        return false;
    }
    if (!is_ascii_alpha(target.front())) {
        return false;
    }
    for (std::size_t index = 1U; index < colon; ++index) {
        const auto value = target[index];
        if (!is_ascii_alphanumeric(value) && value != '+' && value != '-' && value != '.') {
            return false;
        }
    }
    colon_index = colon;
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

[[nodiscard]] std::optional<std::string> decode_local_path(std::string_view encoded) {
    std::string decoded;
    decoded.reserve(encoded.size());
    for (std::size_t index = 0U; index < encoded.size(); ++index) {
        if (encoded[index] != '%') {
            const auto byte = static_cast<unsigned char>(encoded[index]);
            if (byte == 0U || byte < 0x20U || byte == 0x7fU || byte == '\\') {
                return std::nullopt;
            }
            decoded.push_back(encoded[index]);
            continue;
        }
        if (index + 2U >= encoded.size()) {
            return std::nullopt;
        }
        const auto high = hex_value(encoded[index + 1U]);
        const auto low = hex_value(encoded[index + 2U]);
        if (high < 0 || low < 0) {
            return std::nullopt;
        }
        const auto byte = static_cast<unsigned char>((high << 4) | low);
        if (byte == 0U || byte < 0x20U || byte == 0x7fU || byte == '\\') {
            return std::nullopt;
        }
        decoded.push_back(static_cast<char>(byte));
        index += 2U;
    }
    return decoded;
}

void append_utf8(std::string& output, std::uint32_t codepoint) {
    if (codepoint <= 0x7fU) {
        output.push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7ffU) {
        output.push_back(static_cast<char>(0xc0U | (codepoint >> 6U)));
        output.push_back(static_cast<char>(0x80U | (codepoint & 0x3fU)));
    } else if (codepoint <= 0xffffU && (codepoint < 0xd800U || codepoint > 0xdfffU)) {
        output.push_back(static_cast<char>(0xe0U | (codepoint >> 12U)));
        output.push_back(static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3fU)));
        output.push_back(static_cast<char>(0x80U | (codepoint & 0x3fU)));
    } else if (codepoint <= 0x10ffffU) {
        output.push_back(static_cast<char>(0xf0U | (codepoint >> 18U)));
        output.push_back(static_cast<char>(0x80U | ((codepoint >> 12U) & 0x3fU)));
        output.push_back(static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3fU)));
        output.push_back(static_cast<char>(0x80U | (codepoint & 0x3fU)));
    }
}

[[nodiscard]] std::optional<std::uint32_t> parse_entity_number(std::string_view entity) {
    if (entity.empty() || entity.front() != '#') {
        return std::nullopt;
    }
    entity.remove_prefix(1U);
    int base = 10;
    if (!entity.empty() && (entity.front() == 'x' || entity.front() == 'X')) {
        base = 16;
        entity.remove_prefix(1U);
    }
    if (entity.empty()) {
        return std::nullopt;
    }
    std::uint32_t result = 0U;
    for (const auto value : entity) {
        const auto digit = base == 16 ? hex_value(value) : (value >= '0' && value <= '9' ? value - '0' : -1);
        if (digit < 0 || digit >= base ||
            result > (0x10ffffU - static_cast<std::uint32_t>(digit)) / static_cast<std::uint32_t>(base)) {
            return std::nullopt;
        }
        result = result * static_cast<std::uint32_t>(base) + static_cast<std::uint32_t>(digit);
    }
    if (result == 0U || result > 0x10ffffU || (result >= 0xd800U && result <= 0xdfffU)) {
        return std::nullopt;
    }
    return result;
}

[[nodiscard]] std::string decode_html_entities(std::string_view value) {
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
        const auto entity = value.substr(index + 1U, semicolon - index - 1U);
        if (entity == "amp") {
            result.push_back('&');
        } else if (entity == "quot") {
            result.push_back('"');
        } else if (entity == "apos" || entity == "#39") {
            result.push_back('\'');
        } else if (entity == "lt") {
            result.push_back('<');
        } else if (entity == "gt") {
            result.push_back('>');
        } else if (const auto number = parse_entity_number(entity); number.has_value()) {
            append_utf8(result, *number);
        } else {
            result.append(value.substr(index, semicolon - index + 1U));
        }
        index = semicolon + 1U;
    }
    return result;
}

void append_target(std::vector<ExtractedLink>& links, std::string_view target, std::size_t line,
                   std::size_t maximum_links, bool& links_truncated) {
    target = trim_ascii(target);
    if (target.empty()) {
        return;
    }
    if (target.size() >= 2U && target.front() == '<' && target.back() == '>') {
        target.remove_prefix(1U);
        target.remove_suffix(1U);
    }
    auto decoded = decode_html_entities(target);
    if (!trim_ascii(decoded).empty()) {
        if (links.size() >= maximum_links) {
            links_truncated = true;
            return;
        }
        links.push_back({std::string(trim_ascii(decoded)), line});
    }
}

[[nodiscard]] std::size_t count_line(std::string_view text, std::size_t until) noexcept {
    const auto end = std::min(until, text.size());
    return static_cast<std::size_t>(
               std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(end), '\n')) +
           1U;
}

[[nodiscard]] std::optional<std::pair<char, std::size_t>> fenced_marker(std::string_view line) noexcept {
    std::size_t position = 0U;
    while (position < line.size() && line[position] == ' ' && position < 4U) {
        ++position;
    }
    if (position > 3U || position >= line.size() || (line[position] != '`' && line[position] != '~')) {
        return std::nullopt;
    }
    const char marker = line[position];
    const auto first = position;
    while (position < line.size() && line[position] == marker) {
        ++position;
    }
    const auto length = position - first;
    if (length < 3U) {
        return std::nullopt;
    }
    return std::pair<char, std::size_t>{marker, length};
}

[[nodiscard]] bool is_indented_code_line(std::string_view line) noexcept {
    if (!line.empty() && line.front() == '\t') {
        return true;
    }
    std::size_t spaces = 0U;
    while (spaces < line.size() && line[spaces] == ' ' && spaces < 4U) {
        ++spaces;
    }
    return spaces == 4U;
}

[[nodiscard]] std::optional<std::string_view> markdown_destination(std::string_view value) noexcept {
    value = trim_ascii(value);
    if (value.empty()) {
        return std::nullopt;
    }
    if (value.front() == '<') {
        const auto close = value.find('>');
        if (close == std::string_view::npos) {
            return std::nullopt;
        }
        return value.substr(1U, close - 1U);
    }
    std::size_t end = 0U;
    std::size_t nested_parentheses = 0U;
    bool escaped = false;
    for (; end < value.size(); ++end) {
        const char character = value[end];
        if (escaped) {
            escaped = false;
            continue;
        }
        if (character == '\\') {
            escaped = true;
            continue;
        }
        if (character == '(') {
            ++nested_parentheses;
        } else if (character == ')') {
            if (nested_parentheses == 0U) {
                break;
            }
            --nested_parentheses;
        } else if ((character == ' ' || character == '\t') && nested_parentheses == 0U) {
            break;
        }
    }
    if (end == 0U) {
        return std::nullopt;
    }
    return value.substr(0U, end);
}

void extract_markdown_line(std::string_view line, std::size_t line_number, std::vector<ExtractedLink>& links,
                           std::size_t maximum_links, bool& links_truncated) {
    const auto trimmed = trim_ascii(line);
    if (!trimmed.empty() && trimmed.front() == '[') {
        const auto close = trimmed.find(']');
        if (close != std::string_view::npos && close + 1U < trimmed.size() && trimmed[close + 1U] == ':') {
            if (const auto destination = markdown_destination(trimmed.substr(close + 2U));
                destination.has_value()) {
                append_target(links, *destination, line_number, maximum_links, links_truncated);
            }
        }
    }

    std::size_t code_ticks = 0U;
    bool escaped = false;
    for (std::size_t index = 0U; index < line.size() && !links_truncated; ++index) {
        const char character = line[index];
        if (character == '`' && !escaped) {
            std::size_t run = 1U;
            while (index + run < line.size() && line[index + run] == '`') {
                ++run;
            }
            code_ticks = code_ticks == 0U ? run : 0U;
            index += run - 1U;
            escaped = false;
            continue;
        }
        if (code_ticks != 0U) {
            escaped = character == '\\' && !escaped;
            continue;
        }
        if (character == '\\' && !escaped) {
            escaped = true;
            continue;
        }
        if (character == '<' && !escaped) {
            const auto close = line.find('>', index + 1U);
            if (close != std::string_view::npos) {
                const auto candidate = line.substr(index + 1U, close - index - 1U);
                if (candidate.starts_with("http://") || candidate.starts_with("https://")) {
                    append_target(links, candidate, line_number, maximum_links, links_truncated);
                    index = close;
                    escaped = false;
                    continue;
                }
            }
        }
        if (character == ']' && !escaped && index + 1U < line.size() && line[index + 1U] == '(') {
            const auto destination = markdown_destination(line.substr(index + 2U));
            if (destination.has_value()) {
                append_target(links, *destination, line_number, maximum_links, links_truncated);
                const auto next = line.find(')', index + 2U);
                if (next != std::string_view::npos) {
                    index = next;
                }
            }
        }
        escaped = character == '\\' && !escaped;
    }
}

[[nodiscard]] bool is_link_attribute(std::string_view name) noexcept {
    return name == "href" || name == "src" || name == "action" || name == "formaction" || name == "poster" ||
           name == "cite" || name == "longdesc" || name == "data" || name == "background" || name == "srcset";
}

[[nodiscard]] std::size_t find_ascii_case_insensitive(std::string_view text, std::string_view needle,
                                                      std::size_t start) noexcept {
    if (needle.empty() || start > text.size() || needle.size() > text.size() - start) {
        return std::string_view::npos;
    }
    for (std::size_t candidate = start; candidate <= text.size() - needle.size(); ++candidate) {
        bool matches = true;
        for (std::size_t index = 0U; index < needle.size(); ++index) {
            if (lower_ascii(text[candidate + index]) != lower_ascii(needle[index])) {
                matches = false;
                break;
            }
        }
        if (matches) {
            return candidate;
        }
    }
    return std::string_view::npos;
}

void append_srcset(std::vector<ExtractedLink>& links, std::string_view value, std::size_t line,
                   std::size_t maximum_links, bool& links_truncated) {
    std::size_t position = 0U;
    while (position < value.size() && !links_truncated) {
        while (position < value.size() &&
               (value[position] == ' ' || value[position] == '\t' || value[position] == '\r' ||
                value[position] == '\n' || value[position] == ',')) {
            ++position;
        }
        if (position >= value.size()) {
            break;
        }
        const auto start = position;
        const bool data_url = lowercase_ascii(value.substr(position, 5U)) == "data:";
        while (position < value.size() && value[position] != ' ' && value[position] != '\t' &&
               value[position] != '\r' && value[position] != '\n' && (data_url || value[position] != ',')) {
            ++position;
        }
        auto url = trim_ascii(value.substr(start, position - start));
        while (!url.empty() && url.back() == ',') {
            url.remove_suffix(1U);
        }
        append_target(links, url, line, maximum_links, links_truncated);
        while (position < value.size() && value[position] != ',') {
            ++position;
        }
        if (position < value.size()) {
            ++position;
        }
    }
}

void extract_html_links(std::string_view text, std::vector<ExtractedLink>& links, std::size_t maximum_links,
                        std::stop_token cancellation, bool& links_truncated, bool& was_cancelled) {
    std::size_t position = 0U;
    while (position < text.size() && !was_cancelled && !links_truncated) {
        if ((position & 0x3fffU) == 0U && cancellation.stop_requested()) {
            was_cancelled = true;
            return;
        }
        const auto open = text.find('<', position);
        if (open == std::string_view::npos) {
            return;
        }
        if (text.substr(open).starts_with("<!--")) {
            const auto close_comment = text.find("-->", open + 4U);
            position = close_comment == std::string_view::npos ? text.size() : close_comment + 3U;
            continue;
        }
        std::size_t cursor = open + 1U;
        if (cursor < text.size() && (text[cursor] == '/' || text[cursor] == '!' || text[cursor] == '?')) {
            ++cursor;
        }
        if (cursor >= text.size() || !is_ascii_alpha(text[cursor])) {
            position = open + 1U;
            continue;
        }
        const bool closing_tag = text[open + 1U] == '/';
        const auto tag_name_start = cursor;
        while (cursor < text.size() &&
               (is_ascii_alphanumeric(text[cursor]) || text[cursor] == '-' || text[cursor] == ':')) {
            ++cursor;
        }
        const auto tag_name = lowercase_ascii(text.substr(tag_name_start, cursor - tag_name_start));
        while (cursor < text.size() && !links_truncated) {
            while (cursor < text.size() &&
                   (text[cursor] == ' ' || text[cursor] == '\t' || text[cursor] == '\r' ||
                    text[cursor] == '\n' || text[cursor] == '/')) {
                ++cursor;
            }
            if (cursor >= text.size() || text[cursor] == '>') {
                position = std::min(text.size(), cursor + 1U);
                break;
            }
            const auto name_start = cursor;
            while (cursor < text.size() && (is_ascii_alphanumeric(text[cursor]) || text[cursor] == '-' ||
                                            text[cursor] == '_' || text[cursor] == ':')) {
                ++cursor;
            }
            if (cursor == name_start) {
                ++cursor;
                continue;
            }
            const auto attribute_name = lowercase_ascii(text.substr(name_start, cursor - name_start));
            while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == '\t' ||
                                            text[cursor] == '\r' || text[cursor] == '\n')) {
                ++cursor;
            }
            if (cursor >= text.size() || text[cursor] != '=') {
                continue;
            }
            ++cursor;
            while (cursor < text.size() && (text[cursor] == ' ' || text[cursor] == '\t' ||
                                            text[cursor] == '\r' || text[cursor] == '\n')) {
                ++cursor;
            }
            if (cursor >= text.size()) {
                position = text.size();
                break;
            }
            const char quote = text[cursor] == '\'' || text[cursor] == '"' ? text[cursor++] : '\0';
            const auto value_start = cursor;
            if (quote != '\0') {
                while (cursor < text.size() && text[cursor] != quote) {
                    ++cursor;
                }
            } else {
                while (cursor < text.size() && text[cursor] != '>' && text[cursor] != ' ' &&
                       text[cursor] != '\t' && text[cursor] != '\r' && text[cursor] != '\n') {
                    ++cursor;
                }
            }
            const auto value = text.substr(value_start, cursor - value_start);
            if (quote != '\0' && cursor < text.size()) {
                ++cursor;
            }
            if (is_link_attribute(attribute_name)) {
                const auto line = count_line(text, value_start);
                if (attribute_name == "srcset") {
                    append_srcset(links, value, line, maximum_links, links_truncated);
                } else {
                    append_target(links, value, line, maximum_links, links_truncated);
                }
            }
        }
        if (cursor >= text.size() && position <= open) {
            position = text.size();
        }
        if (!closing_tag && (tag_name == "script" || tag_name == "style") && position < text.size()) {
            const auto closing_tag_marker = "</" + tag_name;
            const auto raw_text_end = find_ascii_case_insensitive(text, closing_tag_marker, position);
            position = raw_text_end == std::string_view::npos ? text.size() : raw_text_end;
        }
    }
}

[[nodiscard]] std::string mask_markdown_code(std::string_view text) {
    std::string masked(text);
    std::size_t position = 0U;
    char fence_character = '\0';
    std::size_t fence_length = 0U;
    while (position <= text.size()) {
        const auto line_end = text.find('\n', position);
        const auto end = line_end == std::string_view::npos ? text.size() : line_end;
        const auto line = text.substr(position, end - position);
        const auto marker = fenced_marker(line);
        bool is_fence_line = false;
        if (marker.has_value()) {
            const auto [character, run_length] = *marker;
            if (fence_character == '\0') {
                fence_character = character;
                fence_length = run_length;
                is_fence_line = true;
            } else if (character == fence_character && run_length >= fence_length) {
                fence_character = '\0';
                fence_length = 0U;
                is_fence_line = true;
            }
        }
        if (is_fence_line || fence_character != '\0' || is_indented_code_line(line)) {
            for (std::size_t index = position; index < end; ++index) {
                if (masked[index] != '\r') {
                    masked[index] = ' ';
                }
            }
        } else {
            std::size_t index = position;
            while (index < end) {
                if (text[index] != '`') {
                    ++index;
                    continue;
                }
                std::size_t run = 1U;
                while (index + run < end && text[index + run] == '`') {
                    ++run;
                }
                auto close = index + run;
                bool matched = false;
                while (close < end) {
                    close = text.find('`', close);
                    if (close == std::string_view::npos || close >= end) {
                        break;
                    }
                    std::size_t close_run = 1U;
                    while (close + close_run < end && text[close + close_run] == '`') {
                        ++close_run;
                    }
                    if (close_run == run) {
                        const auto mask_end = close + close_run;
                        std::fill(masked.begin() + static_cast<std::ptrdiff_t>(index),
                                  masked.begin() + static_cast<std::ptrdiff_t>(mask_end), ' ');
                        index = mask_end;
                        matched = true;
                        break;
                    }
                    close += close_run;
                }
                if (!matched) {
                    ++index;
                }
            }
        }
        if (line_end == std::string_view::npos) {
            break;
        }
        position = line_end + 1U;
    }
    return masked;
}

[[nodiscard]] std::vector<ExtractedLink> extract_links(std::string_view text, BrokenLinkSourceKind kind,
                                                       std::size_t maximum_links,
                                                       std::stop_token cancellation, bool& links_truncated,
                                                       bool& was_cancelled) {
    std::vector<ExtractedLink> links;
    if (kind == BrokenLinkSourceKind::markdown) {
        std::size_t position = 0U;
        std::size_t line_number = 1U;
        char fence_character = '\0';
        std::size_t fence_length = 0U;
        while (position <= text.size() && !links_truncated) {
            if (cancellation.stop_requested()) {
                was_cancelled = true;
                return links;
            }
            const auto line_end = text.find('\n', position);
            const auto end = line_end == std::string_view::npos ? text.size() : line_end;
            const auto line = text.substr(position, end - position);
            const auto marker = fenced_marker(line);
            if (marker.has_value()) {
                const auto [character, run_length] = *marker;
                if (fence_character == '\0') {
                    fence_character = character;
                    fence_length = run_length;
                } else if (character == fence_character && run_length >= fence_length) {
                    fence_character = '\0';
                    fence_length = 0U;
                }
            } else if (fence_character == '\0' && !is_indented_code_line(line)) {
                extract_markdown_line(line, line_number, links, maximum_links, links_truncated);
            }
            if (line_end == std::string_view::npos) {
                break;
            }
            position = line_end + 1U;
            ++line_number;
        }
    }
    if (kind == BrokenLinkSourceKind::markdown) {
        const auto masked = mask_markdown_code(text);
        extract_html_links(masked, links, maximum_links, cancellation, links_truncated, was_cancelled);
    } else {
        extract_html_links(text, links, maximum_links, cancellation, links_truncated, was_cancelled);
    }
    return links;
}

[[nodiscard]] bool append_document(BrokenLinkCheckerReport& report, std::vector<Document>& documents,
                                   std::set<std::string>& seen_paths, const std::filesystem::path& path,
                                   const BrokenLinkCheckerOptions& options, std::size_t& total_bytes,
                                   std::stop_token cancellation, Clock::time_point deadline) {
    if (Clock::now() >= deadline) {
        add_limitation(report, "The configured scan time limit was reached while reading local files.");
        report.files_truncated = true;
        return false;
    }
    const auto kind = document_kind(path);
    if (!kind.has_value()) {
        return true;
    }
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        add_limitation(report, "A selected document was skipped because it is inaccessible or is a symlink.");
        return true;
    }
    const auto absolute_path = std::filesystem::absolute(path, error).lexically_normal();
    if (error) {
        add_limitation(report, "A document path could not be normalized and was skipped.");
        return true;
    }
    const auto key = path_key(absolute_path);
    if (!seen_paths.insert(key).second) {
        return true;
    }
    if (report.files_scanned >= options.maximum_files) {
        report.files_truncated = true;
        add_limitation(report, "The configured document count limit was reached.");
        return false;
    }
    const auto file_size = std::filesystem::file_size(absolute_path, error);
    if (error) {
        add_limitation(report, "A document size could not be read; that file was skipped.");
        return true;
    }
    if (file_size > options.maximum_file_bytes ||
        file_size > options.maximum_total_file_bytes - total_bytes) {
        report.files_truncated = true;
        add_limitation(
            report, "A document exceeded the configured per-file or total input byte limit and was skipped.");
        return true;
    }
    std::ifstream stream(absolute_path, std::ios::binary);
    if (!stream) {
        add_limitation(report, "A document could not be opened and was skipped.");
        return true;
    }
    std::string contents;
    contents.resize(static_cast<std::size_t>(file_size));
    if (!contents.empty()) {
        stream.read(contents.data(), static_cast<std::streamsize>(contents.size()));
        if (!stream || static_cast<std::size_t>(stream.gcount()) != contents.size()) {
            add_limitation(report, "A document could not be read completely and was skipped.");
            return true;
        }
    }
    if (cancellation.stop_requested()) {
        return false;
    }
    total_bytes += contents.size();
    documents.push_back({absolute_path, std::move(contents), *kind});
    ++report.files_scanned;
    return true;
}

[[nodiscard]] bool collect_documents(const BrokenLinkCheckerInput& input,
                                     const BrokenLinkCheckerOptions& options, BrokenLinkCheckerReport& report,
                                     std::vector<Document>& documents, std::stop_token cancellation,
                                     Clock::time_point deadline) {
    std::set<std::string> seen_paths;
    std::size_t total_bytes = 0U;
    std::size_t directory_entries = 0U;
    bool skipped_symlink = false;
    for (const auto& selected : input.selected_paths) {
        if (cancellation.stop_requested()) {
            return false;
        }
        if (Clock::now() >= deadline) {
            report.files_truncated = true;
            add_limitation(report,
                           "The configured scan time limit was reached while traversing local files.");
            return true;
        }
        std::error_code error;
        const auto absolute_path = std::filesystem::absolute(selected, error).lexically_normal();
        if (error) {
            add_limitation(report, "A selected path could not be normalized and was skipped.");
            continue;
        }
        const auto status = std::filesystem::symlink_status(absolute_path, error);
        if (error || status.type() == std::filesystem::file_type::not_found) {
            add_limitation(report, "A selected path does not exist or could not be inspected.");
            continue;
        }
        if (std::filesystem::is_symlink(status)) {
            skipped_symlink = true;
            continue;
        }
        if (std::filesystem::is_regular_file(status)) {
            if (!append_document(report, documents, seen_paths, absolute_path, options, total_bytes,
                                 cancellation, deadline)) {
                return !cancellation.stop_requested();
            }
            continue;
        }
        if (!std::filesystem::is_directory(status)) {
            add_limitation(report, "A selected path is neither a regular document nor a directory.");
            continue;
        }
        std::filesystem::recursive_directory_iterator iterator(
            absolute_path, std::filesystem::directory_options::none, error);
        const std::filesystem::recursive_directory_iterator end;
        if (error) {
            add_limitation(report, "A selected project directory could not be traversed.");
            continue;
        }
        while (iterator != end) {
            if (cancellation.stop_requested()) {
                return false;
            }
            if (Clock::now() >= deadline) {
                report.files_truncated = true;
                add_limitation(report,
                               "The configured scan time limit was reached while traversing a project.");
                return true;
            }
            if (++directory_entries > options.maximum_directory_entries) {
                report.files_truncated = true;
                add_limitation(report, "The configured directory entry limit was reached.");
                return true;
            }
            const auto depth = static_cast<std::size_t>(iterator.depth());
            std::error_code entry_error;
            const auto entry_status = iterator->symlink_status(entry_error);
            if (entry_error) {
                add_limitation(report, "An inaccessible directory entry was skipped.");
                iterator.increment(error);
                if (error) {
                    add_limitation(report, "Project traversal stopped after a filesystem error.");
                    break;
                }
                continue;
            }
            if (std::filesystem::is_symlink(entry_status)) {
                skipped_symlink = true;
                iterator.disable_recursion_pending();
            } else if (std::filesystem::is_directory(entry_status)) {
                if (depth >= options.maximum_depth) {
                    iterator.disable_recursion_pending();
                    report.files_truncated = true;
                    add_limitation(report, "The configured project traversal depth limit was reached.");
                }
            } else if (std::filesystem::is_regular_file(entry_status)) {
                if (!append_document(report, documents, seen_paths, iterator->path(), options, total_bytes,
                                     cancellation, deadline)) {
                    return !cancellation.stop_requested();
                }
            }
            iterator.increment(error);
            if (error) {
                add_limitation(report, "Project traversal stopped after a filesystem error.");
                break;
            }
        }
    }
    if (skipped_symlink) {
        add_limitation(report, "Symlinked project entries were skipped and were not traversed.");
    }
    return true;
}

[[nodiscard]] BrokenLinkFinding make_source_finding(const Document& document, const ExtractedLink& link) {
    BrokenLinkFinding finding;
    finding.source_kind = document.kind;
    finding.source_path = document.path.generic_string();
    finding.line = link.line;
    finding.target = link.target;
    return finding;
}

[[nodiscard]] std::optional<std::string> relative_local_path(std::string_view target) {
    target = trim_ascii(target);
    const auto suffix = target.find_first_of("?#");
    auto path = target.substr(0U, suffix);
    if (path.empty()) {
        return std::string{};
    }
    const auto decoded = decode_local_path(path);
    if (!decoded.has_value()) {
        return std::nullopt;
    }
    return decoded;
}

[[nodiscard]] BrokenLinkStatus classify_http_status(int status, bool was_redirected) noexcept {
    if (status == 401 || status == 403 || status == 407) {
        return BrokenLinkStatus::authentication_required;
    }
    if (status == 408) {
        return BrokenLinkStatus::timeout;
    }
    if (status == 429 || status >= 500) {
        return BrokenLinkStatus::temporary_error;
    }
    if (status >= 400) {
        return BrokenLinkStatus::dead;
    }
    if (was_redirected || (status >= 300 && status < 400 && status != 304)) {
        return BrokenLinkStatus::redirected;
    }
    return ((status >= 200 && status < 300) || status == 304) ? BrokenLinkStatus::valid
                                                              : BrokenLinkStatus::network_failure;
}

[[nodiscard]] BrokenLinkStatus classify_network_failure(const RedirectChainReport& report) noexcept {
    switch (report.network_failure) {
    case RedirectChainNetworkFailure::dns_resolution:
        return BrokenLinkStatus::dns_failure;
    case RedirectChainNetworkFailure::timeout:
        return BrokenLinkStatus::timeout;
    case RedirectChainNetworkFailure::tls:
    case RedirectChainNetworkFailure::response_limit:
    case RedirectChainNetworkFailure::transport:
        return BrokenLinkStatus::network_failure;
    case RedirectChainNetworkFailure::connection:
        return BrokenLinkStatus::temporary_error;
    case RedirectChainNetworkFailure::none:
        break;
    }
    const auto explanation = lowercase_ascii(report.explanation);
    if (explanation.find("timeout") != std::string::npos ||
        explanation.find("time limit") != std::string::npos) {
        return BrokenLinkStatus::timeout;
    }
    if (explanation.find("dns") != std::string::npos ||
        explanation.find("resolve host") != std::string::npos) {
        return BrokenLinkStatus::dns_failure;
    }
    return BrokenLinkStatus::network_failure;
}

[[nodiscard]] BrokenLinkStatus classify_chain(const RedirectChainReport& report) noexcept {
    switch (report.stop_reason) {
    case RedirectChainStopReason::blocked_address:
        return BrokenLinkStatus::blocked_address;
    case RedirectChainStopReason::network_error:
        return classify_network_failure(report);
    case RedirectChainStopReason::invalid_redirect:
        return BrokenLinkStatus::malformed_url;
    case RedirectChainStopReason::redirect_loop:
    case RedirectChainStopReason::redirect_limit:
        return BrokenLinkStatus::redirected;
    case RedirectChainStopReason::completed:
        if (report.hops.empty()) {
            return BrokenLinkStatus::network_failure;
        }
        return classify_http_status(report.hops.back().status_code, report.redirect_count > 0U);
    }
    return BrokenLinkStatus::network_failure;
}

[[nodiscard]] std::string chain_explanation(const RedirectChainReport& report, BrokenLinkStatus status) {
    if (!report.explanation.empty()) {
        return report.explanation;
    }
    switch (status) {
    case BrokenLinkStatus::valid:
        return "The URL returned a successful response.";
    case BrokenLinkStatus::redirected:
        return "The URL redirected to another destination.";
    case BrokenLinkStatus::dead:
        return "The server returned an HTTP client error.";
    case BrokenLinkStatus::timeout:
        return "The HTTP request timed out.";
    case BrokenLinkStatus::authentication_required:
        return "The destination requires authentication or denied access.";
    case BrokenLinkStatus::dns_failure:
        return "The hostname could not be resolved by DNS.";
    case BrokenLinkStatus::temporary_error:
        return "The server returned a temporary error response.";
    case BrokenLinkStatus::blocked_address:
        return "The destination was blocked because it resolved to a non-public address.";
    default:
        return "The destination could not be checked safely.";
    }
}

[[nodiscard]] bool validate_options(const BrokenLinkCheckerInput& input,
                                    const BrokenLinkCheckerOptions& options, OperationError& error) {
    if (input.selected_paths.size() > options.maximum_selected_paths ||
        input.selected_paths.size() > kBrokenLinkCheckerMaximumSelectedPaths) {
        error = invalid_input("The selected path list exceeds the configured bound.");
        return false;
    }
    if (options.maximum_selected_paths == 0U ||
        options.maximum_selected_paths > kBrokenLinkCheckerMaximumSelectedPaths ||
        options.maximum_files == 0U || options.maximum_files > kBrokenLinkCheckerMaximumFiles ||
        options.maximum_directory_entries == 0U ||
        options.maximum_directory_entries > kBrokenLinkCheckerMaximumDirectoryEntries ||
        options.maximum_depth == 0U || options.maximum_depth > kBrokenLinkCheckerMaximumDepth ||
        options.maximum_file_bytes == 0U || options.maximum_file_bytes > kBrokenLinkCheckerMaximumFileBytes ||
        options.maximum_total_file_bytes == 0U ||
        options.maximum_total_file_bytes > kBrokenLinkCheckerMaximumTotalFileBytes ||
        options.maximum_links == 0U || options.maximum_links > kBrokenLinkCheckerMaximumLinks ||
        options.maximum_remote_urls == 0U ||
        options.maximum_remote_urls > kBrokenLinkCheckerMaximumRemoteUrls || options.maximum_findings == 0U ||
        options.maximum_findings > kBrokenLinkCheckerMaximumFindings ||
        options.maximum_redirects > kRedirectChainAuditorMaximumRedirects ||
        options.maximum_duration <= std::chrono::milliseconds::zero() ||
        options.maximum_duration > kBrokenLinkCheckerMaximumDuration) {
        error = invalid_input("Broken link checker limits exceed the documented safe bounds.");
        return false;
    }
    if (input.supplied_urls.size() > options.maximum_links) {
        error = invalid_input("Supplied URLs exceed the configured link limit.");
        return false;
    }
    std::size_t supplied_url_bytes = 0U;
    for (const auto& url : input.supplied_urls) {
        if (url.size() > kRedirectChainAuditorMaximumUrlBytes ||
            url.size() > kBrokenLinkCheckerMaximumSuppliedUrlBytes - supplied_url_bytes) {
            error = invalid_input("Supplied URLs exceed the per-URL or total input byte limit.");
            return false;
        }
        supplied_url_bytes += url.size();
    }
    return true;
}

[[nodiscard]] OperationResult<BrokenLinkCheckerReport> check_impl(const BrokenLinkCheckerInput& input,
                                                                  const RedirectHopFetcher* fetcher,
                                                                  bool use_production_auditor,
                                                                  const BrokenLinkCheckerOptions& options,
                                                                  std::stop_token cancellation) {
    OperationError validation_error{OperationErrorCode::invalid_input, {}};
    if (!validate_options(input, options, validation_error)) {
        return validation_error;
    }
    if (!use_production_auditor && (fetcher == nullptr || !*fetcher)) {
        return invalid_input("A one-hop HTTP fetcher is required for the deterministic seam.");
    }
    const auto deadline = Clock::now() + options.maximum_duration;
    BrokenLinkCheckerReport report;
    std::vector<Document> documents;
    if (!collect_documents(input, options, report, documents, cancellation, deadline)) {
        return OperationError{OperationErrorCode::cancelled, "The broken link scan was cancelled."};
    }

    std::map<std::string, std::vector<std::size_t>, std::less<>> remote_references;
    auto process_target = [&](BrokenLinkFinding finding, const std::filesystem::path* source_path) {
        if (report.links_found >= options.maximum_links) {
            report.links_truncated = true;
            return false;
        }
        ++report.links_found;
        const auto target_view = trim_ascii(finding.target);
        std::size_t scheme_colon = 0U;
        if (has_scheme(target_view, scheme_colon)) {
            const auto scheme = lowercase_ascii(target_view.substr(0U, scheme_colon));
            if (scheme == "http" || scheme == "https") {
                finding.status = BrokenLinkStatus::network_not_authorized;
                finding.explanation = "The URL has not been checked yet.";
                if (!append_finding(report, std::move(finding), options.maximum_findings)) {
                    return false;
                }
                const auto& stored = report.findings.back();
                remote_references[stored.target].push_back(report.findings.size() - 1U);
                return true;
            }
            finding.status = finding.source_kind == BrokenLinkSourceKind::supplied_url
                                 ? BrokenLinkStatus::malformed_url
                                 : BrokenLinkStatus::unsupported_scheme;
            finding.explanation =
                finding.source_kind == BrokenLinkSourceKind::supplied_url
                    ? "A supplied URL must use HTTP or HTTPS."
                    : "Only HTTP and HTTPS links are checked remotely; this scheme was not contacted.";
            return append_finding(report, std::move(finding), options.maximum_findings);
        }
        if (target_view.starts_with("//")) {
            finding.status = finding.source_kind == BrokenLinkSourceKind::supplied_url
                                 ? BrokenLinkStatus::malformed_url
                                 : BrokenLinkStatus::unsupported_scheme;
            finding.explanation = finding.source_kind == BrokenLinkSourceKind::supplied_url
                                      ? "A supplied URL must be absolute and use HTTP or HTTPS."
                                      : "A protocol-relative URL cannot be resolved without a page origin.";
            return append_finding(report, std::move(finding), options.maximum_findings);
        }
        if (finding.source_kind == BrokenLinkSourceKind::supplied_url) {
            finding.status = BrokenLinkStatus::malformed_url;
            finding.explanation = "A supplied URL must be an absolute HTTP or HTTPS URL.";
            return append_finding(report, std::move(finding), options.maximum_findings);
        }
        const auto local_path = relative_local_path(target_view);
        if (!local_path.has_value()) {
            finding.status = BrokenLinkStatus::malformed_url;
            finding.explanation = "The local link contains an invalid percent escape or forbidden path byte.";
            return append_finding(report, std::move(finding), options.maximum_findings);
        }
        if (local_path->empty()) {
            return true; // A fragment-only reference points within the current document.
        }
        if (source_path == nullptr) {
            finding.status = BrokenLinkStatus::unsupported_scheme;
            finding.explanation = "A relative local path was supplied without a source document.";
            return append_finding(report, std::move(finding), options.maximum_findings);
        }
        std::error_code error;
        const auto target_path =
            (source_path->parent_path() / std::filesystem::u8path(*local_path)).lexically_normal();
        const bool exists = std::filesystem::exists(target_path, error);
        finding.status =
            error ? BrokenLinkStatus::local_check_failed
                  : (exists ? BrokenLinkStatus::local_target : BrokenLinkStatus::missing_local_target);
        finding.explanation =
            error ? "The local target could not be inspected."
                  : (exists ? "The local target exists." : "The local target does not exist.");
        return append_finding(report, std::move(finding), options.maximum_findings);
    };

    for (const auto& document : documents) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "The broken link scan was cancelled."};
        }
        if (Clock::now() >= deadline) {
            report.links_truncated = true;
            add_limitation(report,
                           "The configured scan time limit was reached while extracting document links.");
            break;
        }
        bool extraction_truncated = false;
        bool parsing_cancelled = false;
        const auto remaining_links = options.maximum_links - report.links_found;
        const auto links = extract_links(document.text, document.kind, remaining_links, cancellation,
                                         extraction_truncated, parsing_cancelled);
        if (parsing_cancelled || cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "The broken link scan was cancelled."};
        }
        for (const auto& link : links) {
            if (cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "The broken link scan was cancelled."};
            }
            if (!process_target(make_source_finding(document, link), &document.path)) {
                report.links_truncated = true;
                add_limitation(report, "The configured link or finding limit was reached.");
                break;
            }
        }
        if (extraction_truncated) {
            report.links_truncated = true;
            add_limitation(report,
                           "The configured link count limit was reached while extracting a document.");
        }
        if (report.links_truncated) {
            break;
        }
    }

    for (const auto& url : input.supplied_urls) {
        if (report.links_truncated) {
            break;
        }
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "The broken link scan was cancelled."};
        }
        BrokenLinkFinding finding;
        finding.source_kind = BrokenLinkSourceKind::supplied_url;
        finding.target = url;
        if (!process_target(std::move(finding), nullptr)) {
            report.links_truncated = true;
            add_limitation(report, "The configured link or finding limit was reached.");
            break;
        }
    }

    if (report.links_truncated) {
        return report;
    }
    if (remote_references.empty()) {
        return report;
    }
    if (!options.user_confirmed_network_access) {
        for (const auto& [url, indexes] : remote_references) {
            static_cast<void>(url);
            for (const auto index : indexes) {
                report.findings[index].status = BrokenLinkStatus::network_not_authorized;
                report.findings[index].explanation =
                    "Public network access was not confirmed, so this URL was left unchecked.";
            }
        }
        return report;
    }

    const auto apply_chain = [&](const std::string& url, const RedirectChainReport& chain) {
        const auto status = classify_chain(chain);
        const int http_status = chain.hops.empty() ? 0 : chain.hops.back().status_code;
        for (const auto finding_index : remote_references.at(url)) {
            auto& finding = report.findings[finding_index];
            finding.status = status;
            finding.final_url = chain.final_url;
            finding.http_status = http_status;
            finding.redirect_count = chain.redirect_count;
            finding.explanation = chain_explanation(chain, status);
        }
    };

    const auto apply_error = [&](const std::string& url, const OperationError& error) {
        BrokenLinkStatus status = BrokenLinkStatus::network_failure;
        if (error.code == OperationErrorCode::permission_denied) {
            status = BrokenLinkStatus::blocked_address;
        } else if (error.code == OperationErrorCode::invalid_input) {
            status = BrokenLinkStatus::malformed_url;
        } else if (error.code == OperationErrorCode::cancelled) {
            status = BrokenLinkStatus::timeout;
        }
        for (const auto finding_index : remote_references.at(url)) {
            report.findings[finding_index].status = status;
            report.findings[finding_index].explanation = error.message;
        }
    };

    std::vector<std::string> unique_urls;
    unique_urls.reserve(std::min(remote_references.size(), options.maximum_remote_urls));
    for (const auto& [url, indexes] : remote_references) {
        static_cast<void>(indexes);
        if (url.size() > kRedirectChainAuditorMaximumUrlBytes) {
            for (const auto index : remote_references.at(url)) {
                report.findings[index].status = BrokenLinkStatus::not_checked_limit;
                report.findings[index].explanation =
                    "The URL exceeds the redirect auditor's per-URL byte limit.";
            }
            continue;
        }
        if (unique_urls.size() >= options.maximum_remote_urls) {
            for (const auto index : remote_references.at(url)) {
                report.findings[index].status = BrokenLinkStatus::not_checked_limit;
                report.findings[index].explanation = "The configured unique remote URL limit was reached.";
            }
            continue;
        }
        unique_urls.push_back(url);
    }

    std::size_t cursor = 0U;
    while (cursor < unique_urls.size()) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "The broken link scan was cancelled."};
        }
        const auto now = Clock::now();
        if (now >= deadline) {
            for (; cursor < unique_urls.size(); ++cursor) {
                for (const auto index : remote_references.at(unique_urls[cursor])) {
                    report.findings[index].status = BrokenLinkStatus::timeout;
                    report.findings[index].explanation =
                        "The checker time limit expired before this URL was checked.";
                }
            }
            add_limitation(report,
                           "Some remote URLs were not checked because the configured time limit expired.");
            break;
        }
        std::vector<std::string> batch;
        std::size_t batch_bytes = 0U;
        while (cursor < unique_urls.size() && batch.size() < kRedirectChainAuditorMaximumTargets) {
            const auto& url = unique_urls[cursor];
            if (!batch.empty() && url.size() > kRedirectChainAuditorMaximumTotalTargetBytes - batch_bytes) {
                break;
            }
            batch_bytes += url.size();
            batch.push_back(url);
            ++cursor;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        if (remaining <= std::chrono::milliseconds::zero()) {
            for (; cursor < unique_urls.size(); ++cursor) {
                for (const auto index : remote_references.at(unique_urls[cursor])) {
                    report.findings[index].status = BrokenLinkStatus::timeout;
                    report.findings[index].explanation =
                        "The checker time limit expired before this URL was checked.";
                }
            }
            add_limitation(report,
                           "Some remote URLs were not checked because the configured time limit expired.");
            break;
        }
        const auto batch_duration = std::min(remaining, kRedirectChainAuditorMaximumDuration);
        RedirectChainOptions redirect_options;
        redirect_options.user_confirmed_network_access = true;
        redirect_options.maximum_targets = batch.size();
        redirect_options.maximum_redirects = options.maximum_redirects;
        redirect_options.maximum_duration = batch_duration;
        OperationResult<std::vector<RedirectChainReport>> audit =
            use_production_auditor
                ? audit_redirect_chains(batch, redirect_options, cancellation)
                : audit_redirect_chains_with_fetcher(batch, *fetcher, redirect_options, cancellation);
        if (const auto* error = std::get_if<OperationError>(&audit)) {
            if (error->code == OperationErrorCode::cancelled) {
                return *error;
            }
            if (error->code == OperationErrorCode::invalid_input && batch.size() > 1U) {
                for (const auto& url : batch) {
                    const auto single_now = Clock::now();
                    if (single_now >= deadline) {
                        for (const auto index : remote_references.at(url)) {
                            report.findings[index].status = BrokenLinkStatus::timeout;
                            report.findings[index].explanation =
                                "The checker time limit expired before this URL was checked.";
                        }
                        continue;
                    }
                    RedirectChainOptions single_options = redirect_options;
                    single_options.maximum_targets = 1U;
                    const auto single_remaining =
                        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - single_now);
                    if (single_remaining <= std::chrono::milliseconds::zero()) {
                        for (const auto index : remote_references.at(url)) {
                            report.findings[index].status = BrokenLinkStatus::timeout;
                            report.findings[index].explanation =
                                "The checker time limit expired before this URL was checked.";
                        }
                        continue;
                    }
                    single_options.maximum_duration =
                        std::min(single_remaining, kRedirectChainAuditorMaximumDuration);
                    const std::vector<std::string> one_url{url};
                    OperationResult<std::vector<RedirectChainReport>> single =
                        use_production_auditor ? audit_redirect_chains(one_url, single_options, cancellation)
                                               : audit_redirect_chains_with_fetcher(
                                                     one_url, *fetcher, single_options, cancellation);
                    if (const auto* single_error = std::get_if<OperationError>(&single)) {
                        if (single_error->code == OperationErrorCode::cancelled) {
                            return *single_error;
                        }
                        apply_error(url, *single_error);
                    } else {
                        const auto& single_chains = std::get<std::vector<RedirectChainReport>>(single);
                        if (single_chains.empty()) {
                            for (const auto index : remote_references.at(url)) {
                                report.findings[index].status = BrokenLinkStatus::network_failure;
                                report.findings[index].explanation =
                                    "The redirect auditor returned no result for this URL.";
                            }
                        } else {
                            ++report.unique_remote_urls_checked;
                            apply_chain(url, single_chains.front());
                        }
                    }
                }
                continue;
            }
            for (const auto& url : batch) {
                apply_error(url, *error);
            }
            continue;
        }
        const auto& chains = std::get<std::vector<RedirectChainReport>>(audit);
        report.unique_remote_urls_checked += batch.size();
        for (std::size_t index = 0U; index < batch.size(); ++index) {
            const auto& url = batch[index];
            if (index >= chains.size()) {
                for (const auto finding_index : remote_references.at(url)) {
                    report.findings[finding_index].status = BrokenLinkStatus::network_failure;
                    report.findings[finding_index].explanation =
                        "The redirect auditor returned no result for this URL.";
                }
                continue;
            }
            const auto& chain = chains[index];
            apply_chain(url, chain);
        }
    }
    return report;
}

} // namespace

OperationResult<BrokenLinkCheckerReport> check_broken_links(const BrokenLinkCheckerInput& input,
                                                            const BrokenLinkCheckerOptions& options,
                                                            std::stop_token cancellation) {
    return check_impl(input, nullptr, true, options, cancellation);
}

OperationResult<BrokenLinkCheckerReport>
check_broken_links_with_fetcher(const BrokenLinkCheckerInput& input, const RedirectHopFetcher& fetcher,
                                const BrokenLinkCheckerOptions& options, std::stop_token cancellation) {
    return check_impl(input, &fetcher, false, options, cancellation);
}

std::string_view to_string(BrokenLinkSourceKind kind) noexcept {
    switch (kind) {
    case BrokenLinkSourceKind::markdown:
        return "markdown";
    case BrokenLinkSourceKind::html:
        return "html";
    case BrokenLinkSourceKind::supplied_url:
        return "supplied_url";
    }
    return "unknown";
}

std::string_view to_string(BrokenLinkStatus status) noexcept {
    switch (status) {
    case BrokenLinkStatus::valid:
        return "valid";
    case BrokenLinkStatus::redirected:
        return "redirected";
    case BrokenLinkStatus::dead:
        return "dead";
    case BrokenLinkStatus::timeout:
        return "timeout";
    case BrokenLinkStatus::authentication_required:
        return "authentication_required";
    case BrokenLinkStatus::dns_failure:
        return "dns_failure";
    case BrokenLinkStatus::temporary_error:
        return "temporary_error";
    case BrokenLinkStatus::blocked_address:
        return "blocked_address";
    case BrokenLinkStatus::network_failure:
        return "network_failure";
    case BrokenLinkStatus::network_not_authorized:
        return "network_not_authorized";
    case BrokenLinkStatus::not_checked_limit:
        return "not_checked_limit";
    case BrokenLinkStatus::missing_local_target:
        return "missing_local_target";
    case BrokenLinkStatus::local_target:
        return "local_target";
    case BrokenLinkStatus::local_check_failed:
        return "local_check_failed";
    case BrokenLinkStatus::unsupported_scheme:
        return "unsupported_scheme";
    case BrokenLinkStatus::malformed_url:
        return "malformed_url";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
