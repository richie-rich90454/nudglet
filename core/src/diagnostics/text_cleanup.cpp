// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/text_cleanup.h"

#include <unicode/uchar.h>
#include <unicode/utf8.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

using Line = std::u32string;

struct CleanLine {
    Line text;
    bool code{};
    bool structural{};
};

void append_code_point(std::string& output, UChar32 code_point) {
    std::array<std::uint8_t, U8_MAX_LENGTH> encoded{};
    int32_t length = 0;
    U8_APPEND_UNSAFE(encoded.data(), length, static_cast<std::uint32_t>(code_point));
    output.append(reinterpret_cast<const char*>(encoded.data()), static_cast<std::size_t>(length));
}

[[nodiscard]] std::size_t leading_spaces(const Line& line) noexcept {
    return static_cast<std::size_t>(
        std::distance(line.begin(), std::find_if(line.begin(), line.end(),
                                                 [](char32_t code_point) { return code_point != U' '; })));
}

[[nodiscard]] std::size_t leading_indent_columns(const Line& line) noexcept {
    std::size_t index = 0;
    std::size_t columns = 0;
    while (index < line.size() && (line[index] == U' ' || line[index] == U'\t')) {
        if (line[index] == U' ') {
            ++columns;
        } else {
            columns += 4U - columns % 4U;
        }
        ++index;
    }
    return columns;
}

[[nodiscard]] bool starts_with_fence(const Line& line, char32_t& fence_character,
                                     std::size_t& fence_length) noexcept {
    const auto start = leading_spaces(line);
    if (start >= line.size()) {
        return false;
    }
    const auto marker = line[start];
    if (marker != U'`' && marker != U'~') {
        return false;
    }
    auto end = start;
    while (end < line.size() && line[end] == marker) {
        ++end;
    }
    fence_length = end - start;
    if (fence_length < 3) {
        return false;
    }
    fence_character = marker;
    return true;
}

[[nodiscard]] bool is_fence_closer(const Line& line, std::size_t marker_end) noexcept {
    return std::all_of(line.begin() + static_cast<std::ptrdiff_t>(marker_end), line.end(),
                       [](char32_t code_point) { return code_point == U' ' || code_point == U'\t'; });
}

[[nodiscard]] bool is_bullet_marker(char32_t code_point) noexcept {
    return code_point == U'-' || code_point == U'+' || code_point == U'*' || code_point == 0x2022 ||
           code_point == 0x25E6 || code_point == 0x25AA || code_point == 0x25CF;
}

[[nodiscard]] std::size_t list_marker_end(std::u32string_view line) noexcept {
    if (line.empty()) {
        return 0;
    }
    if (is_bullet_marker(line.front())) {
        return 1;
    }
    std::size_t end = 0;
    while (end < line.size() && line[end] >= U'0' && line[end] <= U'9') {
        ++end;
    }
    if (end == 0 || end + 1 > line.size() || (line[end] != U'.' && line[end] != U')')) {
        return 0;
    }
    return end + 1;
}

[[nodiscard]] bool is_list_line(std::u32string_view line) noexcept {
    const auto marker_end = list_marker_end(line);
    return marker_end != 0 && (marker_end == line.size() || line[marker_end] == U' ');
}

[[nodiscard]] bool is_markdown_list_line(const Line& line) noexcept {
    const auto start = leading_spaces(line);
    return start < line.size() && is_list_line(std::u32string_view(
                                      line.data() + static_cast<std::ptrdiff_t>(start), line.size() - start));
}

[[nodiscard]] bool is_table_separator_line(const Line& line) noexcept {
    const bool has_pipe = std::find(line.begin(), line.end(), U'|') != line.end();
    auto start = leading_spaces(line);
    auto end = line.size();
    while (end > start && line[end - 1] == U' ') {
        --end;
    }
    if (start < end && line[start] == U'|') {
        ++start;
    }
    if (start < end && line[end - 1] == U'|') {
        --end;
    }

    std::size_t cell_start = start;
    while (cell_start <= end) {
        auto cell_end = cell_start;
        while (cell_end < end && line[cell_end] != U'|') {
            ++cell_end;
        }
        auto trimmed_start = cell_start;
        auto trimmed_end = cell_end;
        while (trimmed_start < trimmed_end && line[trimmed_start] == U' ') {
            ++trimmed_start;
        }
        while (trimmed_end > trimmed_start && line[trimmed_end - 1] == U' ') {
            --trimmed_end;
        }
        if (trimmed_start < trimmed_end && line[trimmed_start] == U':') {
            ++trimmed_start;
        }
        if (trimmed_end > trimmed_start && line[trimmed_end - 1] == U':') {
            --trimmed_end;
        }
        if (trimmed_start < trimmed_end) {
            if (!std::all_of(line.begin() + static_cast<std::ptrdiff_t>(trimmed_start),
                             line.begin() + static_cast<std::ptrdiff_t>(trimmed_end),
                             [](char32_t code_point) { return code_point == U'-'; }) ||
                trimmed_end - trimmed_start < 3) {
                return false;
            }
        } else if (cell_start != start && cell_end != end) {
            return false;
        }
        if (cell_end == end) {
            break;
        }
        cell_start = cell_end + 1;
    }
    return has_pipe;
}

