// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/regex_workbench.h"

#include <re2/re2.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

struct Utf8Issue {
    std::size_t offset{};
};

[[nodiscard]] bool is_continuation(unsigned char value) noexcept { return value >= 0x80U && value <= 0xBFU; }

[[nodiscard]] std::optional<Utf8Issue> first_invalid_utf8(std::string_view text,
                                                          std::stop_token cancellation) noexcept {
    for (std::size_t offset = 0U; offset < text.size();) {
        if ((offset & 0xFFFU) == 0U && cancellation.stop_requested()) {
            return std::nullopt;
        }
        const auto first = static_cast<unsigned char>(text[offset]);
        if (first <= 0x7FU) {
            ++offset;
            continue;
        }

        std::size_t width = 0U;
        if (first >= 0xC2U && first <= 0xDFU) {
            width = 2U;
        } else if (first >= 0xE0U && first <= 0xEFU) {
            width = 3U;
        } else if (first >= 0xF0U && first <= 0xF4U) {
            width = 4U;
        } else {
            return Utf8Issue{offset};
        }
        if (width > text.size() - offset) {
            return Utf8Issue{offset};
        }
        const auto second = static_cast<unsigned char>(text[offset + 1U]);
        if (!is_continuation(second) || (first == 0xE0U && second < 0xA0U) ||
            (first == 0xEDU && second > 0x9FU) || (first == 0xF0U && second < 0x90U) ||
            (first == 0xF4U && second > 0x8FU)) {
            return Utf8Issue{offset};
        }
        for (std::size_t index = 2U; index < width; ++index) {
            if (!is_continuation(static_cast<unsigned char>(text[offset + index]))) {
                return Utf8Issue{offset + index};
            }
        }
        offset += width;
    }
    return std::nullopt;
}

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] bool append_bounded(std::string& output, std::string_view bytes) {
    if (bytes.empty()) {
        return true;
    }
    if (output.size() > kRegexWorkbenchMaximumPreviewBytes ||
        bytes.size() > kRegexWorkbenchMaximumPreviewBytes - output.size()) {
        return false;
    }
    output.append(bytes.data(), bytes.size());
    return true;
}

