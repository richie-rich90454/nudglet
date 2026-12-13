// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/opencv_face_detection_worker_client.h"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <utility>
#include <variant>

TEST_CASE("face-detection worker client rejects invalid RGB geometry before starting a process") {
    nudglet::workers::OpenCvFaceDetectionWorkerClientOptions options;
    options.executable = std::filesystem::absolute("missing-face-detection-worker");
    const nudglet::workers::OpenCvFaceDetectionWorkerClient client(std::move(options));
    const auto result = client.detect_faces_rgb24(
        std::filesystem::absolute("missing-image.rgb"),
        nudglet::workers::kOpenCvFaceDetectionMaximumDimension + 1U, 1U, 3U,
        std::filesystem::absolute("missing-cascade.xml"), "face-test");
    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::invalid_input);
}

TEST_CASE("face-detection worker client rejects a mismatched RGB row stride") {
    nudglet::workers::OpenCvFaceDetectionWorkerClientOptions options;
    options.executable = std::filesystem::absolute("missing-face-detection-worker");
    const nudglet::workers::OpenCvFaceDetectionWorkerClient client(std::move(options));
    const auto result = client.detect_faces_rgb24(
        std::filesystem::absolute("missing-image.rgb"), 2U, 2U, 7U,
        std::filesystem::absolute("missing-cascade.xml"), "face-test");
    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::invalid_input);
}
