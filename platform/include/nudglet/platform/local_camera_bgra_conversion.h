// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/local_drop_camera_scanner.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>

namespace nudglet::platform {

// Converts one bounded AVFoundation BGRA frame into the RGB24 form consumed by the local QR scanner.
[[nodiscard]] OperationResult<diagnostics::LocalDropCameraFrame> convert_local_drop_bgra_frame_to_rgb24(
    std::span<const std::uint8_t> bgra, std::uint32_t width, std::uint32_t height,
    std::size_t source_row_stride, std::stop_token cancellation = {});

} // namespace nudglet::platform
