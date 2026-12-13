// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/scroll_capture_provider.h"
#include "wayland_screen_cast_provider.h"

#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::platform {
namespace {

bool environment_is_wayland() {
    const char* session = std::getenv("XDG_SESSION_TYPE");
    const char* wayland_display = std::getenv("WAYLAND_DISPLAY");
    return (session != nullptr && std::string_view(session) == "wayland") ||
           (wayland_display != nullptr && wayland_display[0] != '\0');
}

class UnavailableScrollCaptureBackend final : public NativeScrollCaptureBackend {
public:
    OperationResult<std::vector<ScrollCaptureDisplay>> list_displays() override {
        return OperationError{OperationErrorCode::unsupported,
                              "Local X11 screen capture is unavailable because this build has no X11 development support."};
    }

    OperationResult<diagnostics::OwnedScrollCaptureFrame>
    capture_display(std::string_view, std::stop_token) override {
        return OperationError{OperationErrorCode::unsupported,
                              "Local X11 screen capture is unavailable because this build has no X11 development support."};
    }
};

} // namespace

std::unique_ptr<NativeScrollCaptureBackend> make_native_scroll_capture_backend() {
    if (environment_is_wayland()) {
        return linux_capture::make_wayland_screen_cast_backend();
    }
    return std::make_unique<UnavailableScrollCaptureBackend>();
}

} // namespace nudglet::platform
