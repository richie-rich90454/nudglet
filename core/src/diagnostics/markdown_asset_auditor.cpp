// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/markdown_asset_auditor.h"

#include "nudglet/utility/utf8.h"

#include <unicode/locid.h>
#include <unicode/stringpiece.h>
#include <unicode/uchar.h>
#include <unicode/unistr.h>
#include <unicode/utf16.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::array<std::string_view, 10> kSkippedDirectories{
    ".git", ".hg", ".svn", "node_modules", "dist", "build", "target", ".next", ".nuxt", "vendor"};
constexpr std::array<std::string_view, 11> kImageExtensions{".png",  ".jpg", ".jpeg", ".gif", ".svg", ".webp",
                                                            ".avif", ".bmp", ".ico",  ".tif", ".tiff"};
constexpr std::array<std::string_view, 4> kMarkdownExtensions{".md", ".markdown", ".mdown", ".mkd"};

struct ProjectEntry {
    std::filesystem::path absolute_path;
    std::filesystem::path relative_path;
    std::string relative_text;
    std::string exact_key;
    std::string folded_key;
    bool directory{};
    bool markdown{};
    bool image{};
};

struct SourceLine {
    std::string text;
    std::size_t number{};
    std::string heading_text;
};

struct MarkdownDocument {
    std::size_t entry_index{};
    std::vector<SourceLine> lines;
    std::map<std::string, std::string> definitions;
    std::set<std::string> anchors;
    std::set<std::size_t> definition_lines;
    bool anchors_complete{true};
};

struct LinkReference {
    std::string destination;
    std::size_t line{};
    bool image{};
};

struct JoinedMarkdown {
    std::string text;
    std::vector<std::size_t> line_starts;
    std::vector<std::size_t> line_numbers;

    [[nodiscard]] std::size_t line_at(std::size_t offset) const {
        const auto next = std::upper_bound(line_starts.begin(), line_starts.end(), offset);
        const auto index = next == line_starts.begin()
                               ? 0U
                               : static_cast<std::size_t>(std::distance(line_starts.begin(), next) - 1);
        return line_numbers[index];
    }
};

struct ResolvedPath {
    std::optional<std::size_t> entry_index;
    bool case_mismatch{};
    bool ambiguous{};
    bool escaped_root{};
    std::string relative_key;
};

[[nodiscard]] JoinedMarkdown join_markdown_lines(const MarkdownDocument& document) {
    JoinedMarkdown joined;
    std::size_t total_size = document.lines.empty() ? 0U : document.lines.size() - 1U;
    for (const auto& line : document.lines) {
        total_size += line.text.size();
    }
    joined.text.reserve(total_size);
    joined.line_starts.reserve(document.lines.size());
    joined.line_numbers.reserve(document.lines.size());
    for (std::size_t index = 0; index < document.lines.size(); ++index) {
        const auto& line = document.lines[index];
        joined.line_starts.push_back(joined.text.size());
        joined.line_numbers.push_back(line.number);
        joined.text.append(line.text);
        if (index + 1U < document.lines.size()) {
            joined.text.push_back('\n');
        }
    }
    return joined;
}

[[nodiscard]] std::string path_text(const std::filesystem::path& path) {
    return utility::to_utf8(path.generic_u8string());
}

[[nodiscard]] std::string lowercase_ascii(std::string value) {
    for (auto& character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte >= 'A' && byte <= 'Z') {
            character = static_cast<char>(byte - 'A' + 'a');
        }
    }
    return value;
}

[[nodiscard]] std::string folded_path(std::string_view value) {
    auto text =
        icu::UnicodeString::fromUTF8(icu::StringPiece(value.data(), static_cast<int32_t>(value.size())));
    text.foldCase();
    std::string result;
    text.toUTF8String(result);
    return result;
}

[[nodiscard]] std::string extension_lower(const std::filesystem::path& path) {
    return lowercase_ascii(path_text(path.extension()));
}

[[nodiscard]] bool has_extension(const std::filesystem::path& path,
                                 const std::array<std::string_view, 4>& extensions) {
    const auto extension = extension_lower(path);
    return std::find(extensions.begin(), extensions.end(), extension) != extensions.end();
}

[[nodiscard]] bool is_image_path(const std::filesystem::path& path) {
    const auto extension = extension_lower(path);
    return std::find(kImageExtensions.begin(), kImageExtensions.end(), extension) != kImageExtensions.end();
}

[[nodiscard]] bool is_skipped_directory(std::string_view name) {
    return std::find(kSkippedDirectories.begin(), kSkippedDirectories.end(), name) !=
           kSkippedDirectories.end();
}

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] bool is_scheme_or_network_path(std::string_view destination) {
    if (destination.starts_with("//") ||
        (destination.size() >= 3U && std::isalpha(static_cast<unsigned char>(destination[0])) != 0 &&
         destination[1] == ':' && (destination[2] == '/' || destination[2] == '\\'))) {
        return true;
    }
    const auto colon = destination.find(':');
    if (colon == std::string_view::npos || colon == 0U) {
        return false;
    }
    if (!std::isalpha(static_cast<unsigned char>(destination.front()))) {
        return false;
    }
    for (std::size_t index = 1; index < colon; ++index) {
        const auto character = static_cast<unsigned char>(destination[index]);
        if (!std::isalnum(character) && character != '+' && character != '-' && character != '.') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::optional<std::string> percent_decode(std::string_view value) {
    std::string decoded;
    decoded.reserve(value.size());
    const auto hex_value = [](char value) -> int {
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
    };
    for (std::size_t index = 0; index < value.size(); ++index) {
        if (value[index] != '%') {
            decoded.push_back(value[index]);
            continue;
        }
        if (index + 2U >= value.size()) {
            return std::nullopt;
        }
        const auto high = hex_value(value[index + 1U]);
        const auto low = hex_value(value[index + 2U]);
        if (high < 0 || low < 0) {
            return std::nullopt;
        }
        const auto byte = static_cast<char>((high << 4) | low);
        if (byte == '\0') {
            return std::nullopt;
        }
        decoded.push_back(byte);
        index += 2U;
    }
    return decoded;
}

[[nodiscard]] bool is_valid_utf8(std::string_view text) noexcept {
    for (std::size_t index = 0; index < text.size();) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7FU) {
            ++index;
            continue;
        }
        if (first >= 0xC2U && first <= 0xDFU && index + 1U < text.size() &&
            (static_cast<unsigned char>(text[index + 1U]) & 0xC0U) == 0x80U) {
            index += 2U;
            continue;
        }
        if (first >= 0xE0U && first <= 0xEFU && index + 2U < text.size()) {
            const auto second = static_cast<unsigned char>(text[index + 1U]);
            const auto third = static_cast<unsigned char>(text[index + 2U]);
            if ((second & 0xC0U) == 0x80U && (third & 0xC0U) == 0x80U &&
                (first != 0xE0U || second >= 0xA0U) && (first != 0xEDU || second <= 0x9FU)) {
                index += 3U;
                continue;
            }
        }
        if (first >= 0xF0U && first <= 0xF4U && index + 3U < text.size()) {
            const auto second = static_cast<unsigned char>(text[index + 1U]);
            const auto third = static_cast<unsigned char>(text[index + 2U]);
            const auto fourth = static_cast<unsigned char>(text[index + 3U]);
            if ((second & 0xC0U) == 0x80U && (third & 0xC0U) == 0x80U && (fourth & 0xC0U) == 0x80U &&
                (first != 0xF0U || second >= 0x90U) && (first != 0xF4U || second <= 0x8FU)) {
                index += 4U;
                continue;
            }
        }
        return false;
    }
    return true;
}

