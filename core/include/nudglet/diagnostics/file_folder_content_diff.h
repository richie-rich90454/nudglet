// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kFileFolderDiffHardMaximumDepth = 64U;
inline constexpr std::size_t kFileFolderDiffHardMaximumEntriesPerTree = 100'000U;
inline constexpr std::size_t kFileFolderDiffHardMaximumFileBytes = 512U << 20U;
inline constexpr std::size_t kFileFolderDiffHardMaximumTotalBytes = 2U << 30U;
inline constexpr std::size_t kFileFolderDiffHardMaximumResultBytes = 32U << 20U;
inline constexpr std::size_t kFileFolderDiffHardMaximumRenameComparisons = 1'000'000U;

enum class FileFolderDiffKind { added, removed, changed, renamed };
enum class FileFolderDiffEntryType { file, directory, symbolic_link, other };
enum class FileFolderDiffMetadataField { entry_type, size, last_write_time, permissions, link_target };

struct FileFolderDiffOptions {
    // Limits apply to each tree; maximum_total_bytes counts bytes read from both trees together,
    // including any reads needed to confirm a rename candidate.
    std::size_t maximum_depth{48U};
    std::size_t maximum_entries_per_tree{50'000U};
    std::size_t maximum_file_bytes{256U << 20U};
    std::size_t maximum_total_bytes{1U << 30U};
    std::size_t maximum_rename_candidate_comparisons{100'000U};
    std::size_t maximum_result_bytes{16U << 20U};
};

struct FileFolderDiffChange {
    FileFolderDiffKind kind{FileFolderDiffKind::changed};
    FileFolderDiffEntryType entry_type{FileFolderDiffEntryType::file};
    // Relative path within the right-hand tree, except for removals which use the left-hand tree.
    // Separators are normalized to `/`; invalid UTF-8 bytes, controls, `%`, and `\\` are percent-escaped.
    // Absolute root paths and file contents are never reported.
    std::string path;
    // Present for renames. The new path is in `path`.
    std::optional<std::string> previous_path;
    std::optional<FileFolderDiffEntryType> previous_entry_type;
    bool contents_changed{};
    // Reports which metadata categories differ without returning the underlying values.
    std::vector<FileFolderDiffMetadataField> metadata_changes;
};

struct FileFolderDiffReport {
    std::vector<FileFolderDiffChange> changes; // Deterministically sorted by reported path.
    std::size_t added_count{};
    std::size_t removed_count{};
    std::size_t changed_count{};
    std::size_t renamed_count{};
    std::size_t left_entry_count{};
    std::size_t right_entry_count{};
    std::size_t left_file_count{};
    std::size_t right_file_count{};
    std::size_t left_directory_count{};
    std::size_t right_directory_count{};
    std::size_t left_symbolic_link_count{};
    std::size_t right_symbolic_link_count{};
    std::size_t content_bytes_read{};
    std::size_t rename_candidate_comparisons{};
    std::size_t result_bytes{}; // Logical report size; allocator overhead is excluded.
};

// Compares two local directory trees without modifying them or following symlinks/reparse points.
// Regular-file contents are streamed under configured limits. Content fingerprints are temporary,
// used only to find exact-content rename candidates, and are never returned. Reports contain
// relative entry paths and change classifications only; they never contain file contents,
// content fingerprints, symlink targets, or absolute root paths. Directory additions/removals and
// metadata changes are reported per entry. File renames are inferred only for exact content matches.
[[nodiscard]] OperationResult<FileFolderDiffReport>
compare_file_folder_trees(const std::filesystem::path& left_root, const std::filesystem::path& right_root,
                          const FileFolderDiffOptions& options = {}, std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(FileFolderDiffKind kind) noexcept;
[[nodiscard]] std::string_view to_string(FileFolderDiffEntryType type) noexcept;
[[nodiscard]] std::string_view to_string(FileFolderDiffMetadataField field) noexcept;

} // namespace nudglet::diagnostics
