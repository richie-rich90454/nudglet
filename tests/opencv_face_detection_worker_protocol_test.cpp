// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/opencv_face_detection_worker_protocol.h"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <variant>

namespace {

using Json = nlohmann::json;
using nudglet::OperationError;
using nudglet::workers::OpenCvFaceDetectionResult;
using nudglet::workers::decode_opencv_face_detection_result;

[[nodiscard]] Json valid_result() {
    return Json{{"protocol_version", nudglet::workers::kOpenCvFaceDetectionWorkerProtocolVersion},
                {"width", 640U}, {"height", 480U}, {"face_count", 3U},
                {"complete", true}, {"detector", "haar_frontal_face"}};
}

} // namespace

TEST_CASE("face-detection worker protocol accepts only bounded aggregate count results") {
    const auto decoded = decode_opencv_face_detection_result(valid_result().dump(), 640U, 480U);
    REQUIRE(std::holds_alternative<OpenCvFaceDetectionResult>(decoded));
    const auto& result = std::get<OpenCvFaceDetectionResult>(decoded);
    CHECK(result.width_pixels == 640U);
    CHECK(result.height_pixels == 480U);
    CHECK(result.face_count == 3U);
    CHECK(result.complete);

    auto capped = valid_result();
    capped["face_count"] = nudglet::workers::kOpenCvFaceDetectionMaximumFaces;
    capped["complete"] = false;
    const auto capped_result = decode_opencv_face_detection_result(capped.dump(), 640U, 480U);
    REQUIRE(std::holds_alternative<OpenCvFaceDetectionResult>(capped_result));
    CHECK_FALSE(std::get<OpenCvFaceDetectionResult>(capped_result).complete);
}

TEST_CASE("face-detection worker protocol rejects inconsistent geometry, counts, and result fields") {
    auto wrong_dimensions = valid_result();
    wrong_dimensions["width"] = 641U;
    CHECK(std::holds_alternative<OperationError>(
        decode_opencv_face_detection_result(wrong_dimensions.dump(), 640U, 480U)));

    auto excessive_count = valid_result();
    excessive_count["face_count"] = nudglet::workers::kOpenCvFaceDetectionMaximumFaces + 1U;
    CHECK(std::holds_alternative<OperationError>(
        decode_opencv_face_detection_result(excessive_count.dump(), 640U, 480U)));

    auto ambiguous_cap = valid_result();
    ambiguous_cap["face_count"] = nudglet::workers::kOpenCvFaceDetectionMaximumFaces;
    CHECK(std::holds_alternative<OperationError>(
        decode_opencv_face_detection_result(ambiguous_cap.dump(), 640U, 480U)));

    auto coordinates_leak = valid_result();
    coordinates_leak["boxes"] = Json::array({Json{{"x", 1}, {"y", 2}, {"w", 3}, {"h", 4}}});
    CHECK(std::holds_alternative<OperationError>(
        decode_opencv_face_detection_result(coordinates_leak.dump(), 640U, 480U)));

    auto wrong_detector = valid_result();
    wrong_detector["detector"] = "identity_recognition";
    CHECK(std::holds_alternative<OperationError>(
        decode_opencv_face_detection_result(wrong_detector.dump(), 640U, 480U)));

    CHECK(std::holds_alternative<OperationError>(decode_opencv_face_detection_result(
        valid_result().dump(), nudglet::workers::kOpenCvFaceDetectionMaximumDimension + 1U, 1U)));
}