[[nodiscard]] std::string normalize_reference_label(std::string_view label) {
    auto text =
        icu::UnicodeString::fromUTF8(icu::StringPiece(label.data(), static_cast<int32_t>(label.size())));
    text.foldCase();
    icu::UnicodeString normalized;
    bool pending_space = false;
    bool has_content = false;
    for (int32_t index = 0; index < text.length();) {
        const auto codepoint = text.char32At(index);
        index += U16_LENGTH(codepoint);
        if (u_isUWhiteSpace(codepoint)) {
            pending_space = has_content;
            continue;
        }
        if (pending_space) {
            normalized.append(static_cast<UChar32>(' '));
            pending_space = false;
        }
        normalized.append(codepoint);
        has_content = true;
    }
    std::string result;
    normalized.toUTF8String(result);
    return result;
}

[[nodiscard]] std::size_t count_run(std::string_view text, std::size_t start, char marker) {
    auto end = start;
    while (end < text.size() && text[end] == marker) {
        ++end;
    }
    return end - start;
}

[[nodiscard]] std::string_view trim_ascii(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1U);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
        text.remove_suffix(1U);
    }
    return text;
}

[[nodiscard]] std::string_view remove_quote_prefix(std::string_view text) {
    for (;;) {
        std::size_t spaces = 0;
        while (spaces < text.size() && spaces < 4U && text[spaces] == ' ') {
            ++spaces;
        }
        if (spaces <= 3U && spaces < text.size() && text[spaces] == '>') {
            text.remove_prefix(spaces + 1U);
            if (!text.empty() && text.front() == ' ') {
                text.remove_prefix(1U);
            }
            continue;
        }
        return text;
    }
}

void strip_html_comments(std::vector<SourceLine>& lines) {
    bool in_comment = false;
    for (auto& line : lines) {
        std::vector<bool> comment_characters(line.text.size(), false);
        for (std::size_t index = 0; index < line.text.size();) {
            if (in_comment) {
                if (line.text.compare(index, 3U, "-->") == 0) {
                    std::fill_n(line.text.begin() + static_cast<std::ptrdiff_t>(index), 3U, ' ');
                    std::fill_n(comment_characters.begin() + static_cast<std::ptrdiff_t>(index), 3U, true);
                    index += 3U;
                    in_comment = false;
                } else {
                    line.text[index] = ' ';
                    comment_characters[index] = true;
                    ++index;
                }
                continue;
            }
            if (line.text.compare(index, 4U, "<!--") == 0) {
                std::fill_n(line.text.begin() + static_cast<std::ptrdiff_t>(index), 4U, ' ');
                std::fill_n(comment_characters.begin() + static_cast<std::ptrdiff_t>(index), 4U, true);
                index += 4U;
                in_comment = true;
                continue;
            }
            ++index;
        }
        for (std::size_t index = 0; index < comment_characters.size() && index < line.heading_text.size();
             ++index) {
            if (comment_characters[index]) {
                line.heading_text[index] = ' ';
            }
        }
    }
}

void mask_inline_code_spans(std::vector<SourceLine>& lines) {
    struct BacktickRun {
        std::size_t line{};
        std::size_t start{};
        std::size_t end{};
        std::size_t length{};
    };
    std::vector<BacktickRun> runs;
    std::map<std::size_t, std::vector<std::size_t>> runs_by_length;
    for (std::size_t line_index = 0; line_index < lines.size(); ++line_index) {
        auto& line = lines[line_index].text;
        for (std::size_t index = 0; index < line.size();) {
            if (line[index] != '`') {
                ++index;
                continue;
            }
            std::size_t backslashes = 0;
            for (auto previous = index; previous > 0U && line[previous - 1U] == '\\'; --previous) {
                ++backslashes;
            }
            const auto length = count_run(line, index, '`');
            const auto end = index + length;
            if ((backslashes % 2U) == 0U) {
                runs_by_length[length].push_back(runs.size());
                runs.push_back({line_index, index, end, length});
            }
            index = end;
        }
    }

    const auto no_match = runs.size();
    std::vector<std::size_t> next_match(runs.size(), no_match);
    for (const auto& [length, positions] : runs_by_length) {
        static_cast<void>(length);
        for (std::size_t index = 0; index + 1U < positions.size(); ++index) {
            next_match[positions[index]] = positions[index + 1U];
        }
    }
    for (std::size_t index = 0; index < runs.size();) {
        const auto closing_run = next_match[index];
        if (closing_run == no_match) {
            ++index;
            continue;
        }
        const auto& opening = runs[index];
        const auto& closing = runs[closing_run];
        for (auto covered_line = opening.line; covered_line <= closing.line; ++covered_line) {
            const auto begin = covered_line == opening.line ? opening.start : 0U;
            const auto finish = covered_line == closing.line ? closing.end : lines[covered_line].text.size();
            std::fill(lines[covered_line].text.begin() + static_cast<std::ptrdiff_t>(begin),
                      lines[covered_line].text.begin() + static_cast<std::ptrdiff_t>(finish), ' ');
        }
        index = closing_run + 1U;
    }
}

[[nodiscard]] std::vector<SourceLine> visible_markdown_lines(std::string_view contents,
                                                             std::size_t maximum_lines,
                                                             std::stop_token cancellation,
                                                             bool& lines_truncated) {
    std::vector<SourceLine> lines;
    const auto expected_lines =
        static_cast<std::size_t>(std::count(contents.begin(), contents.end(), '\n')) + 1U;
    lines.reserve(std::min(expected_lines, maximum_lines));
    bool in_fence = false;
    std::string front_matter_marker;
    std::size_t front_matter_closing_line = 0;
    const auto first_line_end = contents.find('\n');
    auto first_line =
        contents.substr(0U, first_line_end == std::string_view::npos ? contents.size() : first_line_end);
    if (first_line.starts_with("\xEF\xBB\xBF")) {
        first_line.remove_prefix(3U);
    }
    const auto first_line_trimmed = trim_ascii(first_line);
    if (first_line_trimmed == "---" || first_line_trimmed == "+++") {
        front_matter_marker.assign(first_line_trimmed);
        std::size_t scan_start =
            first_line_end == std::string_view::npos ? contents.size() : first_line_end + 1U;
        std::size_t scan_line = 2U;
        while (scan_start <= contents.size()) {
            const auto scan_end = contents.find('\n', scan_start);
            const auto candidate =
                contents.substr(scan_start, scan_end == std::string_view::npos ? contents.size() - scan_start
                                                                               : scan_end - scan_start);
            if (trim_ascii(candidate) == front_matter_marker) {
                front_matter_closing_line = scan_line;
                break;
            }
            if (scan_end == std::string_view::npos) {
                break;
            }
            scan_start = scan_end + 1U;
            ++scan_line;
        }
    }
    char fence_marker = '\0';
    std::size_t fence_length = 0;
    std::size_t line_number = 1;
    std::size_t start = 0;
    while (start <= contents.size()) {
        if (cancellation.stop_requested()) {
            return {};
        }
        if (lines.size() >= maximum_lines) {
            lines_truncated = true;
            break;
        }
        const auto end = contents.find('\n', start);
        auto text = std::string(
            contents.substr(start, end == std::string_view::npos ? contents.size() - start : end - start));
        if (line_number == 1U && text.starts_with("\xEF\xBB\xBF")) {
            text.erase(0U, 3U);
        }
        std::string visible = text;
        if (front_matter_closing_line != 0U && line_number <= front_matter_closing_line) {
            visible.clear();
        }
        auto structural = remove_quote_prefix(visible);
        std::size_t indentation = 0;
        while (indentation < structural.size() && indentation < 4U && structural[indentation] == ' ') {
            ++indentation;
        }
        structural.remove_prefix(indentation);
        if (in_fence) {
            const auto marker_count = structural.empty() ? 0U : count_run(structural, 0U, fence_marker);
            if (marker_count >= fence_length && trim_ascii(structural.substr(marker_count)).empty()) {
                in_fence = false;
            }
            visible.clear();
        } else if (indentation >= 4U || (!structural.empty() && structural.front() == '\t')) {
            visible.clear();
        } else if (!structural.empty() && (structural.front() == '`' || structural.front() == '~')) {
            const auto marker = structural.front();
            const auto marker_count = count_run(structural, 0U, marker);
            if (marker_count >= 3U &&
                (marker != '`' || structural.find('`', marker_count) == std::string_view::npos)) {
                in_fence = true;
                fence_marker = marker;
                fence_length = marker_count;
                visible.clear();
            }
        }
        auto heading_text = visible;
        lines.push_back({std::move(visible), line_number, std::move(heading_text)});
        ++line_number;
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1U;
    }
    mask_inline_code_spans(lines);
    strip_html_comments(lines);
    return lines;
}