[[nodiscard]] bool has_markdown_table_pipe(const Line& line) noexcept {
    return std::find(line.begin(), line.end(), U'|') != line.end();
}

[[nodiscard]] std::vector<bool> identify_markdown_table_lines(const std::vector<Line>& lines) {
    std::vector<bool> table_lines(lines.size(), false);
    std::size_t index = 0;
    while (index < lines.size()) {
        if (!has_markdown_table_pipe(lines[index])) {
            ++index;
            continue;
        }
        const auto run_start = index;
        bool contains_separator = false;
        while (index < lines.size() && has_markdown_table_pipe(lines[index])) {
            contains_separator = contains_separator || is_table_separator_line(lines[index]);
            ++index;
        }
        if (contains_separator) {
            std::fill(table_lines.begin() + static_cast<std::ptrdiff_t>(run_start),
                      table_lines.begin() + static_cast<std::ptrdiff_t>(index), true);
        }
    }
    return table_lines;
}

[[nodiscard]] bool is_thematic_break(const Line& line) noexcept {
    auto start = leading_spaces(line);
    if (start == line.size() || (line[start] != U'-' && line[start] != U'_' && line[start] != U'*')) {
        return false;
    }
    const auto marker = line[start];
    std::size_t marker_count = 0;
    for (auto index = start; index < line.size(); ++index) {
        if (line[index] == marker) {
            ++marker_count;
        } else if (line[index] != U' ') {
            return false;
        }
    }
    return marker_count >= 3;
}

