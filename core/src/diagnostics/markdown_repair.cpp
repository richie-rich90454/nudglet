// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/markdown_repair.h"

#include <unicode/utf8.h>

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace nudglet::diagnostics {
namespace {

struct Line {
    std::string text;
    std::string ending;
    std::size_t offset{};
};

struct Fence {
    char marker{};
    std::size_t length{};
    std::size_t quote_depth{};
    std::size_t marker_offset{};
    std::string prefix;
};

[[nodiscard]] bool ascii_space(char value) noexcept { return value == ' ' || value == '\t'; }

[[nodiscard]] std::string_view trim(std::string_view value) noexcept {
    while (!value.empty() && ascii_space(value.front())) {
        value.remove_prefix(1);
    }
    while (!value.empty() && ascii_space(value.back())) {
        value.remove_suffix(1);
    }
    return value;
}

[[nodiscard]] bool starts_with(std::string_view value, std::string_view prefix) noexcept {
    return value.size() >= prefix.size() && value.substr(0, prefix.size()) == prefix;
}

[[nodiscard]] std::optional<Fence> fence_marker(std::string_view line) {
    std::size_t index = 0;
    while (index < line.size() && line[index] == ' ' && index < 4U) {
        ++index;
    }
    if (index > 3U) {
        return std::nullopt;
    }

    std::size_t quote_depth = 0;
    while (index < line.size() && line[index] == '>') {
        ++quote_depth;
        ++index;
        if (index < line.size() && (line[index] == ' ' || line[index] == '\t')) {
            ++index;
        }
    }
    std::size_t container_indent = 0;
    while (index < line.size() && line[index] == ' ') {
        ++container_indent;
        ++index;
    }
    if (container_indent > 3U || index == line.size() || (line[index] != '`' && line[index] != '~')) {
        return std::nullopt;
    }
    const auto marker = line[index];
    const auto begin = index;
    while (index < line.size() && line[index] == marker) {
        ++index;
    }
    if (index - begin < 3U) {
        return std::nullopt;
    }
    if (marker == '`' && line.find('`', index) != std::string_view::npos) {
        return std::nullopt;
    }
    return Fence{marker, index - begin, quote_depth, begin, std::string(line.substr(0, begin))};
}

[[nodiscard]] bool closes_fence(std::string_view line, const Fence& fence) {
    const auto marker = fence_marker(line);
    if (!marker.has_value() || marker->marker != fence.marker || marker->length < fence.length ||
        marker->quote_depth != fence.quote_depth) {
        return false;
    }
    const auto index = marker->marker_offset + marker->length;
    return trim(line.substr(index)).empty();
}

[[nodiscard]] bool is_list_marker(std::string_view line, std::size_t start) noexcept {
    if (start >= line.size()) {
        return false;
    }
    const auto first = line[start];
    if ((first == '-' || first == '+' || first == '*') && start + 1U < line.size() &&
        ascii_space(line[start + 1U])) {
        return true;
    }
    auto index = start;
    while (index < line.size() && std::isdigit(static_cast<unsigned char>(line[index])) != 0) {
        ++index;
    }
    return index > start && index + 1U < line.size() && (line[index] == '.' || line[index] == ')') &&
           ascii_space(line[index + 1U]);
}

[[nodiscard]] bool is_indented_code_line(std::string_view line) noexcept {
    std::size_t index = 0;
    std::size_t columns = 0;
    while (index < line.size() && (line[index] == ' ' || line[index] == '\t')) {
        columns = line[index] == '\t' ? ((columns / 4U) + 1U) * 4U : columns + 1U;
        ++index;
    }
    return columns >= 4U && !is_list_marker(line, index);
}

struct Cells {
    std::string indent;
    bool outer_left{};
    bool outer_right{};
    std::vector<std::string> values;
};

struct BacktickRun {
    std::size_t position{};
    std::size_t length{};
    bool paired{};
};

[[nodiscard]] bool is_escaped(std::string_view line, std::size_t position) noexcept {
    std::size_t backslashes = 0;
    while (position > 0U && line[position - 1U] == '\\') {
        --position;
        ++backslashes;
    }
    return (backslashes & 1U) != 0U;
}

[[nodiscard]] bool pair_inline_code_runs(std::vector<std::vector<BacktickRun>>& runs_by_line,
                                         const std::vector<bool>& protected_line,
                                         std::stop_token cancellation) {
    std::vector<std::pair<std::size_t, std::size_t>> region_runs;
    const auto pair_region = [&]() {
        std::unordered_map<std::size_t, std::size_t> next_by_length;
        std::vector<std::size_t> next_match(region_runs.size(), region_runs.size());
        for (std::size_t index = region_runs.size(); index > 0U; --index) {
            const auto token = index - 1U;
            if ((token & 0x3FFU) == 0U && cancellation.stop_requested()) {
                return false;
            }
            const auto [line, run] = region_runs[token];
            const auto length = runs_by_line[line][run].length;
            if (const auto found = next_by_length.find(length); found != next_by_length.end()) {
                next_match[token] = found->second;
            }
            next_by_length[length] = token;
        }
        for (std::size_t index = 0; index < region_runs.size();) {
            if ((index & 0x3FFU) == 0U && cancellation.stop_requested()) {
                return false;
            }
            const auto matching = next_match[index];
            if (matching == region_runs.size()) {
                ++index;
                continue;
            }
            const auto [open_line, open_run] = region_runs[index];
            const auto [close_line, close_run] = region_runs[matching];
            runs_by_line[open_line][open_run].paired = true;
            runs_by_line[close_line][close_run].paired = true;
            index = matching + 1U;
        }
        region_runs.clear();
        return true;
    };

    for (std::size_t line = 0; line < runs_by_line.size(); ++line) {
        if ((line & 0x3FFU) == 0U && cancellation.stop_requested()) {
            return false;
        }
        if (protected_line[line]) {
            if (!pair_region()) {
                return false;
            }
            continue;
        }
        for (std::size_t run = 0; run < runs_by_line[line].size(); ++run) {
            region_runs.emplace_back(line, run);
        }
    }
    return pair_region();
}

[[nodiscard]] bool is_table_delimiter_pipe(std::string_view line, std::size_t target) noexcept {
    bool escaped = false;
    std::size_t code_ticks = 0;
    for (std::size_t index = 0; index <= target && index < line.size(); ++index) {
        const auto character = line[index];
        if (index == target && character == '|' && !escaped && code_ticks == 0U) {
            return true;
        }
        if (character == '`' && !escaped) {
            std::size_t run = 1;
            while (index + run < line.size() && line[index + run] == '`') {
                ++run;
            }
            if (code_ticks == 0U) {
                code_ticks = run;
            } else if (code_ticks == run) {
                code_ticks = 0U;
            }
            index += run - 1U;
            escaped = false;
        } else if (character == '\\' && !escaped) {
            escaped = true;
        } else {
            escaped = false;
        }
    }
    return false;
}

[[nodiscard]] Cells split_table_cells(std::string_view line) {
    Cells result;
    std::size_t start = 0;
    while (start < line.size() && line[start] == ' ') {
        result.indent.push_back(line[start++]);
    }
    auto body = line.substr(start);
    if (!body.empty() && body.front() == '|') {
        result.outer_left = true;
        body.remove_prefix(1);
    }
    if (!body.empty()) {
        const auto last = body.find_last_not_of(" \t");
        if (last != std::string_view::npos && body[last] == '|' && is_table_delimiter_pipe(body, last)) {
            body = body.substr(0, last);
            result.outer_right = true;
        }
    }

    std::size_t cell_start = 0;
    bool escaped = false;
    std::size_t code_ticks = 0;
    for (std::size_t index = 0; index <= body.size(); ++index) {
        if (index == body.size() || (body[index] == '|' && !escaped && code_ticks == 0U)) {
            result.values.emplace_back(trim(body.substr(cell_start, index - cell_start)));
            cell_start = index + 1U;
            escaped = false;
            continue;
        }
        const auto character = body[index];
        if (character == '`' && !escaped) {
            std::size_t run = 1;
            while (index + run < body.size() && body[index + run] == '`') {
                ++run;
            }
            if (code_ticks == 0U) {
                code_ticks = run;
            } else if (code_ticks == run) {
                code_ticks = 0U;
            }
            index += run - 1U;
            escaped = false;
        } else if (character == '\\' && !escaped) {
            escaped = true;
        } else {
            escaped = false;
        }
    }
    if (result.values.size() > 1U && result.values.back().empty() && result.outer_right) {
        result.values.pop_back();
    }
    return result;
}

[[nodiscard]] bool separator_candidate(std::string_view line) noexcept {
    bool has_dash = false;
    for (const auto character : line) {
        if (character == '-') {
            has_dash = true;
        } else if (character != '|' && character != ':' && !ascii_space(character)) {
            return false;
        }
    }
    return has_dash;
}

[[nodiscard]] bool valid_separator_cell(std::string_view cell) noexcept {
    std::size_t dashes = 0;
    for (const auto character : cell) {
        if (character == '-') {
            ++dashes;
        } else if (character != ':') {
            return false;
        }
    }
    return dashes >= 3U;
}

[[nodiscard]] std::string compose_cells(const Cells& cells, const std::vector<std::string>& values) {
    std::string output = cells.indent;
    if (cells.outer_left) {
        output += "| ";
    }
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (index != 0U) {
            output += " | ";
        }
        output += values[index];
    }
    if (cells.outer_right) {
        output += " |";
    }
    return output;
}

[[nodiscard]] bool ascii_punctuation(char value) noexcept {
    const auto byte = static_cast<unsigned char>(value);
    return (byte >= 0x21U && byte <= 0x2FU) || (byte >= 0x3AU && byte <= 0x40U) ||
           (byte >= 0x5BU && byte <= 0x60U) || (byte >= 0x7BU && byte <= 0x7EU);
}

[[nodiscard]] std::string preferred_ending(const std::vector<Line>& lines) {
    for (const auto& line : lines) {
        if (!line.ending.empty()) {
            return line.ending;
        }
    }
    return "\n";
}

} // namespace