[[nodiscard]] std::optional<std::pair<std::string, std::size_t>>
parse_inline_destination(std::string_view line, std::size_t open, std::stop_token cancellation,
                         bool& cancelled);
[[nodiscard]] std::vector<std::uint32_t> matching_brackets(std::string_view line,
                                                           std::stop_token cancellation, bool& cancelled);

[[nodiscard]] std::string heading_plain_text(std::string_view heading) {
    struct CodeRun {
        std::size_t start{};
        std::size_t end{};
        std::size_t length{};
    };
    struct CodeSpan {
        std::size_t content_start{};
        std::size_t content_end{};
        std::size_t end{};
    };
    std::vector<CodeRun> code_runs;
    std::map<std::size_t, std::vector<std::size_t>> runs_by_length;
    for (std::size_t index = 0; index < heading.size();) {
        if (heading[index] != '`') {
            ++index;
            continue;
        }
        std::size_t preceding_backslashes = 0;
        for (auto previous = index; previous > 0U && heading[previous - 1U] == '\\'; --previous) {
            ++preceding_backslashes;
        }
        const auto length = count_run(heading, index, '`');
        const auto end = index + length;
        if ((preceding_backslashes % 2U) == 0U) {
            runs_by_length[length].push_back(code_runs.size());
            code_runs.push_back({index, end, length});
        }
        index = end;
    }
    std::map<std::size_t, CodeSpan> code_spans;
    std::vector<std::size_t> next_matching_run(code_runs.size(), code_runs.size());
    for (const auto& [length, positions] : runs_by_length) {
        static_cast<void>(length);
        for (std::size_t index = 0; index + 1U < positions.size(); ++index) {
            next_matching_run[positions[index]] = positions[index + 1U];
        }
    }
    for (std::size_t index = 0; index < code_runs.size();) {
        const auto closing_index = next_matching_run[index];
        if (closing_index == code_runs.size()) {
            ++index;
            continue;
        }
        const auto& opening = code_runs[index];
        const auto& closing = code_runs[closing_index];
        code_spans.emplace(opening.start, CodeSpan{opening.end, closing.start, closing.end});
        index = closing_index + 1U;
    }

    const auto is_html_tag_prefix = [heading](std::size_t position) {
        auto name_start = position + 1U;
        if (name_start < heading.size() && (heading[name_start] == '!' || heading[name_start] == '?')) {
            return true;
        }
        if (name_start < heading.size() && heading[name_start] == '/') {
            ++name_start;
        }
        if (name_start >= heading.size() ||
            std::isalpha(static_cast<unsigned char>(heading[name_start])) == 0) {
            return false;
        }
        auto name_end = name_start + 1U;
        while (
            name_end < heading.size() &&
            (std::isalnum(static_cast<unsigned char>(heading[name_end])) != 0 || heading[name_end] == '-')) {
            ++name_end;
        }
        return name_end < heading.size() &&
               (heading[name_end] == '>' ||
                std::isspace(static_cast<unsigned char>(heading[name_end])) != 0 || heading[name_end] == '/');
    };

    std::map<std::size_t, std::size_t> html_tag_spans;
    for (std::size_t index = 0; index < heading.size(); ++index) {
        if (heading[index] != '<') {
            continue;
        }
        const auto code_span = code_spans.upper_bound(index);
        if (code_span != code_spans.begin() && std::prev(code_span)->second.end > index) {
            index = std::prev(code_span)->second.end - 1U;
            continue;
        }
        if (!is_html_tag_prefix(index)) {
            continue;
        }
        auto close = index + 1U;
        char quote = '\0';
        for (; close < heading.size(); ++close) {
            if (quote != '\0') {
                if (heading[close] == quote) {
                    quote = '\0';
                }
            } else if (heading[close] == '\'' || heading[close] == '"') {
                quote = heading[close];
            } else if (heading[close] == '>') {
                break;
            }
        }
        if (close == heading.size()) {
            break;
        }
        html_tag_spans.emplace(index, close);
        index = close;
    }

    std::string bracket_text(heading);
    for (const auto& [start, span] : code_spans) {
        std::fill(bracket_text.begin() + static_cast<std::ptrdiff_t>(start),
                  bracket_text.begin() + static_cast<std::ptrdiff_t>(span.end), ' ');
    }
    for (const auto& [start, end] : html_tag_spans) {
        std::fill(bracket_text.begin() + static_cast<std::ptrdiff_t>(start),
                  bracket_text.begin() + static_cast<std::ptrdiff_t>(end + 1U), ' ');
    }

    bool cancelled = false;
    const auto bracket_matches = matching_brackets(bracket_text, {}, cancelled);
    static_cast<void>(cancelled);
    constexpr auto no_match = std::numeric_limits<std::uint32_t>::max();
    std::string plain_text;
    plain_text.reserve(heading.size());
    for (std::size_t index = 0; index < heading.size(); ++index) {
        const auto code_span = code_spans.find(index);
        if (code_span != code_spans.end()) {
            plain_text.append(
                heading.substr(code_span->second.content_start,
                               code_span->second.content_end - code_span->second.content_start));
            index = code_span->second.end - 1U;
            continue;
        }
        const auto html_tag = html_tag_spans.find(index);
        if (html_tag != html_tag_spans.end()) {
            index = html_tag->second;
            continue;
        }
        if (heading[index] == '[' && bracket_matches[index] != no_match && bracket_matches[index] > index) {
            const auto close = static_cast<std::size_t>(bracket_matches[index]);
            auto suffix = close + 1U;
            while (suffix < heading.size() &&
                   std::isspace(static_cast<unsigned char>(heading[suffix])) != 0) {
                ++suffix;
            }
            if (suffix < heading.size() && heading[suffix] == '(') {
                const auto parsed = parse_inline_destination(heading, suffix, {}, cancelled);
                if (parsed.has_value()) {
                    plain_text.append(heading.substr(index + 1U, close - index - 1U));
                    index = parsed->second - 1U;
                    continue;
                }
            } else if (suffix < heading.size() && heading[suffix] == '[' &&
                       bracket_matches[suffix] != no_match && bracket_matches[suffix] > suffix) {
                plain_text.append(heading.substr(index + 1U, close - index - 1U));
                index = static_cast<std::size_t>(bracket_matches[suffix]);
                continue;
            }
        }
        plain_text.push_back(heading[index]);
    }
    return plain_text;
}

