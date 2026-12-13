// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/scroll_capture_stitcher.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::platform {

struct ScrollCaptureDisplay {
    // Stable only for the lifetime of the current capture session.
    std::string id;
    std::string name;
    // Native desktop coordinates; units follow the platform API (physical pixels on Windows/X11,
    // logical points on macOS). Width and height are always physical pixels.
    std::int32_t x{};
    std::int32_t y{};
    std::uint32_t width{};
    std::uint32_t height{};
    bool primary{};
};

enum class ScrollCaptureUserDecision { capture_frame, finish, cancel };

struct ScrollCaptureUserAction {
    ScrollCaptureUserDecision decision{ScrollCaptureUserDecision::cancel};
    // Required on the first frame. Later actions may omit it, but may not change displays.
    std::optional<std::string> display_id;
};

// The desktop shell implements this interface by showing a visible, cancellable prompt. Calls
// occur synchronously on the operation thread; implementations must marshal UI work to the UI
// thread and unblock when cancellation is requested. No screen capture starts until the user
// explicitly chooses capture_frame.
class ScrollCaptureUserInteraction {
public:
    virtual ~ScrollCaptureUserInteraction() = default;

    [[nodiscard]] virtual OperationResult<ScrollCaptureUserAction>
    request_action(std::size_t frame_index, std::span<const ScrollCaptureDisplay> displays,
                   std::optional<std::string_view> active_display_id,
                   std::stop_token cancellation) = 0;

    // Called after the chosen display and frame bounds are validated, immediately before the OS
    // reads pixels. Desktop shells use this to hide their windows and allow the compositor to
    // present the unobstructed desktop. Restore is called after every capture attempt, including
    // errors and cancellation.
    [[nodiscard]] virtual OperationResult<std::monostate>
    before_capture(std::string_view display_id, std::stop_token cancellation) {
        (void)display_id;
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Screen capture was cancelled."};
        }
        return std::monostate{};
    }
    [[nodiscard]] virtual OperationResult<std::monostate>
    after_capture(std::stop_token cancellation) {
        (void)cancellation;
        return std::monostate{};
    }
};

// Platform-specific implementation backed by the operating system's local display API. Captures
// must be tightly packed RGBA8, bounded by the stitcher's documented per-frame limits, and must
// check cancellation before allocating or copying pixels.
class NativeScrollCaptureBackend {
public:
    virtual ~NativeScrollCaptureBackend() = default;

    [[nodiscard]] virtual OperationResult<std::vector<ScrollCaptureDisplay>> list_displays() = 0;
    [[nodiscard]] virtual OperationResult<diagnostics::OwnedScrollCaptureFrame>
    capture_display(std::string_view display_id, std::stop_token cancellation) = 0;
};

// Enforces an ordered, explicit capture session around the native backend. It always captures
// one display, never drives or scrolls another application, and returns empty optional only after
// the user selects Finish or the core's frame limit is reached.
class PlatformScrollCaptureFrameProvider final : public diagnostics::ScrollCaptureFrameProvider {
public:
    PlatformScrollCaptureFrameProvider(std::unique_ptr<NativeScrollCaptureBackend> backend,
                                       ScrollCaptureUserInteraction& interaction);

    [[nodiscard]] OperationResult<std::optional<diagnostics::OwnedScrollCaptureFrame>>
    capture_next_frame(std::size_t frame_index, std::stop_token cancellation) override;

private:
    std::unique_ptr<NativeScrollCaptureBackend> backend_;
    ScrollCaptureUserInteraction& interaction_;
    std::optional<std::string> active_display_id_;
    std::optional<std::pair<std::uint32_t, std::uint32_t>> frame_dimensions_;
    std::size_t captured_frames_{};
    bool finished_{};
    std::mutex mutex_;
};

// Creates the native provider for the current platform. Unsupported sessions are reported on the
// first request so the UI can show the session-specific reason alongside the capture controls.
[[nodiscard]] std::unique_ptr<diagnostics::ScrollCaptureFrameProvider>
make_native_scroll_capture_frame_provider(ScrollCaptureUserInteraction& interaction);

// Implemented once by the platform-specific source file selected by the build.
[[nodiscard]] std::unique_ptr<NativeScrollCaptureBackend> make_native_scroll_capture_backend();

// Drops the alpha channel from one validated native RGBA8 frame and copies it into a bounded,
// tightly packed RGB24 buffer suitable for the stitcher's retained in-memory image workflow.
[[nodiscard]] OperationResult<diagnostics::OwnedScrollCaptureFrame>
convert_screen_capture_frame_to_rgb24(const diagnostics::OwnedScrollCaptureFrame& frame,
                                      std::stop_token cancellation = {});

} // namespace nudglet::platform
