// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/scroll_capture_provider.h"

#include <ApplicationServices/ApplicationServices.h>
#include <CoreGraphics/CoreGraphics.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::platform {
namespace {

OperationError mac_error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

std::vector<CGDirectDisplayID> active_display_ids() {
    uint32_t count{};
    if (CGGetActiveDisplayList(0U, nullptr, &count) != kCGErrorSuccess || count == 0U) return {};
    std::vector<CGDirectDisplayID> ids(count);
    if (CGGetActiveDisplayList(count, ids.data(), &count) != kCGErrorSuccess) return {};
    ids.resize(count);
    return ids;
}

bool parse_display_id(std::string_view value, CGDirectDisplayID& id) {
    if (value.empty()) return false;
    std::uint64_t parsed{};
    for (const char character : value) {
        if (character < '0' || character > '9') return false;
        parsed = parsed * 10U + static_cast<std::uint64_t>(character - '0');
        if (parsed > std::numeric_limits<CGDirectDisplayID>::max()) return false;
    }
    id = static_cast<CGDirectDisplayID>(parsed);
    return true;
}

class MacScrollCaptureBackend final : public NativeScrollCaptureBackend {
public:
    OperationResult<std::vector<ScrollCaptureDisplay>> list_displays() override {
        auto ids = active_display_ids();
        if (ids.empty()) {
            return mac_error(OperationErrorCode::unsupported, "No active macOS display is available.");
        }
        std::vector<ScrollCaptureDisplay> displays;
        displays.reserve(ids.size());
        for (const auto id : ids) {
            const CGRect bounds = CGDisplayBounds(id);
            const auto width = CGDisplayPixelsWide(id);
            const auto height = CGDisplayPixelsHigh(id);
            if (width == 0U || height == 0U || width > UINT32_MAX || height > UINT32_MAX ||
                !std::isfinite(bounds.origin.x) || !std::isfinite(bounds.origin.y)) {
                continue;
            }
            const auto clamp_origin = [](CGFloat value) {
                return static_cast<std::int32_t>(std::clamp(static_cast<double>(value),
                    static_cast<double>(std::numeric_limits<std::int32_t>::min()),
                    static_cast<double>(std::numeric_limits<std::int32_t>::max())));
            };
            displays.push_back({std::to_string(id),
                                CGDisplayIsMain(id) ? "Main display" : "Display " + std::to_string(id),
                                clamp_origin(bounds.origin.x), clamp_origin(bounds.origin.y),
                                static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
                                CGDisplayIsMain(id)});
        }
        if (displays.empty()) {
            return mac_error(OperationErrorCode::unsupported,
                             "macOS did not expose any display with usable pixel dimensions.");
        }
        return displays;
    }