[[nodiscard]] std::string slugify_heading(std::string_view heading) {
    const auto plain_heading = heading_plain_text(heading);
    auto text = icu::UnicodeString::fromUTF8(
        icu::StringPiece(plain_heading.data(), static_cast<int32_t>(plain_heading.size())));
    text.toLower(icu::Locale::getRoot());
    std::string slug;
    bool separator = false;
    for (int32_t index = 0; index < text.length();) {
        const auto codepoint = text.char32At(index);
        index += U16_LENGTH(codepoint);
        const auto category = u_charType(codepoint);
        const bool combining_mark = category == U_NON_SPACING_MARK || category == U_COMBINING_SPACING_MARK ||
                                    category == U_ENCLOSING_MARK;
        if (u_isalnum(codepoint) != 0 || codepoint == '_' || combining_mark) {
            if (separator && !slug.empty() && slug.back() != '-') {
                slug.push_back('-');
            }
            separator = false;
            icu::UnicodeString encoded;
            encoded.append(codepoint);
            encoded.toUTF8String(slug);
        } else if (u_isUWhiteSpace(codepoint) != 0 || codepoint == '-' || category == U_DASH_PUNCTUATION) {
            separator = true;
        }
    }
    while (!slug.empty() && slug.back() == '-') {
        slug.pop_back();
    }
    return slug;
}

void add_anchor(MarkdownDocument& document, std::string anchor) {
    if (!anchor.empty()) {
        document.anchors.insert(std::move(anchor));
    }
}

void collect_heading_anchors(MarkdownDocument& document) {
    std::map<std::string, std::size_t> slug_counts;
    for (std::size_t index = 0; index < document.lines.size(); ++index) {
        auto line = trim_ascii(remove_quote_prefix(document.lines[index].heading_text));
        std::string heading_text;
        if (!line.empty() && line.front() == '#') {
            const auto hashes = count_run(line, 0U, '#');
            if (hashes <= 6U && (hashes == line.size() || line[hashes] == ' ' || line[hashes] == '\t')) {
                line.remove_prefix(hashes);
                line = trim_ascii(line);
                while (!line.empty() && line.back() == '#') {
                    line.remove_suffix(1U);
                }
                heading_text = std::string(trim_ascii(line));
            }
        } else if (index + 1U < document.lines.size()) {
            auto underline = trim_ascii(remove_quote_prefix(document.lines[index + 1U].text));
            if (underline.size() >= 1U && (underline.front() == '=' || underline.front() == '-')) {
                const auto marker = underline.front();
                if (std::all_of(
                        underline.begin(), underline.end(),
                        [marker](char value) { return value == marker || value == ' ' || value == '\t'; }) &&
                    !trim_ascii(document.lines[index].heading_text).empty()) {
                    heading_text = std::string(line);
                }
            }
        }
        if (heading_text.empty()) {
            continue;
        }
        constexpr std::string_view id_marker = " {#";
        const auto id_start = heading_text.rfind(id_marker);
        if (id_start != std::string::npos && heading_text.back() == '}') {
            add_anchor(document, heading_text.substr(id_start + id_marker.size(),
                                                     heading_text.size() - id_start - id_marker.size() - 1U));
            heading_text.resize(id_start);
        }
        auto slug = slugify_heading(heading_text);
        if (!slug.empty()) {
            const auto count = slug_counts[slug]++;
            if (count != 0U) {
                slug += "-" + std::to_string(count);
            }
            add_anchor(document, std::move(slug));
        }
    }
}

[[nodiscard]] std::optional<std::string> parse_reference_destination(std::string_view text) {
    text = trim_ascii(text);
    if (text.empty()) {
        return std::nullopt;
    }
    if (text.front() == '<') {
        const auto end = text.find('>');
        if (end == std::string_view::npos) {
            return std::nullopt;
        }
        return std::string(text.substr(1U, end - 1U));
    }
    std::size_t end = 0;
    int paren_depth = 0;
    while (end < text.size()) {
        if (text[end] == '\\' && end + 1U < text.size()) {
            end += 2U;
            continue;
        }
        if (text[end] == '(') {
            ++paren_depth;
        } else if (text[end] == ')' && paren_depth > 0) {
            --paren_depth;
        } else if (std::isspace(static_cast<unsigned char>(text[end])) != 0 && paren_depth == 0) {
            break;
        }
        ++end;
    }
    if (end == 0U) {
        return std::nullopt;
    }
    return std::string(text.substr(0U, end));
}

[[nodiscard]] bool parse_reference_definition(std::string_view line, std::string& label,
                                              std::optional<std::string>& destination) {
    auto text = trim_ascii(remove_quote_prefix(line));
    if (text.empty() || text.front() != '[') {
        return false;
    }
    const auto close = text.find(']');
    if (close == std::string_view::npos || close + 1U >= text.size() || text[close + 1U] != ':') {
        return false;
    }
    label = normalize_reference_label(text.substr(1U, close - 1U));
    text = trim_ascii(text.substr(close + 2U));
    destination = parse_reference_destination(text);
    return true;
}

[[nodiscard]] std::optional<std::pair<std::string, std::size_t>>
parse_inline_destination(std::string_view line, std::size_t open, std::stop_token cancellation,
                         bool& cancelled) {
    if (open >= line.size() || line[open] != '(') {
        return std::nullopt;
    }
    auto index = open + 1U;
    while (index < line.size() && std::isspace(static_cast<unsigned char>(line[index])) != 0) {
        if ((index & 0xFFFU) == 0U && cancellation.stop_requested()) {
            cancelled = true;
            return std::nullopt;
        }
        ++index;
    }
    std::string destination;
    if (index < line.size() && line[index] == '<') {
        auto close = index + 1U;
        while (close < line.size() && line[close] != '>') {
            if ((close & 0xFFFU) == 0U && cancellation.stop_requested()) {
                cancelled = true;
                return std::nullopt;
            }
            ++close;
        }
        if (close == line.size()) {
            return std::nullopt;
        }
        destination.assign(line.substr(index + 1U, close - index - 1U));
        index = close + 1U;
    } else {
        int depth = 0;
        while (index < line.size()) {
            if ((index & 0xFFFU) == 0U && cancellation.stop_requested()) {
                cancelled = true;
                return std::nullopt;
            }
            const auto value = line[index];
            if (value == '\\' && index + 1U < line.size()) {
                destination.push_back(line[index + 1U]);
                index += 2U;
                continue;
            }
            if (value == '(') {
                ++depth;
            } else if (value == ')') {
                if (depth == 0) {
                    break;
                }
                --depth;
            } else if (std::isspace(static_cast<unsigned char>(value)) != 0 && depth == 0) {
                break;
            }
            destination.push_back(value);
            ++index;
        }
    }
    char title_quote = '\0';
    int title_parenthesis_depth = 0;
    while (index < line.size()) {
        if ((index & 0xFFFU) == 0U && cancellation.stop_requested()) {
            cancelled = true;
            return std::nullopt;
        }
        const auto value = line[index];
        if (value == '\\' && index + 1U < line.size()) {
            index += 2U;
            continue;
        }
        if (title_quote != '\0') {
            if (value == title_quote) {
                title_quote = '\0';
            }
        } else if (value == '\'' || value == '"') {
            title_quote = value;
        } else if (value == '(') {
            ++title_parenthesis_depth;
        } else if (value == ')') {
            if (title_parenthesis_depth == 0) {
                return std::pair{std::move(destination), index + 1U};
            }
            --title_parenthesis_depth;
        }
        ++index;
    }
    return std::nullopt;
}

[[nodiscard]] std::vector<std::uint32_t> matching_brackets(std::string_view line,
                                                           std::stop_token cancellation, bool& cancelled) {
    constexpr auto no_match = std::numeric_limits<std::uint32_t>::max();
    std::vector<std::uint32_t> matches(line.size(), no_match);
    std::vector<std::uint32_t> openings;
    openings.reserve(line.size() / 8U);
    for (std::size_t index = 0; index < line.size(); ++index) {
        if ((index & 0xFFFU) == 0U && cancellation.stop_requested()) {
            cancelled = true;
            return {};
        }
        if (line[index] == '\\') {
            ++index;
            continue;
        }
        if (line[index] == '[') {
            openings.push_back(static_cast<std::uint32_t>(index));
        } else if (line[index] == ']' && !openings.empty()) {
            const auto opening = openings.back();
            openings.pop_back();
            matches[opening] = static_cast<std::uint32_t>(index);
            matches[index] = opening;
        }
    }
    return matches;
}

