// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kDrivePreflightMaximumEntries = 250'000U;
inline constexpr std::size_t kDrivePreflightMaximumDepth = 256U;
inline constexpr std::size_t kDrivePreflightMaximumComponentLength = 32'768U;
inline constexpr std::size_t kDrivePreflightMaximumPathBytes = 32U << 10U;
inline constexpr std::size_t kDrivePreflightMaximumTotalPathBytes = 64U << 20U;
inline constexpr std::size_t kDrivePreflightMaximumIssues = 100'000U;
inline constexpr std::size_t kDrivePreflightMaximumCollisionEntries = 100'000U;
inline constexpr std::string_view kDrivePreflightDestinationActiveCaseSensitiveDirectory =
    "destination_active_case_sensitive_directory";

enum class DriveTarget { windows, macos, linux, fat32 };

enum class IssueSeverity { warning, error };

enum class DriveFeatureState { present, absent, unknown, unsupported };

struct DriveFeatureObservation {
    std::string name;
    DriveFeatureState state = DriveFeatureState::unknown;
    std::string detail;
};

struct DriveFilesystemEvidence {
    std::string filesystem_type;
    bool filesystem_type_known = false;
    std::vector<DriveFeatureObservation> features;
};

struct DrivePreflightOptions {
    DriveTarget target = DriveTarget::windows;
    std::size_t max_path_length = 0;
    std::size_t max_component_length = 255;
    std::uintmax_t max_file_size = 4'294'967'295ULL;
    std::size_t max_issues = 10'000;
    std::size_t max_collision_entries = 20'000;
    std::size_t max_entries = 100'000U;
    std::size_t max_depth = 128U;
    std::size_t max_relative_path_bytes = 16U << 10U;
    std::size_t max_total_path_bytes = 32U << 20U;
    // Optional existing destination directory. The scanner opens it read-only
    // and reports only facts the active platform can verify safely.
    std::filesystem::path destination_path;
};

struct DrivePreflightIssue {
    std::string relative_path;
    std::string code;
    std::string message;
    IssueSeverity severity;
};

struct DrivePreflightReport {
    DriveTarget target;
    DriveFilesystemEvidence source_filesystem;
    std::size_t files_scanned = 0;
    std::size_t directories_scanned = 0;
    std::size_t entries_scanned = 0;
    std::vector<DrivePreflightIssue> issues;
    std::vector<std::string> limitations;
    bool issues_truncated = false;
    bool collision_checks_truncated = false;
    bool scan_incomplete = false;
    bool destination_path_selected = false;
    DriveFilesystemEvidence destination_filesystem;
};

[[nodiscard]] std::vector<DrivePreflightIssue> validate_filename(const std::filesystem::path& relative_path,
                                                                 const DrivePreflightOptions& options);

[[nodiscard]] OperationResult<DrivePreflightReport> preflight_directory(const std::filesystem::path& root,
                                                                        const DrivePreflightOptions& options,
                                                                        std::stop_token cancellation = {});

[[nodiscard]] std::string to_string(DriveTarget target);
[[nodiscard]] std::string to_string(IssueSeverity severity);
[[nodiscard]] std::string to_string(DriveFeatureState state);

} // namespace nudglet::diagnostics
