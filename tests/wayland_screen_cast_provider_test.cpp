// SPDX-License-Identifier: GPL-3.0-only
#include "../platform/linux/wayland_screen_cast_provider.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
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
using nudglet::platform::PlatformScrollCaptureFrameProvider;
using nudglet::platform::ScrollCaptureDisplay;
using nudglet::platform::ScrollCaptureUserAction;
using nudglet::platform::ScrollCaptureUserDecision;
using nudglet::platform::ScrollCaptureUserInteraction;
using nudglet::platform::linux_capture::WaylandScreenCastNativeBackend;
using nudglet::platform::linux_capture::WaylandScreenCastSession;

OwnedScrollCaptureFrame valid_frame() {
    OwnedScrollCaptureFrame frame;
    frame.width = 2U;
    frame.height = 1U;
    frame.row_stride = 8U;
    frame.pixel_format = ScrollCapturePixelFormat::rgba32;
    frame.pixels = {255U, 0U, 0U, 255U, 0U, 255U, 0U, 255U};
    return frame;
}

struct SessionState {
    std::size_t capture_count{};
    std::size_t close_count{};
    std::deque<OwnedScrollCaptureFrame> frames;
};

class FakePortalSession final : public WaylandScreenCastSession {
public:
    explicit FakePortalSession(std::shared_ptr<SessionState> state) : state_(std::move(state)) {}

    OperationResult<OwnedScrollCaptureFrame> capture_frame(std::stop_token cancellation) override {
        ++state_->capture_count;
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "capture cancelled"};
        }
        if (state_->frames.empty()) {
            return OperationError{OperationErrorCode::io_error, "no scripted frame"};
        }
        auto frame = std::move(state_->frames.front());
        state_->frames.pop_front();
        return frame;
    }

    void close() noexcept override { ++state_->close_count; }

private:
    std::shared_ptr<SessionState> state_;
};

class FakeInteraction final : public ScrollCaptureUserInteraction {
public:
    std::deque<ScrollCaptureUserAction> actions;
    std::size_t request_count{};
    std::string displayed_name;

    OperationResult<ScrollCaptureUserAction>
    request_action(std::size_t, std::span<const ScrollCaptureDisplay> displays,
                   std::optional<std::string_view>, std::stop_token cancellation) override {
        ++request_count;
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "cancelled before capture"};
        }
        if (displays.empty() || actions.empty()) {
            return OperationError{OperationErrorCode::internal_error, "missing scripted user action"};
        }
        displayed_name = displays.front().name;
        auto action = std::move(actions.front());
        actions.pop_front();
        return action;
    }
};

OperationError error_of(const auto& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

TEST_CASE("Wayland portal session opens only after the user explicitly chooses Capture") {
    auto state = std::make_shared<SessionState>();
    state->frames.push_back(valid_frame());
    std::size_t session_factory_calls{};
    auto backend = std::make_unique<WaylandScreenCastNativeBackend>([&](std::stop_token cancellation)
        -> OperationResult<std::unique_ptr<WaylandScreenCastSession>> {
        ++session_factory_calls;
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "cancelled before portal"};
        }
        return std::unique_ptr<WaylandScreenCastSession>(std::make_unique<FakePortalSession>(state));
    });
    FakeInteraction interaction;
    interaction.actions.push_back({ScrollCaptureUserDecision::capture_frame, "wayland-portal-monitor"});
    interaction.actions.push_back({ScrollCaptureUserDecision::finish, std::nullopt});
    {
        PlatformScrollCaptureFrameProvider provider(std::move(backend), interaction);
        auto captured = provider.capture_next_frame(0U, {});
        REQUIRE(std::holds_alternative<std::optional<OwnedScrollCaptureFrame>>(captured));
        const auto& frame = std::get<std::optional<OwnedScrollCaptureFrame>>(captured);
        REQUIRE(frame);
        CHECK(frame->width == 2U);
        CHECK(frame->pixels[0] == 255U);
        CHECK(session_factory_calls == 1U);
        CHECK(state->capture_count == 1U);
        CHECK(interaction.displayed_name.find("system share dialog") != std::string::npos);

        auto finished = provider.capture_next_frame(1U, {});
        REQUIRE(std::holds_alternative<std::optional<OwnedScrollCaptureFrame>>(finished));
        CHECK_FALSE(std::get<std::optional<OwnedScrollCaptureFrame>>(finished));
        CHECK(session_factory_calls == 1U);
    }
    CHECK(state->close_count == 1U);
}

TEST_CASE("Wayland portal consent is never requested after the user cancels the capture prompt") {
    auto state = std::make_shared<SessionState>();
    std::size_t session_factory_calls{};
    auto backend = std::make_unique<WaylandScreenCastNativeBackend>([&](std::stop_token)
        -> OperationResult<std::unique_ptr<WaylandScreenCastSession>> {
        ++session_factory_calls;
        return std::unique_ptr<WaylandScreenCastSession>(std::make_unique<FakePortalSession>(state));
    });
    FakeInteraction interaction;
    interaction.actions.push_back({ScrollCaptureUserDecision::cancel, std::nullopt});
    PlatformScrollCaptureFrameProvider provider(std::move(backend), interaction);

    const auto result = provider.capture_next_frame(0U, {});
    CHECK(error_of(result).code == OperationErrorCode::cancelled);
    CHECK(interaction.request_count == 1U);
    CHECK(session_factory_calls == 0U);
    CHECK(state->capture_count == 0U);
}

TEST_CASE("Wayland portal provider rejects an invalid or oversized PipeWire frame and closes consent") {
    auto state = std::make_shared<SessionState>();
    auto malformed = valid_frame();
    malformed.row_stride = 7U;
    state->frames.push_back(std::move(malformed));
    auto backend = std::make_unique<WaylandScreenCastNativeBackend>([state](std::stop_token)
        -> OperationResult<std::unique_ptr<WaylandScreenCastSession>> {
        return std::unique_ptr<WaylandScreenCastSession>(std::make_unique<FakePortalSession>(state));
    });
    FakeInteraction interaction;
    interaction.actions.push_back({ScrollCaptureUserDecision::capture_frame, "wayland-portal-monitor"});
    PlatformScrollCaptureFrameProvider provider(std::move(backend), interaction);

    const auto result = provider.capture_next_frame(0U, {});
    CHECK(error_of(result).code == OperationErrorCode::invalid_input);
    CHECK(state->capture_count == 1U);
    CHECK(state->close_count == 1U);
}

} // namespace
