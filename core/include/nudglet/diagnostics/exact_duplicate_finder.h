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

inline constexpr std::size_t kExactDuplicateFinderHardMaximumDepth = 128U;
inline constexpr std::size_t kExactDuplicateFinderHardMaximumEntries = 250'000U;
inline constexpr std::uint64_t kExactDuplicateFinderHardMaximumFileBytes = 64ULL << 30U;
inline constexpr std::uint64_t kExactDuplicateFinderHardMaximumReadBytes = 1ULL << 40U;
inline constexpr std::size_t kExactDuplicateFinderHardMaximumComparisons = 1'000'000U;
inline constexpr std::size_t kExactDuplicateFinderHardMaximumResultBytes = 64U << 20U;

struct ExactDuplicateFinderOptions {
    std::size_t maximum_depth{64U};
    std::size_t maximum_entries{100'000U};
    std::uint64_t maximum_file_bytes{8ULL << 30U};
    // Counts all bytes read while hashing and confirming exact matches.
    std::uint64_t maximum_read_bytes{256ULL << 30U};
    std::size_t maximum_exact_comparisons{100'000U};
    // Conservative JSON export size bound; allocator/container overhead is excluded.
    std::size_t maximum_result_bytes{32U << 20U};
};

struct ExactDuplicateFileReview {
    // Relative to the scanned root, with unsafe and invalid UTF-8 bytes escaped.
    std::string relative_path;
    std::uint64_t size_bytes{};
};

struct ExactDuplicateGroupReview {
    // SHA-256 is included as review evidence. Every reported group is also
    // confirmed by a streaming byte-for-byte comparison.
    std::string sha256;
    std::uint64_t size_bytes{};
    std::vector<ExactDuplicateFileReview> files;
};

struct ExactDuplicateFinderReport {
    std::uint32_t schema_version{1U};
    std::vector<ExactDuplicateGroupReview> groups;
    std::size_t directory_entries_visited{};
    std::size_t directories_seen{};
    std::size_t regular_files_seen{};
    std::size_t candidate_files_hashed{};
    std::size_t duplicate_file_count{};
    std::size_t excluded_symlink_or_reparse_count{};
    std::size_t excluded_non_regular_count{};
    std::size_t exact_comparisons{};
    std::uint64_t content_bytes_read{};
    // Bytes reclaimable if one copy per group were retained. No files are changed.
    std::uint64_t duplicate_bytes_reclaimable{};
    std::size_t result_bytes{};
};

// Scans one local directory tree. Symbolic links and reparse points are never
// followed. File contents are streamed through SHA-256, and digest matches are
// byte-compared before they are reported. The report contains only escaped
// relative paths, sizes, hashes, and aggregate counts: it never contains file
// contents, absolute paths, or symlink targets. This function is read-only and
// never deletes or modifies files.
[[nodiscard]] OperationResult<ExactDuplicateFinderReport>
find_exact_duplicates(const std::filesystem::path& root,
                      const ExactDuplicateFinderOptions& options = {},
                      std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