[[nodiscard]] bool is_structural_line(const Line& line) noexcept {
    const auto start = leading_spaces(line);
    if (start == line.size()) {
        return false;
    }
    const std::u32string_view content(line.data() + static_cast<std::ptrdiff_t>(start), line.size() - start);
    if (is_list_line(content)) {
        return true;
    }
    if (content.front() == U'>') {
        return true;
    }
    if (content.front() == U'#') {
        auto marker_end = std::size_t{0};
        while (marker_end < content.size() && content[marker_end] == U'#') {
            ++marker_end;
        }
        if (marker_end <= 6 && (marker_end == content.size() || content[marker_end] == U' ')) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool is_artifact(char32_t code_point) noexcept {
    return code_point == 0x00AD || code_point == 0x200B || code_point == 0x2060 || code_point == 0xFEFF;
}

[[nodiscard]] char32_t normalized_quote(char32_t code_point) noexcept {
    switch (code_point) {
    case 0x2018:
    case 0x2019:
    case 0x201A:
    case 0x201B:
        return U'\'';
    case 0x201C:
    case 0x201D:
    case 0x201E:
    case 0x201F:
        return U'"';
    default:
        return code_point;
    }
}

[[nodiscard]] Line normalize_line(const Line& source, const TextCleanupOptions& options, std::size_t& changes,
                                  bool preserve_indentation = false) {
    Line mapped;
    mapped.reserve(source.size());
    std::size_t initial_spaces = 0;
    bool at_start = true;
    for (auto code_point : source) {
        if (options.remove_copied_formatting_artifacts && is_artifact(code_point)) {
            ++changes;
            continue;
        }
        if (options.quote_style == QuoteStyle::straight) {
            const auto quote = normalized_quote(code_point);
            if (quote != code_point) {
                code_point = quote;
                ++changes;
            }
        }
        if (u_isUWhiteSpace(static_cast<UChar32>(code_point))) {
            if (code_point != U' ') {
                ++changes;
            }
            code_point = U' ';
        }
        if (code_point == U' ') {
            if (at_start) {
                ++initial_spaces;
                continue;
            }
            if (!mapped.empty() && mapped.back() == U' ') {
                ++changes;
                continue;
            }
        } else {
            at_start = false;
        }
        mapped.push_back(code_point);
    }

    while (!mapped.empty() && mapped.back() == U' ') {
        mapped.pop_back();
        ++changes;
    }
    if (mapped.empty()) {
        changes += initial_spaces;
        return mapped;
    }

    const bool explicit_bullet = mapped.front() == 0x2022 || mapped.front() == 0x25E6 ||
                                 mapped.front() == 0x25AA || mapped.front() == 0x25CF;
    if (explicit_bullet) {
        mapped.front() = U'-';
        ++changes;
    }
    if (explicit_bullet && mapped.size() > 1 && mapped[1] != U' ') {
        mapped.insert(mapped.begin() + 1, U' ');
        ++changes;
    }

    const bool structural = is_structural_line(mapped);
    if (structural || preserve_indentation) {
        mapped.insert(mapped.begin(), initial_spaces, U' ');
    } else {
        changes += initial_spaces;
    }
    return mapped;
}

[[nodiscard]] std::vector<bool> identify_code_lines(const std::vector<Line>& lines) {
    std::vector<bool> code_lines(lines.size(), false);
    bool inside_fence = false;
    char32_t active_fence = 0;
    std::size_t active_fence_length = 0;
    for (std::size_t index = 0; index < lines.size(); ++index) {
        char32_t fence_character = 0;
        std::size_t fence_length = 0;
        const bool fence_line = starts_with_fence(lines[index], fence_character, fence_length);
        if (inside_fence) {
            code_lines[index] = true;
            const auto marker_end = leading_spaces(lines[index]) + fence_length;
            if (fence_line && fence_character == active_fence && fence_length >= active_fence_length &&
                is_fence_closer(lines[index], marker_end)) {
                inside_fence = false;
            }
        } else if (fence_line) {
            code_lines[index] = true;
            inside_fence = true;
            active_fence = fence_character;
            active_fence_length = fence_length;
        } else if (leading_indent_columns(lines[index]) >= 4) {
            code_lines[index] = true;
        }
    }
    return code_lines;
}

[[nodiscard]] std::vector<bool> identify_list_fence_lines(const std::vector<Line>& lines,
                                                          const std::vector<bool>& code_lines) {
    std::vector<bool> list_fence_lines(lines.size(), false);
    bool inside_fence = false;
    bool inside_list_fence = false;
    char32_t active_fence = 0;
    std::size_t active_fence_length = 0;
    for (std::size_t index = 0; index < lines.size(); ++index) {
        char32_t fence_character = 0;
        std::size_t fence_length = 0;
        const bool fence_line = starts_with_fence(lines[index], fence_character, fence_length);
        if (inside_fence) {
            list_fence_lines[index] = inside_list_fence;
            const auto marker_end = leading_spaces(lines[index]) + fence_length;
            if (fence_line && fence_character == active_fence && fence_length >= active_fence_length &&
                is_fence_closer(lines[index], marker_end)) {
                inside_fence = false;
                inside_list_fence = false;
            }
        } else if (code_lines[index] && fence_line) {
            inside_fence = true;
            active_fence = fence_character;
            active_fence_length = fence_length;
            const auto indentation = leading_spaces(lines[index]);
            inside_list_fence = indentation > 0 && indentation < 4;
            list_fence_lines[index] = inside_list_fence;
        }
    }
    return list_fence_lines;
}

} // namespace

OperationResult<TextCleanupReport> cleanup_text(std::string_view text, const TextCleanupOptions& options) {
    if (text.size() > kTextCleanupMaximumInputBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Text Cleanup accepts up to 1 MiB of UTF-8 text per operation."};
    }

    std::vector<Line> lines;
    Line current_line;
    const auto byte_length = static_cast<int32_t>(text.size());
    const auto* utf8 = reinterpret_cast<const std::uint8_t*>(text.data());
    int32_t offset = 0;
    bool ended_with_line_break = false;
    std::size_t changes = 0;
    const auto finish_line = [&]() {
        if (lines.size() >= kTextCleanupMaximumLines) {
            return false;
        }
        lines.push_back(std::move(current_line));
        current_line = {};
        return true;
    };
    while (offset < byte_length) {
        const auto byte_offset = offset;
        UChar32 code_point = 0;
        U8_NEXT(utf8, offset, byte_length, code_point);
        if (code_point < 0) {
            return OperationError{
                OperationErrorCode::invalid_input,
                "Text Cleanup requires valid UTF-8 text; an invalid sequence starts at byte " +
                    std::to_string(byte_offset) + "."};
        }
        if (code_point == '\r') {
            if (offset < byte_length && utf8[offset] == '\n') {
                ++offset;
            }
            if (!finish_line()) {
                return OperationError{OperationErrorCode::invalid_input,
                                      "Text Cleanup accepts up to 100,000 lines per operation."};
            }
            ended_with_line_break = true;
            ++changes;
            continue;
        }
        if (code_point == '\n' || code_point == 0x85 || code_point == 0x2028 || code_point == 0x2029) {
            if (!finish_line()) {
                return OperationError{OperationErrorCode::invalid_input,
                                      "Text Cleanup accepts up to 100,000 lines per operation."};
            }
            if (code_point == 0x2029) {
                if (!finish_line()) {
                    return OperationError{OperationErrorCode::invalid_input,
                                          "Text Cleanup accepts up to 100,000 lines per operation."};
                }
            }
            ended_with_line_break = true;
            if (code_point != '\n') {
                ++changes;
            }
            continue;
        }
        ended_with_line_break = false;
        current_line.push_back(static_cast<char32_t>(code_point));
    }
    if (!ended_with_line_break || lines.empty()) {
        if (!finish_line()) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Text Cleanup accepts up to 100,000 lines per operation."};
        }
    }

    const auto code_lines = identify_code_lines(lines);
    const auto list_fence_lines = identify_list_fence_lines(lines, code_lines);
    const auto table_lines = identify_markdown_table_lines(lines);
    std::vector<CleanLine> normalized_lines;
    normalized_lines.reserve(lines.size());
    bool in_list_item = false;
    for (std::size_t index = 0; index < lines.size(); ++index) {
        if (code_lines[index]) {
            normalized_lines.push_back(CleanLine{std::move(lines[index]), true, true});
            if (!list_fence_lines[index]) {
                in_list_item = false;
            }
            continue;
        }
        const auto indentation = leading_spaces(lines[index]);
        const bool source_list_line = is_markdown_list_line(lines[index]);
        const bool list_continuation =
            in_list_item && indentation > 0 && indentation < 4 && !lines[index].empty() && !source_list_line;
        auto cleaned_line = normalize_line(lines[index], options, changes, list_continuation);
        const bool cleaned_line_is_empty = cleaned_line.empty();
        const bool structural = is_structural_line(cleaned_line) || table_lines[index] ||
                                is_thematic_break(cleaned_line) || list_continuation;
        if (cleaned_line.empty() && !normalized_lines.empty() && normalized_lines.back().text.empty() &&
            !normalized_lines.back().code) {
            ++changes;
            continue;
        }
        if (options.remove_consecutive_duplicate_lines && !cleaned_line.empty() &&
            !normalized_lines.empty() && !normalized_lines.back().code &&
            !normalized_lines.back().text.empty() && cleaned_line == normalized_lines.back().text &&
            !table_lines[index]) {
            ++changes;
            in_list_item = source_list_line || list_continuation;
            continue;
        }
        normalized_lines.push_back(CleanLine{std::move(cleaned_line), false, structural});
        if (!cleaned_line_is_empty) {
            in_list_item = source_list_line || list_continuation;
        }
    }

    std::vector<CleanLine> joined_lines;
    joined_lines.reserve(normalized_lines.size());
    for (std::size_t index = 0; index < normalized_lines.size(); ++index) {
        auto line = std::move(normalized_lines[index]);
        while (options.join_wrapped_lines && !line.code && !line.structural && !line.text.empty() &&
               index + 1 < normalized_lines.size() && !normalized_lines[index + 1].code &&
               !normalized_lines[index + 1].structural && !normalized_lines[index + 1].text.empty()) {
            line.text.push_back(U' ');
            line.text.append(normalized_lines[index + 1].text);
            ++index;
            ++changes;
        }
        joined_lines.push_back(std::move(line));
    }

    std::string cleaned;
    cleaned.reserve(text.size());
    for (std::size_t index = 0; index < joined_lines.size(); ++index) {
        for (const auto code_point : joined_lines[index].text) {
            append_code_point(cleaned, static_cast<UChar32>(code_point));
        }
        if (index + 1 < joined_lines.size() || ended_with_line_break) {
            cleaned.push_back('\n');
        }
    }

    const auto output_bytes = cleaned.size();
    return TextCleanupReport{std::move(cleaned), text.size(), output_bytes, changes};
}

} // namespace nudglet::diagnostics