[[nodiscard]] bool append_rewrite(std::string& output, std::string_view rewrite,
                                  const std::vector<absl::string_view>& groups) {
    for (std::size_t index = 0U; index < rewrite.size(); ++index) {
        if (rewrite[index] != '\\') {
            if (!append_bounded(output, rewrite.substr(index, 1U))) {
                return false;
            }
            continue;
        }
        ++index;
        if (index >= rewrite.size()) {
            // CheckRewriteString should reject a trailing escape. Keep this expansion bounded and
            // memory-safe even if the dependency's validation behavior changes.
            return false;
        }
        const auto escaped = rewrite[index];
        if (escaped == '\\') {
            if (!append_bounded(output, "\\")) {
                return false;
            }
            continue;
        }
        const auto group_number = static_cast<std::size_t>(escaped - '0');
        if (group_number < groups.size() && groups[group_number].data() != nullptr &&
            !append_bounded(output,
                            std::string_view(groups[group_number].data(), groups[group_number].size()))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::size_t next_utf8_boundary(std::string_view text, std::size_t offset) noexcept {
    if (offset >= text.size()) {
        return text.size();
    }
    const auto first = static_cast<unsigned char>(text[offset]);
    std::size_t width = 1U;
    if (first >= 0xC2U && first <= 0xDFU) {
        width = 2U;
    } else if (first >= 0xE0U && first <= 0xEFU) {
        width = 3U;
    } else if (first >= 0xF0U && first <= 0xF4U) {
        width = 4U;
    }
    return std::min(text.size(), offset + width);
}

[[nodiscard]] std::size_t byte_offset(std::string_view input, absl::string_view range,
                                      std::size_t fallback) noexcept {
    if (range.data() == nullptr || input.empty()) {
        return fallback;
    }
    return static_cast<std::size_t>(range.data() - input.data());
}

void add_performance_warnings(RegexWorkbenchReport& report, std::string_view pattern, std::string_view text) {
    if (pattern.size() >= kRegexWorkbenchPerformanceWarningPatternBytes) {
        report.performance_warnings.push_back(
            RegexPerformanceWarning{RegexPerformanceWarningKind::large_pattern,
                                    "This pattern is large; compilation and matching may take longer. "
                                    "RE2 remains non-backtracking."});
    }
    if (!pattern.empty() && text.size() > kRegexWorkbenchPerformanceWarningWorkEstimate / pattern.size()) {
        report.performance_warnings.push_back(RegexPerformanceWarning{
            RegexPerformanceWarningKind::pattern_input_work_estimate,
            "The pattern and input are both large. RE2 avoids catastrophic backtracking, "
            "but total work still grows with pattern and input size."});
    }
}

} // namespace

OperationResult<RegexWorkbenchReport> run_regex_workbench(std::string_view text, std::string_view pattern,
                                                          std::optional<std::string_view> replacement,
                                                          const RegexWorkbenchOptions& options,
                                                          std::stop_token cancellation) {
    if (text.size() > kRegexWorkbenchMaximumInputBytes) {
        return invalid_input("Regex Workbench accepts at most 1 MiB of input text.");
    }
    if (pattern.size() > kRegexWorkbenchMaximumPatternBytes) {
        return invalid_input("Regex Workbench accepts patterns up to 4 KiB.");
    }
    if (replacement.has_value() && replacement->size() > kRegexWorkbenchMaximumReplacementBytes) {
        return invalid_input("Regex Workbench accepts replacement text up to 64 KiB.");
    }
    if (options.maximum_matches == 0U || options.maximum_matches > kRegexWorkbenchMaximumMatches) {
        return invalid_input("The requested match limit must be between 1 and 10,000.");
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The regex workbench operation was cancelled."};
    }
    if (const auto issue = first_invalid_utf8(text, cancellation); issue.has_value()) {
        return invalid_input("Input text is not valid UTF-8 at byte " + std::to_string(issue->offset) + ".");
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The regex workbench operation was cancelled."};
    }
    if (const auto issue = first_invalid_utf8(pattern, cancellation); issue.has_value()) {
        return invalid_input("The regex pattern is not valid UTF-8 at byte " + std::to_string(issue->offset) +
                             ".");
    }
    if (replacement.has_value()) {
        if (const auto issue = first_invalid_utf8(*replacement, cancellation); issue.has_value()) {
            return invalid_input("Replacement text is not valid UTF-8 at byte " +
                                 std::to_string(issue->offset) + ".");
        }
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The regex workbench operation was cancelled."};
    }

    RegexWorkbenchReport report;
    report.input_bytes = text.size();
    report.pattern_bytes = pattern.size();
    report.replacement_requested = replacement.has_value();
    report.replacement_bytes = replacement.has_value() ? replacement->size() : 0U;
    add_performance_warnings(report, pattern, text);

    re2::RE2::Options re2_options;
    re2_options.set_encoding(re2::RE2::Options::EncodingUTF8);
    re2_options.set_case_sensitive(options.case_sensitive);
    re2_options.set_dot_nl(options.dot_matches_newline);
    re2_options.set_log_errors(false);
    re2_options.set_max_mem(static_cast<std::int64_t>(kRegexWorkbenchMaximumCompiledMemoryBytes));
    const auto pattern_view = absl::string_view(pattern.data(), pattern.size());
    re2::RE2 expression(pattern_view, re2_options);
    if (!expression.ok()) {
        report.pattern_valid = false;
        report.pattern_error = "RE2 could not compile this pattern. Check its syntax; lookaround assertions "
                               "and backreferences are "
                               "not supported.";
        if (replacement.has_value()) {
            report.replacement_valid = false;
            report.replacement_error = "Replacement validation requires a valid pattern.";
        }
        return report;
    }
    report.pattern_valid = true;

    const auto capture_group_count = expression.NumberOfCapturingGroups();
    if (capture_group_count < 0 ||
        static_cast<std::size_t>(capture_group_count) > kRegexWorkbenchMaximumCaptureGroups) {
        return invalid_input("Regex Workbench supports at most 64 capture groups.");
    }

    bool replacement_is_valid = false;
    if (replacement.has_value()) {
        std::string rewrite_error;
        replacement_is_valid = expression.CheckRewriteString(
            absl::string_view(replacement->data(), replacement->size()), &rewrite_error);
        report.replacement_valid = replacement_is_valid;
        if (!replacement_is_valid) {
            report.replacement_error =
                "Replacement syntax is invalid or refers to a capture group that does not exist.";
        }
    }

    std::vector<absl::string_view> group_views(static_cast<std::size_t>(capture_group_count) + 1U);
    const auto source = absl::string_view(text.data(), text.size());
    std::size_t search_offset = 0U;
    std::size_t copy_offset = 0U;
    bool replacement_preview_overflowed = false;
    std::string replacement_preview;
    if (replacement.has_value() && replacement_is_valid) {
        replacement_preview.reserve(std::min(text.size(), kRegexWorkbenchMaximumPreviewBytes));
    }

    while (search_offset <= text.size()) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled,
                                  "The regex workbench operation was cancelled."};
        }
        if (!expression.Match(source, search_offset, text.size(), re2::RE2::UNANCHORED, group_views.data(),
                              static_cast<int>(group_views.size()))) {
            break;
        }

        if (report.matches.size() >= options.maximum_matches) {
            ++report.match_count;
            report.match_count_is_lower_bound = true;
            report.performance_warnings.push_back(RegexPerformanceWarning{
                RegexPerformanceWarningKind::match_limit_reached,
                "The match storage limit was reached; the reported match count is a lower "
                "bound."});
            break;
        }

        const auto full_match = group_views.front();
        const auto match_start = byte_offset(text, full_match, search_offset);
        const auto match_length = full_match.size();
        const auto match_end = match_start + match_length;
        if (match_start < copy_offset || match_end > text.size()) {
            return OperationError{OperationErrorCode::internal_error,
                                  "The regex engine returned an invalid match range."};
        }

        RegexMatchPreview match;
        match.full_match = RegexByteRange{match_start, match_length};
        match.captures.reserve(static_cast<std::size_t>(capture_group_count));
        for (std::size_t group_number = 1U; group_number < group_views.size(); ++group_number) {
            const auto group = group_views[group_number];
            RegexCapturePreview capture;
            capture.group_number = group_number;
            if (group.data() != nullptr) {
                capture.state = RegexCaptureState::matched;
                capture.range = RegexByteRange{byte_offset(text, group, match_start), group.size()};
            } else if (text.empty()) {
                capture.state = RegexCaptureState::empty_input_ambiguous;
                capture.range = RegexByteRange{0U, 0U};
            } else {
                capture.state = RegexCaptureState::unmatched;
            }
            match.captures.push_back(std::move(capture));
        }
        report.matches.push_back(std::move(match));
        report.highlight_spans.push_back(RegexHighlightSpan{RegexByteRange{match_start, match_length}});
        ++report.match_count;

        if (replacement.has_value() && replacement_is_valid && !replacement_preview_overflowed) {
            const auto unmatched = text.substr(copy_offset, match_start - copy_offset);
            if (!append_bounded(replacement_preview, unmatched) ||
                !append_rewrite(replacement_preview, *replacement, group_views)) {
                replacement_preview_overflowed = true;
                replacement_preview.clear();
            }
        }

        copy_offset = match_end;
        if (match_length == 0U) {
            if (match_end >= text.size()) {
                break;
            }
            search_offset = next_utf8_boundary(text, match_end);
        } else {
            search_offset = match_end;
        }
    }

    if (replacement.has_value() && replacement_is_valid) {
        if (report.match_count_is_lower_bound) {
            report.replacement_preview_omitted_reason =
                "The match limit was reached, so a complete replacement preview was not produced.";
        } else if (replacement_preview_overflowed ||
                   !append_bounded(replacement_preview, text.substr(copy_offset))) {
            report.replacement_preview_omitted_reason =
                "The replacement preview would exceed the 8 MiB output limit.";
            report.performance_warnings.push_back(RegexPerformanceWarning{
                RegexPerformanceWarningKind::replacement_preview_limit_reached,
                "The replacement preview was omitted because its bounded output size was "
                "exceeded."});
        } else {
            report.replacement_preview = std::move(replacement_preview);
        }
    }

    return report;
}

