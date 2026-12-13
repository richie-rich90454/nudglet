// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/git_patch_inspector.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

struct PatchLine {
    std::string_view text;
    std::size_t number{};
    bool crlf_ending{};
};

struct TextLine {
    std::string_view text;
    std::string_view ending;
};

struct HunkLine {
    char kind{};
    std::string_view text;
    std::size_t patch_line{};
    bool old_no_newline{};
    bool new_no_newline{};
    bool crlf_ending{};
};

struct Hunk {
    std::size_t old_start{};
    std::size_t old_count{};
    std::size_t new_start{};
    std::size_t new_count{};
    std::size_t patch_line{};
    std::vector<HunkLine> lines;
};

struct FilePatch {
    std::string old_diff_path;
    std::string new_diff_path;
    std::optional<std::string> old_header_path;
    std::optional<std::string> new_header_path;
    std::optional<std::string> rename_from;
    std::optional<std::string> rename_to;
    std::optional<std::string> copy_from;
    std::optional<std::string> copy_to;
    std::vector<Hunk> hunks;
    std::size_t header_line{};
    bool binary{};
    bool new_file_mode{};
    bool deleted_file_mode{};
    bool old_mode{};
    bool new_mode{};
    bool valid{true};
};

struct ParsedRange {
    std::size_t start{};
    std::size_t count{};
};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] bool starts_with(std::string_view text, std::string_view prefix) noexcept {
    return text.size() >= prefix.size() && text.substr(0U, prefix.size()) == prefix;
}

[[nodiscard]] bool is_cancelled(std::stop_token token) noexcept { return token.stop_requested(); }

[[nodiscard]] bool valid_utf8(std::string_view text, std::stop_token cancellation = {},
                              bool* cancelled = nullptr) noexcept {
    for (std::size_t index = 0U; index < text.size();) {
        if ((index & 0xFFFU) == 0U && is_cancelled(cancellation)) {
            if (cancelled != nullptr) {
                *cancelled = true;
            }
            return false;
        }
        const auto first = static_cast<unsigned char>(text[index]);
        if (first == 0U) {
            return false;
        }
        if (first <= 0x7FU) {
            ++index;
            continue;
        }
        std::size_t width = 0U;
        std::uint32_t value = 0U;
        if (first >= 0xC2U && first <= 0xDFU) {
            width = 2U;
            value = first & 0x1FU;
        } else if (first >= 0xE0U && first <= 0xEFU) {
            width = 3U;
            value = first & 0x0FU;
        } else if (first >= 0xF0U && first <= 0xF4U) {
            width = 4U;
            value = first & 0x07U;
        } else {
            return false;
        }
        if (width > text.size() - index) {
            return false;
        }
        for (std::size_t offset = 1U; offset < width; ++offset) {
            const auto byte = static_cast<unsigned char>(text[index + offset]);
            if ((byte & 0xC0U) != 0x80U) {
                return false;
            }
            value = (value << 6U) | (byte & 0x3FU);
        }
        if ((width == 3U && value < 0x800U) || (width == 4U && value < 0x10000U) ||
            (value >= 0xD800U && value <= 0xDFFFU) || value > 0x10FFFFU) {
            return false;
        }
        index += width;
    }
    return true;
}

[[nodiscard]] std::vector<PatchLine> split_patch_lines(std::string_view text, bool& over_line_limit,
                                                       bool& cancelled, std::stop_token cancellation) {
    std::vector<PatchLine> lines;
    const auto first_newline = text.find('\n');
    const bool patch_records_use_crlf =
        first_newline != std::string_view::npos && first_newline > 0U && text[first_newline - 1U] == '\r';
    std::size_t position = 0U;
    std::size_t number = 1U;
    while (position < text.size()) {
        if (((number - 1U) & 0x3FFU) == 0U && is_cancelled(cancellation)) {
            cancelled = true;
            return {};
        }
        const auto newline = text.find('\n', position);
        const auto end = newline == std::string_view::npos ? text.size() : newline;
        auto line = text.substr(position, end - position);
        const bool record_crlf = newline != std::string_view::npos && !line.empty() && line.back() == '\r';
        if (record_crlf) {
            line.remove_suffix(1U);
        }
        const bool crlf_content_ending =
            record_crlf && (!patch_records_use_crlf || (!line.empty() && line.back() == '\r'));
        lines.push_back({line, number++, crlf_content_ending});
        if (lines.size() > kGitPatchInspectorMaximumLines) {
            over_line_limit = true;
            return {};
        }
        if (newline == std::string_view::npos) {
            break;
        }
        position = newline + 1U;
    }
    return lines;
}

[[nodiscard]] bool valid_git_version_line(std::string_view text) noexcept {
    std::size_t components = 0U;
    std::size_t component_digits = 0U;
    for (const char value : text) {
        if (value >= '0' && value <= '9') {
            ++component_digits;
        } else if (value == '.' && component_digits != 0U) {
            ++components;
            component_digits = 0U;
        } else {
            return false;
        }
    }
    return component_digits != 0U && components >= 2U;
}

