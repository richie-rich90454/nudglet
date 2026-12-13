// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kStackTraceOrganizerMaximumReports = 128U;
inline constexpr std::size_t kStackTraceOrganizerMaximumTotalInputBytes = 4U << 20U;
inline constexpr std::size_t kStackTraceOrganizerMaximumReportBytes = 512U << 10U;
inline constexpr std::size_t kStackTraceOrganizerMaximumLineBytes = 16U << 10U;
inline constexpr std::size_t kStackTraceOrganizerMaximumFramesPerReport = 256U;
inline constexpr std::size_t kStackTraceOrganizerMaximumExceptionsPerReport = 32U;
inline constexpr std::size_t kStackTraceOrganizerMaximumFindings = 2'000U;
inline constexpr std::size_t kStackTraceOrganizerMaximumCommonLocations = 1'024U;
inline constexpr std::size_t kStackTraceOrganizerMaximumSimilarityLinks = 4'096U;
inline constexpr std::size_t kStackTraceOrganizerMaximumPreviewFieldBytes = 512U;

enum class StackTraceFindingKind {
    empty_report,
    invalid_utf8,
    oversized_line,
    frame_limit,
    exception_limit,
    preview_limit,
    unrecognized_report
};

struct StackTraceFinding {
    StackTraceFindingKind kind{StackTraceFindingKind::unrecognized_report};
    std::size_t report_index{};
    std::size_t line_number{};
    std::size_t byte_offset{};
    std::size_t byte_length{};
    // Diagnostic text never includes a raw source line or exception message.
    std::string explanation;
};

struct StackTraceExceptionPreview {
    std::string type;
    std::string message_preview;
    bool message_truncated{};
};

struct StackTraceFramePreview {
    std::size_t frame_index{};
    std::string function;
    std::string source_path;
    std::optional<std::size_t> line_number;
    std::optional<std::size_t> column_number;
};

struct StackTraceReportPreview {
    std::size_t report_index{};
    std::size_t input_bytes{};
    std::vector<StackTraceExceptionPreview> exception_chain;
    std::vector<StackTraceFramePreview> frames;
    std::optional<std::size_t> failure_group_id;
    bool frames_truncated{};
    bool exceptions_truncated{};
    bool lines_truncated{};
};

struct StackTraceFailureGroup {
    std::size_t group_id{};
    std::size_t representative_report_index{};
    std::vector<std::size_t> report_indices;
    std::size_t exact_duplicate_count{};
};

struct StackTraceSimilarityLink {
    std::size_t first_failure_group_id{};
    std::size_t second_failure_group_id{};
    std::size_t common_frame_prefix_count{};
    // Integer percentage based on common ordered frame prefix / longer trace length.
    std::size_t similarity_percent{};
};

struct StackTraceSimilarCluster {
    std::size_t cluster_id{};
    std::vector<std::size_t> failure_group_ids;
};

struct StackTraceCommonSourceLocation {
    std::string source_path;
    std::optional<std::size_t> line_number;
    std::size_t occurrence_count{};
    std::vector<std::size_t> report_indices;
};

struct StackTraceOrganizerOptions {
    // Similarity uses ordered frame prefixes while ignoring source line and column numbers.
    std::size_t minimum_similarity_percent{60U};
    std::size_t minimum_common_frame_prefix{2U};
};

struct StackTraceOrganizerReport {
    std::size_t input_bytes{};
    std::vector<StackTraceReportPreview> reports;
    std::vector<StackTraceFailureGroup> identical_failure_groups;
    std::vector<StackTraceSimilarityLink> similar_trace_links;
    std::vector<StackTraceSimilarCluster> similar_trace_clusters;
    std::vector<StackTraceCommonSourceLocation> common_source_locations;
    std::vector<StackTraceFinding> findings;
    bool findings_truncated{};
    bool similarities_truncated{};
    bool common_locations_truncated{};
};

// Each input view is one crash report. The organizer parses common Python, Java, .NET, Node.js,
// and symbolized native frame forms. It groups exact normalized failures and links similar traces
// by ordered frame prefixes. It never returns raw stack lines; displayed exception/function/path
// fields are bounded and scrub likely credentials/tokens before they enter the report.
[[nodiscard]] OperationResult<StackTraceOrganizerReport>
organize_stack_traces(std::span<const std::string_view> crash_reports,
                      const StackTraceOrganizerOptions& options = {}, std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(StackTraceFindingKind kind) noexcept;

} // namespace nudglet::diagnostics
