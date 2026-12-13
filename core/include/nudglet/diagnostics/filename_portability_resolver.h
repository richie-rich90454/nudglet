// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/drive_preflight.h"
#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <filesystem>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kFilenamePortabilityMaximumEntries = 100'000U;
inline constexpr std::size_t kFilenamePortabilityMaximumPathBytes = 32U << 10U;
inline constexpr std::size_t kFilenamePortabilityMaximumComponentBytes = 4U << 10U;
inline constexpr std::size_t kFilenamePortabilityMaximumTotalPathBytes = 64U << 20U;
inline constexpr std::size_t kFilenamePortabilityMaximumFindings = 100'000U;
inline constexpr std::size_t kFilenamePortabilityMaximumOutputBytes = 64U << 20U;

struct FilenamePortabilityOptions {
    DriveTarget target{DriveTarget::windows};
    std::size_t maximum_path_length{};
    std::size_t maximum_component_length{255U};
    std::size_t maximum_entries{50'000U};
    std::size_t maximum_relative_path_bytes{16U << 10U};
    std::size_t maximum_total_path_bytes{16U << 20U};
    std::size_t maximum_findings{50'000U};
    std::size_t maximum_output_bytes{16U << 20U};
};

struct FilenamePortabilityChange {
    std::string current_relative_path;
    std::string proposed_relative_path;
    bool is_directory{};
    bool is_symbolic_link{};
    std::vector<std::string> reasons;
};

struct FilenamePortabilityReport {
    DriveTarget target{DriveTarget::windows};
    std::size_t entries_scanned{};
    std::size_t files_scanned{};
    std::size_t directories_scanned{};
    std::size_t symbolic_links_not_followed{};
    // Contains every path that would change, including descendants of renamed directories.
    // Proposed names are previews only; the operation never renames or writes files.
    std::vector<FilenamePortabilityChange> changes;
};

struct FilenameCollisionKeys {
    std::string normalized_nfc;
    std::string target_comparison_key;
};

// Creates the stable Unicode normalization and target comparison keys shared by the
// filename preview and cross-platform drive preflight operations.
[[nodiscard]] OperationResult<FilenameCollisionKeys>
filename_collision_keys(std::string_view filename, DriveTarget target);

// Scans the explicitly supplied directory without following symbolic links or changing files.
// Names are normalized to Unicode NFC, validated with the shared drive_preflight filename rules,
// and assigned deterministic collision-free sibling names. Case folding is applied for Windows,
// macOS, and FAT32 target profiles. File extensions are preserved when the target's length rules
// allow it; if an extension alone prevents a safe name, it is shortened only as a last resort.
[[nodiscard]] OperationResult<FilenamePortabilityReport>
preview_filename_portability(const std::filesystem::path& root,
                             const FilenamePortabilityOptions& options = {},
                             std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