[[nodiscard]] std::vector<LinkReference> parse_markdown_links(const MarkdownDocument& document,
                                                              const JoinedMarkdown& joined,
                                                              std::size_t& remaining_references,
                                                              bool& references_truncated,
                                                              std::stop_token cancellation, bool& cancelled) {
    std::vector<LinkReference> links;
    const auto add_link = [&](std::string destination, std::size_t line, bool image) {
        if (remaining_references == 0U) {
            references_truncated = true;
            return;
        }
        --remaining_references;
        links.push_back({std::move(destination), line, image});
    };
    if (cancellation.stop_requested()) {
        cancelled = true;
        return links;
    }
    const std::string_view line(joined.text);
    const auto bracket_matches = matching_brackets(line, cancellation, cancelled);
    if (cancelled) {
        return links;
    }
    constexpr auto no_match = std::numeric_limits<std::uint32_t>::max();
    for (std::size_t index = 0; index < line.size(); ++index) {
        if ((index & 0xFFFU) == 0U && cancellation.stop_requested()) {
            cancelled = true;
            return links;
        }
        if (line[index] != '[') {
            continue;
        }
        std::size_t preceding_backslashes = 0;
        for (auto previous = index; previous > 0U && line[previous - 1U] == '\\'; --previous) {
            ++preceding_backslashes;
        }
        if ((preceding_backslashes % 2U) != 0U) {
            continue;
        }
        const auto source_line_number = joined.line_at(index);
        if (document.definition_lines.contains(source_line_number)) {
            const auto next_line = line.find('\n', index);
            if (next_line == std::string_view::npos) {
                break;
            }
            index = next_line;
            continue;
        }
        bool image = false;
        if (index > 0U && line[index - 1U] == '!') {
            std::size_t image_marker_backslashes = 0;
            for (auto previous = index - 1U; previous > 0U && line[previous - 1U] == '\\'; --previous) {
                ++image_marker_backslashes;
            }
            image = (image_marker_backslashes % 2U) == 0U;
        }
        const auto close = bracket_matches[index];
        if (close == no_match || close < index) {
            continue;
        }
        auto suffix = static_cast<std::size_t>(close) + 1U;
        while (suffix < line.size() && std::isspace(static_cast<unsigned char>(line[suffix])) != 0) {
            ++suffix;
        }
        if (suffix < line.size() && line[suffix] == '(') {
            const auto parsed = parse_inline_destination(line, suffix, cancellation, cancelled);
            if (cancelled) {
                return links;
            }
            if (parsed.has_value()) {
                add_link(parsed->first, source_line_number, image);
                index = parsed->second - 1U;
            } else {
                // The rest of this document is inside an unterminated or malformed destination.
                // Skipping it prevents later '[' characters from triggering repeated rescans.
                break;
            }
            continue;
        }
        std::string label(line.substr(index + 1U, close - index - 1U));
        if (suffix < line.size() && line[suffix] == '[' && bracket_matches[suffix] != no_match &&
            bracket_matches[suffix] > suffix) {
            const auto reference_end = bracket_matches[suffix];
            const auto explicit_label = line.substr(suffix + 1U, reference_end - suffix - 1U);
            if (!explicit_label.empty()) {
                label.assign(explicit_label);
            }
            index = reference_end;
        }
        const auto definition = document.definitions.find(normalize_reference_label(label));
        if (definition != document.definitions.end()) {
            add_link(definition->second, source_line_number, image);
        }
    }
    return links;
}

[[nodiscard]] std::string lowercase_ascii_view(std::string_view text) {
    return lowercase_ascii(std::string(text));
}

[[nodiscard]] std::vector<std::string> parse_srcset_candidates(std::string_view srcset,
                                                               std::size_t maximum_candidates,
                                                               std::stop_token cancellation,
                                                               bool& references_truncated,
                                                               bool& cancelled) {
    std::vector<std::string> candidates;
    std::size_t cursor = 0U;
    while (cursor < srcset.size()) {
        if ((cursor & 0xFFFU) == 0U && cancellation.stop_requested()) {
            cancelled = true;
            return candidates;
        }
        while (cursor < srcset.size() &&
               (std::isspace(static_cast<unsigned char>(srcset[cursor])) != 0 || srcset[cursor] == ',')) {
            if ((cursor & 0xFFFU) == 0U && cancellation.stop_requested()) {
                cancelled = true;
                return candidates;
            }
            ++cursor;
        }
        if (cursor == srcset.size()) {
            break;
        }

        const auto url_start = cursor;
        while (cursor < srcset.size() && std::isspace(static_cast<unsigned char>(srcset[cursor])) == 0) {
            if ((cursor & 0xFFFU) == 0U && cancellation.stop_requested()) {
                cancelled = true;
                return candidates;
            }
            ++cursor;
        }
        auto url_end = cursor;
        while (url_end > url_start && srcset[url_end - 1U] == ',') {
            if ((url_end & 0xFFFU) == 0U && cancellation.stop_requested()) {
                cancelled = true;
                return candidates;
            }
            --url_end;
        }
        if (url_end > url_start) {
            if (candidates.size() >= maximum_candidates) {
                references_truncated = true;
                return candidates;
            }
            candidates.emplace_back(srcset.substr(url_start, url_end - url_start));
        }

        // A trailing comma on a URL already separates this candidate. Commas inside
        // the URL itself (for example in a data URL) remain part of the candidate.
        if (url_end != cursor) {
            continue;
        }
        while (cursor < srcset.size() && std::isspace(static_cast<unsigned char>(srcset[cursor])) != 0) {
            if ((cursor & 0xFFFU) == 0U && cancellation.stop_requested()) {
                cancelled = true;
                return candidates;
            }
            ++cursor;
        }
        while (cursor < srcset.size() && srcset[cursor] != ',') {
            if ((cursor & 0xFFFU) == 0U && cancellation.stop_requested()) {
                cancelled = true;
                return candidates;
            }
            ++cursor;
        }
        if (cursor < srcset.size()) {
            ++cursor;
        }
    }
    return candidates;
}

