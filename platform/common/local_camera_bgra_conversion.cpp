// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/local_camera_bgra_conversion.h"

#include <algorithm>
#include <limits>
#include <new>
#include <utility>

namespace nudglet::platform {

OperationResult<diagnostics::LocalDropCameraFrame> convert_local_drop_bgra_frame_to_rgb24(
    std::span<const std::uint8_t> bgra, std::uint32_t width, std::uint32_t height,
    std::size_t source_row_stride, std::stop_token cancellation) {
    using diagnostics::kLocalDropCameraMaximumDimension;
    using diagnostics::kLocalDropCameraMaximumFrameBytes;
    using diagnostics::kLocalDropCameraMaximumPixels;

    if (cancellation.stop_requested())
        return OperationError{OperationErrorCode::cancelled, "Live camera scanning was cancelled."};
    if (width == 0U || height == 0U || width > kLocalDropCameraMaximumDimension ||
        height > kLocalDropCameraMaximumDimension ||
        static_cast<std::uint64_t>(width) * height > kLocalDropCameraMaximumPixels ||
        width > std::numeric_limits<std::size_t>::max() / 4U) {
        return OperationError{OperationErrorCode::invalid_input,
            "The camera frame is outside the bounded BGRA conversion dimensions."};
    }
    const std::size_t minimum_stride = static_cast<std::size_t>(width) * 4U;
    if (source_row_stride < minimum_stride ||
        height > std::numeric_limits<std::size_t>::max() / source_row_stride ||
        source_row_stride * height > (4U << 20U) || bgra.size() < source_row_stride * height) {
        return OperationError{OperationErrorCode::invalid_input,
            "The camera returned an incomplete or invalid BGRA frame layout."};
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
        const auto* source = bgra.data() + static_cast<std::size_t>(row) * source_row_stride;
        auto* destination = frame.rgb24.data() + static_cast<std::size_t>(row) * frame.row_stride;
        for (std::uint32_t column = 0U; column < width; ++column) {
            if ((column & 0x3FFU) == 0U && cancellation.stop_requested())
                return OperationError{OperationErrorCode::cancelled, "Live camera scanning was cancelled."};
            const std::size_t source_offset = static_cast<std::size_t>(column) * 4U;
            const std::size_t destination_offset = static_cast<std::size_t>(column) * 3U;
            destination[destination_offset] = source[source_offset + 2U];
            destination[destination_offset + 1U] = source[source_offset + 1U];
            destination[destination_offset + 2U] = source[source_offset];
        }
    }
    return std::move(frame);
}

} // namespace nudglet::platform