[[nodiscard]] bool is_git_format_patch_signature(const std::vector<PatchLine>& lines, std::size_t index,
                                                  std::size_t end) noexcept {
    if (index + 1U >= end || lines[index].text != "-- " ||
        !valid_git_version_line(lines[index + 1U].text)) {
        return false;
    }
    for (std::size_t trailing = index + 2U; trailing < end; ++trailing) {
        if (!lines[trailing].text.empty()) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::optional<std::size_t> parse_unsigned(std::string_view text) noexcept {
    if (text.empty()) {
        return std::nullopt;
    }
    std::size_t value = 0U;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

[[nodiscard]] std::optional<ParsedRange> parse_range(std::string_view text, char prefix) noexcept {
    if (text.empty() || text.front() != prefix) {
        return std::nullopt;
    }
    text.remove_prefix(1U);
    const auto comma = text.find(',');
    const auto start = parse_unsigned(text.substr(0U, comma));
    if (!start) {
        return std::nullopt;
    }
    std::size_t count = 1U;
    if (comma != std::string_view::npos) {
        const auto parsed_count = parse_unsigned(text.substr(comma + 1U));
        if (!parsed_count) {
            return std::nullopt;
        }
        count = *parsed_count;
    }
    return ParsedRange{*start, count};
}

[[nodiscard]] std::optional<Hunk> parse_hunk_header(const PatchLine& line) {
    if (!starts_with(line.text, "@@ ")) {
        return std::nullopt;
    }
    auto rest = line.text.substr(3U);
    const auto old_end = rest.find(' ');
    if (old_end == std::string_view::npos) {
        return std::nullopt;
    }
    const auto old_range = parse_range(rest.substr(0U, old_end), '-');
    rest.remove_prefix(old_end + 1U);
    const auto new_end = rest.find(' ');
    if (new_end == std::string_view::npos) {
        return std::nullopt;
    }
    const auto new_range = parse_range(rest.substr(0U, new_end), '+');
    rest.remove_prefix(new_end + 1U);
    if (!old_range || !new_range || !starts_with(rest, "@@") ||
        (rest.size() > 2U && rest[2U] != ' ' && rest[2U] != '\t')) {
        return std::nullopt;
    }
    if ((old_range->count > 0U && old_range->start == 0U) ||
        (new_range->count > 0U && new_range->start == 0U)) {
        return std::nullopt;
    }
    return Hunk{old_range->start, old_range->count, new_range->start, new_range->count, line.number, {}};
}

// Decodes Git's quoted path representation, including its octal byte escapes.
[[nodiscard]] bool parse_git_token(std::string_view input, std::string& decoded, std::size_t& consumed) {
    decoded.clear();
    consumed = 0U;
    if (input.empty()) {
        return false;
    }
    if (input.front() != '"') {
        const auto end = input.find_first_of(" \t");
        consumed = end == std::string_view::npos ? input.size() : end;
        decoded.assign(input.substr(0U, consumed));
        return !decoded.empty();
    }
    std::size_t index = 1U;
    while (index < input.size()) {
        const char ch = input[index++];
        if (ch == '"') {
            consumed = index;
            return true;
        }
        if (ch != '\\') {
            decoded.push_back(ch);
            continue;
        }
        if (index >= input.size()) {
            return false;
        }
        const char escaped = input[index++];
        switch (escaped) {
        case 'a':
            decoded.push_back('\a');
            break;
        case 'b':
            decoded.push_back('\b');
            break;
        case 't':
            decoded.push_back('\t');
            break;
        case 'n':
            decoded.push_back('\n');
            break;
        case 'v':
            decoded.push_back('\v');
            break;
        case 'f':
            decoded.push_back('\f');
            break;
        case 'r':
            decoded.push_back('\r');
            break;
        case '\\':
        case '"':
            decoded.push_back(escaped);
            break;
        default: {
            if (escaped < '0' || escaped > '7' || index + 1U >= input.size() || input[index] < '0' ||
                input[index] > '7' || input[index + 1U] < '0' || input[index + 1U] > '7') {
                return false;
            }
            const unsigned value = static_cast<unsigned>(escaped - '0') * 64U +
                                   static_cast<unsigned>(input[index] - '0') * 8U +
                                   static_cast<unsigned>(input[index + 1U] - '0');
            if (value > 0xFFU) {
                return false;
            }
            decoded.push_back(static_cast<char>(value));
            index += 2U;
            break;
        }
        }
    }
    return false;
}

[[nodiscard]] bool only_horizontal_space(std::string_view text) noexcept {
    return std::all_of(text.begin(), text.end(), [](char ch) { return ch == ' ' || ch == '\t'; });
}

[[nodiscard]] std::optional<std::pair<std::string, std::string>> parse_diff_paths(std::string_view line) {
    if (!starts_with(line, "diff --git ")) {
        return std::nullopt;
    }
    auto rest = line.substr(11U);
    std::string old_path;
    std::string new_path;
    std::size_t consumed = 0U;
    if (!parse_git_token(rest, old_path, consumed)) {
        return std::nullopt;
    }
    rest.remove_prefix(consumed);
    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
        rest.remove_prefix(1U);
    }
    if (!parse_git_token(rest, new_path, consumed)) {
        return std::nullopt;
    }
    rest.remove_prefix(consumed);
    if (!only_horizontal_space(rest)) {
        return std::nullopt;
    }
    return std::pair<std::string, std::string>{std::move(old_path), std::move(new_path)};
}

[[nodiscard]] std::optional<std::string> parse_single_path(std::string_view rest) {
    std::string path;
    std::size_t consumed = 0U;
    if (!parse_git_token(rest, path, consumed)) {
        return std::nullopt;
    }
    rest.remove_prefix(consumed);
    if (!only_horizontal_space(rest)) {
        return std::nullopt;
    }
    return path;
}

[[nodiscard]] bool strip_prefix(std::string_view value, std::string_view prefix, std::string& output) {
    if (!starts_with(value, prefix)) {
        return false;
    }
    output.assign(value.substr(prefix.size()));
    return true;
}

[[nodiscard]] bool safe_repo_path(std::string_view path) noexcept {
    if (path.empty() || path.size() > 4'096U || path.front() == '/' || path.front() == '\\' ||
        path.find('\\') != std::string_view::npos || path.find(':') != std::string_view::npos ||
        path.find('\0') != std::string_view::npos || !valid_utf8(path)) {
        return false;
    }
    std::size_t start = 0U;
    while (start <= path.size()) {
        const auto end = path.find('/', start);
        const auto component =
            path.substr(start, end == std::string_view::npos ? path.size() - start : end - start);
        if (component.empty() || component == "." || component == "..") {
            return false;
        }
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1U;
    }
    return true;
}

[[nodiscard]] bool valid_git_mode(std::string_view line, std::string_view prefix) noexcept {
    if (!starts_with(line, prefix)) {
        return false;
    }
    const auto mode = line.substr(prefix.size());
    return mode.size() == 6U &&
           std::all_of(mode.begin(), mode.end(), [](char digit) { return digit >= '0' && digit <= '7'; });
}

[[nodiscard]] bool conflict_marker(std::string_view line) noexcept {
    return starts_with(line, "<<<<<<<") || line == "=======" || starts_with(line, "|||||||") ||
           starts_with(line, ">>>>>>>");
}

[[nodiscard]] bool whitespace_corruption(std::string_view line) noexcept {
    if (!line.empty() && (line.back() == ' ' || line.back() == '\t')) {
        return true;
    }
    std::size_t indentation = 0U;
    while (indentation < line.size() && (line[indentation] == ' ' || line[indentation] == '\t')) {
        if (line[indentation] == ' ' && indentation + 1U < line.size() && line[indentation + 1U] == '\t') {
            return true;
        }
        ++indentation;
    }
    return false;
}

[[nodiscard]] std::vector<TextLine> split_source(std::string_view text, std::string_view& default_ending,
                                                 bool& over_line_limit, bool& cancelled,
                                                 std::stop_token cancellation) {
    std::vector<TextLine> lines;
    std::size_t lf_count = 0U;
    std::size_t crlf_count = 0U;
    std::size_t cr_count = 0U;
    std::size_t position = 0U;
    while (position < text.size()) {
        if ((lines.size() & 0x3FFU) == 0U && is_cancelled(cancellation)) {
            cancelled = true;
            return {};
        }
        const auto ending_at = text.find_first_of("\r\n", position);
        if (ending_at == std::string_view::npos) {
            lines.push_back({text.substr(position), {}});
            position = text.size();
        } else {
            std::string_view ending;
            std::size_t next = ending_at + 1U;
            if (text[ending_at] == '\r' && next < text.size() && text[next] == '\n') {
                ending = "\r\n";
                ++next;
                ++crlf_count;
            } else if (text[ending_at] == '\r') {
                ending = "\r";
                ++cr_count;
            } else {
                ending = "\n";
                ++lf_count;
            }
            lines.push_back({text.substr(position, ending_at - position), ending});
            position = next;
        }
        if (lines.size() > kGitPatchInspectorMaximumLines) {
            over_line_limit = true;
            return {};
        }
    }
    if (crlf_count >= lf_count && crlf_count >= cr_count && crlf_count > 0U) {
        default_ending = "\r\n";
    } else if (cr_count > lf_count && cr_count > 0U) {
        default_ending = "\r";
    } else {
        default_ending = "\n";
    }
    return lines;
}

void add_finding(GitPatchInspectorReport& report, const GitPatchInspectorOptions& options,
                 GitPatchFindingKind kind, std::string path, std::size_t line, std::string message,
                 GitPatchFindingSeverity severity = GitPatchFindingSeverity::error) {
    if (severity == GitPatchFindingSeverity::error) {
        ++report.error_count;
    } else {
        ++report.warning_count;
    }
    if (report.findings.size() >= options.maximum_findings) {
        report.findings_truncated = true;
        return;
    }
    report.findings.push_back({kind, severity, std::move(path), line, std::move(message)});
}

void mark_invalid(FilePatch& file, GitPatchInspectorReport& report, const GitPatchInspectorOptions& options,
                  std::string path, std::size_t line, std::string message,
                  GitPatchFindingKind kind = GitPatchFindingKind::invalid_structure) {
    file.valid = false;
    add_finding(report, options, kind, std::move(path), line, std::move(message));
}

[[nodiscard]] bool parse_patch_section(const std::vector<PatchLine>& lines, std::size_t begin,
                                       std::size_t end, FilePatch& file, GitPatchInspectorReport& report,
                                       const GitPatchInspectorOptions& options,
                                       std::stop_token cancellation) {
    file.header_line = lines[begin].number;
    const auto pair = parse_diff_paths(lines[begin].text);
    if (!pair) {
        mark_invalid(file, report, options, {}, lines[begin].number, "The Git file header is malformed.");
        return false;
    }
    std::string old_path;
    std::string new_path;
    if (!strip_prefix(pair->first, "a/", old_path) || !strip_prefix(pair->second, "b/", new_path)) {
        mark_invalid(file, report, options, {}, lines[begin].number,
                     "Git file paths must use the a/ and b/ prefixes.",
                     GitPatchFindingKind::path_inconsistency);
    } else {
        file.old_diff_path = std::move(old_path);
        file.new_diff_path = std::move(new_path);
        if (!safe_repo_path(file.old_diff_path) || !safe_repo_path(file.new_diff_path)) {
            mark_invalid(file, report, options, file.old_diff_path, lines[begin].number,
                         "A patch path is absolute, malformed, or escapes the repository.",
                         GitPatchFindingKind::unsafe_path);
        }
    }

    std::size_t index = begin + 1U;
    while (index < end) {
        if (((index - begin) & 0x3FFU) == 0U && is_cancelled(cancellation)) {
            return false;
        }
        const auto& line = lines[index];
        if (is_git_format_patch_signature(lines, index, end)) {
            break;
        }
        if (line.text == "GIT binary patch" || starts_with(line.text, "Binary files ")) {
            file.binary = true;
            // Binary payload is opaque to this text-only inspector. Its section boundary was
            // found before parsing, so the remainder can be skipped without interpreting data.
            break;
        }
        if (starts_with(line.text, "new file mode ")) {
            file.new_file_mode = true;
            if (!valid_git_mode(line.text, "new file mode ")) {
                mark_invalid(file, report, options, file.new_diff_path, line.number,
                             "The new-file mode is malformed.");
            }
            ++index;
            continue;
        }
        if (starts_with(line.text, "deleted file mode ")) {
            file.deleted_file_mode = true;
            if (!valid_git_mode(line.text, "deleted file mode ")) {
                mark_invalid(file, report, options, file.old_diff_path, line.number,
                             "The deleted-file mode is malformed.");
            }
            ++index;
            continue;
        }
        if (starts_with(line.text, "old mode ") || starts_with(line.text, "new mode ")) {
            const bool is_old_mode = starts_with(line.text, "old mode ");
            const std::string_view prefix = is_old_mode ? "old mode " : "new mode ";
            file.old_mode = file.old_mode || is_old_mode;
            file.new_mode = file.new_mode || !is_old_mode;
            if (!valid_git_mode(line.text, prefix)) {
                mark_invalid(file, report, options, file.old_diff_path, line.number,
                             "A file mode is malformed.");
            }
            ++index;
            continue;
        }
        if (starts_with(line.text, "rename from ")) {
            file.rename_from = parse_single_path(line.text.substr(12U));
            if (!file.rename_from) {
                mark_invalid(file, report, options, file.old_diff_path, line.number,
                             "The rename source header is malformed.",
                             GitPatchFindingKind::path_inconsistency);
            }
            ++index;
            continue;
        }
        if (starts_with(line.text, "rename to ")) {
            file.rename_to = parse_single_path(line.text.substr(10U));
            if (!file.rename_to) {
                mark_invalid(file, report, options, file.new_diff_path, line.number,
                             "The rename destination header is malformed.",
                             GitPatchFindingKind::path_inconsistency);
            }
            ++index;
            continue;
        }
        if (starts_with(line.text, "copy from ")) {
            file.copy_from = parse_single_path(line.text.substr(10U));
            if (!file.copy_from) {
                mark_invalid(file, report, options, file.old_diff_path, line.number,
                             "The copy source header is malformed.", GitPatchFindingKind::path_inconsistency);
            }
            ++index;
            continue;
        }
        if (starts_with(line.text, "copy to ")) {
            file.copy_to = parse_single_path(line.text.substr(8U));
            if (!file.copy_to) {
                mark_invalid(file, report, options, file.new_diff_path, line.number,
                             "The copy destination header is malformed.",
                             GitPatchFindingKind::path_inconsistency);
            }
            ++index;
            continue;
        }
        if (starts_with(line.text, "--- ")) {
            std::string path;
            std::size_t consumed = 0U;
            const auto rest = line.text.substr(4U);
            if (!parse_git_token(rest, path, consumed) || !only_horizontal_space(rest.substr(consumed))) {
                mark_invalid(file, report, options, file.old_diff_path, line.number,
                             "The old-file header is malformed.", GitPatchFindingKind::path_inconsistency);
            } else if (file.old_header_path) {
                mark_invalid(file, report, options, file.old_diff_path, line.number,
                             "A file section contains more than one old-file header.");
            } else if (path == "/dev/null") {
                file.old_header_path = std::string{};
            } else {
                std::string stripped;
                if (!strip_prefix(path, "a/", stripped)) {
                    mark_invalid(file, report, options, path, line.number,
                                 "The old-file header must use a/ or /dev/null.",
                                 GitPatchFindingKind::path_inconsistency);
                } else {
                    file.old_header_path = std::move(stripped);
                }
            }
            ++index;
            continue;
        }
        if (starts_with(line.text, "+++ ")) {
            std::string path;
            std::size_t consumed = 0U;
            const auto rest = line.text.substr(4U);
            if (!parse_git_token(rest, path, consumed) || !only_horizontal_space(rest.substr(consumed))) {
                mark_invalid(file, report, options, file.new_diff_path, line.number,
                             "The new-file header is malformed.", GitPatchFindingKind::path_inconsistency);
            } else if (file.new_header_path) {
                mark_invalid(file, report, options, file.new_diff_path, line.number,
                             "A file section contains more than one new-file header.");
            } else if (path == "/dev/null") {
                file.new_header_path = std::string{};
            } else {
                std::string stripped;
                if (!strip_prefix(path, "b/", stripped)) {
                    mark_invalid(file, report, options, path, line.number,
                                 "The new-file header must use b/ or /dev/null.",
                                 GitPatchFindingKind::path_inconsistency);
                } else {
                    file.new_header_path = std::move(stripped);
                }
            }
            ++index;
            continue;
        }
        if (starts_with(line.text, "@@ ")) {
            if (!file.old_header_path || !file.new_header_path) {
                mark_invalid(file, report, options, file.old_diff_path, line.number,
                             "A text hunk is missing its --- and +++ file headers.");
            }
            auto hunk = parse_hunk_header(line);
            if (!hunk) {
                mark_invalid(file, report, options, file.old_diff_path, line.number,
                             "The unified hunk header has invalid ranges.");
                ++index;
                continue;
            }
            ++index;
            std::size_t old_seen = 0U;
            std::size_t new_seen = 0U;
            while (index < end) {
                if (((index - begin) & 0x3FFU) == 0U && is_cancelled(cancellation)) {
                    return false;
                }
                const auto& body = lines[index];
                if (body.text == "\\ No newline at end of file") {
                    if (hunk->lines.empty()) {
                        mark_invalid(file, report, options, file.old_diff_path, body.number,
                                     "A no-newline marker has no preceding hunk line.");
                    } else {
                        auto& previous = hunk->lines.back();
                        if (previous.kind == ' ' || previous.kind == '-') {
                            previous.old_no_newline = true;
                        }
                        if (previous.kind == ' ' || previous.kind == '+') {
                            previous.new_no_newline = true;
                        }
                    }
                    ++index;
                    continue;
                }
                if (old_seen == hunk->old_count && new_seen == hunk->new_count) {
                    break;
                }
                if (body.text.empty() ||
                    (body.text.front() != ' ' && body.text.front() != '+' && body.text.front() != '-')) {
                    break;
                }
                const char kind = body.text.front();
                auto content = body.text.substr(1U);
                const bool crlf_ending = body.crlf_ending;
                if (crlf_ending && !content.empty() && content.back() == '\r') {
                    content.remove_suffix(1U);
                }
                hunk->lines.push_back({kind, content, body.number, false, false, crlf_ending});
                if (kind == ' ' || kind == '-') {
                    ++old_seen;
                }
                if (kind == ' ' || kind == '+') {
                    ++new_seen;
                }
                if (kind == '+' && whitespace_corruption(content)) {
                    add_finding(report, options, GitPatchFindingKind::whitespace_error, file.new_diff_path,
                                body.number,
                                "An added line contains trailing whitespace or a space before a tab.",
                                GitPatchFindingSeverity::warning);
                }
                if ((kind == '+' || kind == ' ') && conflict_marker(content)) {
                    add_finding(report, options, GitPatchFindingKind::conflict_marker, file.new_diff_path,
                                body.number, "A hunk contains a merge conflict marker.");
                }
                ++index;
            }
            if (old_seen != hunk->old_count || new_seen != hunk->new_count) {
                mark_invalid(file, report, options, file.old_diff_path, hunk->patch_line,
                             "The hunk body line counts do not match its header.");
            }
            file.hunks.push_back(std::move(*hunk));
            continue;
        }
        if (starts_with(line.text, "index ") || starts_with(line.text, "old mode ") ||
            starts_with(line.text, "new mode ") || starts_with(line.text, "similarity index ") ||
            starts_with(line.text, "dissimilarity index ") || line.text.empty()) {
            ++index;
            continue;
        }
        mark_invalid(file, report, options, file.old_diff_path, line.number,
                     "The file section contains an unsupported or misplaced patch line.");
        ++index;
    }

    if (file.old_header_path && !file.old_header_path->empty() &&
        *file.old_header_path != file.old_diff_path) {
        mark_invalid(file, report, options, *file.old_header_path, file.header_line,
                     "The --- path does not match the diff --git source path.",
                     GitPatchFindingKind::path_inconsistency);
    }
    if (file.new_header_path && !file.new_header_path->empty() &&
        *file.new_header_path != file.new_diff_path) {
        mark_invalid(file, report, options, *file.new_header_path, file.header_line,
                     "The +++ path does not match the diff --git destination path.",
                     GitPatchFindingKind::path_inconsistency);
    }
    if (file.rename_from && *file.rename_from != file.old_diff_path) {
        mark_invalid(file, report, options, *file.rename_from, file.header_line,
                     "The rename source does not match the diff --git path.",
                     GitPatchFindingKind::path_inconsistency);
    }
    if (file.rename_to && *file.rename_to != file.new_diff_path) {
        mark_invalid(file, report, options, *file.rename_to, file.header_line,
                     "The rename destination does not match the diff --git path.",
                     GitPatchFindingKind::path_inconsistency);
    }
    if (file.copy_from && *file.copy_from != file.old_diff_path) {
        mark_invalid(file, report, options, *file.copy_from, file.header_line,
                     "The copy source does not match the diff --git path.",
                     GitPatchFindingKind::path_inconsistency);
    }
    if (file.copy_to && *file.copy_to != file.new_diff_path) {
        mark_invalid(file, report, options, *file.copy_to, file.header_line,
                     "The copy destination does not match the diff --git path.",
                     GitPatchFindingKind::path_inconsistency);
    }
    if (file.rename_from && !safe_repo_path(*file.rename_from)) {
        mark_invalid(file, report, options, *file.rename_from, file.header_line,
                     "The rename source path is unsafe.", GitPatchFindingKind::unsafe_path);
    }
    if (file.rename_to && !safe_repo_path(*file.rename_to)) {
        mark_invalid(file, report, options, *file.rename_to, file.header_line,
                     "The rename destination path is unsafe.", GitPatchFindingKind::unsafe_path);
    }
    if (file.copy_from && !safe_repo_path(*file.copy_from)) {
        mark_invalid(file, report, options, *file.copy_from, file.header_line,
                     "The copy source path is unsafe.", GitPatchFindingKind::unsafe_path);
    }
    if (file.copy_to && !safe_repo_path(*file.copy_to)) {
        mark_invalid(file, report, options, *file.copy_to, file.header_line,
                     "The copy destination path is unsafe.", GitPatchFindingKind::unsafe_path);
    }
    if (file.rename_from.has_value() != file.rename_to.has_value()) {
        mark_invalid(file, report, options, file.old_diff_path, file.header_line,
                     "A rename requires both source and destination metadata.",
                     GitPatchFindingKind::path_inconsistency);
    }
    if (file.copy_from.has_value() != file.copy_to.has_value()) {
        mark_invalid(file, report, options, file.old_diff_path, file.header_line,
                     "A copy requires both source and destination metadata.",
                     GitPatchFindingKind::path_inconsistency);
    }
    if (file.old_header_path.has_value() != file.new_header_path.has_value()) {
        mark_invalid(file, report, options, file.old_diff_path, file.header_line,
                     "A file section must provide both --- and +++ headers or neither.");
    }
    if ((file.old_header_path && !file.old_header_path->empty() && !safe_repo_path(*file.old_header_path)) ||
        (file.new_header_path && !file.new_header_path->empty() && !safe_repo_path(*file.new_header_path))) {
        mark_invalid(file, report, options, file.old_diff_path, file.header_line,
                     "A --- or +++ path is unsafe.", GitPatchFindingKind::unsafe_path);
    }
    if (file.old_diff_path != file.new_diff_path && !file.rename_from && !file.copy_from) {
        mark_invalid(file, report, options, file.new_diff_path, file.header_line,
                     "Different source and destination paths require rename or copy metadata.",
                     GitPatchFindingKind::path_inconsistency);
    }
    if (file.old_header_path && file.old_header_path->empty() && !file.new_file_mode) {
        mark_invalid(file, report, options, file.new_diff_path, file.header_line,
                     "A /dev/null source must be marked as a new file.",
                     GitPatchFindingKind::path_inconsistency);
    }
    if (file.new_header_path && file.new_header_path->empty() && !file.deleted_file_mode) {
        mark_invalid(file, report, options, file.old_diff_path, file.header_line,
                     "A /dev/null destination must be marked as a deleted file.",
                     GitPatchFindingKind::path_inconsistency);
    }
    if (file.new_file_mode && file.old_header_path && !file.old_header_path->empty()) {
        mark_invalid(file, report, options, *file.old_header_path, file.header_line,
                     "A new-file mode conflicts with the --- source path.",
                     GitPatchFindingKind::path_inconsistency);
    }
    if (file.deleted_file_mode && file.new_header_path && !file.new_header_path->empty()) {
        mark_invalid(file, report, options, *file.new_header_path, file.header_line,
                     "A deleted-file mode conflicts with the +++ destination path.",
                     GitPatchFindingKind::path_inconsistency);
    }
    if (file.old_mode != file.new_mode) {
        mark_invalid(file, report, options, file.old_diff_path, file.header_line,
                     "A mode change requires both old mode and new mode metadata.");
    }
    bool has_text_change = false;
    for (const auto& hunk : file.hunks) {
        if (std::any_of(hunk.lines.begin(), hunk.lines.end(),
                        [](const HunkLine& line) { return line.kind == '+' || line.kind == '-'; })) {
            has_text_change = true;
            break;
        }
    }
    if (!file.binary && !file.new_file_mode && !file.deleted_file_mode && !file.old_mode &&
        !file.rename_from && !file.copy_from && !has_text_change) {
        mark_invalid(file, report, options, file.old_diff_path, file.header_line,
                     "The Git file section does not describe a file change.");
    }
    if (file.binary && !file.hunks.empty()) {
        mark_invalid(file, report, options, file.old_diff_path, file.header_line,
                     "A file section cannot contain both a binary payload and text hunks.");
    }
    return true;
}

[[nodiscard]] std::string serialize_lines(const std::vector<TextLine>& lines, std::size_t maximum_bytes,
                                          bool& exceeded, std::stop_token cancellation) {
    std::size_t bytes = 0U;
    std::size_t index = 0U;
    for (const auto& line : lines) {
        if ((index++ & 0x3FFU) == 0U && is_cancelled(cancellation)) {
            return {};
        }
        const std::size_t line_bytes = line.text.size() + line.ending.size();
        if (line_bytes > maximum_bytes - bytes) {
            exceeded = true;
            return {};
        }
        bytes += line_bytes;
    }
    std::string output;
    output.reserve(bytes);
    index = 0U;
    for (const auto& line : lines) {
        if ((index++ & 0x3FFU) == 0U && is_cancelled(cancellation)) {
            return {};
        }
        output += line.text;
        output += line.ending;
    }
    return output;
}

[[nodiscard]] bool apply_hunks(FilePatch& file, std::string_view source, GitPatchInspectorReport& report,
                               const GitPatchInspectorOptions& options, std::string_view display_path,
                               std::size_t maximum_output_bytes, std::string& output,
                               std::stop_token cancellation) {
    std::string_view default_ending = "\n";
    bool over_line_limit = false;
    bool cancelled = false;
    auto original = split_source(source, default_ending, over_line_limit, cancelled, cancellation);
    if (cancelled) {
        return false;
    }
    if (over_line_limit) {
        add_finding(report, options, GitPatchFindingKind::resource_limit, std::string(display_path), 0U,
                    "The source file exceeds the line limit.");
        return false;
    }
    std::size_t added_lines = 0U;
    std::size_t deleted_lines = 0U;
    for (const auto& hunk : file.hunks) {
        for (const auto& line : hunk.lines) {
            if (((added_lines + deleted_lines) & 0x3FFU) == 0U && is_cancelled(cancellation)) {
                return false;
            }
            if (line.kind == '+') {
                ++added_lines;
            } else if (line.kind == '-') {
                ++deleted_lines;
            }
        }
    }
    if (deleted_lines > original.size() ||
        added_lines > kGitPatchInspectorMaximumLines - (original.size() - deleted_lines)) {
        report.previews_truncated = true;
        add_finding(report, options, GitPatchFindingKind::resource_limit, std::string(display_path), 0U,
                    "The resulting file exceeds the line-count limit.");
        return false;
    }
    std::vector<TextLine> result;
    result.reserve(original.size() - deleted_lines + added_lines);
    std::size_t source_cursor = 0U;
    std::size_t output_cursor = 0U;
    bool can_apply = true;
    for (const auto& hunk : file.hunks) {
        if (is_cancelled(cancellation)) {
            return false;
        }
        const std::size_t hunk_start = hunk.old_count == 0U ? hunk.old_start : hunk.old_start - 1U;
        if (hunk_start < source_cursor || hunk_start > original.size()) {
            add_finding(report, options, GitPatchFindingKind::missing_context, std::string(display_path),
                        hunk.patch_line, "The hunk starts outside the remaining source context.");
            can_apply = false;
            break;
        }
        const std::size_t new_cursor = output_cursor + (hunk_start - source_cursor);
        const std::size_t new_hunk_start = hunk.new_count == 0U ? hunk.new_start : hunk.new_start - 1U;
        if (new_cursor != new_hunk_start) {
            add_finding(report, options, GitPatchFindingKind::invalid_structure, std::string(display_path),
                        hunk.patch_line,
                        "The hunk's new-file line range is inconsistent with earlier hunks.");
            can_apply = false;
            break;
        }
        result.insert(result.end(), original.begin() + static_cast<std::ptrdiff_t>(source_cursor),
                      original.begin() + static_cast<std::ptrdiff_t>(hunk_start));
        output_cursor = new_cursor;
        source_cursor = hunk_start;
        for (const auto& line : hunk.lines) {
            if ((output_cursor & 0x3FFU) == 0U && is_cancelled(cancellation)) {
                return false;
            }
            if (line.kind == ' ' || line.kind == '-') {
                const auto expected_ending = line.old_no_newline ? std::string_view{}
                                             : line.crlf_ending  ? std::string_view{"\r\n"}
                                                                 : std::string_view{"\n"};
                if (source_cursor >= original.size() || original[source_cursor].text != line.text ||
                    original[source_cursor].ending != expected_ending) {
                    add_finding(report, options, GitPatchFindingKind::missing_context,
                                std::string(display_path), line.patch_line,
                                "A hunk context or removed line does not match the supplied source.");
                    can_apply = false;
                    break;
                }
            }
            if (line.kind == ' ') {
                auto copy = original[source_cursor];
                if (line.new_no_newline) {
                    copy.ending = {};
                }
                result.push_back(std::move(copy));
                ++output_cursor;
                ++source_cursor;
            } else if (line.kind == '-') {
                ++source_cursor;
            } else if (line.kind == '+') {
                const auto ending = line.new_no_newline ? std::string_view{}
                                    : line.crlf_ending  ? std::string_view{"\r\n"}
                                                        : default_ending;
                result.push_back({line.text, ending});
                ++output_cursor;
            }
        }
        if (!can_apply) {
            break;
        }
    }
    if (!can_apply) {
        return false;
    }
    if (is_cancelled(cancellation)) {
        return false;
    }
    result.insert(result.end(), original.begin() + static_cast<std::ptrdiff_t>(source_cursor),
                  original.end());
    for (std::size_t index = 0U; index + 1U < result.size(); ++index) {
        if ((index & 0x3FFU) == 0U && is_cancelled(cancellation)) {
            return false;
        }
        if (result[index].ending.empty()) {
            add_finding(report, options, GitPatchFindingKind::invalid_structure, std::string(display_path),
                        0U, "A no-newline marker appears before the final output line.");
            return false;
        }
    }
    bool exceeded = false;
    output = serialize_lines(result, maximum_output_bytes, exceeded, cancellation);
    if (exceeded) {
        report.previews_truncated = true;
        add_finding(report, options, GitPatchFindingKind::resource_limit, std::string(display_path), 0U,
                    "The dry-run preview exceeds the configured output limit.");
        return false;
    }
    return true;
}

} // namespace

OperationResult<GitPatchInspectorReport> inspect_git_patch(std::string_view patch,
                                                           const GitPatchSourceFiles& source_files,
                                                           const GitPatchInspectorOptions& options,
                                                           std::stop_token cancellation) {
    if (patch.size() > kGitPatchInspectorMaximumPatchBytes) {
        return invalid_input("The patch exceeds the 16 MiB input limit.");
    }
    if (source_files.size() > kGitPatchInspectorMaximumFiles) {
        return invalid_input("The supplied source file count exceeds the hard limit.");
    }
    if (options.expected_binary_paths.size() > kGitPatchInspectorMaximumFiles) {
        return invalid_input("The expected binary path count exceeds the hard limit.");
    }
    if (options.maximum_findings == 0U || options.maximum_findings > kGitPatchInspectorMaximumFindings ||
        options.maximum_preview_bytes > kGitPatchInspectorMaximumPreviewBytes) {
        return invalid_input("Inspector limits must be positive and within the supported bounds.");
    }
    if (is_cancelled(cancellation)) {
        return OperationError{OperationErrorCode::cancelled, "Patch inspection was cancelled."};
    }
    bool validation_cancelled = false;
    if (!valid_utf8(patch, cancellation, &validation_cancelled)) {
        if (validation_cancelled) {
            return OperationError{OperationErrorCode::cancelled, "Patch inspection was cancelled."};
        }
        return invalid_input("The patch must be valid UTF-8 text without NUL bytes.");
    }

    GitPatchInspectorReport report;
    report.patch_bytes = patch.size();
    std::size_t total_source_bytes = 0U;
    std::size_t source_index = 0U;
    for (const auto& [path, contents] : source_files) {
        if ((source_index++ & 0x1FU) == 0U && is_cancelled(cancellation)) {
            return OperationError{OperationErrorCode::cancelled, "Patch inspection was cancelled."};
        }
        if (!safe_repo_path(path)) {
            return invalid_input("A supplied source key is not a safe repository-relative path.");
        }
        if (contents.size() > kGitPatchInspectorMaximumSourceBytes - total_source_bytes) {
            return invalid_input("The supplied source contents exceed the 64 MiB aggregate limit.");
        }
        total_source_bytes += contents.size();
        validation_cancelled = false;
        if (!valid_utf8(contents, cancellation, &validation_cancelled)) {
            if (validation_cancelled) {
                return OperationError{OperationErrorCode::cancelled, "Patch inspection was cancelled."};
            }
            return invalid_input("Supplied source contents must be UTF-8 text without NUL bytes.");
        }
    }
    report.source_bytes = total_source_bytes;
    for (const auto& path : options.expected_binary_paths) {
        if (!safe_repo_path(path)) {
            return invalid_input("An expected binary path is not a safe repository-relative path.");
        }
    }
    if (is_cancelled(cancellation)) {
        return OperationError{OperationErrorCode::cancelled, "Patch inspection was cancelled."};
    }

    bool patch_lines_limited = false;
    bool split_cancelled = false;
    const auto lines = split_patch_lines(patch, patch_lines_limited, split_cancelled, cancellation);
    if (split_cancelled) {
        return OperationError{OperationErrorCode::cancelled, "Patch inspection was cancelled."};
    }
    if (patch_lines_limited) {
        return invalid_input("The patch exceeds the line-count limit.");
    }
    std::vector<std::pair<std::size_t, std::size_t>> sections;
    bool found_first_diff = false;
    bool mail_preamble = false;
    for (std::size_t index = 0U; index < lines.size(); ++index) {
        if ((index & 0x3FFU) == 0U && is_cancelled(cancellation)) {
            return OperationError{OperationErrorCode::cancelled, "Patch inspection was cancelled."};
        }
        if (starts_with(lines[index].text, "diff --git ")) {
            found_first_diff = true;
            if (sections.size() >= kGitPatchInspectorMaximumFiles) {
                return invalid_input("The patch exceeds the file-section limit.");
            }
            sections.emplace_back(index, lines.size());
            if (sections.size() > 1U) {
                sections[sections.size() - 2U].second = index;
            }
        } else if (!found_first_diff && !lines[index].text.empty() && !mail_preamble) {
            if (starts_with(lines[index].text, "From ")) {
                mail_preamble = true;
            } else {
                add_finding(report, options, GitPatchFindingKind::invalid_structure, {}, lines[index].number,
                            "Patch content appears before the first diff --git header.");
                found_first_diff = true;
            }
        }
    }
    if (sections.empty()) {
        add_finding(report, options, GitPatchFindingKind::invalid_structure, {}, 0U,
                    "No diff --git file sections were found.");
        return report;
    }

    std::vector<FilePatch> files;
    files.reserve(sections.size());
    for (const auto& [begin, end] : sections) {
        if (is_cancelled(cancellation)) {
            return OperationError{OperationErrorCode::cancelled, "Patch inspection was cancelled."};
        }
        FilePatch file;
        (void)parse_patch_section(lines, begin, end, file, report, options, cancellation);
        if (is_cancelled(cancellation)) {
            return OperationError{OperationErrorCode::cancelled, "Patch inspection was cancelled."};
        }
        files.push_back(std::move(file));
    }

    std::set<std::string, std::less<>> seen_touched_paths;
    for (std::size_t file_index = 0U; file_index < files.size(); ++file_index) {
        if (is_cancelled(cancellation)) {
            return OperationError{OperationErrorCode::cancelled, "Patch inspection was cancelled."};
        }
        auto& file = files[file_index];
        const bool has_headers = file.old_header_path.has_value() && file.new_header_path.has_value();
        const bool added = file.new_file_mode || (has_headers && file.old_header_path->empty());
        const bool deleted = file.deleted_file_mode || (has_headers && file.new_header_path->empty());
        const std::string old_path =
            added ? std::string{}
                  : (has_headers && !file.old_header_path->empty() ? *file.old_header_path
                                                                   : file.old_diff_path);
        const std::string new_path =
            deleted ? std::string{}
                    : (has_headers && !file.new_header_path->empty() ? *file.new_header_path
                                                                     : file.new_diff_path);
        std::set<std::string, std::less<>> section_paths;
        for (const auto& path : {old_path, new_path}) {
            if (path.empty() || !section_paths.insert(path).second) {
                continue;
            }
            if (!seen_touched_paths.insert(path).second) {
                mark_invalid(file, report, options, path, file.header_line,
                             "Multiple patch sections modify the same repository path.",
                             GitPatchFindingKind::path_inconsistency);
            }
        }
        GitPatchFilePreview preview;
        preview.old_path = added ? std::string{} : old_path;
        preview.new_path = deleted ? std::string{} : new_path;
        preview.added = added;
        preview.deleted = deleted;
        preview.renamed = !added && !deleted && old_path != new_path;
        preview.copied = file.copy_from.has_value() || file.copy_to.has_value();
        preview.binary = file.binary;

        if (file.binary) {
            if (!options.expected_binary_paths.contains(old_path) &&
                !options.expected_binary_paths.contains(new_path)) {
                add_finding(report, options, GitPatchFindingKind::unexpected_binary_change, old_path,
                            file.header_line,
                            "The patch contains an unlisted binary change that cannot be previewed.",
                            GitPatchFindingSeverity::warning);
            }
            report.files.push_back(std::move(preview));
            continue;
        }

        if (!has_headers && !file.hunks.empty()) {
            mark_invalid(file, report, options, old_path, file.header_line,
                         "Text hunks require matching old-file and new-file headers.");
        }
        if (!file.hunks.empty() && !has_headers) {
            report.files.push_back(std::move(preview));
            continue;
        }
        if (!added && !source_files.contains(old_path)) {
            add_finding(report, options, GitPatchFindingKind::missing_context, old_path, file.header_line,
                        "The original source content was not supplied for this patch path.");
            report.files.push_back(std::move(preview));
            continue;
        }
        if (added && source_files.contains(new_path)) {
            mark_invalid(file, report, options, new_path, file.header_line,
                         "The patch adds a path that already exists in the supplied source set.",
                         GitPatchFindingKind::path_inconsistency);
        }
        if (!added && !new_path.empty() && new_path != old_path && source_files.contains(new_path)) {
            mark_invalid(file, report, options, new_path, file.header_line,
                         "The rename or copy destination already exists in the supplied source set.",
                         GitPatchFindingKind::path_inconsistency);
        }
        if (file.hunks.empty()) {
            // Mode-only and rename-only changes retain the original bytes as their dry-run preview.
            if (file.valid && !added && !deleted) {
                const auto& source = source_files.at(old_path);
                const std::size_t remaining_preview_bytes =
                    options.maximum_preview_bytes - report.preview_bytes;
                if (source.size() > remaining_preview_bytes) {
                    report.previews_truncated = true;
                    add_finding(report, options, GitPatchFindingKind::resource_limit, preview.new_path,
                                file.header_line, "The dry-run preview exceeds the configured output limit.");
                } else {
                    preview.preview_text = source;
                    preview.preview_available = file.valid;
                }
            } else {
                preview.preview_available = file.valid;
            }
        } else {
            const std::string_view source = added ? std::string_view{} : source_files.at(old_path);
            std::string output;
            const std::size_t remaining_preview_bytes = options.maximum_preview_bytes - report.preview_bytes;
            const bool applied =
                file.valid && apply_hunks(file, source, report, options,
                                          added ? std::string_view(new_path) : std::string_view(old_path),
                                          remaining_preview_bytes, output, cancellation);
            if (is_cancelled(cancellation)) {
                return OperationError{OperationErrorCode::cancelled, "Patch inspection was cancelled."};
            }
            if (applied) {
                preview.preview_text = std::move(output);
                preview.preview_available = true;
            }
        }
        if (preview.preview_available) {
            if (preview.preview_text.size() > options.maximum_preview_bytes - report.preview_bytes) {
                preview.preview_text.clear();
                preview.preview_available = false;
                report.previews_truncated = true;
                add_finding(report, options, GitPatchFindingKind::resource_limit, preview.new_path,
                            file.header_line,
                            "The aggregate dry-run preview exceeds the configured output limit.");
            } else {
                report.preview_bytes += preview.preview_text.size();
            }
        }
        report.files.push_back(std::move(preview));
    }
    return report;
}

std::string_view to_string(GitPatchFindingKind kind) noexcept {
    switch (kind) {
    case GitPatchFindingKind::invalid_structure:
        return "invalid_structure";
    case GitPatchFindingKind::missing_context:
        return "missing_context";
    case GitPatchFindingKind::whitespace_error:
        return "whitespace_error";
    case GitPatchFindingKind::conflict_marker:
        return "conflict_marker";
    case GitPatchFindingKind::unsafe_path:
        return "unsafe_path";
    case GitPatchFindingKind::path_inconsistency:
        return "path_inconsistency";
    case GitPatchFindingKind::unexpected_binary_change:
        return "unexpected_binary_change";
    case GitPatchFindingKind::resource_limit:
        return "resource_limit";
    }
    return "unknown";
}

std::string_view to_string(GitPatchFindingSeverity severity) noexcept {
    switch (severity) {
    case GitPatchFindingSeverity::warning:
        return "warning";
    case GitPatchFindingSeverity::error:
        return "error";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
