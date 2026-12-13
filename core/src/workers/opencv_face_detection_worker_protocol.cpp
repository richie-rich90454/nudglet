// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/opencv_face_detection_worker_protocol.h"

#include "nudglet/workers/worker_protocol.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string_view>
#include <variant>
#include <utility>

namespace nudglet::workers {
namespace {

using Json = nlohmann::json;

[[nodiscard]] OperationError malformed(std::string message) {
    return {OperationErrorCode::io_error, std::move(message)};
}

[[nodiscard]] bool unsigned_value(const Json& object, const char* key, std::uint64_t& result) {
    if (!object.contains(key)) return false;
    const auto& value = object.at(key);
    if (value.is_number_unsigned()) {
        result = value.get<std::uint64_t>();
        return true;
    }
    if (value.is_number_integer()) {
        const auto signed_value = value.get<std::int64_t>();
        if (signed_value < 0) return false;
        result = static_cast<std::uint64_t>(signed_value);
        return true;
    }
    return false;
}

} // namespace

OperationResult<OpenCvFaceDetectionResult>
decode_opencv_face_detection_result(std::string_view payload_json,
                                    std::uint32_t expected_width,
                                    std::uint32_t expected_height) {
    if (expected_width == 0U || expected_height == 0U ||
        expected_width > kOpenCvFaceDetectionMaximumDimension ||
        expected_height > kOpenCvFaceDetectionMaximumDimension ||
        static_cast<std::uint64_t>(expected_width) * expected_height > kOpenCvFaceDetectionMaximumPixels ||
        payload_json.empty() || payload_json.size() > kWorkerProtocolMaximumJsonBytes) {
        return malformed("Face-detection worker result or expected image geometry is outside supported bounds.");
    }
    try {
        const auto value = Json::parse(payload_json.begin(), payload_json.end(), nullptr, true, false);
        if (!value.is_object() || value.size() != 6U || !value.contains("protocol_version") ||
            !value.contains("width") || !value.contains("height") || !value.contains("face_count") ||
            !value.contains("complete") || !value.contains("detector") || !value.at("complete").is_boolean() ||
            !value.at("detector").is_string() || value.at("detector") != "haar_frontal_face") {
            return malformed("Face-detection worker returned an invalid result shape.");
        }
        std::uint64_t version{};
        std::uint64_t width{};
        std::uint64_t height{};
        std::uint64_t face_count{};
        if (!unsigned_value(value, "protocol_version", version) ||
            version != kOpenCvFaceDetectionWorkerProtocolVersion ||
            !unsigned_value(value, "width", width) || width != expected_width ||
            !unsigned_value(value, "height", height) || height != expected_height ||
            !unsigned_value(value, "face_count", face_count) || face_count > kOpenCvFaceDetectionMaximumFaces) {
            return malformed("Face-detection worker result did not match the requested bounded image.");
        }
        const bool complete = value.at("complete").get<bool>();
        if (complete && face_count == kOpenCvFaceDetectionMaximumFaces) {
            // A full count at the cap is ambiguous; the worker must report this case as incomplete.
            return malformed("Face-detection worker did not mark a capped result incomplete.");
        }
        return OpenCvFaceDetectionResult{expected_width, expected_height,
                                         static_cast<std::uint32_t>(face_count), complete};
    } catch (const Json::exception&) {
        return malformed("Face-detection worker returned invalid result JSON.");
    }
}

} // namespace nudglet::workers
