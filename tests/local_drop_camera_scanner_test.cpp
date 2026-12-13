// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/local_drop_camera_scanner.h"

#include "nudglet/diagnostics/qr_barcode_payload_builder.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <deque>
#include <stop_token>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace nudglet;
using namespace nudglet::diagnostics;

class TestCameraSource final : public LocalDropCameraFrameSource {
public:
    OperationResult<std::optional<LocalDropCameraFrame>> next_frame(
        std::chrono::steady_clock::time_point deadline, std::stop_token cancellation) override {
        ++calls;
        last_deadline = deadline;
        if (cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "test cancellation"};
        if (failure) return *failure;
        if (frames.empty()) return std::optional<LocalDropCameraFrame>{};
        auto frame = std::move(frames.front());
        frames.pop_front();
        return std::optional<LocalDropCameraFrame>{std::move(frame)};
    }

    std::deque<LocalDropCameraFrame> frames;
    std::optional<OperationError> failure;
    std::size_t calls{};
    std::chrono::steady_clock::time_point last_deadline{};
};

LocalDropCameraFrame rgb_frame(const CodeBuilderArtifact& artifact) {
    LocalDropCameraFrame frame;
    frame.width = artifact.width;
    frame.height = artifact.height;
    frame.row_stride = static_cast<std::size_t>(frame.width) * 3U;
    frame.rgb24.resize(frame.row_stride * frame.height);
    for (std::size_t pixel = 0U; pixel < artifact.luminance_pixels.size(); ++pixel) {
        const auto value = artifact.luminance_pixels[pixel];
        frame.rgb24[pixel * 3U] = value;
        frame.rgb24[pixel * 3U + 1U] = value;
        frame.rgb24[pixel * 3U + 2U] = value;
    }
    return frame;
}

CodeBuilderArtifact invitation_qr(std::string payload) {
    const CodeBuildRequest request{PlainTextCodePayload{std::move(payload)}, CodeSymbology::qr_code};
    const auto result = build_code(request);
    REQUIRE(std::holds_alternative<CodeBuilderArtifact>(result));
    return std::get<CodeBuilderArtifact>(result);
}

TEST_CASE("Local drop camera frame decoder enforces bounds and returns only one bounded QR") {
    const auto artifact = invitation_qr("nudglet-local-drop://camera-test-invitation");
    auto frame = rgb_frame(artifact);
    auto decoded = decode_local_drop_camera_frame(frame);
    REQUIRE(std::holds_alternative<std::optional<std::string>>(decoded));
    REQUIRE(std::get<std::optional<std::string>>(decoded).has_value());
    CHECK(*std::get<std::optional<std::string>>(decoded) == "nudglet-local-drop://camera-test-invitation");

    LocalDropCameraFrame invalid;
    invalid.width = kLocalDropCameraMaximumDimension + 1U;
    invalid.height = 1U;
    const auto rejected = decode_local_drop_camera_frame(invalid);
    REQUIRE(std::holds_alternative<OperationError>(rejected));
    CHECK(std::get<OperationError>(rejected).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Local drop camera scanner honors cancellation and reports camera failures") {
    TestCameraSource cancelled_source;
    std::stop_source cancellation;
    cancellation.request_stop();
    auto cancelled = scan_local_drop_camera_invitation(cancelled_source, cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    CHECK(std::get<OperationError>(cancelled).code == OperationErrorCode::cancelled);
    CHECK(cancelled_source.calls == 0U);

    TestCameraSource unavailable_source;
    unavailable_source.failure = OperationError{OperationErrorCode::permission_denied,
                                                 "Camera permission is denied."};
    auto unavailable = scan_local_drop_camera_invitation(unavailable_source);
    REQUIRE(std::holds_alternative<OperationError>(unavailable));
    CHECK(std::get<OperationError>(unavailable).code == OperationErrorCode::permission_denied);
    CHECK(unavailable_source.calls == 1U);
}

TEST_CASE("Local drop camera scanner returns one frame's invitation without starting pairing") {
    TestCameraSource source;
    source.frames.push_back(rgb_frame(invitation_qr("local-invitation-payload")));
    const auto started = std::chrono::steady_clock::now();
    auto scanned = scan_local_drop_camera_invitation(source);
    REQUIRE(std::holds_alternative<std::string>(scanned));
    CHECK(std::get<std::string>(scanned) == "local-invitation-payload");
    CHECK(source.calls == 1U);
    CHECK(source.last_deadline > started + std::chrono::seconds{14});
    CHECK(source.last_deadline < started + std::chrono::seconds{16});
}

} // namespace
