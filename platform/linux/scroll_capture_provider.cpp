// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/scroll_capture_provider.h"
#include "wayland_screen_cast_provider.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::platform {
namespace {

OperationError x11_error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

bool environment_is_wayland() {
    const char* session = std::getenv("XDG_SESSION_TYPE");
    const char* wayland_display = std::getenv("WAYLAND_DISPLAY");
    return (session != nullptr && std::string_view(session) == "wayland") ||
           (wayland_display != nullptr && wayland_display[0] != '\0');
}

bool display_is_local(std::string_view name) {
    const auto colon = name.find(':');
    if (colon == std::string_view::npos) return false;
    const auto host = name.substr(0U, colon);
    return host.empty() || host == "unix" || host == "unix/" || host == "localhost" ||
           host == "127.0.0.1" || host == "::1";
}

OperationError wayland_not_supported() {
    return x11_error(OperationErrorCode::unsupported,
                     "Direct capture is unavailable in this Wayland session. A secure XDG Desktop Portal ScreenCast permission flow and PipeWire stream are required; this session provider does not bypass that flow. Take a screenshot with the desktop's capture UI and import the local image instead.");
}

OperationResult<Display*> open_local_x_display() {
    if (environment_is_wayland()) return wayland_not_supported();
    const char* configured_name = std::getenv("DISPLAY");
    if (configured_name == nullptr || configured_name[0] == '\0') {
        return x11_error(OperationErrorCode::unsupported,
                         "No local X11 display is available. Use the operating system screenshot UI and import its local image.");
    }
    const std::string_view name(configured_name);
    if (!display_is_local(name)) {
        return x11_error(OperationErrorCode::unsupported,
                         "Remote X11 displays are not captured. Choose a local desktop session to keep capture local.");
    }
    Display* display = XOpenDisplay(configured_name);
    if (display == nullptr) {
        return x11_error(OperationErrorCode::permission_denied,
                         "The local X11 server refused access. Check the desktop session and its display permissions.");
    }
    return display;
}

unsigned char component_to_byte(unsigned long pixel, unsigned long mask) {
    if (mask == 0UL) return 0U;
    unsigned int shift{};
    while (((mask >> shift) & 1UL) == 0UL) ++shift;
    const auto component_mask = mask >> shift;
    const auto component = (pixel & mask) >> shift;
    return static_cast<unsigned char>((component * 255UL + component_mask / 2UL) / component_mask);
}

std::string screen_id(int screen) {
    return "x11-screen-" + std::to_string(screen);
}

class X11ScrollCaptureBackend final : public NativeScrollCaptureBackend {
public:
    OperationResult<std::vector<ScrollCaptureDisplay>> list_displays() override {
        auto display_result = open_local_x_display();
        if (auto* error = std::get_if<OperationError>(&display_result)) return *error;
        using DisplayHandle = std::unique_ptr<Display, decltype(&XCloseDisplay)>;
        DisplayHandle display(std::get<Display*>(display_result), &XCloseDisplay);
        const int screen = DefaultScreen(display.get());
        const int width = DisplayWidth(display.get(), screen);
        const int height = DisplayHeight(display.get(), screen);
        if (width <= 0 || height <= 0) {
            return x11_error(OperationErrorCode::unsupported, "The local X11 screen has no usable pixel dimensions.");
        }
        std::vector<ScrollCaptureDisplay> displays;
        displays.push_back({screen_id(screen), "X11 desktop", 0, 0, static_cast<std::uint32_t>(width),
                            static_cast<std::uint32_t>(height), true});
        return displays;
    }

    OperationResult<diagnostics::OwnedScrollCaptureFrame>
    capture_display(std::string_view display_id, std::stop_token cancellation) override {
        using namespace diagnostics;
        if (cancellation.stop_requested()) {
            return x11_error(OperationErrorCode::cancelled, "Screen capture was cancelled.");
        }
        auto display_result = open_local_x_display();
        if (auto* error = std::get_if<OperationError>(&display_result)) return *error;
        using DisplayHandle = std::unique_ptr<Display, decltype(&XCloseDisplay)>;
        DisplayHandle display(std::get<Display*>(display_result), &XCloseDisplay);
        const int screen = DefaultScreen(display.get());
        if (display_id != screen_id(screen)) {
            return x11_error(OperationErrorCode::not_found,
                             "The selected X11 desktop changed during the capture session.");
        }
        const int width = DisplayWidth(display.get(), screen);
        const int height = DisplayHeight(display.get(), screen);
        if (width <= 0 || height <= 0 || static_cast<std::uint64_t>(width) > kScrollStitcherMaximumFrameDimension ||
            static_cast<std::uint64_t>(height) > kScrollStitcherMaximumFrameDimension ||
            static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) > kScrollStitcherMaximumFramePixels) {
            return x11_error(OperationErrorCode::invalid_input,
                             "The X11 desktop exceeds the scrolling capture frame limits.");
        }
        if (cancellation.stop_requested()) {
            return x11_error(OperationErrorCode::cancelled, "Screen capture was cancelled.");
        }

        XImage* raw_image = XGetImage(display.get(), RootWindow(display.get(), screen), 0, 0,
                                      static_cast<unsigned int>(width), static_cast<unsigned int>(height),
                                      AllPlanes, ZPixmap);
        struct ImageDeleter {
            void operator()(XImage* value) const { if (value != nullptr) XDestroyImage(value); }
        };
        using ImageHandle = std::unique_ptr<XImage, ImageDeleter>;
        ImageHandle image(raw_image);
        if (!image) {
            return x11_error(OperationErrorCode::io_error,
                             "The local X11 server could not provide pixels for the desktop image.");
        }

        OwnedScrollCaptureFrame frame;
        frame.width = static_cast<std::uint32_t>(width);
        frame.height = static_cast<std::uint32_t>(height);
        frame.row_stride = static_cast<std::size_t>(frame.width) * 4U;
        frame.pixel_format = ScrollCapturePixelFormat::rgba32;
        frame.pixels.resize(frame.row_stride * frame.height);
        for (std::uint32_t row = 0U; row < frame.height; ++row) {
            if (cancellation.stop_requested()) {
                return x11_error(OperationErrorCode::cancelled, "Screen capture was cancelled.");
            }
            for (std::uint32_t column = 0U; column < frame.width; ++column) {
                const auto pixel = XGetPixel(image.get(), static_cast<int>(column), static_cast<int>(row));
                const auto offset = static_cast<std::size_t>(row) * frame.row_stride +
                                    static_cast<std::size_t>(column) * 4U;
                frame.pixels[offset] = component_to_byte(pixel, image->red_mask);
                frame.pixels[offset + 1U] = component_to_byte(pixel, image->green_mask);
                frame.pixels[offset + 2U] = component_to_byte(pixel, image->blue_mask);
                frame.pixels[offset + 3U] = 255U;
            }
        }
        return frame;
    }
};

} // namespace

std::unique_ptr<NativeScrollCaptureBackend> make_native_scroll_capture_backend() {
    if (environment_is_wayland()) {
        return linux_capture::make_wayland_screen_cast_backend();
    }
    return std::make_unique<X11ScrollCaptureBackend>();
}

} // namespace nudglet::platform
