// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kArchiveInspectorMaximumInputBytes = 256U << 20U;
inline constexpr std::size_t kArchiveInspectorMaximumEntries = 100'000U;
inline constexpr std::size_t kArchiveInspectorMaximumPathBytes = 4'096U;
inline constexpr std::uint64_t kArchiveInspectorMaximumEntryBytes = 1ULL << 30U;
inline constexpr std::uint64_t kArchiveInspectorMaximumExpandedBytes = 2ULL << 30U;
inline constexpr std::size_t kArchiveInspectorMaximumReportBytes = 32U << 20U;

enum class ArchiveEntryKind { regular_file, directory, symbolic_link, hard_link, special, unknown };

enum class ArchiveIntegrity { verified, unverified_encrypted, not_applicable };

struct ArchiveInspectorOptions {
    std::size_t maximum_input_bytes{64U << 20U};
    std::size_t maximum_entries{50'000U};
    std::uint64_t maximum_entry_bytes{256ULL << 20U};
    std::uint64_t maximum_expanded_bytes{512ULL << 20U};
    std::size_t maximum_report_bytes{16U << 20U};
};

struct ArchiveInspectorEntry {
    // Original UTF-8 member path as stored in the archive. Unsafe paths remain visible for review.
    std::string path;
    ArchiveEntryKind kind{ArchiveEntryKind::unknown};
    std::uint64_t declared_size{};
    std::uint64_t verified_size{};
    std::uint32_t permissions{};
    std::int64_t modified_time_seconds{};
    ArchiveIntegrity integrity{ArchiveIntegrity::not_applicable};
    bool encrypted{};
    bool safe_relative_path{};
    bool extractable{};
};

struct ArchiveInspectorReport {
    // Name reported by the installed libarchive engine, such as ZIP or POSIX ustar.
    std::string format_name;
    std::vector<ArchiveInspectorEntry> entries;
    std::uint64_t total_declared_bytes{};
    std::uint64_t total_verified_bytes{};
    bool integrity_verified{true};
};

struct ArchiveExtractionOptions {
    std::size_t maximum_input_bytes{64U << 20U};
    std::size_t maximum_entries{50'000U};
    std::uint64_t maximum_entry_bytes{256ULL << 20U};
    std::uint64_t maximum_expanded_bytes{512ULL << 20U};
    std::size_t maximum_report_bytes{16U << 20U};
};

struct ArchiveExtractionReport {
    std::vector<std::string> extracted_paths;
    std::uint64_t bytes_written{};
};

// Lists archive entries and fully reads regular file data through libarchive so format checks,
// decompression limits, and available per-entry checksums are enforced. Supported formats and
// filters are those enabled in the installed libarchive build. Links and unsafe paths are listed
// but never considered extractable. No files are written and no network access occurs.
[[nodiscard]] OperationResult<ArchiveInspectorReport>
inspect_archive(std::span<const std::byte> archive_bytes, const ArchiveInspectorOptions& options = {},
                std::stop_token cancellation = {});

// Extracts only the selected zero-based entry indexes into an existing destination directory.
// The complete archive is validated before writing. Absolute paths, traversal components,
// Windows drive/ADS names, reserved device names, links, special files, duplicate/colliding output
// paths, and existing output paths are rejected. Extraction is bounded and cancellation-aware.
// Existing files are never overwritten; writes are constrained with libarchive's secure disk-writer
// flags. The destination itself must already exist as a directory.
[[nodiscard]] OperationResult<ArchiveExtractionReport>
extract_archive_entries(std::span<const std::byte> archive_bytes, std::span<const std::size_t> entry_indexes,
                        const std::filesystem::path& destination,
                        const ArchiveExtractionOptions& options = {}, std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(ArchiveEntryKind kind) noexcept;
[[nodiscard]] std::string_view to_string(ArchiveIntegrity integrity) noexcept;

} // namespace nudglet::diagnostics