[[nodiscard]] std::vector<LinkReference>
parse_html_references(MarkdownDocument& document, const JoinedMarkdown& joined,
                      std::size_t& remaining_references, bool& references_truncated,
                      std::stop_token cancellation, bool& cancelled) {
    std::vector<LinkReference> links;
    const auto add_link = [&](std::string destination, std::size_t line, bool image) {
        if (remaining_references == 0U) {
            references_truncated = true;
            return;
        }
        --remaining_references;
        links.push_back({std::move(destination), line, image});
    };
    const std::string_view line(joined.text);
    std::size_t index = 0;
    while ((index = line.find('<', index)) != std::string_view::npos) {
        if ((index & 0xFFFU) == 0U && cancellation.stop_requested()) {
            cancelled = true;
            return links;
        }
        auto end = index + 1U;
        char quote = '\0';
        for (; end < line.size(); ++end) {
            if ((end & 0xFFFU) == 0U && cancellation.stop_requested()) {
                cancelled = true;
                return links;
            }
            if (quote != '\0') {
                if (line[end] == quote) {
                    quote = '\0';
                }
            } else if (line[end] == '\'' || line[end] == '"') {
                quote = line[end];
            } else if (line[end] == '>') {
                break;
            }
        }
        if (end >= line.size()) {
            break;
        }
        const auto source_line_number = joined.line_at(index);
        auto tag = line.substr(index + 1U, end - index - 1U);
        if (!tag.empty() && tag.front() != '/' && tag.front() != '!') {
            std::size_t cursor = 0;
            while (cursor < tag.size() && std::isspace(static_cast<unsigned char>(tag[cursor])) == 0) {
                ++cursor;
            }
            const auto tag_name = lowercase_ascii_view(tag.substr(0, cursor));
            std::string href;
            std::string src;
            std::string srcset;
            std::string poster;
            std::string object_data;
            while (cursor < tag.size()) {
                if ((cursor & 0xFFFU) == 0U && cancellation.stop_requested()) {
                    cancelled = true;
                    return links;
                }
                while (cursor < tag.size() &&
                       (std::isspace(static_cast<unsigned char>(tag[cursor])) != 0 || tag[cursor] == '/')) {
                    ++cursor;
                }
                const auto name_start = cursor;
                while (cursor < tag.size() && tag[cursor] != '=' &&
                       std::isspace(static_cast<unsigned char>(tag[cursor])) == 0) {
                    ++cursor;
                }
                if (cursor == name_start) {
                    break;
                }
                const auto name = lowercase_ascii_view(tag.substr(name_start, cursor - name_start));
                while (cursor < tag.size() && std::isspace(static_cast<unsigned char>(tag[cursor])) != 0) {
                    ++cursor;
                }
                std::string value;
                if (cursor < tag.size() && tag[cursor] == '=') {
                    ++cursor;
                    while (cursor < tag.size() &&
                           std::isspace(static_cast<unsigned char>(tag[cursor])) != 0) {
                        ++cursor;
                    }
                    if (cursor < tag.size() && (tag[cursor] == '\'' || tag[cursor] == '"')) {
                        const auto delimiter = tag[cursor++];
                        const auto value_start = cursor;
                        while (cursor < tag.size() && tag[cursor] != delimiter) {
                            ++cursor;
                        }
                        value.assign(tag.substr(value_start, cursor - value_start));
                        if (cursor < tag.size()) {
                            ++cursor;
                        }
                    } else {
                        const auto value_start = cursor;
                        while (cursor < tag.size() &&
                               std::isspace(static_cast<unsigned char>(tag[cursor])) == 0) {
                            ++cursor;
                        }
                        value.assign(tag.substr(value_start, cursor - value_start));
                    }
                }
                if (name == "id" || (tag_name == "a" && name == "name")) {
                    add_anchor(document, std::move(value));
                } else if (name == "href" && (tag_name == "a" || tag_name == "area" || tag_name == "link")) {
                    href = std::move(value);
                } else if (name == "src" &&
                           (tag_name == "img" || tag_name == "script" || tag_name == "iframe" ||
                            tag_name == "frame" || tag_name == "audio" || tag_name == "video" ||
                            tag_name == "track" || tag_name == "source" || tag_name == "embed" ||
                            tag_name == "input")) {
                    src = std::move(value);
                } else if ((name == "srcset" && (tag_name == "img" || tag_name == "source")) ||
                           (name == "imagesrcset" && tag_name == "link")) {
                    srcset = std::move(value);
                } else if (name == "poster" && tag_name == "video") {
                    poster = std::move(value);
                } else if (name == "data" && tag_name == "object") {
                    object_data = std::move(value);
                }
            }
            if (!href.empty()) {
                add_link(std::move(href), source_line_number, false);
            }
            if (!src.empty()) {
                add_link(std::move(src), source_line_number, tag_name == "img");
            }
            if (!srcset.empty()) {
                auto candidates = parse_srcset_candidates(srcset, remaining_references, cancellation,
                                                           references_truncated, cancelled);
                if (cancelled) {
                    return links;
                }
                for (auto& candidate : candidates) {
                    add_link(std::move(candidate), source_line_number, true);
                }
            }
            if (!poster.empty()) {
                add_link(std::move(poster), source_line_number, true);
            }
            if (!object_data.empty()) {
                add_link(std::move(object_data), source_line_number, false);
            }
        }
        index = end + 1U;
    }
    return links;
}

[[nodiscard]] std::optional<std::string> read_bounded_file(const std::filesystem::path& path,
                                                           std::size_t maximum_bytes) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return std::nullopt;
    }
    std::string contents;
    contents.reserve(std::min<std::size_t>(maximum_bytes, 64U * 1024U));
    std::array<char, 8192> buffer{};
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count > 0) {
            const auto amount = static_cast<std::size_t>(count);
            if (amount > maximum_bytes - contents.size()) {
                return std::nullopt;
            }
            contents.append(buffer.data(), amount);
        }
    }
    if (!input.eof()) {
        return std::nullopt;
    }
    return contents;
}

[[nodiscard]] ResolvedPath
resolve_project_path(std::string path, const ProjectEntry& source, const std::vector<ProjectEntry>& entries,
                     const std::map<std::string, std::size_t>& exact_entries,
                     const std::map<std::string, std::vector<std::size_t>>& folded_entries) {
    if (path.empty()) {
        return {.entry_index = exact_entries.at(source.exact_key), .relative_key = source.exact_key};
    }
    std::replace(path.begin(), path.end(), '\\', '/');
    const bool root_relative = !path.empty() && path.front() == '/';
    std::vector<std::string> components;
    if (!root_relative) {
        for (const auto& component : source.relative_path.parent_path()) {
            const auto text = path_text(component);
            if (!text.empty() && text != ".") {
                components.push_back(text);
            }
        }
    }
    std::size_t start = root_relative ? 1U : 0U;
    while (start <= path.size()) {
        const auto end = path.find('/', start);
        const auto component =
            path.substr(start, end == std::string::npos ? path.size() - start : end - start);
        if (component.empty() || component == ".") {
            // Empty path components and current-directory markers do not change the target.
        } else if (component == "..") {
            if (components.empty()) {
                return {std::nullopt, false, false, true, {}};
            }
            components.pop_back();
        } else {
            components.push_back(component);
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1U;
    }
    std::string key;
    for (const auto& component : components) {
        if (!key.empty()) {
            key.push_back('/');
        }
        key += component;
    }
    const auto exact = exact_entries.find(key);
    if (exact != exact_entries.end()) {
        return {exact->second, false, false, false, key};
    }
    const auto folded = folded_entries.find(folded_path(key));
    if (folded == folded_entries.end()) {
        return {std::nullopt, false, false, false, std::move(key)};
    }
    if (folded->second.size() != 1U) {
        return {std::nullopt, false, true, false, std::move(key)};
    }
    const auto found = folded->second.front();
    return {found, true, false, false, entries[found].exact_key};
}

[[nodiscard]] bool is_markdown_fragment_target(const ProjectEntry& entry) { return entry.markdown; }

} // namespace

