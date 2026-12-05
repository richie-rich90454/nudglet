// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

enum class DriveTarget { windows, macos, linux, fat32 };

enum class IssueSeverity { warning, error };

struct DrivePreflightOptions {
    DriveTarget target = DriveTarget::windows;
    std::size_t max_path_length = 0;
    std::size_t max_component_length = 255;
    std::uintmax_t max_file_size = 4'294'967'295ULL;
    std::size_t max_issues = 10'000;
    std::size_t max_collision_entries = 20'000;
};

struct DrivePreflightIssue {
    std::string relative_path;
    std::string code;
    std::string message;
    IssueSeverity severity;
};

struct DrivePreflightReport {
    DriveTarget target;
    std::size_t files_scanned = 0;
    std::size_t directories_scanned = 0;
    std::vector<DrivePreflightIssue> issues;
    std::vector<std::string> limitations;
    bool issues_truncated = false;
    bool collision_checks_truncated = false;
};

[[nodiscard]] std::vector<DrivePreflightIssue> validate_filename(const std::filesystem::path& relative_path,
                                                                 const DrivePreflightOptions& options);

[[nodiscard]] OperationResult<DrivePreflightReport> preflight_directory(const std::filesystem::path& root,
                                                                        const DrivePreflightOptions& options,
                                                                        std::stop_token cancellation = {});

[[nodiscard]] std::string to_string(DriveTarget target);
[[nodiscard]] std::string to_string(IssueSeverity severity);

} // namespace nudglet::diagnostics
