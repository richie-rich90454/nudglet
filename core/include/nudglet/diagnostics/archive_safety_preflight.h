// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/archive_inspector.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

enum class ArchiveSafetySeverity { info, warning, error };

struct ArchiveSafetyPreflightOptions {
    ArchiveInspectorOptions archive{};
    // Compares total declared expanded bytes with the archive's input byte count. The finding is
    // emitted only once the configured minimum expanded size is reached.
    double maximum_expansion_ratio{1'000.0};
    std::uint64_t minimum_expanded_bytes_for_ratio{1U << 20U};
    std::size_t maximum_findings{10'000U};
    std::size_t maximum_collision_entries{20'000U};
    std::size_t maximum_collision_index_bytes{8U << 20U};
    std::size_t maximum_report_bytes{8U << 20U};
};

struct ArchiveSafetyFinding {
    std::string code;
    std::string message;
    ArchiveSafetySeverity severity{ArchiveSafetySeverity::warning};
    std::optional<std::size_t> entry_index;
    std::optional<std::size_t> related_entry_index;
    // UTF-8 path with terminal control bytes escaped. Link targets and file contents are omitted.
    std::string path;
    std::optional<double> observed_ratio;
};

struct ArchiveSafetyPreflightReport {
    std::string format_name;
    std::size_t archive_bytes{};
    std::size_t entries_scanned{};
    std::uint64_t total_declared_bytes{};
    std::uint64_t total_verified_bytes{};
    // Total declared expanded bytes divided by archive_bytes.
    double archive_expansion_ratio{};
    bool integrity_verified{};
    bool safe_to_extract{true};
    bool findings_truncated{};
    bool collision_checks_truncated{};
    bool symbolic_link_checks_truncated{};
    std::vector<ArchiveSafetyFinding> findings;
};

// Performs a read-only, bounded safety review before extraction. The archive is fully inspected
// with the shared archive engine first, then member names, link targets, Unicode/case collisions,
// compression ratio, and nested archive signatures are reviewed. No archive content or link target
// is included in findings. A successful report can still contain errors or truncated checks; callers
// must inspect safe_to_extract and the truncation flags before treating the review as complete.
[[nodiscard]] OperationResult<ArchiveSafetyPreflightReport>
preflight_archive_safety(std::span<const std::byte> archive_bytes,
                         const ArchiveSafetyPreflightOptions& options = {},
                         std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(ArchiveSafetySeverity severity) noexcept;

} // namespace nudglet::diagnostics
