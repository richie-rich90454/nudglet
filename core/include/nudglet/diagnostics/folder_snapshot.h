// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kFolderSnapshotHardMaximumDepth = 128U;
inline constexpr std::size_t kFolderSnapshotHardMaximumEntries = 250'000U;
inline constexpr std::uint64_t kFolderSnapshotHardMaximumFileBytes = 64ULL << 30U;
inline constexpr std::uint64_t kFolderSnapshotHardMaximumChecksumBytes = 1ULL << 40U;
inline constexpr std::size_t kFolderSnapshotHardMaximumManifestBytes = 64U << 20U;
inline constexpr std::size_t kFolderSnapshotHardMaximumResultBytes = 64U << 20U;

enum class FolderSnapshotEntryType { regular_file, directory, symbolic_link, other };

struct FolderSnapshotOptions {
    std::size_t maximum_depth{64U};
    std::size_t maximum_entries{100'000U};
    // Maximum size of an individual file when checksums are enabled.
    std::uint64_t maximum_file_bytes{8ULL << 30U};
    // Counts bytes read only when include_sha256 is enabled.
    std::uint64_t maximum_checksum_bytes{256ULL << 30U};
    std::size_t maximum_result_bytes{32U << 20U};
    bool include_sha256{false};
};

struct FolderSnapshotEntry {
    // Escaped, normalized path relative to the scanned root.
    std::string relative_path;
    FolderSnapshotEntryType type{FolderSnapshotEntryType::other};
    std::optional<std::uint64_t> size_bytes;
    // UTC nanoseconds since the Unix epoch. Unavailable for symlinks and special entries.
    std::optional<std::int64_t> modified_time_unix_ns;
    // SHA-256 is present only for regular files when requested.
    std::optional<std::string> sha256;
};

class FolderSnapshot final {
public:
    std::uint32_t schema_version{1U};
    std::vector<FolderSnapshotEntry> entries;
    std::size_t directories_seen{};
    std::size_t regular_files_seen{};
    std::size_t symbolic_links_seen{};
    std::size_t other_entries_seen{};
    std::uint64_t checksum_bytes_read{};
    std::size_t result_bytes{};

private:
    std::filesystem::path source_root_;
    friend struct FolderSnapshotAccess;
};

enum class FolderSnapshotChangeKind { added, removed, changed };
enum class FolderSnapshotChangedField { type, size, modified_time, checksum };

struct FolderSnapshotChange {
    FolderSnapshotChangeKind kind{FolderSnapshotChangeKind::changed};
    std::string relative_path;
    std::vector<FolderSnapshotChangedField> changed_fields;
};

struct FolderSnapshotComparisonReport {
    std::vector<FolderSnapshotChange> changes;
    std::size_t added_count{};
    std::size_t removed_count{};
    std::size_t changed_count{};
    std::size_t result_bytes{};
};

struct FolderSnapshotManifestOptions {
    std::size_t maximum_manifest_bytes{32U << 20U};
    std::size_t maximum_entries{100'000U};
    std::size_t maximum_result_bytes{32U << 20U};
};

struct FolderSnapshotManifestWriteReport {
    std::size_t bytes_written{};
    // SHA-256 of the exact serialized manifest bytes written to disk.
    std::string sha256;
};

// Builds a deterministic, read-only directory inventory. Symlinks and reparse
// points are recorded as entries and never followed. Optional file checksums
// are streamed and bounded. The returned report and manifest contain only
// relative escaped paths and metadata, never absolute root paths or link targets.
[[nodiscard]] OperationResult<FolderSnapshot>
create_folder_snapshot(const std::filesystem::path& root, const FolderSnapshotOptions& options = {},
                       std::stop_token cancellation = {});

// Compares two inventories by normalized relative path. A checksum change is
// reported only when both snapshots contain checksums for that file.
[[nodiscard]] OperationResult<FolderSnapshotComparisonReport>
compare_folder_snapshots(const FolderSnapshot& before, const FolderSnapshot& after,
                         std::size_t maximum_result_bytes = 16U << 20U,
                         std::stop_token cancellation = {});

// Produces compact canonical JSON with a SHA-256 integrity digest. The digest
// detects accidental or un-resealed changes; it is not a digital signature.
[[nodiscard]] OperationResult<std::string>
serialize_folder_snapshot_manifest(const FolderSnapshot& snapshot,
                                  const FolderSnapshotManifestOptions& options = {},
                                  std::stop_token cancellation = {});

// Writes only to the caller's explicit, previously nonexistent output path.
// The output must be outside the source tree. It is staged beside the target
// and atomically published without overwriting an existing file.
[[nodiscard]] OperationResult<FolderSnapshotManifestWriteReport>
write_folder_snapshot_manifest(const FolderSnapshot& snapshot, const std::filesystem::path& output_path,
                               const FolderSnapshotManifestOptions& options = {},
                               std::stop_token cancellation = {});

[[nodiscard]] OperationResult<FolderSnapshot>
load_folder_snapshot_manifest(const std::filesystem::path& manifest_path,
                              const FolderSnapshotManifestOptions& options = {},
                              std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(FolderSnapshotEntryType type) noexcept;
[[nodiscard]] std::string_view to_string(FolderSnapshotChangeKind kind) noexcept;
[[nodiscard]] std::string_view to_string(FolderSnapshotChangedField field) noexcept;

} // namespace nudglet::diagnostics
