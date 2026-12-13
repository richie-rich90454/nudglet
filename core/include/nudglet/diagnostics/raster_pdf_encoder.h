// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kRasterPdfEncoderMaximumPages = 256U;
inline constexpr std::uint32_t kRasterPdfEncoderMaximumDimension = 100'000U;
inline constexpr std::uint32_t kRasterPdfEncoderMaximumPageDimension = 100'000U;
inline constexpr std::size_t kRasterPdfEncoderMaximumPagePixels = 64U << 20U;
inline constexpr std::size_t kRasterPdfEncoderMaximumTotalPixels = 256U << 20U;
inline constexpr std::size_t kRasterPdfEncoderMaximumOutputBytes = 256U << 20U;

struct RasterPdfPageView {
    // Top-down straight RGBA8 pixels shared by every page in this page plan.
    std::span<const std::uint8_t> rgba8;
    std::uint32_t image_width{};
    std::uint32_t image_height{};
    std::size_t row_stride{};
    std::uint32_t source_x{};
    std::uint32_t source_y{};
    std::uint32_t source_width{};
    std::uint32_t source_height{};
    double page_width_points{};
    double page_height_points{};
    double content_x_points{};
    double content_y_points{};
    double content_width_points{};
    double content_height_points{};
};

struct RasterPdfEncoderOptions {
    std::array<std::uint8_t, 3U> opaque_background{255U, 255U, 255U};
    std::size_t maximum_pages{kRasterPdfEncoderMaximumPages};
    std::size_t maximum_total_pixels{kRasterPdfEncoderMaximumTotalPixels};
    std::size_t maximum_output_bytes{kRasterPdfEncoderMaximumOutputBytes};
};

// Encodes reviewed raster page slices as a new in-memory PDF 1.7 document. Each page gets one
// lossless RGB image compressed with zlib; alpha is composited against opaque_background. This
// produces a raster PDF, not a searchable or editable vector document. Inputs, work, page count,
// and output bytes are bounded, and cancellation is checked during row conversion/compression.
[[nodiscard]] OperationResult<std::vector<std::uint8_t>>
encode_raster_pdf(std::span<const RasterPdfPageView> pages,
                  const RasterPdfEncoderOptions& options = {},
                  std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
