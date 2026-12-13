// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kRegexWorkbenchMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kRegexWorkbenchMaximumPatternBytes = 4U << 10U;
inline constexpr std::size_t kRegexWorkbenchMaximumReplacementBytes = 64U << 10U;
inline constexpr std::size_t kRegexWorkbenchMaximumCaptureGroups = 64U;
inline constexpr std::size_t kRegexWorkbenchMaximumMatches = 10'000U;
inline constexpr std::size_t kRegexWorkbenchMaximumPreviewBytes = 8U << 20U;
inline constexpr std::size_t kRegexWorkbenchMaximumCompiledMemoryBytes = 8U << 20U;
inline constexpr std::size_t kRegexWorkbenchMaximumEscapeInputBytes = 64U << 10U;
inline constexpr std::size_t kRegexWorkbenchMaximumEscapeOutputBytes = 128U << 10U;
inline constexpr std::size_t kRegexWorkbenchPerformanceWarningPatternBytes = 1U << 10U;
inline constexpr std::size_t kRegexWorkbenchPerformanceWarningWorkEstimate = 64U << 20U;

struct RegexByteRange {
    std::size_t start_byte{};
    std::size_t byte_length{};

    friend bool operator==(const RegexByteRange&, const RegexByteRange&) = default;
};

enum class RegexCaptureState { matched, unmatched, empty_input_ambiguous };

struct RegexCapturePreview {
    // Capture numbers start at 1. Capture 0 is represented by RegexMatchPreview::full_match.
    std::size_t group_number{};
    RegexCaptureState state{RegexCaptureState::unmatched};
    std::optional<RegexByteRange> range;
};

struct RegexMatchPreview {
    RegexByteRange full_match;
    std::vector<RegexCapturePreview> captures;
};

struct RegexHighlightSpan {
    // Full match range for review-layer highlighting; no markup is inserted into source text.
    RegexByteRange range;
};

enum class RegexPerformanceWarningKind {
    large_pattern,
    pattern_input_work_estimate,
    match_limit_reached,
    replacement_preview_limit_reached
};

struct RegexPerformanceWarning {
    RegexPerformanceWarningKind kind{RegexPerformanceWarningKind::large_pattern};
    std::string explanation;
};

struct RegexWorkbenchOptions {
    bool case_sensitive{true};
    bool dot_matches_newline{};
    // A per-operation cap that may be lowered from the hard maximum.
    std::size_t maximum_matches{kRegexWorkbenchMaximumMatches};
};

struct RegexWorkbenchReport {
    bool pattern_valid{};
    std::optional<std::string> pattern_error;
    bool replacement_requested{};
    std::optional<bool> replacement_valid;
    std::optional<std::string> replacement_error;
    std::optional<std::string> replacement_preview;
    std::optional<std::string> replacement_preview_omitted_reason;
    std::vector<RegexMatchPreview> matches;
    std::vector<RegexHighlightSpan> highlight_spans;
    std::vector<RegexPerformanceWarning> performance_warnings;
    // This is exact unless match_count_is_lower_bound is true. In that case one extra match was
    // observed after the storage cap, so the true count is at least this value.
    std::size_t match_count{};
    bool match_count_is_lower_bound{};
    std::size_t input_bytes{};
    std::size_t pattern_bytes{};
    std::size_t replacement_bytes{};
};

// Matches UTF-8 text with RE2, returns byte ranges for UI highlighting and capture groups, and
// optionally builds a bounded replacement preview. RE2's non-backtracking engine is used for all
// pattern execution. Unsupported syntax is reported as a safe report result. Inputs and caller
// buffers are never mutated; replacements are preview-only.
[[nodiscard]] OperationResult<RegexWorkbenchReport>
run_regex_workbench(std::string_view text, std::string_view pattern,
                    std::optional<std::string_view> replacement = std::nullopt,
                    const RegexWorkbenchOptions& options = {}, std::stop_token cancellation = {});

// Returns an RE2 expression that matches the supplied literal text exactly. This does not execute
// or compile the returned expression.
[[nodiscard]] OperationResult<std::string> escape_regex_literal(std::string_view literal,
                                                                std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(RegexCaptureState state) noexcept;
[[nodiscard]] std::string_view to_string(RegexPerformanceWarningKind kind) noexcept;

} // namespace nudglet::diagnostics