OperationResult<MarkdownAssetAuditReport> audit_markdown_project(const std::filesystem::path& root,
                                                                 const MarkdownAssetAuditOptions& options,
                                                                 std::stop_token cancellation) {
    if (options.maximum_markdown_files == 0U ||
        options.maximum_markdown_files > kMarkdownAssetAuditMaximumFiles ||
        options.maximum_directory_entries == 0U ||
        options.maximum_directory_entries > kMarkdownAssetAuditMaximumEntries ||
        options.maximum_markdown_file_bytes == 0U ||
        options.maximum_markdown_file_bytes > kMarkdownAssetAuditMaximumFileBytes ||
        options.maximum_total_markdown_bytes == 0U ||
        options.maximum_total_markdown_bytes > kMarkdownAssetAuditMaximumTotalBytes ||
        options.maximum_lines == 0U || options.maximum_lines > kMarkdownAssetAuditMaximumLines ||
        options.maximum_findings == 0U || options.maximum_findings > kMarkdownAssetAuditMaximumFindings ||
        options.maximum_references == 0U ||
        options.maximum_references > kMarkdownAssetAuditMaximumReferences) {
        return invalid_input("Audit limits must be positive and within the documented safety caps.");
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Markdown project audit was cancelled."};
    }
    std::error_code error;
    const auto canonical_root = std::filesystem::canonical(root, error);
    if (error) {
        return OperationError{error == std::errc::permission_denied ? OperationErrorCode::permission_denied
                                                                    : OperationErrorCode::not_found,
                              "The documentation project directory could not be opened."};
    }
    if (!std::filesystem::is_directory(canonical_root, error) || error) {
        return invalid_input("The audit root must be an existing directory.");
    }

    MarkdownAssetAuditReport report;
    std::vector<ProjectEntry> entries;
    std::vector<std::filesystem::path> pending_directories{canonical_root};
    std::size_t visited_entries = 0;
    bool tree_complete = true;
    while (!pending_directories.empty()) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Markdown project audit was cancelled."};
        }
        auto directory = std::move(pending_directories.back());
        pending_directories.pop_back();
        std::vector<std::filesystem::directory_entry> children;
        std::filesystem::directory_iterator iterator(directory, error);
        if (error) {
            tree_complete = false;
            report.limitations.push_back("A directory could not be read: " +
                                         path_text(directory.lexically_relative(canonical_root)));
            error.clear();
            continue;
        }
        const std::filesystem::directory_iterator end;
        while (iterator != end) {
            if (cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "Markdown project audit was cancelled."};
            }
            if (++visited_entries > options.maximum_directory_entries) {
                return invalid_input("The project exceeds the configured directory-entry limit.");
            }
            children.push_back(*iterator);
            iterator.increment(error);
            if (error) {
                tree_complete = false;
                report.limitations.push_back("A directory listing was incomplete: " +
                                             path_text(directory.lexically_relative(canonical_root)));
                error.clear();
                break;
            }
        }
        std::sort(children.begin(), children.end(), [](const auto& left, const auto& right) {
            return path_text(left.path().filename()) < path_text(right.path().filename());
        });
        for (const auto& child : children) {
            const auto status = child.symlink_status(error);
            if (error) {
                tree_complete = false;
                report.limitations.push_back("An entry could not be inspected: " +
                                             path_text(child.path().lexically_relative(canonical_root)));
                error.clear();
                continue;
            }
            if (std::filesystem::is_symlink(status)) {
                tree_complete = false;
                report.limitations.push_back("A symbolic link was skipped: " +
                                             path_text(child.path().lexically_relative(canonical_root)));
                continue;
            }
            const auto relative = child.path().lexically_relative(canonical_root);
            const auto name = lowercase_ascii(path_text(child.path().filename()));
            const bool is_directory = std::filesystem::is_directory(status);
            if (is_directory && is_skipped_directory(name)) {
                continue;
            }
            if (!is_directory && !std::filesystem::is_regular_file(status)) {
                continue;
            }
            ProjectEntry entry;
            entry.absolute_path = child.path();
            entry.relative_path = relative;
            entry.relative_text = path_text(relative);
            entry.exact_key = entry.relative_text;
            entry.folded_key = folded_path(entry.exact_key);
            entry.directory = is_directory;
            entry.markdown = !is_directory && has_extension(child.path(), kMarkdownExtensions);
            entry.image = !is_directory && is_image_path(child.path());
            entries.push_back(std::move(entry));
            if (is_directory) {
                pending_directories.push_back(child.path());
            }
        }
    }
    std::sort(entries.begin(), entries.end(),
              [](const auto& left, const auto& right) { return left.exact_key < right.exact_key; });

    std::map<std::string, std::size_t> exact_entries;
    std::map<std::string, std::vector<std::size_t>> folded_entries;
    std::vector<std::size_t> markdown_entries;
    std::vector<std::size_t> image_entries;
    for (std::size_t index = 0; index < entries.size(); ++index) {
        exact_entries.emplace(entries[index].exact_key, index);
        folded_entries[entries[index].folded_key].push_back(index);
        if (entries[index].markdown) {
            markdown_entries.push_back(index);
        }
        if (entries[index].image) {
            image_entries.push_back(index);
        }
    }
    if (markdown_entries.size() > options.maximum_markdown_files) {
        return invalid_input("The project exceeds the configured Markdown-file limit.");
    }
    if (markdown_entries.empty()) {
        report.limitations.push_back("No supported Markdown files were found in the project.");
    }
    report.image_assets_scanned = image_entries.size();

    std::vector<MarkdownDocument> documents;
    documents.reserve(markdown_entries.size());
    std::size_t total_bytes = 0;
    std::size_t total_lines = 0;
    bool all_documents_loaded = tree_complete;
    for (const auto entry_index : markdown_entries) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Markdown project audit was cancelled."};
        }
        const auto& entry = entries[entry_index];
        const auto remaining = options.maximum_total_markdown_bytes - total_bytes;
        const auto file_limit = std::min(options.maximum_markdown_file_bytes, remaining);
        auto contents = read_bounded_file(entry.absolute_path, file_limit);
        if (!contents.has_value()) {
            all_documents_loaded = false;
            report.limitations.push_back("A Markdown file was unreadable or exceeded a byte limit: " +
                                         entry.relative_text);
            continue;
        }
        if (!is_valid_utf8(*contents)) {
            all_documents_loaded = false;
            report.limitations.push_back("A Markdown file is not valid UTF-8 and was skipped: " +
                                         entry.relative_text);
            continue;
        }
        total_bytes += contents->size();
        MarkdownDocument document;
        document.entry_index = entry_index;
        bool lines_truncated = false;
        document.lines = visible_markdown_lines(*contents, options.maximum_lines - total_lines, cancellation,
                                                lines_truncated);
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Markdown project audit was cancelled."};
        }
        total_lines += document.lines.size();
        document.anchors_complete = !lines_truncated;
        ++report.markdown_files_scanned;
        collect_heading_anchors(document);
        documents.push_back(std::move(document));
        if (lines_truncated) {
            all_documents_loaded = false;
            report.limitations.push_back("Markdown content exceeded the configured total line limit.");
            break;
        }
    }

    std::map<std::size_t, std::size_t> document_by_entry;
    for (std::size_t index = 0; index < documents.size(); ++index) {
        document_by_entry.emplace(documents[index].entry_index, index);
    }

    const auto add_finding = [&](MarkdownAssetFinding finding) {
        if (report.findings.size() < options.maximum_findings) {
            report.findings.push_back(std::move(finding));
        } else {
            report.findings_truncated = true;
        }
    };
    std::set<std::size_t> used_image_entries;
    std::set<std::size_t> incomplete_anchor_limit_reported;
    std::vector<std::vector<LinkReference>> links_by_document;
    links_by_document.reserve(documents.size());
    std::size_t remaining_definitions = options.maximum_references;
    std::size_t remaining_references = options.maximum_references;
    bool reference_limit_reported = false;
    for (auto& document : documents) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Markdown project audit was cancelled."};
        }
        const auto& source = entries[document.entry_index];
        for (std::size_t line_index = 0; line_index < document.lines.size(); ++line_index) {
            const auto& line = document.lines[line_index];
            std::string label;
            std::optional<std::string> destination;
            if (!parse_reference_definition(line.text, label, destination)) {
                continue;
            }
            if (!destination.has_value() && line_index + 1U < document.lines.size()) {
                auto continuation = remove_quote_prefix(document.lines[line_index + 1U].text);
                std::size_t indentation = 0;
                while (indentation < continuation.size() && continuation[indentation] == ' ' &&
                       indentation < 4U) {
                    ++indentation;
                }
                if (indentation > 0U && indentation <= 3U) {
                    destination = parse_reference_destination(continuation.substr(indentation));
                    if (destination.has_value()) {
                        document.definition_lines.insert(document.lines[line_index + 1U].number);
                    }
                }
            }
            if (!destination.has_value()) {
                continue;
            }
            document.definition_lines.insert(line.number);
            if (remaining_definitions == 0U) {
                report.references_truncated = true;
                all_documents_loaded = false;
                if (!reference_limit_reported) {
                    report.limitations.push_back(
                        "Reference definitions exceeded the configured reference limit.");
                    reference_limit_reported = true;
                }
                continue;
            }
            --remaining_definitions;
            const auto [definition, inserted] = document.definitions.emplace(label, *destination);
            if (!inserted) {
                add_finding({MarkdownAssetFindingKind::duplicate_reference, source.relative_text, label,
                             line.number, "The reference label is defined more than once in this file."});
            }
            static_cast<void>(definition);
        }
        bool links_truncated = false;
        bool parser_cancelled = false;
        const auto joined = join_markdown_lines(document);
        auto links = parse_markdown_links(document, joined, remaining_references, links_truncated,
                                          cancellation, parser_cancelled);
        if (parser_cancelled || cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Markdown project audit was cancelled."};
        }
        auto html_links = parse_html_references(document, joined, remaining_references, links_truncated,
                                                cancellation, parser_cancelled);
        if (parser_cancelled || cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Markdown project audit was cancelled."};
        }
        if (links_truncated) {
            report.references_truncated = true;
            all_documents_loaded = false;
            if (!reference_limit_reported) {
                report.limitations.push_back("Link references exceeded the configured reference limit.");
                reference_limit_reported = true;
            }
        }
        links.insert(links.end(), std::make_move_iterator(html_links.begin()),
                     std::make_move_iterator(html_links.end()));
        links_by_document.push_back(std::move(links));
        std::vector<SourceLine>().swap(document.lines);
        document.definitions.clear();
        document.definition_lines.clear();
    }

    for (std::size_t document_index = 0; document_index < documents.size(); ++document_index) {
        const auto& document = documents[document_index];
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Markdown project audit was cancelled."};
        }
        const auto& source = entries[document.entry_index];
        std::map<std::string, std::size_t> local_reference_counts;
        for (const auto& link : links_by_document[document_index]) {
            if (cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "Markdown project audit was cancelled."};
            }
            ++report.references_scanned;
            std::string_view destination(link.destination);
            if (destination.empty() || is_scheme_or_network_path(destination)) {
                continue;
            }
            const auto fragment_position = destination.find('#');
            const auto fragment_raw = fragment_position == std::string_view::npos
                                          ? std::string_view{}
                                          : destination.substr(fragment_position + 1U);
            auto path_raw = fragment_position == std::string_view::npos
                                ? destination
                                : destination.substr(0U, fragment_position);
            const auto query_position = path_raw.find('?');
            if (query_position != std::string_view::npos) {
                path_raw = path_raw.substr(0U, query_position);
            }
            const auto decoded_path = percent_decode(path_raw);
            const auto decoded_fragment = percent_decode(fragment_raw);
            if (!decoded_path.has_value() || !decoded_fragment.has_value()) {
                add_finding({link.image ? MarkdownAssetFindingKind::missing_image
                                        : MarkdownAssetFindingKind::broken_relative_link,
                             source.relative_text, link.destination, link.line,
                             "The target contains an invalid percent escape or encoded null byte."});
                continue;
            }
            const auto resolved =
                resolve_project_path(*decoded_path, source, entries, exact_entries, folded_entries);
            const auto is_image_reference = link.image || is_image_path(std::filesystem::path(*decoded_path));
            const auto missing_kind = is_image_reference ? MarkdownAssetFindingKind::missing_image
                                                         : MarkdownAssetFindingKind::broken_relative_link;
            if (resolved.escaped_root) {
                add_finding({missing_kind, source.relative_text, link.destination, link.line,
                             "The relative target escapes the documentation project root."});
                continue;
            }
            if (!resolved.entry_index.has_value()) {
                const auto detail = resolved.ambiguous
                                        ? "The target matches multiple paths with different capitalization."
                                        : "The relative target does not exist in the project.";
                add_finding({missing_kind, source.relative_text, link.destination, link.line, detail});
                continue;
            }
            const auto target_index = *resolved.entry_index;
            const auto& target_entry = entries[target_index];
            if (target_entry.image) {
                used_image_entries.insert(target_index);
            }
            if (resolved.case_mismatch) {
                add_finding({MarkdownAssetFindingKind::path_case_mismatch, source.relative_text,
                             link.destination, link.line,
                             "The target's capitalization differs from the actual path: " +
                                 target_entry.relative_text});
            }
            const auto duplicate_key = target_entry.exact_key + "#" + *decoded_fragment;
            if (++local_reference_counts[duplicate_key] == 2U) {
                add_finding({MarkdownAssetFindingKind::duplicate_reference, source.relative_text,
                             link.destination, link.line,
                             "This file references the same local target more than once."});
            }
            if (!decoded_fragment->empty() && is_markdown_fragment_target(target_entry)) {
                const auto target_document = document_by_entry.find(target_index);
                if (target_document == document_by_entry.end()) {
                    if (incomplete_anchor_limit_reported.insert(target_index).second) {
                        report.limitations.push_back(
                            "An anchor could not be checked in an unreadable or unscanned Markdown file: " +
                            target_entry.relative_text);
                    }
                } else {
                    const auto& target = documents[target_document->second];
                    if (!target.anchors_complete) {
                        if (incomplete_anchor_limit_reported.insert(target_index).second) {
                            report.limitations.push_back("An anchor could not be checked in Markdown content "
                                                         "beyond the configured line "
                                                         "limit: " +
                                                         target_entry.relative_text);
                        }
                    } else if (!target.anchors.contains(*decoded_fragment)) {
                        add_finding({MarkdownAssetFindingKind::missing_anchor, source.relative_text,
                                     link.destination, link.line,
                                     "The target Markdown file does not define the requested heading or HTML "
                                     "anchor."});
                    }
                }
            }
        }
    }

    if (all_documents_loaded) {
        for (const auto entry_index : image_entries) {
            if (!used_image_entries.contains(entry_index)) {
                add_finding({MarkdownAssetFindingKind::unused_asset, entries[entry_index].relative_text,
                             entries[entry_index].relative_text, 0U,
                             "No scanned Markdown image or link reference uses this image asset."});
            }
        }
    } else if (!image_entries.empty()) {
        report.limitations.push_back(
            "Unused-image analysis was skipped because not all Markdown files were scanned.");
    }

    std::sort(report.findings.begin(), report.findings.end(), [](const auto& left, const auto& right) {
        if (left.source_path != right.source_path) {
            return left.source_path < right.source_path;
        }
        if (left.line != right.line) {
            return left.line < right.line;
        }
        if (left.kind != right.kind) {
            return left.kind < right.kind;
        }
        return left.target < right.target;
    });
    std::sort(report.limitations.begin(), report.limitations.end());
    report.limitations.erase(std::unique(report.limitations.begin(), report.limitations.end()),
                             report.limitations.end());
    return report;
}

std::string_view to_string(MarkdownAssetFindingKind kind) noexcept {
    switch (kind) {
    case MarkdownAssetFindingKind::missing_image:
        return "missing_image";
    case MarkdownAssetFindingKind::broken_relative_link:
        return "broken_relative_link";
    case MarkdownAssetFindingKind::path_case_mismatch:
        return "path_case_mismatch";
    case MarkdownAssetFindingKind::missing_anchor:
        return "missing_anchor";
    case MarkdownAssetFindingKind::unused_asset:
        return "unused_asset";
    case MarkdownAssetFindingKind::duplicate_reference:
        return "duplicate_reference";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