OperationResult<std::string> escape_regex_literal(std::string_view literal, std::stop_token cancellation) {
    if (literal.size() > kRegexWorkbenchMaximumEscapeInputBytes) {
        return invalid_input("Regex escaping accepts at most 64 KiB of literal text.");
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The regex escaping operation was cancelled."};
    }
    if (const auto issue = first_invalid_utf8(literal, cancellation); issue.has_value()) {
        return invalid_input("Literal text is not valid UTF-8 at byte " + std::to_string(issue->offset) +
                             ".");
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The regex escaping operation was cancelled."};
    }
    auto escaped = re2::RE2::QuoteMeta(absl::string_view(literal.data(), literal.size()));
    if (escaped.size() > kRegexWorkbenchMaximumEscapeOutputBytes) {
        return OperationError{OperationErrorCode::internal_error,
                              "The escaped literal exceeded its documented output bound."};
    }
    return escaped;
}

std::string_view to_string(RegexCaptureState state) noexcept {
    switch (state) {
    case RegexCaptureState::matched:
        return "matched";
    case RegexCaptureState::unmatched:
        return "unmatched";
    case RegexCaptureState::empty_input_ambiguous:
        return "empty_input_ambiguous";
    }
    return "unknown";
}

std::string_view to_string(RegexPerformanceWarningKind kind) noexcept {
    switch (kind) {
    case RegexPerformanceWarningKind::large_pattern:
        return "large_pattern";
    case RegexPerformanceWarningKind::pattern_input_work_estimate:
        return "pattern_input_work_estimate";
    case RegexPerformanceWarningKind::match_limit_reached:
        return "match_limit_reached";
    case RegexPerformanceWarningKind::replacement_preview_limit_reached:
        return "replacement_preview_limit_reached";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
