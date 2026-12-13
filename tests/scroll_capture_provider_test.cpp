// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/scroll_capture_provider.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::OwnedScrollCaptureFrame;
using nudglet::diagnostics::ScrollCapturePixelFormat;
using nudglet::platform::NativeScrollCaptureBackend;
using nudglet::platform::PlatformScrollCaptureFrameProvider;
using nudglet::platform::ScrollCaptureDisplay;
using nudglet::platform::ScrollCaptureUserAction;
using nudglet::platform::ScrollCaptureUserDecision;
using nudglet::platform::ScrollCaptureUserInteraction;
using nudglet::platform::convert_screen_capture_frame_to_rgb24;

OwnedScrollCaptureFrame small_frame(std::uint8_t value = 1U) {
    OwnedScrollCaptureFrame frame;
    frame.width = 2U;
    frame.height = 2U;
    frame.row_stride = 8U;
    frame.pixel_format = ScrollCapturePixelFormat::rgba32;
    frame.pixels.assign(16U, value);
    return frame;
}

class FakeBackend final : public NativeScrollCaptureBackend {
public:
    std::vector<ScrollCaptureDisplay> displays{{"display-a", "Primary", 0, 0, 2U, 2U, true},
                                               {"display-b", "Secondary", 2, 0, 2U, 2U, false}};
    std::deque<OwnedScrollCaptureFrame> frames;
    std::vector<std::string> captured_display_ids;

    OperationResult<std::vector<ScrollCaptureDisplay>> list_displays() override { return displays; }

    OperationResult<OwnedScrollCaptureFrame>
    capture_display(std::string_view display_id, std::stop_token) override {
        captured_display_ids.emplace_back(display_id);
        if (frames.empty()) return OperationError{OperationErrorCode::io_error, "no scripted frame"};
        auto frame = std::move(frames.front());
        frames.pop_front();
        return frame;
    }
};

class FakeInteraction final : public ScrollCaptureUserInteraction {
public:
    std::deque<ScrollCaptureUserAction> actions;
    std::vector<std::size_t> requested_indices;
    std::vector<std::optional<std::string>> active_displays;
    std::size_t before_capture_count{};
    std::size_t after_capture_count{};
    bool fail_before_capture{};
    bool fail_after_capture{};

    OperationResult<ScrollCaptureUserAction>
    request_action(std::size_t frame_index, std::span<const ScrollCaptureDisplay> displays,
                   std::optional<std::string_view> active_display_id, std::stop_token cancellation) override {
        requested_indices.push_back(frame_index);
        active_displays.push_back(active_display_id ? std::optional<std::string>(*active_display_id) : std::nullopt);
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "cancelled before prompt"};
        }
        if (displays.empty() || actions.empty()) {
            return OperationError{OperationErrorCode::internal_error, "missing fake prompt state"};
        }
        auto action = std::move(actions.front());
        actions.pop_front();
        return action;
    }

    OperationResult<std::monostate> before_capture(std::string_view, std::stop_token) override {
        ++before_capture_count;
        if (fail_before_capture) return OperationError{OperationErrorCode::io_error, "hide failed"};
        return std::monostate{};
    }

    OperationResult<std::monostate> after_capture(std::stop_token) override {
        ++after_capture_count;
        if (fail_after_capture) return OperationError{OperationErrorCode::io_error, "restore failed"};
        return std::monostate{};
    }
};

