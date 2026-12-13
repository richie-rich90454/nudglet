// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace nudglet::workers {

inline constexpr std::uint32_t kOpenCvFaceDetectionWorkerProtocolVersion = 1U;
inline constexpr std::uint32_t kOpenCvFaceDetectionMaximumDimension = 16'384U;
inline constexpr std::size_t kOpenCvFaceDetectionMaximumPixels = 16U << 20U;
inline constexpr std::size_t kOpenCvFaceDetectionMaximumImageBytes = 48U << 20U;
inline constexpr std::size_t kOpenCvFaceDetectionMaximumModelBytes = 16U << 20U;
inline constexpr std::uint32_t kOpenCvFaceDetectionMaximumFaces = 4'096U;
inline constexpr std::size_t kOpenCvFaceDetectionMaximumPathBytes = 32'768U;

struct OpenCvFaceDetectionResult {
    std::uint32_t width_pixels{};
    std::uint32_t height_pixels{};
    std::uint32_t face_count{};
    // False means the worker found more results than its bounded count limit can return.
    bool complete{};
};

// Worker responses contain only geometry, aggregate count, and whether that count was truncated.
// They never contain coordinates, image data, model contents, or identity information.
[[nodiscard]] OperationResult<OpenCvFaceDetectionResult>
decode_opencv_face_detection_result(std::string_view payload_json,
                                    std::uint32_t expected_width,
                                    std::uint32_t expected_height);

} // namespace nudglet::workers
