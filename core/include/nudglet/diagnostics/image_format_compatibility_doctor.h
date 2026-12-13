// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kImageFormatCompatibilityMaximumInputBytes = 64U << 20U;
inline constexpr std::size_t kImageFormatCompatibilityMaximumChunks = 100'000U;
inline constexpr std::size_t kImageFormatCompatibilityMaximumSvgScanBytes = 1U << 20U;

enum class ImageFormatKind { unknown, jpeg, png, webp, tiff, gif, svg, heif, avif };
enum class ImageEngineStatus { available, unavailable, unknown, not_applicable };
enum class ImageCompatibilitySeverity { information, warning, error };
enum class ImageCompatibilityFindingCode {
    decoder_unavailable,
    encoder_unavailable,
    decoder_support_unknown,
    unsupported_bit_depth,
    color_profile_may_be_lost,
    transparency_may_be_lost,
    embedded_color_profile,
    transparency_present,
    metadata_scan_limited,
    item_properties_incomplete,
    svg_declarations_not_processed,
    optional_engine_status_unknown,
    payload_not_decoded,
    payload_decoded,
    payload_decode_unavailable,
    payload_decode_failed,
    payload_dimensions_mismatch,
    unknown_format
};

enum class ImagePayloadDecodeStatus { not_requested, first_frame_decoded, unavailable, failed };

struct ImageFormatEngineAvailability {
    ImageFormatKind format{ImageFormatKind::unknown};
    ImageEngineStatus decoder{ImageEngineStatus::unknown};
    ImageEngineStatus encoder{ImageEngineStatus::unknown};
    // Optional facts supplied by the integration after querying its actual engine. No decoder
    // capability is inferred from a container parser or from a codec being present in a build.
    std::optional<bool> decoder_preserves_color_profiles;
    std::optional<bool> decoder_preserves_transparency;
    std::optional<bool> encoder_preserves_color_profiles;
    std::optional<bool> encoder_preserves_transparency;
    // Empty means the integration has not supplied a depth capability list.
    std::vector<std::uint16_t> decoder_supported_bit_depths;
    std::vector<std::uint16_t> encoder_supported_bit_depths;
    std::string engine_name;
    std::string explanation;
};

struct ImageCompatibilityFinding {
    ImageCompatibilitySeverity severity{ImageCompatibilitySeverity::information};
    ImageCompatibilityFindingCode code{ImageCompatibilityFindingCode::metadata_scan_limited};
    std::string message;
};

struct ImageFormatCompatibilityReport {
    std::size_t input_bytes{};
    ImageFormatKind container{ImageFormatKind::unknown};
    std::optional<std::uint32_t> width;
    std::optional<std::uint32_t> height;
    // For TIFF and HEIF/AVIF this is the common per-channel depth when all inspected channels agree.
    std::optional<std::uint16_t> bit_depth;
    bool format_supports_embedded_color_profiles{};
    std::optional<bool> embedded_color_profile_present;
    bool format_supports_transparency{};
    // This is an alpha/transparency channel or format feature, not a pixel-by-pixel claim that
    // at least one rendered pixel is visually transparent.
    std::optional<bool> transparency_present;
    // True means the supported header/metadata scan completed. Payload decoding is reported
    // separately and is limited to the first frame for animated or multi-page containers.
    bool metadata_scan_complete{};
    ImagePayloadDecodeStatus payload_decode_status{ImagePayloadDecodeStatus::not_requested};
    bool payload_decoded{};
    // Null means the parser did not provide dimensions or decoding was not attempted.
    std::optional<bool> decoded_dimensions_match;
    std::size_t chunks_examined{};
    ImageFormatEngineAvailability engine;
    std::vector<ImageCompatibilityFinding> findings;
};

struct ImageFormatCompatibilityOptions {
    std::size_t maximum_input_bytes{kImageFormatCompatibilityMaximumInputBytes};
    std::size_t maximum_chunks{kImageFormatCompatibilityMaximumChunks};
    std::size_t maximum_svg_scan_bytes{kImageFormatCompatibilityMaximumSvgScanBytes};
    // Decode and validate a bounded first frame for supported raster formats. SVG is never
    // evaluated. HEIF/AVIF are attempted only through the explicit safe FFmpeg still-image path.
    bool decode_payload{};
    // Callers should populate these from the selected decoder/encoder's runtime capability
    // query. HEIF and AVIF remain explicitly unknown when no optional engine is configured.
    std::vector<ImageFormatEngineAvailability> engines;
};

// Inspects bounded container headers and metadata. When decode_payload is requested it also
// decodes one bounded raster frame via the linked FFmpeg software decoder. It never evaluates SVG,
// resolves XML entities, changes bytes, or claims that a conversion can be performed.
[[nodiscard]] OperationResult<ImageFormatCompatibilityReport>
inspect_image_format_compatibility(std::string_view bytes,
                                   const ImageFormatCompatibilityOptions& options = {},
                                   std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(ImageFormatKind kind) noexcept;
[[nodiscard]] std::string_view to_string(ImageEngineStatus status) noexcept;
[[nodiscard]] std::string_view to_string(ImageCompatibilitySeverity severity) noexcept;
[[nodiscard]] std::string_view to_string(ImageCompatibilityFindingCode code) noexcept;
[[nodiscard]] std::string_view to_string(ImagePayloadDecodeStatus status) noexcept;

} // namespace nudglet::diagnostics
