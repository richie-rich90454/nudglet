// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/scroll_capture_provider.h"

#include <algorithm>
#include <exception>
#include <limits>
#include <string>
#include <utility>

namespace nudglet::platform {
namespace {

OperationError invalid_capture(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

OperationError cancelled_capture() {
    return {OperationErrorCode::cancelled, "Screen capture was cancelled."};
}

std::optional<OperationError> validate_frame(const diagnostics::OwnedScrollCaptureFrame& frame) {
    using namespace diagnostics;
    if (frame.width == 0U || frame.height == 0U ||
        frame.width > kScrollStitcherMaximumFrameDimension ||
        frame.height > kScrollStitcherMaximumFrameDimension ||
        static_cast<std::uint64_t>(frame.width) * frame.height > kScrollStitcherMaximumFramePixels) {
        return invalid_capture("The selected display exceeds the scrolling capture frame limits.");
    }
    constexpr std::size_t bytes_per_pixel = 4U;
    if (frame.width > std::numeric_limits<std::size_t>::max() / bytes_per_pixel) {
        return invalid_capture("The selected display dimensions overflow the frame buffer limits.");
    }
    const auto expected_stride = static_cast<std::size_t>(frame.width) * bytes_per_pixel;
    if (frame.pixel_format != ScrollCapturePixelFormat::rgba32 || frame.row_stride != expected_stride ||
        frame.height > std::numeric_limits<std::size_t>::max() / expected_stride ||
        frame.pixels.size() != expected_stride * static_cast<std::size_t>(frame.height)) {
        return invalid_capture("The native capture backend returned an invalid RGBA frame layout.");
    }
    return std::nullopt;
}

} // namespace

PlatformScrollCaptureFrameProvider::PlatformScrollCaptureFrameProvider(
    std::unique_ptr<NativeScrollCaptureBackend> backend, ScrollCaptureUserInteraction& interaction)
    : backend_(std::move(backend)), interaction_(interaction) {}

OperationResult<std::optional<diagnostics::OwnedScrollCaptureFrame>>
PlatformScrollCaptureFrameProvider::capture_next_frame(std::size_t frame_index,
                                                       std::stop_token cancellation) {
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
        return OperationError{OperationErrorCode::internal_error,
                              "A scrolling capture request is already in progress."};
    }
    if (cancellation.stop_requested()) return cancelled_capture();
    if (!backend_) {
        return OperationError{OperationErrorCode::unsupported,
                              "Native screen capture is unavailable on this platform."};
    }
    if (finished_ || captured_frames_ >= diagnostics::kScrollStitcherMaximumFrames) {
        finished_ = true;
        return std::optional<diagnostics::OwnedScrollCaptureFrame>{};
    }
    if (frame_index != captured_frames_) {
        return invalid_capture("Screen capture frames must be requested in increasing order.");
    }

    auto displays_result = backend_->list_displays();
    if (auto* error = std::get_if<OperationError>(&displays_result)) return *error;
    auto displays = std::get<std::vector<ScrollCaptureDisplay>>(std::move(displays_result));
    if (displays.empty()) {
        return OperationError{OperationErrorCode::unsupported,
                              "No capturable local display is available in this session."};
    }
    if (cancellation.stop_requested()) return cancelled_capture();

    const auto active_id = active_display_id_
                               ? std::optional<std::string_view>(*active_display_id_)
                               : std::nullopt;
    auto action_result = interaction_.request_action(frame_index, displays, active_id, cancellation);
    if (auto* error = std::get_if<OperationError>(&action_result)) return *error;
    if (cancellation.stop_requested()) return cancelled_capture();

    auto action = std::get<ScrollCaptureUserAction>(std::move(action_result));
    switch (action.decision) {
    case ScrollCaptureUserDecision::cancel:
        return cancelled_capture();
    case ScrollCaptureUserDecision::finish:
        finished_ = true;
        return std::optional<diagnostics::OwnedScrollCaptureFrame>{};
    case ScrollCaptureUserDecision::capture_frame:
        break;
    default:
        return invalid_capture("The desktop returned an unknown scrolling capture action.");
    }

    std::string chosen_display_id;
    if (!active_display_id_) {
        if (!action.display_id || action.display_id->empty()) {
            return invalid_capture("Choose a display before capturing the first frame.");
        }
        const auto selected = std::find_if(displays.begin(), displays.end(), [&](const auto& display) {
            return display.id == *action.display_id;
        });
        if (selected == displays.end()) {
            return invalid_capture("The selected display is no longer available.");
        }
        chosen_display_id = selected->id;
    } else if (action.display_id && *action.display_id != *active_display_id_) {
        return invalid_capture("A scrolling capture session must use the same display for every frame.");
    } else {
        chosen_display_id = *active_display_id_;
    }

    if (std::none_of(displays.begin(), displays.end(), [&](const auto& display) {
            return display.id == chosen_display_id;
        })) {
        return OperationError{OperationErrorCode::not_found,
                              "The selected display was disconnected during the capture session."};
    }
    if (cancellation.stop_requested()) return cancelled_capture();

