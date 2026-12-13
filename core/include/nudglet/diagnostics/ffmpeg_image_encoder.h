// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::uint32_t kRasterImageEncoderMaximumDimension = 16'384U;
inline constexpr std::size_t kRasterImageEncoderMaximumPixels = 16'000'000U;
inline constexpr std::size_t kRasterImageEncoderMaximumOutputBytes = 64U << 20U;

struct RgbaRasterView {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
    std::span<const std::uint8_t> rgba8;
};

// Encodes caller-owned straight-alpha RGBA8 pixels as a standalone PNG. Dimensions, pixel count,
// stride, output size, and cancellation are bounded; the encoder never writes files.
[[nodiscard]] OperationResult<std::vector<std::uint8_t>>
encode_raster_png(const RgbaRasterView& image,
                  std::size_t maximum_output_bytes = kRasterImageEncoderMaximumOutputBytes,
                  std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
