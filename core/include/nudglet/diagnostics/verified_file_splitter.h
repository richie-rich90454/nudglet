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

inline constexpr std::size_t kVerifiedFileSplitterMaximumChunks = 65'536U;
inline constexpr std::size_t kVerifiedFileSplitterMaximumManifestBytes = 32U << 20U;
inline constexpr std::uint64_t kVerifiedFileSplitterMaximumFileBytes = 1ULL << 40U;
inline constexpr std::uint64_t kVerifiedFileSplitterMaximumChunkBytes = 1ULL << 30U;

struct VerifiedFileChunk {
    // Deterministic SHA-256 identifier derived from the chunk order, size, and chunk checksum.
    std::string id;
    std::uint64_t order{};
    std::uint64_t size{};
    std::string sha256;
};

struct VerifiedFileManifest {
    std::uint32_t version{1U};
    std::string original_name;
    std::uint64_t original_size{};
    // Source filesystem time in its native clock's duration ticks; informational, not restored.
    std::int64_t original_modified_time{};
    // Source permission or attribute bits; informational, not restored.
    std::uint32_t original_permissions{};
    std::string original_sha256;
    std::uint64_t chunk_size{};
    std::vector<VerifiedFileChunk> chunks;
};

struct VerifiedFileSplitOptions {
    // Must name an existing ordinary directory. Chunk files and the manifest are created inside it.
    std::filesystem::path output_directory;
    std::string manifest_filename{"manifest.json"};
    std::uint64_t chunk_size{8U << 20U};
    std::uint64_t maximum_input_bytes{16ULL << 30U};
    std::size_t maximum_chunks{kVerifiedFileSplitterMaximumChunks};
    std::size_t maximum_manifest_bytes{16U << 20U};
};

struct VerifiedFileSplitResult {
    VerifiedFileManifest manifest;
    std::filesystem::path manifest_path;
};

struct VerifiedFileJoinOptions {
    std::uint64_t maximum_output_bytes{16ULL << 30U};
    std::size_t maximum_chunks{kVerifiedFileSplitterMaximumChunks};
    std::size_t maximum_manifest_bytes{16U << 20U};
};

// Splits an explicitly selected regular file into bounded, streamed chunk files. Existing outputs
// are never overwritten. The manifest is written last and is usable only after the split succeeds.
[[nodiscard]] OperationResult<VerifiedFileSplitResult>
split_file_verified(const std::filesystem::path& input_path, const VerifiedFileSplitOptions& options,
                    std::stop_token cancellation = {});

// Serializes and parses the versioned JSON manifest with strict field, identifier, ordering, and
// resource-limit checks. The caller should retain the returned string as the manifest artifact.
[[nodiscard]] OperationResult<std::string>
serialize_verified_file_manifest(const VerifiedFileManifest& manifest,
                                 std::size_t maximum_bytes = 16U << 20U,
                                 std::size_t maximum_chunks = kVerifiedFileSplitterMaximumChunks,
                                 std::stop_token cancellation = {});
[[nodiscard]] OperationResult<VerifiedFileManifest>
parse_verified_file_manifest(std::string_view json, std::size_t maximum_chunks = kVerifiedFileSplitterMaximumChunks,
                             std::stop_token cancellation = {});

// Reads chunks beside manifest_path, verifies every chunk and the complete original hash, then
// atomically creates destination_path without replacing an existing file. Destination is explicit.
[[nodiscard]] OperationResult<std::filesystem::path>
join_file_verified(const std::filesystem::path& manifest_path,
                   const std::filesystem::path& destination_path,
                   const VerifiedFileJoinOptions& options = {},
                   std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