OperationError error_of(const auto& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

TEST_CASE("platform scrolling capture waits for an explicit display and finish action") {
    auto backend = std::make_unique<FakeBackend>();
    auto* backend_observer = backend.get();
    backend->frames.push_back(small_frame(7U));
    backend->frames.push_back(small_frame(9U));
    FakeInteraction interaction;
    interaction.actions.push_back({ScrollCaptureUserDecision::capture_frame, "display-a"});
    interaction.actions.push_back({ScrollCaptureUserDecision::capture_frame, std::nullopt});
    interaction.actions.push_back({ScrollCaptureUserDecision::finish, std::nullopt});
    PlatformScrollCaptureFrameProvider provider(std::move(backend), interaction);

    auto first = provider.capture_next_frame(0U, {});
    REQUIRE(std::holds_alternative<std::optional<OwnedScrollCaptureFrame>>(first));
    REQUIRE(std::get<std::optional<OwnedScrollCaptureFrame>>(first));
    CHECK(std::get<std::optional<OwnedScrollCaptureFrame>>(first)->pixels.front() == 7U);
    CHECK(backend_observer->captured_display_ids == std::vector<std::string>{"display-a"});

    auto second = provider.capture_next_frame(1U, {});
    REQUIRE(std::holds_alternative<std::optional<OwnedScrollCaptureFrame>>(second));
    REQUIRE(std::get<std::optional<OwnedScrollCaptureFrame>>(second));
    CHECK(std::get<std::optional<OwnedScrollCaptureFrame>>(second)->pixels.front() == 9U);
    CHECK(backend_observer->captured_display_ids == std::vector<std::string>{"display-a", "display-a"});

    auto finished = provider.capture_next_frame(2U, {});
    REQUIRE(std::holds_alternative<std::optional<OwnedScrollCaptureFrame>>(finished));
    CHECK_FALSE(std::get<std::optional<OwnedScrollCaptureFrame>>(finished));
    CHECK(interaction.requested_indices == std::vector<std::size_t>{0U, 1U, 2U});
    CHECK(interaction.active_displays[0] == std::nullopt);
    CHECK(interaction.active_displays[1] == std::optional<std::string>{"display-a"});
    CHECK(interaction.before_capture_count == 2U);
    CHECK(interaction.after_capture_count == 2U);
}

TEST_CASE("platform scrolling capture rejects display changes and preserves session order") {
    auto backend = std::make_unique<FakeBackend>();
    auto* backend_observer = backend.get();
    backend->frames.push_back(small_frame());
    backend->frames.push_back(small_frame());
    FakeInteraction interaction;
    interaction.actions.push_back({ScrollCaptureUserDecision::capture_frame, "display-a"});
    interaction.actions.push_back({ScrollCaptureUserDecision::capture_frame, "display-b"});
    PlatformScrollCaptureFrameProvider provider(std::move(backend), interaction);

    auto first = provider.capture_next_frame(0U, {});
    REQUIRE(std::holds_alternative<std::optional<OwnedScrollCaptureFrame>>(first));
    CHECK(std::get<std::optional<OwnedScrollCaptureFrame>>(first));
    const auto changed = error_of(provider.capture_next_frame(1U, {}));
    CHECK(changed.code == OperationErrorCode::invalid_input);
    CHECK(backend_observer->captured_display_ids == std::vector<std::string>{"display-a"});
    CHECK(std::holds_alternative<OperationError>(provider.capture_next_frame(4U, {})));
}

TEST_CASE("platform scrolling capture checks cancellation before user interaction") {
    auto backend = std::make_unique<FakeBackend>();
    FakeInteraction interaction;
    PlatformScrollCaptureFrameProvider provider(std::move(backend), interaction);
    std::stop_source source;
    source.request_stop();

    const auto error = error_of(provider.capture_next_frame(0U, source.get_token()));
    CHECK(error.code == OperationErrorCode::cancelled);
    CHECK(interaction.requested_indices.empty());
}

TEST_CASE("platform scrolling capture always restores the desktop after a backend failure") {
    auto backend = std::make_unique<FakeBackend>();
    FakeInteraction interaction;
    interaction.actions.push_back({ScrollCaptureUserDecision::capture_frame, "display-a"});
    PlatformScrollCaptureFrameProvider provider(std::move(backend), interaction);

    const auto error = error_of(provider.capture_next_frame(0U, {}));
    CHECK(error.code == OperationErrorCode::io_error);
    CHECK(interaction.before_capture_count == 1U);
    CHECK(interaction.after_capture_count == 1U);
}

TEST_CASE("platform scrolling capture surfaces a failed desktop restoration") {
    auto backend = std::make_unique<FakeBackend>();
    backend->frames.push_back(small_frame());
    FakeInteraction interaction;
    interaction.actions.push_back({ScrollCaptureUserDecision::capture_frame, "display-a"});
    interaction.fail_after_capture = true;
    PlatformScrollCaptureFrameProvider provider(std::move(backend), interaction);

    const auto error = error_of(provider.capture_next_frame(0U, {}));
    CHECK(error.code == OperationErrorCode::io_error);
    CHECK(error.message == "restore failed");
    CHECK(interaction.after_capture_count == 1U);
}

TEST_CASE("screen capture RGBA frames convert to tightly packed bounded RGB24") {
    OwnedScrollCaptureFrame rgba;
    rgba.width = 2U;
    rgba.height = 1U;
    rgba.row_stride = 8U;
    rgba.pixel_format = ScrollCapturePixelFormat::rgba32;
    rgba.pixels = {10U, 20U, 30U, 0U, 40U, 50U, 60U, 255U};

    const auto converted_result = convert_screen_capture_frame_to_rgb24(rgba);
    REQUIRE(std::holds_alternative<OwnedScrollCaptureFrame>(converted_result));
    const auto& converted = std::get<OwnedScrollCaptureFrame>(converted_result);
    CHECK(converted.width == 2U);
    CHECK(converted.height == 1U);
    CHECK(converted.row_stride == 6U);
    CHECK(converted.pixel_format == ScrollCapturePixelFormat::rgb24);
    CHECK(converted.pixels == std::vector<std::uint8_t>{10U, 20U, 30U, 40U, 50U, 60U});
}

TEST_CASE("screen capture RGB conversion rejects malformed and oversized buffers") {
    auto malformed = small_frame();
    malformed.row_stride = 4U;
    CHECK(error_of(convert_screen_capture_frame_to_rgb24(malformed)).code == OperationErrorCode::invalid_input);

    auto oversized = small_frame();
    oversized.width = nudglet::diagnostics::kScrollStitcherMaximumFrameDimension + 1U;
    CHECK(error_of(convert_screen_capture_frame_to_rgb24(oversized)).code == OperationErrorCode::invalid_input);
}

TEST_CASE("platform scrolling capture rejects oversized and malformed native frames") {
    auto backend = std::make_unique<FakeBackend>();
    auto* backend_observer = backend.get();
    auto oversized = small_frame();
    oversized.width = nudglet::diagnostics::kScrollStitcherMaximumFrameDimension + 1U;
    backend->frames.push_back(std::move(oversized));
    backend->frames.push_back(small_frame());
    FakeInteraction interaction;
    interaction.actions.push_back({ScrollCaptureUserDecision::capture_frame, "display-a"});
    interaction.actions.push_back({ScrollCaptureUserDecision::capture_frame, "display-a"});
    PlatformScrollCaptureFrameProvider provider(std::move(backend), interaction);

    const auto oversized_error = error_of(provider.capture_next_frame(0U, {}));
    CHECK(oversized_error.code == OperationErrorCode::invalid_input);
    auto valid_retry = provider.capture_next_frame(0U, {});
    REQUIRE(std::holds_alternative<std::optional<OwnedScrollCaptureFrame>>(valid_retry));
    CHECK(std::get<std::optional<OwnedScrollCaptureFrame>>(valid_retry));
    CHECK(backend_observer->captured_display_ids.size() == 2U);
}

TEST_CASE("platform scrolling capture stops prompting at the stitcher frame limit") {
    auto backend = std::make_unique<FakeBackend>();
    auto* backend_observer = backend.get();
    FakeInteraction interaction;
    for (std::size_t frame = 0U; frame < nudglet::diagnostics::kScrollStitcherMaximumFrames; ++frame) {
        backend->frames.push_back(small_frame());
        interaction.actions.push_back({ScrollCaptureUserDecision::capture_frame,
                                       frame == 0U ? std::optional<std::string>("display-a") : std::nullopt});
    }
    PlatformScrollCaptureFrameProvider provider(std::move(backend), interaction);

    for (std::size_t frame = 0U; frame < nudglet::diagnostics::kScrollStitcherMaximumFrames; ++frame) {
        const auto result = provider.capture_next_frame(frame, {});
        REQUIRE(std::holds_alternative<std::optional<OwnedScrollCaptureFrame>>(result));
        CHECK(std::get<std::optional<OwnedScrollCaptureFrame>>(result));
    }
    const auto finished = provider.capture_next_frame(nudglet::diagnostics::kScrollStitcherMaximumFrames, {});
    REQUIRE(std::holds_alternative<std::optional<OwnedScrollCaptureFrame>>(finished));
    CHECK_FALSE(std::get<std::optional<OwnedScrollCaptureFrame>>(finished));
    CHECK(interaction.requested_indices.size() == nudglet::diagnostics::kScrollStitcherMaximumFrames);
    CHECK(backend_observer->captured_display_ids.size() == nudglet::diagnostics::kScrollStitcherMaximumFrames);
}

} // namespace