    OperationResult<diagnostics::OwnedScrollCaptureFrame>
    capture_display(std::string_view display_id, std::stop_token cancellation) override {
        using namespace diagnostics;
        if (cancellation.stop_requested()) {
            return mac_error(OperationErrorCode::cancelled, "Screen capture was cancelled.");
        }
        if (!CGPreflightScreenCaptureAccess() && !CGRequestScreenCaptureAccess()) {
            return mac_error(OperationErrorCode::permission_denied,
                             "macOS denied screen recording. Allow Nudglet in System Settings > Privacy & Security > Screen Recording, then restart the app and try again.");
        }
        if (cancellation.stop_requested()) {
            return mac_error(OperationErrorCode::cancelled, "Screen capture was cancelled.");
        }

        CGDirectDisplayID selected_id{};
        if (!parse_display_id(display_id, selected_id)) {
            return mac_error(OperationErrorCode::invalid_input, "The selected macOS display identifier is invalid.");
        }
        const auto ids = active_display_ids();
        if (std::find(ids.begin(), ids.end(), selected_id) == ids.end()) {
            return mac_error(OperationErrorCode::not_found,
                             "The selected macOS display was disconnected during the capture session.");
        }
        const auto width = CGDisplayPixelsWide(selected_id);
        const auto height = CGDisplayPixelsHigh(selected_id);
        if (width == 0U || height == 0U || width > kScrollStitcherMaximumFrameDimension ||
            height > kScrollStitcherMaximumFrameDimension ||
            static_cast<std::uint64_t>(width) * height > kScrollStitcherMaximumFramePixels) {
            return mac_error(OperationErrorCode::invalid_input,
                             "The selected macOS display exceeds the scrolling capture frame limits.");
        }

        using ImageRef = std::unique_ptr<CGImage, decltype(&CGImageRelease)>;
        ImageRef image(CGDisplayCreateImage(selected_id), &CGImageRelease);
        if (!image) {
            return mac_error(OperationErrorCode::permission_denied,
                             "macOS did not provide display pixels. Check screen recording permission and restart Nudglet if it was just changed.");
        }
        const auto image_width = CGImageGetWidth(image.get());
        const auto image_height = CGImageGetHeight(image.get());
        if (image_width != width || image_height != height) {
            return mac_error(OperationErrorCode::io_error,
                             "macOS returned a display image whose pixel dimensions changed during capture.");
        }

        OwnedScrollCaptureFrame frame;
        frame.width = static_cast<std::uint32_t>(width);
        frame.height = static_cast<std::uint32_t>(height);
        frame.row_stride = static_cast<std::size_t>(frame.width) * 4U;
        frame.pixel_format = ScrollCapturePixelFormat::rgba32;
        frame.pixels.resize(frame.row_stride * frame.height);
        using ColorSpaceRef = std::unique_ptr<CGColorSpace, decltype(&CGColorSpaceRelease)>;
        ColorSpaceRef color_space(CGColorSpaceCreateDeviceRGB(), &CGColorSpaceRelease);
        if (!color_space) {
            return mac_error(OperationErrorCode::io_error, "macOS could not create the capture color space.");
        }
        using ContextRef = std::unique_ptr<CGContext, decltype(&CGContextRelease)>;
        ContextRef context(CGBitmapContextCreate(frame.pixels.data(), frame.width, frame.height, 8U,
                                                 frame.row_stride, color_space.get(),
                                                 kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big),
                           &CGContextRelease);
        if (!context) {
            return mac_error(OperationErrorCode::io_error, "macOS could not initialize the bounded RGBA frame.");
        }
        if (cancellation.stop_requested()) {
            return mac_error(OperationErrorCode::cancelled, "Screen capture was cancelled.");
        }

        // CGBitmapContext has a bottom-left drawing origin. Flip it so the byte buffer is top-down,
        // matching the raster-frame contract consumed by the stitcher.
        CGContextTranslateCTM(context.get(), 0.0, static_cast<CGFloat>(frame.height));
        CGContextScaleCTM(context.get(), 1.0, -1.0);
        CGContextDrawImage(context.get(), CGRectMake(0.0, 0.0, frame.width, frame.height), image.get());
        CGContextFlush(context.get());
        if (cancellation.stop_requested()) {
            return mac_error(OperationErrorCode::cancelled, "Screen capture was cancelled.");
        }
        for (std::uint32_t row = 0U; row < frame.height; ++row) {
            if (cancellation.stop_requested()) {
                return mac_error(OperationErrorCode::cancelled, "Screen capture was cancelled.");
            }
            const auto alpha_offset = static_cast<std::size_t>(row) * frame.row_stride + 3U;
            for (std::uint32_t column = 0U; column < frame.width; ++column) {
                frame.pixels[alpha_offset + static_cast<std::size_t>(column) * 4U] = 255U;
            }
        }
        return frame;
    }
};

} // namespace

std::unique_ptr<NativeScrollCaptureBackend> make_native_scroll_capture_backend() {
    return std::make_unique<MacScrollCaptureBackend>();
}

} // namespace nudglet::platform
