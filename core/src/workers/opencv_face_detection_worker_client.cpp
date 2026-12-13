// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/opencv_face_detection_worker_client.h"

#include "nudglet/platform/worker_process.h"
#include "nudglet/workers/worker_exchange.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::workers {
namespace {

using Json = nlohmann::json;
inline constexpr std::size_t kMaximumResponseBytes = 1U << 20U;

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError protocol_error(std::string message) {
    return {OperationErrorCode::io_error, std::move(message)};
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] bool valid_path(const std::filesystem::path& path) {
    if (path.empty() || !path.is_absolute() || path != path.lexically_normal()) return false;
    const auto encoded = path_to_utf8(path);
    return !encoded.empty() && encoded.size() <= kOpenCvFaceDetectionMaximumPathBytes &&
           encoded.find('\0') == std::string::npos;
}

[[nodiscard]] OperationResult<bool> validate_regular_file(const std::filesystem::path& path,
                                                           std::size_t maximum_bytes,
                                                           std::string_view label) {
    if (!valid_path(path)) return invalid(std::string(label) + " path must be a bounded absolute normalized local path.");
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error) {
        if (error == std::errc::no_such_file_or_directory)
            return OperationError{OperationErrorCode::not_found, std::string(label) + " was not found."};
        return OperationError{OperationErrorCode::io_error, std::string(label) + " could not be inspected."};
    }
    if (std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status))
        return invalid(std::string(label) + " must be an ordinary local file without a symbolic link.");
    const auto size = std::filesystem::file_size(path, error);
    if (error) return OperationError{OperationErrorCode::io_error, std::string(label) + " size could not be inspected."};
    if (size == 0U || size > maximum_bytes)
        return invalid(std::string(label) + " is empty or exceeds its configured byte limit.");
    return true;
}

struct WorkerTerminalError { OperationError error; };

[[nodiscard]] OperationResult<WorkerTerminalError> decode_worker_error(std::string_view payload) {
    try {
        const auto value = Json::parse(payload.begin(), payload.end(), nullptr, true, false);
        if (!value.is_object() || value.size() != 3U || !value.contains("protocol_version") ||
            !value.contains("code") || !value.contains("message") ||
            !value.at("protocol_version").is_number_unsigned() ||
            value.at("protocol_version").get<std::uint64_t>() != kOpenCvFaceDetectionWorkerProtocolVersion ||
            !value.at("code").is_string() || !value.at("message").is_string()) {
            return protocol_error("Face-detection worker returned an invalid error message.");
        }
        const auto& code = value.at("code").get_ref<const std::string&>();
        const auto& message = value.at("message").get_ref<const std::string&>();
        if (message.empty() || message.size() > 512U)
            return protocol_error("Face-detection worker returned an invalid error message.");
        OperationErrorCode mapped = OperationErrorCode::internal_error;
        if (code == "invalid_input") mapped = OperationErrorCode::invalid_input;
        else if (code == "not_found") mapped = OperationErrorCode::not_found;
        else if (code == "permission_denied") mapped = OperationErrorCode::permission_denied;
        else if (code == "io_error") mapped = OperationErrorCode::io_error;
        else if (code == "cancelled") mapped = OperationErrorCode::cancelled;
        else if (code == "unsupported") mapped = OperationErrorCode::unsupported;
        else if (code != "internal_error") return protocol_error("Face-detection worker returned an unsupported error category.");
        return WorkerTerminalError{OperationError{mapped, message}};
    } catch (const Json::exception&) {
        return protocol_error("Face-detection worker returned invalid error JSON.");
    }
}

[[nodiscard]] OperationResult<WorkerExchangeResponse> exchange(
    const OpenCvFaceDetectionWorkerClientOptions& options, std::string_view request_id,
    const Json& payload, std::stop_token cancellation) {
    if (!valid_path(options.executable) || options.timeout <= std::chrono::milliseconds::zero() ||
        options.timeout > std::chrono::minutes{5} || options.maximum_image_bytes == 0U ||
        options.maximum_image_bytes > kOpenCvFaceDetectionMaximumImageBytes || options.maximum_model_bytes == 0U ||
        options.maximum_model_bytes > kOpenCvFaceDetectionMaximumModelBytes) {
        return invalid("Face-detection worker configuration is outside its supported bounds.");
    }
    const auto serialized = payload.dump(-1, ' ', false, Json::error_handler_t::strict);
    if (serialized.size() > kWorkerProtocolMaximumJsonBytes)
        return invalid("Face-detection request exceeds the framed JSON size limit.");
    platform::ProcessRunOptions process_options;
    process_options.maximum_stdout_bytes = kMaximumResponseBytes;
    process_options.timeout = options.timeout;
    return platform::run_worker_request(options.executable, {}, request_id, serialized, process_options, cancellation);
}

