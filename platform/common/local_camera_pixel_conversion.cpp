// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/local_camera_pixel_conversion.h"

#include <algorithm>
#include <limits>
#include <new>
#include <utility>

namespace nudglet::platform {
namespace {

[[nodiscard]] std::uint8_t clamp_channel(int value) noexcept {
    return static_cast<std::uint8_t>(std::clamp(value, 0, 255));
}

} // namespace

OperationResult<diagnostics::LocalDropCameraFrame> convert_local_drop_yuyv_frame_to_rgb24(
    std::span<const std::uint8_t> yuyv, std::uint32_t width, std::uint32_t height,
    std::size_t source_row_stride, std::stop_token cancellation) {
    using diagnostics::kLocalDropCameraMaximumDimension;
    using diagnostics::kLocalDropCameraMaximumFrameBytes;
    using diagnostics::kLocalDropCameraMaximumPixels;

    if (cancellation.stop_requested())
        return OperationError{OperationErrorCode::cancelled, "Live camera scanning was cancelled."};
    if (width == 0U || height == 0U || width > kLocalDropCameraMaximumDimension ||
        height > kLocalDropCameraMaximumDimension ||
        static_cast<std::uint64_t>(width) * height > kLocalDropCameraMaximumPixels ||
        (width & 1U) != 0U || width > std::numeric_limits<std::size_t>::max() / 2U) {
        return OperationError{OperationErrorCode::invalid_input,
            "The camera frame is outside the bounded YUYV conversion dimensions."};
    }
    const std::size_t minimum_stride = static_cast<std::size_t>(width) * 2U;
    if (source_row_stride < minimum_stride || height > std::numeric_limits<std::size_t>::max() / source_row_stride ||
        yuyv.size() < source_row_stride * height) {
        return OperationError{OperationErrorCode::invalid_input,
            "The camera returned an incomplete or invalid YUYV frame layout."};
    }

    diagnostics::LocalDropCameraFrame frame;
    frame.width = width;
    frame.height = height;
    frame.row_stride = static_cast<std::size_t>(width) * 3U;
    if (height > std::numeric_limits<std::size_t>::max() / frame.row_stride ||
        frame.row_stride * height > kLocalDropCameraMaximumFrameBytes) {
        return OperationError{OperationErrorCode::invalid_input,
            "The converted camera frame exceeds the bounded RGB24 size."};
    }
    try {
        frame.rgb24.resize(frame.row_stride * height);
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error,
            "Memory was unavailable for a bounded camera frame."};
    }

    for (std::uint32_t row = 0U; row < height; ++row) {
        if (cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "Live camera scanning was cancelled."};
        const auto* source = yuyv.data() + static_cast<std::size_t>(row) * source_row_stride;
        auto* destination = frame.rgb24.data() + static_cast<std::size_t>(row) * frame.row_stride;
        for (std::uint32_t column = 0U; column < width; column += 2U) {
            if ((column & 0x3FFU) == 0U && cancellation.stop_requested())
                return OperationError{OperationErrorCode::cancelled, "Live camera scanning was cancelled."};
            const std::size_t input_offset = static_cast<std::size_t>(column) * 2U;
            const int y0 = static_cast<int>(source[input_offset]);
            const int u = static_cast<int>(source[input_offset + 1U]) - 128;
            const int y1 = static_cast<int>(source[input_offset + 2U]);
            const int v = static_cast<int>(source[input_offset + 3U]) - 128;
            const auto convert_pixel = [u, v](int y, std::uint8_t* rgb) {
                const int c = std::max(0, y - 16);
                rgb[0] = clamp_channel((298 * c + 409 * v + 128) >> 8);
                rgb[1] = clamp_channel((298 * c - 100 * u - 208 * v + 128) >> 8);
                rgb[2] = clamp_channel((298 * c + 516 * u + 128) >> 8);
            };
            const std::size_t output_offset = static_cast<std::size_t>(column) * 3U;
            convert_pixel(y0, destination + output_offset);
            convert_pixel(y1, destination + output_offset + 3U);
        }
    }
    return std::move(frame);
}

} // namespace nudglet::platform
