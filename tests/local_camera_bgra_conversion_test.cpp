// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/local_camera_bgra_conversion.h"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <stop_token>
#include <variant>
#include <vector>

namespace {

using namespace nudglet;
using namespace nudglet::platform;

TEST_CASE("Local camera BGRA conversion returns bounded RGB24 and ignores row padding") {
    // Opaque blue and red pixels, followed by four bytes of row padding.
    const std::vector<std::uint8_t> input{255U, 0U, 0U, 255U, 0U, 0U, 255U, 255U,
                                           0U, 0U, 0U, 0U};
    const auto converted = convert_local_drop_bgra_frame_to_rgb24(input, 2U, 1U, 12U);
    REQUIRE(std::holds_alternative<diagnostics::LocalDropCameraFrame>(converted));
    const auto& frame = std::get<diagnostics::LocalDropCameraFrame>(converted);
    REQUIRE(frame.width == 2U);
    REQUIRE(frame.height == 1U);
    REQUIRE(frame.row_stride == 6U);
    REQUIRE(frame.rgb24.size() == 6U);
    CHECK(frame.rgb24[0] == 0U);
    CHECK(frame.rgb24[1] == 0U);
    CHECK(frame.rgb24[2] == 255U);
    CHECK(frame.rgb24[3] == 255U);
    CHECK(frame.rgb24[4] == 0U);
    CHECK(frame.rgb24[5] == 0U);
}

TEST_CASE("Local camera BGRA conversion rejects incomplete and oversized layouts") {
    const std::vector<std::uint8_t> input{0U, 0U, 0U, 255U};
    const auto truncated = convert_local_drop_bgra_frame_to_rgb24(input, 1U, 2U, 4U);
    REQUIRE(std::holds_alternative<OperationError>(truncated));
    CHECK(std::get<OperationError>(truncated).code == OperationErrorCode::invalid_input);

    const auto short_stride = convert_local_drop_bgra_frame_to_rgb24(input, 1U, 1U, 3U);
    REQUIRE(std::holds_alternative<OperationError>(short_stride));
    CHECK(std::get<OperationError>(short_stride).code == OperationErrorCode::invalid_input);

    const auto oversized = convert_local_drop_bgra_frame_to_rgb24(
        input, diagnostics::kLocalDropCameraMaximumDimension + 1U, 1U, 4U);
    REQUIRE(std::holds_alternative<OperationError>(oversized));
    CHECK(std::get<OperationError>(oversized).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Local camera BGRA conversion observes cancellation before allocation") {
    const std::vector<std::uint8_t> input{0U, 0U, 0U, 255U};
    std::stop_source cancellation;
    cancellation.request_stop();
    const auto converted = convert_local_drop_bgra_frame_to_rgb24(
        input, 1U, 1U, 4U, cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(converted));
    CHECK(std::get<OperationError>(converted).code == OperationErrorCode::cancelled);
}

} // namespace