[[nodiscard]] OperationResult<WorkerExchangeResponse> terminal_result(
    const OpenCvFaceDetectionWorkerClientOptions& options, std::string_view request_id,
    const Json& payload, std::stop_token cancellation) {
    auto response = exchange(options, request_id, payload, cancellation);
    if (const auto* failure = std::get_if<OperationError>(&response)) return *failure;
    auto result = std::get<WorkerExchangeResponse>(std::move(response));
    if (!result.progress_payloads_json.empty())
        return protocol_error("Face-detection worker returned unexpected progress metadata.");
    if (result.terminal_type == WorkerMessageType::cancel)
        return OperationError{OperationErrorCode::cancelled, "The local face-detection operation was cancelled."};
    if (result.terminal_type == WorkerMessageType::error) {
        auto decoded = decode_worker_error(result.terminal_payload_json);
        if (const auto* failure = std::get_if<OperationError>(&decoded)) return *failure;
        return std::get<WorkerTerminalError>(std::move(decoded)).error;
    }
    if (result.terminal_type != WorkerMessageType::result)
        return protocol_error("Face-detection worker returned an unsupported terminal message.");
    return result;
}

} // namespace

OpenCvFaceDetectionWorkerClient::OpenCvFaceDetectionWorkerClient(OpenCvFaceDetectionWorkerClientOptions options)
    : options_(std::move(options)) {
    if (!options_.executable.empty()) return;
    const auto application = platform::current_executable_path();
    const auto* application_path = std::get_if<std::filesystem::path>(&application);
    if (application_path == nullptr) return;
#if defined(_WIN32)
    constexpr auto worker_name = "nudglet-worker-face-detection.exe";
#else
    constexpr auto worker_name = "nudglet-worker-face-detection";
#endif
    options_.executable = application_path->parent_path() / worker_name;
}

OperationResult<OpenCvFaceDetectionResult>
OpenCvFaceDetectionWorkerClient::detect_faces_rgb24(
    const std::filesystem::path& rgb24_artifact, std::uint32_t width_pixels,
    std::uint32_t height_pixels, std::size_t row_stride_bytes,
    const std::filesystem::path& local_cascade_file, std::string request_id,
    std::stop_token cancellation) const {
    const auto config_valid = valid_path(options_.executable) &&
        options_.timeout > std::chrono::milliseconds::zero() && options_.timeout <= std::chrono::minutes{5} &&
        options_.maximum_image_bytes > 0U && options_.maximum_image_bytes <= kOpenCvFaceDetectionMaximumImageBytes &&
        options_.maximum_model_bytes > 0U && options_.maximum_model_bytes <= kOpenCvFaceDetectionMaximumModelBytes;
    if (!config_valid) return invalid("Face-detection worker configuration is outside its supported bounds.");
    if (width_pixels == 0U || height_pixels == 0U || width_pixels > kOpenCvFaceDetectionMaximumDimension ||
        height_pixels > kOpenCvFaceDetectionMaximumDimension ||
        static_cast<std::uint64_t>(width_pixels) * height_pixels > kOpenCvFaceDetectionMaximumPixels ||
        width_pixels > std::numeric_limits<std::size_t>::max() / 3U ||
        row_stride_bytes != static_cast<std::size_t>(width_pixels) * 3U ||
        height_pixels > std::numeric_limits<std::size_t>::max() / row_stride_bytes) {
        return invalid("Face-detection input must have bounded tightly packed RGB24 geometry.");
    }
    const auto image_size = static_cast<std::size_t>(height_pixels) * row_stride_bytes;
    if (image_size == 0U || image_size > options_.maximum_image_bytes)
        return invalid("Face-detection RGB24 input exceeds the configured byte limit.");
    auto image = validate_regular_file(rgb24_artifact, options_.maximum_image_bytes, "RGB24 artifact");
    if (const auto* failure = std::get_if<OperationError>(&image)) return *failure;
    std::error_code error;
    const auto actual_size = std::filesystem::file_size(rgb24_artifact, error);
    if (error || actual_size != image_size)
        return OperationError{OperationErrorCode::io_error,
                              "Face-detection RGB24 artifact size does not match its declared geometry."};
    auto model = validate_regular_file(local_cascade_file, options_.maximum_model_bytes, "Local face cascade");
    if (const auto* failure = std::get_if<OperationError>(&model)) return *failure;
    if (request_id.empty() || request_id.size() > 64U)
        return invalid("Face-detection request ID is outside the supported bounds.");

    Json request{{"protocol_version", kOpenCvFaceDetectionWorkerProtocolVersion},
                 {"operation", "detect_rgb24"},
                 {"image_path", path_to_utf8(rgb24_artifact)},
                 {"cascade_path", path_to_utf8(local_cascade_file)},
                 {"width", width_pixels}, {"height", height_pixels},
                 {"stride", row_stride_bytes}, {"maximum_faces", kOpenCvFaceDetectionMaximumFaces}};
    auto response = terminal_result(options_, request_id, request, cancellation);
    if (const auto* failure = std::get_if<OperationError>(&response)) return *failure;
    const auto& worker_response = std::get<WorkerExchangeResponse>(response);
    return decode_opencv_face_detection_result(worker_response.terminal_payload_json,
                                                width_pixels, height_pixels);
}

} // namespace nudglet::workers
