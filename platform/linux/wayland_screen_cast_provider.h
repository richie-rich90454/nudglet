// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/platform/scroll_capture_provider.h"

#include <cstddef>
#include <functional>
#include <memory>
#include <stop_token>

namespace nudglet::platform::linux_capture {

// A single user-authorized XDG Desktop Portal session and its PipeWire stream. Production
// implementations must obtain the stream through ScreenCast.Start/OpenPipeWireRemote; they must
// never read Wayland compositor memory or create a session before the user chooses Capture.
class WaylandScreenCastSession {
public:
    virtual ~WaylandScreenCastSession() = default;

    [[nodiscard]] virtual OperationResult<diagnostics::OwnedScrollCaptureFrame>
    capture_frame(std::stop_token cancellation) = 0;

    // Closes both the PipeWire stream and the portal session. Safe to call repeatedly.
    virtual void close() noexcept = 0;
};

using WaylandScreenCastSessionFactory =
    std::function<OperationResult<std::unique_ptr<WaylandScreenCastSession>>(std::stop_token)>;

// Backend shared by the portal implementation and focused fake-based tests. The single display
// entry is a placeholder; the portal's own consent dialog selects exactly one monitor and the
// returned PipeWire format supplies physical pixel dimensions.
class WaylandScreenCastNativeBackend final : public NativeScrollCaptureBackend {
public:
    explicit WaylandScreenCastNativeBackend(WaylandScreenCastSessionFactory session_factory);
    ~WaylandScreenCastNativeBackend() override;

    [[nodiscard]] OperationResult<std::vector<ScrollCaptureDisplay>> list_displays() override;
    [[nodiscard]] OperationResult<diagnostics::OwnedScrollCaptureFrame>
    capture_display(std::string_view display_id, std::stop_token cancellation) override;

private:
    WaylandScreenCastSessionFactory session_factory_;
    std::unique_ptr<WaylandScreenCastSession> session_;
    std::size_t captured_frames_{};
    std::size_t captured_bytes_{};
};

// Selects the concrete provider when NUDGLET_HAS_WAYLAND_SCREENCAST is enabled and returns a
// reasoned unsupported backend otherwise. The secure portal flow begins only inside capture.
[[nodiscard]] std::unique_ptr<NativeScrollCaptureBackend> make_wayland_screen_cast_backend();

} // namespace nudglet::platform::linux_capture
