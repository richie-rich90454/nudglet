// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kMediaMetadataPrivacyCleanerMaximumInputBytes = 32U << 20U;
inline constexpr std::size_t kMediaMetadataPrivacyCleanerMaximumFindings = 8'192U;
inline constexpr std::size_t kMediaMetadataPrivacyCleanerMaximumExpandedTextBytes = 16U << 20U;
inline constexpr std::size_t kMediaMetadataPrivacyCleanerMaximumExpandedTextStreamBytes = 4U << 20U;

enum class MetadataMediaFormat { jpeg, png };

enum class MetadataPrivacyCategory : std::uint32_t {
    location = 1U << 0U,
    device = 1U << 1U,
    recording_software = 1U << 2U,
    timestamps = 1U << 3U,
    embedded_comments = 1U << 4U,
    other_metadata = 1U << 5U
};

struct MetadataRemovalSelection {
    bool location{};
    bool device{};
    bool recording_software{};
    bool timestamps{};
    bool embedded_comments{};
    // Removes all recognized removable metadata blocks, including technical profiles.
    bool other_metadata{};
};

struct MediaMetadataPrivacyCleanerOptions {
    // May lower the hard limit, but cannot raise it.
    std::size_t maximum_input_bytes{kMediaMetadataPrivacyCleanerMaximumInputBytes};
};

struct MediaMetadataFinding {
    // Labels are fixed descriptions, not metadata values from the media.
    std::string_view block_type;
    std::uint64_t byte_offset{};
    std::uint64_t byte_count{};
    // Categories the block may contain, inferred from its format/type or text keyword.
    std::uint32_t possible_category_mask{};
    bool removed{};
};

struct MediaMetadataPrivacyCleanerReport {
    MetadataMediaFormat format{MetadataMediaFormat::jpeg};
    std::size_t input_bytes{};
    std::size_t output_bytes{};
    std::vector<MediaMetadataFinding> findings;
    std::vector<std::byte> cleaned_bytes;
    std::uint64_t removed_block_count{};
    std::uint64_t removed_byte_count{};
    std::uint64_t unclassified_metadata_retained_count{};
    bool changed{};
    // False when an unclassified block had to be retained or a requested-category block remains.
    bool selection_fully_applied{};
    // Image/thumbnail/animation payloads are preserved opaquely and are not searched for PII.
    bool embedded_image_payloads_inspected{};
    // Number of PNG compressed text streams that were fully validated under the expanded-byte cap.
    // Text values remain private and are not returned or searched for personal information.
    std::uint64_t compressed_png_text_streams_validated{};
};

// Inspects and selectively removes metadata from complete JPEG or PNG byte streams. All retained
// bytes, including compressed image data, are copied verbatim; no pixels are decoded or modified.
// Removing selected color/profile or resolution chunks can change how some viewers display an image.
// JPEG EXIF/XMP/IPTC blocks are removed whole because safe in-place field-level edits require
// rebuilding their internal offset tables. PNG eXIf is also removed whole. PNG text chunks are
// selected by their keyword without exposing their values; compressed zTXt/iTXt streams are
// decompressed only into a bounded scratch buffer to validate zlib framing, then discarded.
// Unknown ancillary metadata is conservatively removable; unknown critical PNG
// chunks are preserved because removing them could damage image semantics.
//
// The parser validates JPEG marker/scan framing and PNG chunk bounds and CRCs. It does not decode
// pixel streams, validate image codecs, inspect thumbnails/embedded payloads, or support WebP,
// TIFF, GIF, HEIF/AVIF, MP4, or other containers. Diagnostics never include metadata values.
[[nodiscard]] OperationResult<MediaMetadataPrivacyCleanerReport>
inspect_and_clean_media_metadata(std::span<const std::byte> input,
                                 const MetadataRemovalSelection& selection = {},
                                 const MediaMetadataPrivacyCleanerOptions& options = {},
                                 std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(MetadataMediaFormat format) noexcept;

} // namespace nudglet::diagnostics
