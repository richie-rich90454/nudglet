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

inline constexpr std::size_t kBuildLogMaximumSources = 128U;
inline constexpr std::size_t kBuildLogMaximumInputBytes = 16U << 20U;
inline constexpr std::size_t kBuildLogMaximumLineBytes = 64U << 10U;
inline constexpr std::size_t kBuildLogMaximumDiagnostics = 10'000U;
inline constexpr std::size_t kBuildLogMaximumCandidates = 5'000U;
inline constexpr std::size_t kBuildLogMaximumResultBytes = 4U << 20U;
inline constexpr std::size_t kBuildLogMaximumLocationBytes = 4'096U;

enum class BuildLogDiagnosticKind {
    missing_dependency,
    compiler_mismatch,
    linker_failure,
    configuration_error,
    compiler_error,
    build_system_error,
    unclassified_error,
    warning
};

enum class BuildLogTool { gcc, clang, msvc, rustc, linker, cmake, ninja, make, unknown };

enum class BuildLogDiagnosticRole { root_cause_candidate, likely_cascade, warning };

enum class BuildLogCandidateConfidence { strong_signal, heuristic };

struct BuildLogInput {
    // Each input is one already-read UTF-8-compatible compiler or build log. Its name and contents
    // are borrowed only for the duration of the call and are never copied into the report.
    std::string_view name;
    std::string_view text;
};

struct BuildLogOptions {
    // Per-operation limits can be lowered, but not raised above the public hard limits.
    std::size_t maximum_sources{64U};
    std::size_t maximum_input_bytes{8U << 20U};
    std::size_t maximum_line_bytes{32U << 10U};
    std::size_t maximum_diagnostics{5'000U};
    std::size_t maximum_candidates{2'000U};
    std::size_t maximum_result_bytes{2U << 20U};
};

struct BuildLogSourceLocation {
    // Only safe relative source paths are included. Absolute paths, traversal paths, malformed
    // UTF-8 paths, and paths containing control characters are omitted to avoid leaking host data.
    std::string relative_path;
    std::size_t line{}; // One-based compiler source line.
    std::optional<std::size_t> column;

    friend bool operator==(const BuildLogSourceLocation&, const BuildLogSourceLocation&) = default;
};

struct BuildLogDiagnostic {
    BuildLogDiagnosticKind kind{BuildLogDiagnosticKind::unclassified_error};
    BuildLogDiagnosticRole role{BuildLogDiagnosticRole::root_cause_candidate};
    BuildLogTool tool{BuildLogTool::unknown};
    std::size_t source_index{}; // Index in the caller's input span; no source name is retained.
    std::size_t log_line{};     // One-based physical log line.
    std::optional<BuildLogSourceLocation> source_location;
    // A compiler/linker identifier such as C1083 or LNK2019. Raw diagnostic text is never returned.
    std::optional<std::string> diagnostic_code;
    std::optional<std::size_t> root_cause_candidate_id;
    // Fixed, non-sensitive summary derived from `kind`; it never copies log text or literal values.
    std::string summary;
};

struct BuildLogRootCauseCandidate {
    std::size_t candidate_id{};
    BuildLogDiagnosticKind kind{BuildLogDiagnosticKind::unclassified_error};
    BuildLogCandidateConfidence confidence{BuildLogCandidateConfidence::heuristic};
    std::size_t source_index{};
    std::size_t first_log_line{};
    std::optional<BuildLogSourceLocation> source_location;
    // Indexes into `diagnostics`; the first index is the candidate, remaining indexes are likely
    // cascades attributed by narrow, documented heuristics.
    std::vector<std::size_t> diagnostic_indices;
    std::string explanation;
};

struct BuildLogReport {
    std::size_t sources_inspected{};
    std::size_t input_bytes{};
    std::size_t log_lines_scanned{};
    std::size_t oversized_lines_skipped{};
    std::size_t diagnostics_truncated_count{};
    std::size_t candidates_truncated_count{};
    // Estimated owned report storage, including the fixed report object and retained strings.
    std::size_t result_bytes{};
    std::optional<std::size_t> first_error_diagnostic_index;
    std::vector<BuildLogDiagnostic> diagnostics; // Source order, then physical line order.
    std::vector<BuildLogRootCauseCandidate> root_cause_candidates;
    bool diagnostics_truncated{};
    bool candidates_truncated{};
    bool result_truncated{};
};

// Extracts common GCC/Clang, MSVC, rustc, linker, CMake, Ninja, and Make diagnostics from bounded,
// already-read logs. Root candidates are ranked by their first occurrence. Only explicit missing-
// dependency/compiler-compatibility signals are classified as strong; other candidates are
// heuristics. Build-stop summaries and a narrow set of same-file follow-on errors may be attached
// as likely cascades. This is not a compiler parser: unsupported formats and causal relationships
// remain unclassified, and no diagnostic is asserted to be the unique root cause. The operation is
// deterministic, read-only, cancellation-aware, and never returns raw log lines or absolute paths.
[[nodiscard]] OperationResult<BuildLogReport>
extract_build_log_root_causes(std::span<const BuildLogInput> inputs, const BuildLogOptions& options = {},
                              std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(BuildLogDiagnosticKind kind) noexcept;
[[nodiscard]] std::string_view to_string(BuildLogTool tool) noexcept;
[[nodiscard]] std::string_view to_string(BuildLogDiagnosticRole role) noexcept;
[[nodiscard]] std::string_view to_string(BuildLogCandidateConfidence confidence) noexcept;

} // namespace nudglet::diagnostics
