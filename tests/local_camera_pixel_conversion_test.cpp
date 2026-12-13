// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/local_camera_pixel_conversion.h"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <stop_token>
#include <variant>
#include <vector>

namespace {

using namespace nudglet;
using namespace nudglet::platform;

TEST_CASE("Local camera YUYV conversion returns bounded RGB24 and preserves row layout") {
    // Two pixels: neutral black followed by neutral white in limited-range BT.601 YUYV.
    const std::vector<std::uint8_t> input{16U, 128U, 235U, 128U};
    const auto converted = convert_local_drop_yuyv_frame_to_rgb24(input, 2U, 1U, 4U);
    REQUIRE(std::holds_alternative<diagnostics::LocalDropCameraFrame>(converted));
    const auto& frame = std::get<diagnostics::LocalDropCameraFrame>(converted);
    REQUIRE(frame.width == 2U);
    REQUIRE(frame.height == 1U);
    REQUIRE(frame.row_stride == 6U);
    REQUIRE(frame.rgb24.size() == 6U);
    CHECK(frame.rgb24[0] == 0U);
    CHECK(frame.rgb24[1] == 0U);
    CHECK(frame.rgb24[2] == 0U);
    CHECK(frame.rgb24[3] == 255U);
    CHECK(frame.rgb24[4] == 255U);
    CHECK(frame.rgb24[5] == 255U);
}

TEST_CASE("Local camera YUYV conversion rejects incomplete, odd, and oversized layouts") {
    const std::vector<std::uint8_t> short_input{16U, 128U, 235U};
    const auto truncated = convert_local_drop_yuyv_frame_to_rgb24(short_input, 2U, 1U, 4U);
    REQUIRE(std::holds_alternative<OperationError>(truncated));
    CHECK(std::get<OperationError>(truncated).code == OperationErrorCode::invalid_input);

    const std::vector<std::uint8_t> input{16U, 128U, 235U, 128U};
    const auto odd_width = convert_local_drop_yuyv_frame_to_rgb24(input, 1U, 1U, 4U);
    REQUIRE(std::holds_alternative<OperationError>(odd_width));
    CHECK(std::get<OperationError>(odd_width).code == OperationErrorCode::invalid_input);

    const auto oversized = convert_local_drop_yuyv_frame_to_rgb24(
        input, diagnostics::kLocalDropCameraMaximumDimension + 1U, 1U, 4U);
    REQUIRE(std::holds_alternative<OperationError>(oversized));
    CHECK(std::get<OperationError>(oversized).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Local camera YUYV conversion observes cancellation before allocation") {
    const std::vector<std::uint8_t> input{16U, 128U, 235U, 128U};
    std::stop_source cancellation;
    cancellation.request_stop();
    const auto converted = convert_local_drop_yuyv_frame_to_rgb24(input, 2U, 1U, 4U,
                                                                  cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(converted));
    CHECK(std::get<OperationError>(converted).code == OperationErrorCode::cancelled);
}

} // namespace
