// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::uint32_t kLocalDropCameraMaximumDimension = 1'280U;
inline constexpr std::size_t kLocalDropCameraMaximumPixels = 921'600U;
inline constexpr std::size_t kLocalDropCameraMaximumFrameBytes = kLocalDropCameraMaximumPixels * 3U;
inline constexpr std::chrono::milliseconds kLocalDropCameraMinimumFrameInterval{250};
inline constexpr std::chrono::seconds kLocalDropCameraMaximumSession{15};
inline constexpr std::size_t kLocalDropCameraMaximumFrames = 60U;

struct LocalDropCameraFrame final {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
    // Caller-owned RGB24 camera pixels. The frame clears its pixel allocation when destroyed.
    std::vector<std::uint8_t> rgb24;

    LocalDropCameraFrame() = default;
    LocalDropCameraFrame(LocalDropCameraFrame&& other) noexcept;
    LocalDropCameraFrame& operator=(LocalDropCameraFrame&& other) noexcept;
    LocalDropCameraFrame(const LocalDropCameraFrame&) = delete;
    LocalDropCameraFrame& operator=(const LocalDropCameraFrame&) = delete;
    ~LocalDropCameraFrame();
};

// A native source captures one in-memory RGB24 frame. Implementations must honor the supplied
// deadline and stop token, release camera resources promptly, and never retain returned frames.
class LocalDropCameraFrameSource {
public:
    virtual ~LocalDropCameraFrameSource() = default;
    [[nodiscard]] virtual OperationResult<std::optional<LocalDropCameraFrame>> next_frame(
        std::chrono::steady_clock::time_point deadline, std::stop_token cancellation) = 0;
};

// Scans one frame and returns the payload only when exactly one QR code fits the local-drop
// invitation bound. Other QR codes, ambiguous frames, and frames without QR are ignored.
[[nodiscard]] OperationResult<std::optional<std::string>>
decode_local_drop_camera_frame(const LocalDropCameraFrame& frame,
                               std::stop_token cancellation = {});

// Captures at no more than four frames per second, for at most 15 seconds and 60 frames. A
// successful decode only returns the invitation for explicit review; it never begins pairing.
[[nodiscard]] OperationResult<std::string> scan_local_drop_camera_invitation(
    LocalDropCameraFrameSource& source, std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