    auto prepare_result = interaction_.before_capture(chosen_display_id, cancellation);
    if (auto* error = std::get_if<OperationError>(&prepare_result)) return *error;
    struct RestoreAfterCapture {
        ScrollCaptureUserInteraction& interaction;
        std::stop_token cancellation;
        bool restored{};
        [[nodiscard]] OperationResult<std::monostate> restore() {
            if (restored) return std::monostate{};
            restored = true;
            try {
                return interaction.after_capture(cancellation);
            } catch (const std::exception&) {
                return OperationError{OperationErrorCode::internal_error,
                                      "The desktop could not be restored after screen capture."};
            } catch (...) {
                return OperationError{OperationErrorCode::internal_error,
                                      "The desktop could not be restored after screen capture."};
            }
        }
        ~RestoreAfterCapture() {
            if (!restored) {
                try {
                    (void)interaction.after_capture(cancellation);
                } catch (...) {
                }
            }
        }
    } restore{interaction_, cancellation};

    OperationResult<diagnostics::OwnedScrollCaptureFrame> frame_result =
        OperationError{OperationErrorCode::internal_error, "Native screen capture did not return a frame."};
    try {
        if (cancellation.stop_requested()) {
            frame_result = cancelled_capture();
        } else {
            frame_result = backend_->capture_display(chosen_display_id, cancellation);
        }
    } catch (...) {
        auto restore_result = restore.restore();
        if (auto* error = std::get_if<OperationError>(&restore_result)) return *error;
        throw;
    }
    auto restore_result = restore.restore();
    if (auto* error = std::get_if<OperationError>(&restore_result)) return *error;
    if (auto* error = std::get_if<OperationError>(&frame_result)) return *error;
    auto frame = std::get<diagnostics::OwnedScrollCaptureFrame>(std::move(frame_result));
    if (cancellation.stop_requested()) return cancelled_capture();
    if (auto frame_error = validate_frame(frame)) return *frame_error;
    const auto dimensions = std::pair{frame.width, frame.height};
    if (frame_dimensions_ && *frame_dimensions_ != dimensions) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The selected display changed size during capture. Start a new session."};
    }
    frame_dimensions_ = dimensions;
    if (!active_display_id_) active_display_id_ = std::move(chosen_display_id);
    ++captured_frames_;
    return std::optional<diagnostics::OwnedScrollCaptureFrame>{std::move(frame)};
}

std::unique_ptr<diagnostics::ScrollCaptureFrameProvider>
make_native_scroll_capture_frame_provider(ScrollCaptureUserInteraction& interaction) {
    return std::make_unique<PlatformScrollCaptureFrameProvider>(make_native_scroll_capture_backend(),
                                                               interaction);
}

OperationResult<diagnostics::OwnedScrollCaptureFrame>
convert_screen_capture_frame_to_rgb24(const diagnostics::OwnedScrollCaptureFrame& frame,
                                      std::stop_token cancellation) {
    using namespace diagnostics;
    if (frame.width == 0U || frame.height == 0U ||
        frame.width > kScrollStitcherMaximumFrameDimension ||
        frame.height > kScrollStitcherMaximumFrameDimension ||
        static_cast<std::uint64_t>(frame.width) * frame.height > kScrollStitcherMaximumFramePixels) {
        return invalid_capture("The screen capture frame exceeds the bounded RGB conversion limits.");
    }
    if (frame.pixel_format != ScrollCapturePixelFormat::rgba32 ||
        frame.width > std::numeric_limits<std::size_t>::max() / 4U) {
        return invalid_capture("Screen capture conversion requires a valid RGBA8 frame.");
    }
    const auto input_stride = static_cast<std::size_t>(frame.width) * 4U;
    if (frame.row_stride != input_stride ||
        frame.height > std::numeric_limits<std::size_t>::max() / input_stride ||
        frame.pixels.size() != input_stride * static_cast<std::size_t>(frame.height)) {
        return invalid_capture("The screen capture frame has an invalid RGBA8 memory layout.");
    }
    if (cancellation.stop_requested()) return cancelled_capture();

    OwnedScrollCaptureFrame converted;
    converted.width = frame.width;
    converted.height = frame.height;
    converted.row_stride = static_cast<std::size_t>(frame.width) * 3U;
    converted.pixel_format = ScrollCapturePixelFormat::rgb24;
    converted.pixels.resize(converted.row_stride * converted.height);
    for (std::uint32_t row = 0U; row < frame.height; ++row) {
        if (cancellation.stop_requested()) return cancelled_capture();
        const auto source_offset = static_cast<std::size_t>(row) * input_stride;
        const auto target_offset = static_cast<std::size_t>(row) * converted.row_stride;
        for (std::uint32_t column = 0U; column < frame.width; ++column) {
            const auto source_pixel = source_offset + static_cast<std::size_t>(column) * 4U;
            const auto target_pixel = target_offset + static_cast<std::size_t>(column) * 3U;
            converted.pixels[target_pixel] = frame.pixels[source_pixel];
            converted.pixels[target_pixel + 1U] = frame.pixels[source_pixel + 1U];
            converted.pixels[target_pixel + 2U] = frame.pixels[source_pixel + 2U];
        }
    }
    return converted;
}

} // namespace nudglet::platform
