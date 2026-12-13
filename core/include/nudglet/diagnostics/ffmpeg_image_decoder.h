// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <stop_token>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kRasterImageDecoderMaximumInputBytes = 64U << 20U;
inline constexpr std::size_t kRasterImageDecoderMaximumPixels = 16'000'000U;
inline constexpr std::uint32_t kRasterImageDecoderMaximumDimension = 16'384U;
inline constexpr std::size_t kRasterImageDecoderMaximumOutputBytes = 64U << 20U;

struct RasterImageDecodeOptions {
    std::size_t maximum_input_bytes{kRasterImageDecoderMaximumInputBytes};
    std::size_t maximum_pixels{kRasterImageDecoderMaximumPixels};
    std::uint32_t maximum_dimension{kRasterImageDecoderMaximumDimension};
    std::size_t maximum_output_bytes{kRasterImageDecoderMaximumOutputBytes};
    // Preserve a decoded alpha plane for callers that modify pixels and need to retain transparency.
    bool preserve_alpha{};
    // Decode and validate one frame without retaining converted pixel buffers. Width and height
    // are still returned, allowing compatibility checks to validate compressed payloads cheaply.
    bool validate_only{};
    // Permit FFmpeg's ISO-BMFF reader for HEIF/AVIF still images. Set this only after a caller
    // has independently identified the selected bytes as a HEIF/AVIF image; ordinary video
    // containers remain outside the raster-image decoder's input policy.
    bool allow_iso_bmff_still_image{};
};

struct DecodedRasterImage {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
    // Packed RGB24 bytes, row-major and owned by this result.
    std::vector<std::uint8_t> rgb24;
    // Optional one-byte-per-pixel straight alpha. Empty means the caller did not request alpha.
    std::vector<std::uint8_t> alpha8;
};

// Decodes one local PNG, JPEG, BMP, TIFF, or WebP raster image through the linked FFmpeg
// software decoder. Animated images are represented by their first decoded frame. The input
// must be an ordinary non-symlink file and both compressed and decoded sizes are bounded.
[[nodiscard]] OperationResult<DecodedRasterImage>
decode_raster_image_file(const std::filesystem::path& path,
                        const RasterImageDecodeOptions& options = {},
                        std::stop_token cancellation = {});

// Decodes supported still-image containers from a bounded in-memory copy. HEIF/AVIF require the
// explicit option above after the caller has validated their image brands. FFmpeg reads only
// through a private memory-backed AVIO context and cannot follow references to another file or
// network resource. This is suitable when the caller has already read a file once under its own
// no-follow and identity policy.
[[nodiscard]] OperationResult<DecodedRasterImage>
decode_raster_image_bytes(std::span<const std::uint8_t> bytes,
                          const RasterImageDecodeOptions& options = {},
                          std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
