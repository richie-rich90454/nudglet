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

inline constexpr std::size_t kImageMetadataPrivacyAuditorMaximumInputBytes = 32U << 20U;
inline constexpr std::size_t kImageMetadataPrivacyAuditorMaximumFindings = 8'192U;

enum class AuditedImageMetadataFormat { jpeg, png, webp, tiff };

enum class ImagePrivacyCategory : std::uint32_t {
    location = 1U << 0U,
    device_identifier = 1U << 1U,
    timestamp = 1U << 2U,
    editing_software = 1U << 3U,
    comments_and_authorship = 1U << 4U,
    opaque_metadata = 1U << 5U
};

enum class ImageMetadataField {
    gps_coordinates,
    camera_serial_number,
    device_identifier,
    capture_timestamp,
    modification_timestamp,
    editing_software,
    embedded_thumbnail,
    comments_and_authorship,
    png_modification_time,
    opaque_metadata
};

struct ImageMetadataRemovalSelection {
    bool location{};
    bool device_identifiers{};
    bool timestamps{};
    bool editing_software{};
    bool comments_and_authorship{};
    // Removes every removable metadata block supported by this build, including profiles and
    // unclassified ancillary/application metadata. Pixel, codec, and alpha streams are retained.
    bool all_supported_metadata{};
};

struct PngModificationTime {
    std::uint16_t year{};
    std::uint8_t month{};
    std::uint8_t day{};
    std::uint8_t hour{};
    std::uint8_t minute{};
    std::uint8_t second{};
};

struct ImageMetadataPrivacyAuditorOptions {
    // May lower the hard bound, but cannot raise it.
    std::size_t maximum_input_bytes{kImageMetadataPrivacyAuditorMaximumInputBytes};
    // Set only when the caller separately decodes and scans every XMP packet in the same source.
    // This allows a workflow such as Share Check to account for XMP values without returning them
    // from this category-only metadata report.
    bool xmp_values_inspected_by_caller{};
    ImageMetadataRemovalSelection removal{};
    // Corrects a PNG tIME chunk in the in-memory preview. JPEG EXIF date correction is not
    // supported by this byte-preserving implementation.
    bool correct_png_modification_time{};
    PngModificationTime png_modification_time{};
};

struct ImageMetadataPrivacyFinding {
    ImageMetadataField field{ImageMetadataField::opaque_metadata};
    // Fixed labels selected by the parser; metadata values are never returned.
    std::string_view source;
    std::uint64_t byte_offset{};
    std::uint64_t byte_count{};
    std::uint32_t possible_category_mask{};
    bool removable{};
    bool selected_for_removal{};
    bool removed{};
};

struct ImageMetadataPrivacyAuditorReport {
    AuditedImageMetadataFormat format{AuditedImageMetadataFormat::jpeg};
    std::size_t input_bytes{};
    std::size_t preview_bytes{};
    std::vector<ImageMetadataPrivacyFinding> findings;
    // A complete transformed image held in memory for preview/export by the caller. The input
    // file is never written by this core operation.
    std::vector<std::byte> preview_bytes_data;
    std::uint64_t gps_item_count{};
    std::uint64_t device_identifier_item_count{};
    std::uint64_t timestamp_item_count{};
    std::uint64_t editing_software_item_count{};
    std::uint64_t comment_item_count{};
    std::uint64_t embedded_thumbnail_count{};
    std::uint64_t opaque_metadata_block_count{};
    bool metadata_scan_complete{};
    bool selected_removals_fully_applied{};
    bool potentially_sensitive_metadata_remains{};
    bool correction_applied{};
    bool image_payload_bytes_preserved{};
    bool metadata_values_exposed{};
    bool embedded_thumbnail_pixels_inspected{};
    bool exif_maker_notes_decoded{};
    bool block_level_removal_may_remove_unselected_metadata{};
    bool retained_unknown_metadata_may_contain_private_data{};
    std::vector<std::string_view> limitations;
};

// Audits complete JPEG, PNG, WebP, and classic TIFF byte streams for privacy-relevant EXIF, IPTC, XMP, and
// container metadata. Supported removals are applied to a preview byte vector without writing source
// files. Removal granularity is a complete JPEG segment, PNG chunk, or TIFF IFD entry and its
// exclusively referenced value, so selecting one category can remove other fields stored in the same
// block. PNG tIME can be
// corrected in the preview; JPEG timestamp correction, metadata-value editing, BigTIFF/GIF/HEIF/AVIF,
// compressed text other than bounded iTXt XMP, maker-note decoding, and thumbnail pixel inspection
// are not supported. GUID-linked JPEG extended XMP is reassembled only under strict size bounds.
// WebP metadata chunks are inspected but the image bitstream is not decoded. Metadata values are
// never included in findings.
[[nodiscard]] OperationResult<ImageMetadataPrivacyAuditorReport>
audit_image_metadata_privacy(std::span<const std::byte> input,
                              const ImageMetadataPrivacyAuditorOptions& options = {},
                              std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(AuditedImageMetadataFormat format) noexcept;
[[nodiscard]] std::string_view to_string(ImageMetadataField field) noexcept;

} // namespace nudglet::diagnostics