OperationResult<MarkdownRepairReport>
repair_markdown(std::string_view text, const MarkdownRepairOptions& options, std::stop_token cancellation) {
    if (text.size() > kMarkdownRepairMaximumInputBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Markdown Repair accepts up to 1 MiB of UTF-8 text per operation."};
    }
    if (text.size() > static_cast<std::size_t>(INT32_MAX)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The Markdown text is too large to inspect."};
    }
    const auto* utf8 = reinterpret_cast<const std::uint8_t*>(text.data());
    for (int32_t index = 0; index < static_cast<int32_t>(text.size());) {
        UChar32 code_point = 0;
        U8_NEXT(utf8, index, static_cast<int32_t>(text.size()), code_point);
        if (code_point < 0) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Markdown Repair requires valid UTF-8 input."};
        }
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The Markdown repair preview was cancelled."};
    }

    std::vector<Line> lines;
    lines.reserve(std::min(text.size() / 24U + 1U, kMarkdownRepairMaximumLines));
    std::size_t offset = 0;
    while (offset < text.size()) {
        const auto begin = offset;
        while (offset < text.size() && text[offset] != '\r' && text[offset] != '\n') {
            ++offset;
        }
        std::string ending;
        if (offset < text.size()) {
            const auto first = text[offset++];
            ending.push_back(first);
            if (first == '\r' && offset < text.size() && text[offset] == '\n') {
                ending.push_back(text[offset++]);
            }
        }
        lines.push_back(Line{std::string(text.substr(begin, (offset - begin) - ending.size())),
                             std::move(ending), begin});
        if (lines.size() > kMarkdownRepairMaximumLines) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Markdown Repair accepts at most 100,000 lines per operation."};
        }
        if ((lines.size() & 0x3FFU) == 0U && cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled,
                                  "The Markdown repair preview was cancelled."};
        }
    }
    if (text.empty()) {
        lines.push_back(Line{});
    }

    MarkdownRepairReport report;
    report.input_bytes = text.size();
    std::size_t preview_bytes = text.size();
    const auto can_grow_preview = [&](std::size_t growth) {
        return growth <= kMarkdownRepairMaximumOutputBytes - preview_bytes;
    };
    const auto replace_line_text = [&](Line& line, std::string replacement) {
        const auto growth =
            replacement.size() > line.text.size() ? replacement.size() - line.text.size() : 0U;
        if (!can_grow_preview(growth)) {
            return false;
        }
        if (replacement.size() >= line.text.size()) {
            preview_bytes += growth;
        } else {
            preview_bytes -= line.text.size() - replacement.size();
        }
        line.text = std::move(replacement);
        return true;
    };
    const auto output_limit_error = [] {
        return OperationError{OperationErrorCode::invalid_input,
                              "The Markdown repair preview would exceed the 4 MiB output limit."};
    };
    const auto add_finding = [&](MarkdownFindingKind kind, std::size_t line_index, std::size_t byte_length,
                                 bool repaired, std::string explanation) {
        if (report.findings.size() >= kMarkdownRepairMaximumFindings) {
            report.findings_truncated = true;
            if (repaired) {
                ++report.repair_count;
            }
            return;
        }
        const auto line_number = line_index + 1U;
        const auto byte_offset = line_index < lines.size() ? lines[line_index].offset : text.size();
        report.findings.push_back(
            MarkdownFinding{kind, byte_offset, byte_length, line_number, repaired, std::move(explanation)});
        if (repaired) {
            ++report.repair_count;
        }
    };

    std::vector<bool> protected_line(lines.size(), false);
    std::size_t front_matter_end = 0;
    if (!lines.empty()) {
        auto first = std::string_view(lines.front().text);
        if (starts_with(first, "\xEF\xBB\xBF")) {
            first.remove_prefix(3);
        }
        if (trim(first) == "---") {
            std::size_t closing = lines.size();
            for (std::size_t index = 1; index < lines.size(); ++index) {
                if ((index & 0x3FFU) == 0U && cancellation.stop_requested()) {
                    return OperationError{OperationErrorCode::cancelled,
                                          "The Markdown repair preview was cancelled."};
                }
                if (trim(lines[index].text) == "---" || trim(lines[index].text) == "...") {
                    closing = index;
                    break;
                }
            }
            // An unclosed horizontal rule at the start of a document is valid Markdown. Only
            // infer an unclosed front-matter block when its contents contain a top-level
            // key/value pair, which is the format this conservative validator supports.
            // This prevents ordinary prose or a list after a horizontal rule from being
            // swallowed into metadata and receiving a synthetic closing delimiter.
            bool has_top_level_key_value = false;
            if (closing == lines.size()) {
                for (std::size_t index = 1; index < lines.size(); ++index) {
                    if ((index & 0x3FFU) == 0U && cancellation.stop_requested()) {
                        return OperationError{OperationErrorCode::cancelled,
                                              "The Markdown repair preview was cancelled."};
                    }
                    const auto content = std::string_view(lines[index].text);
                    if (!content.empty() && (content.front() == ' ' || content.front() == '\t')) {
                        continue;
                    }
                    const auto value = trim(content);
                    if (value.empty() || value.front() == '#') {
                        continue;
                    }
                    const auto colon = value.find(':');
                    if (colon != std::string_view::npos && colon != 0U &&
                        (colon + 1U == value.size() || value[colon + 1U] == ' ' ||
                         value[colon + 1U] == '\t')) {
                        has_top_level_key_value = true;
                        break;
                    }
                }
            }
            if (closing != lines.size() || has_top_level_key_value) {
                const auto end = closing == lines.size() ? lines.size() : closing + 1U;
                std::vector<std::pair<std::string, std::size_t>> keys;
                keys.reserve(std::min(closing - 1U, std::size_t{4'096U}));
                for (std::size_t index = 1; index < closing; ++index) {
                    if ((index & 0x3FFU) == 0U && cancellation.stop_requested()) {
                        return OperationError{OperationErrorCode::cancelled,
                                              "The Markdown repair preview was cancelled."};
                    }
                    auto raw_content = std::string_view(lines[index].text);
                    std::size_t indentation = 0;
                    while (indentation < raw_content.size() && ascii_space(raw_content[indentation])) {
                        ++indentation;
                    }
                    if (indentation != 0U) {
                        continue;
                    }
                    const auto content = trim(raw_content);
                    if (content.empty() || content.front() == '#') {
                        continue;
                    }
                    if (content.front() == '-' || content.front() == '{' || content.front() == '[') {
                        continue;
                    }
                    const auto colon = content.find(':');
                    if (colon == std::string_view::npos || colon == 0U ||
                        (colon + 1U < content.size() && content[colon + 1U] != ' ' &&
                         content[colon + 1U] != '\t')) {
                        add_finding(
                            MarkdownFindingKind::invalid_front_matter, index, lines[index].text.size(), false,
                            "This front-matter line does not look like a valid top-level YAML key/value pair; "
                            "review it with a YAML parser.");
                        continue;
                    }
                    keys.emplace_back(std::string(trim(content.substr(0, colon))), index);
                }
                std::sort(keys.begin(), keys.end(), [](const auto& left, const auto& right) {
                    if (left.first != right.first) {
                        return left.first < right.first;
                    }
                    return left.second < right.second;
                });
                if (cancellation.stop_requested()) {
                    return OperationError{OperationErrorCode::cancelled,
                                          "The Markdown repair preview was cancelled."};
                }
                for (std::size_t index = 1; index < keys.size(); ++index) {
                    if ((index & 0x3FFU) == 0U && cancellation.stop_requested()) {
                        return OperationError{OperationErrorCode::cancelled,
                                              "The Markdown repair preview was cancelled."};
                    }
                    if (keys[index - 1U].first == keys[index].first) {
                        add_finding(MarkdownFindingKind::invalid_front_matter, keys[index].second,
                                    keys[index].first.size(), false,
                                    "This top-level front-matter key is duplicated; choose which value to keep.");
                    }
                }
                for (std::size_t index = 0; index < end; ++index) {
                    protected_line[index] = true;
                }
                if (closing == lines.size()) {
                    const bool repaired = options.apply_repairs;
                    add_finding(MarkdownFindingKind::invalid_front_matter, 0U, lines.front().text.size(),
                                repaired,
                                "The opening front-matter delimiter has no closing delimiter; a closing --- was "
                                "added to the preview.");
                    if (repaired) {
                        const auto ending = preferred_ending(lines);
                        const auto growth = 3U + ending.size();
                        if (!can_grow_preview(growth)) {
                            return output_limit_error();
                        }
                        preview_bytes += growth;
                        if (!lines.empty() && !lines.back().ending.empty()) {
                            lines.push_back(Line{"---", ending, text.size()});
                        } else {
                            if (!lines.empty()) {
                                lines.back().ending = ending;
                            }
                            lines.push_back(Line{"---", "", text.size()});
                        }
                        protected_line.push_back(true);
                    }
                    front_matter_end = lines.size();
                } else {
                    front_matter_end = end;
                }
            }
        }
    }

    // Mark fenced blocks before any Markdown-aware cleanup so examples remain byte-for-byte untouched.
    std::optional<std::pair<Fence, std::size_t>> open_fence;
    for (std::size_t index = front_matter_end; index < lines.size(); ++index) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled,
                                  "The Markdown repair preview was cancelled."};
        }
        const auto marker = fence_marker(lines[index].text);
        if (!open_fence.has_value()) {
            if (marker.has_value()) {
                open_fence = std::pair{*marker, index};
                protected_line[index] = true;
            }
        } else {
            protected_line[index] = true;
            if (closes_fence(lines[index].text, open_fence->first)) {
                open_fence.reset();
            }
        }
    }
    if (open_fence.has_value()) {
        const auto [fence, opener] = *open_fence;
        const bool repaired = options.apply_repairs;
        add_finding(MarkdownFindingKind::broken_code_fence, opener, fence.length, repaired,
                    "This code fence has no matching closer; a matching fence was added to the preview.");
        if (repaired) {
            const auto ending = preferred_ending(lines);
            const auto last_line_had_ending = lines.empty() || !lines.back().ending.empty();
            const auto closing_text = fence.prefix + std::string(fence.length, fence.marker);
            const auto growth = closing_text.size() + ending.size();
            if (!can_grow_preview(growth)) {
                return output_limit_error();
            }
            preview_bytes += growth;
            if (!lines.empty() && !last_line_had_ending) {
                lines.back().ending = ending;
            }
            lines.push_back(Line{closing_text, last_line_had_ending ? ending : "", text.size()});
            protected_line.push_back(true);
        }
    }
    protected_line.resize(lines.size(), false);
    for (std::size_t index = front_matter_end; index < lines.size(); ++index) {
        if (!protected_line[index] && is_indented_code_line(lines[index].text)) {
            protected_line[index] = true;
        }
    }

    // Heading repairs and conservative structure checks.
    std::size_t previous_heading = 0;
    for (std::size_t index = 0; index < lines.size(); ++index) {
        if ((index & 0x3FFU) == 0U && cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled,
                                  "The Markdown repair preview was cancelled."};
        }
        if (protected_line[index]) {
            continue;
        }
        auto& line = lines[index];
        std::size_t start = 0;
        while (start < line.text.size() && line.text[start] == ' ' && start < 4U) {
            ++start;
        }
        std::size_t hashes = 0;
        while (start + hashes < line.text.size() && line.text[start + hashes] == '#') {
            ++hashes;
        }
        if (hashes > 0U && hashes <= 6U) {
            const auto after = start + hashes;
            if (after < line.text.size() && line.text[after] != ' ' && line.text[after] != '\t' &&
                line.text[after] != '#') {
                const bool repaired = options.apply_repairs;
                add_finding(
                    MarkdownFindingKind::heading_inconsistency, index, hashes, repaired,
                    "An ATX heading marker needs a space before its title; a space was inserted in the "
                    "preview.");
                if (repaired) {
                    if (!can_grow_preview(1U)) {
                        return output_limit_error();
                    }
                    ++preview_bytes;
                    line.text.insert(after, 1U, ' ');
                }
            }
            if (previous_heading != 0U && hashes > previous_heading + 1U) {
                add_finding(
                    MarkdownFindingKind::heading_inconsistency, index, hashes, false,
                    "This heading skips one or more levels. The hierarchy was not changed automatically.");
            }
            previous_heading = hashes;
        }
    }

    // Tables are repaired only when a separator-like row makes the table boundary unambiguous.
    for (std::size_t index = 0; index + 1U < lines.size(); ++index) {
        if ((index & 0x3FFU) == 0U && cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled,
                                  "The Markdown repair preview was cancelled."};
        }
        if (protected_line[index] || protected_line[index + 1U] ||
            lines[index].text.find('|') == std::string::npos ||
            !separator_candidate(lines[index + 1U].text)) {
            continue;
        }
        auto header = split_table_cells(lines[index].text);
        auto separator = split_table_cells(lines[index + 1U].text);
        if (header.values.empty() || header.values.size() > 256U) {
            continue;
        }
        bool malformed = separator.values.size() != header.values.size();
        std::vector<std::string> repaired_separator;
        repaired_separator.reserve(header.values.size());
        for (std::size_t cell = 0; cell < header.values.size(); ++cell) {
            std::string_view old =
                cell < separator.values.size() ? separator.values[cell] : std::string_view{};
            const bool valid = valid_separator_cell(old);
            malformed = malformed || !valid;
            std::string replacement = valid ? std::string(old) : "---";
            if (valid && old.find(':') != std::string_view::npos) {
                replacement = "---";
                if (old.front() == ':') {
                    replacement.insert(replacement.begin(), ':');
                }
                if (old.back() == ':') {
                    replacement.push_back(':');
                }
            } else if (!valid) {
                if (!old.empty() && old.front() == ':') {
                    replacement.insert(replacement.begin(), ':');
                }
                if (!old.empty() && old.back() == ':') {
                    replacement.push_back(':');
                }
            }
            repaired_separator.push_back(std::move(replacement));
        }
        if (malformed) {
            const bool repaired = options.apply_repairs;
            add_finding(MarkdownFindingKind::malformed_table, index + 1U, lines[index + 1U].text.size(),
                        repaired,
                        "The table separator does not provide one valid alignment cell per header; it was "
                        "normalized in the preview.");
            if (repaired) {
                if (!replace_line_text(lines[index + 1U], compose_cells(separator, repaired_separator))) {
                    return output_limit_error();
                }
            }
        }
        auto row = index + 2U;
        for (; row < lines.size(); ++row) {
            if ((row & 0x3FFU) == 0U && cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled,
                                      "The Markdown repair preview was cancelled."};
            }
            if (protected_line[row] || trim(lines[row].text).empty() ||
                lines[row].text.find('|') == std::string::npos) {
                break;
            }
            auto cells = split_table_cells(lines[row].text);
            if (cells.values.size() < header.values.size()) {
                const bool repaired = options.apply_repairs;
                add_finding(
                    MarkdownFindingKind::malformed_table, row, lines[row].text.size(), repaired,
                    "This table row has fewer cells than its header; blank cells were appended to the "
                    "preview.");
                if (repaired) {
                    cells.values.resize(header.values.size());
                    if (!replace_line_text(lines[row], compose_cells(cells, cells.values))) {
                        return output_limit_error();
                    }
                }
            } else if (cells.values.size() > header.values.size()) {
                add_finding(
                    MarkdownFindingKind::malformed_table, row, lines[row].text.size(), false,
                    "This table row has more cells than its header; the extra content was preserved.");
            }
        }
        index = row - 1U;
    }

    std::vector<std::vector<BacktickRun>> backtick_runs(lines.size());
    for (std::size_t line = 0; line < lines.size(); ++line) {
        if (protected_line[line]) {
            continue;
        }
        for (std::size_t character = 0; character < lines[line].text.size();) {
            if ((character & 0x3FFU) == 0U && cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled,
                                      "The Markdown repair preview was cancelled."};
            }
            if (lines[line].text[character] != '`' || is_escaped(lines[line].text, character)) {
                ++character;
                continue;
            }
            std::size_t run = 1U;
            while (character + run < lines[line].text.size() && lines[line].text[character + run] == '`') {
                ++run;
            }
            backtick_runs[line].push_back(BacktickRun{character, run, false});
            character += run;
        }
    }
    if (!pair_inline_code_runs(backtick_runs, protected_line, cancellation)) {
        return OperationError{OperationErrorCode::cancelled, "The Markdown repair preview was cancelled."};
    }

    std::size_t blank_run = 0;
    std::size_t inline_code_ticks = 0;
    std::size_t current_line_tick_run = 0;
    for (std::size_t index = 0; index < lines.size(); ++index) {
        if ((index & 0x3FFU) == 0U && cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled,
                                  "The Markdown repair preview was cancelled."};
        }
        if (protected_line[index]) {
            blank_run = 0;
            inline_code_ticks = 0;
            current_line_tick_run = 0;
            continue;
        }
        auto& line = lines[index];
        current_line_tick_run = 0;
        for (std::size_t character = 0; character < line.text.size(); ++character) {
            if (line.text[character] == '`') {
                while (current_line_tick_run < backtick_runs[index].size() &&
                       backtick_runs[index][current_line_tick_run].position < character) {
                    ++current_line_tick_run;
                }
                if (current_line_tick_run < backtick_runs[index].size() &&
                    backtick_runs[index][current_line_tick_run].position == character) {
                    const auto& run = backtick_runs[index][current_line_tick_run];
                    if (run.paired) {
                        if (inline_code_ticks == 0U) {
                            inline_code_ticks = run.length;
                        } else if (inline_code_ticks == run.length) {
                            inline_code_ticks = 0U;
                        }
                    }
                    character += run.length - 1U;
                    ++current_line_tick_run;
                }
            } else if (line.text[character] == '\\') {
                const auto run_start = character;
                while (character < line.text.size() && line.text[character] == '\\') {
                    ++character;
                }
                const auto run_length = character - run_start;
                if (inline_code_ticks == 0U && character < line.text.size() &&
                    (run_length & 1U) != 0U &&
                    !ascii_punctuation(line.text[character])) {
                    add_finding(
                        MarkdownFindingKind::escaping, index, run_length + 1U, false,
                        "An unpaired backslash before a non-punctuation character is literal in Markdown and "
                        "may be accidental; review it without changing the source automatically.");
                }
                --character;
            }
        }
        if (trim(line.text).empty()) {
            if (inline_code_ticks != 0U) {
                blank_run = 0;
                continue;
            }
            ++blank_run;
            if (blank_run > 2U && options.apply_repairs && !line.text.empty()) {
                add_finding(
                    MarkdownFindingKind::formatting_artifact, index, line.text.size(), true,
                    "This blank line was redundant; the preview keeps at most two consecutive blank lines.");
                preview_bytes -= line.text.size();
                line.text.clear();
                preview_bytes -= line.ending.size();
                line.ending.clear();
            } else if (blank_run > 2U && options.apply_repairs) {
                add_finding(
                    MarkdownFindingKind::formatting_artifact, index, line.text.size(), true,
                    "This blank line was redundant; the preview keeps at most two consecutive blank lines.");
                preview_bytes -= line.ending.size();
                line.ending.clear();
            } else if (blank_run > 2U) {
                add_finding(MarkdownFindingKind::formatting_artifact, index, line.text.size(), false,
                            "This run contains more than two blank lines.");
            }
            continue;
        }
        blank_run = 0;

        std::size_t indent = 0;
        std::size_t expanded_columns = 0;
        while (indent < line.text.size() && (line.text[indent] == ' ' || line.text[indent] == '\t')) {
            expanded_columns =
                line.text[indent] == '\t' ? ((expanded_columns / 4U) + 1U) * 4U : expanded_columns + 1U;
            ++indent;
        }
        if (indent > 0U && line.text.substr(0, indent).find('\t') != std::string::npos &&
            is_list_marker(line.text, indent)) {
            const bool repaired = options.apply_repairs;
            add_finding(
                MarkdownFindingKind::list_indentation, index, indent, repaired,
                "A tab appears in list indentation; it was expanded using four-column tab stops in the "
                "preview.");
            if (repaired) {
                auto replacement = line.text;
                replacement.replace(0, indent, expanded_columns, ' ');
                if (!replace_line_text(line, std::move(replacement))) {
                    return output_limit_error();
                }
            }
        }

        std::size_t trailing = line.text.size();
        while (trailing > 0U && (line.text[trailing - 1U] == ' ' || line.text[trailing - 1U] == '\t')) {
            --trailing;
        }
        const auto trailing_spaces = line.text.size() - trailing;
        const auto trailing_text = std::string_view(line.text).substr(trailing);
        const bool preserve_hard_break =
            trailing_spaces >= 2U && trailing > 0U && trailing_text.ends_with("  ") &&
            trailing_text.find('\t') == std::string_view::npos &&
            std::string_view(line.text).substr(0, trailing).find_first_not_of(' ') != std::string_view::npos;
        const auto wanted_trailing = preserve_hard_break ? 2U : 0U;
        if (inline_code_ticks == 0U && trailing_spaces != wanted_trailing) {
            const bool repaired = options.apply_repairs;
            add_finding(MarkdownFindingKind::formatting_artifact, index, trailing_spaces, repaired,
                        "Trailing whitespace was normalized while preserving Markdown's two-space hard break "
                        "syntax.");
            if (repaired) {
                const auto new_size = trailing + wanted_trailing;
                preview_bytes -= line.text.size() - new_size;
                line.text.resize(new_size, ' ');
            }
        }
    }

    report.repaired_text.reserve(preview_bytes);
    for (const auto& line : lines) {
        if (line.text.size() > kMarkdownRepairMaximumOutputBytes - report.repaired_text.size() ||
            line.ending.size() >
                kMarkdownRepairMaximumOutputBytes - report.repaired_text.size() - line.text.size()) {
            return output_limit_error();
        }
        report.repaired_text += line.text;
        report.repaired_text += line.ending;
    }
    report.output_bytes = report.repaired_text.size();
    return report;
}

std::string_view to_string(MarkdownFindingKind kind) noexcept {
    switch (kind) {
    case MarkdownFindingKind::broken_code_fence:
        return "broken_code_fence";
    case MarkdownFindingKind::malformed_table:
        return "malformed_table";
    case MarkdownFindingKind::invalid_front_matter:
        return "invalid_front_matter";
    case MarkdownFindingKind::heading_inconsistency:
        return "heading_inconsistency";
    case MarkdownFindingKind::list_indentation:
        return "list_indentation";
    case MarkdownFindingKind::escaping:
        return "escaping";
    case MarkdownFindingKind::formatting_artifact:
        return "formatting_artifact";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
