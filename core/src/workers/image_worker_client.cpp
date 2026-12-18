// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/image_worker_client.h"

#include "nudglet/platform/worker_process.h"
#include "nudglet/workers/worker_exchange.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

namespace nudglet::workers {
namespace {

using Json = nlohmann::json;

inline constexpr std::size_t kMaximumWorkerResponseBytes = 1U << 20U;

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
    return !encoded.empty() && encoded.size() <= kImageWorkerMaximumPathBytes &&
           encoded.find('\0') == std::string::npos;
}

[[nodiscard]] OperationResult<bool> validate_regular_input(const std::filesystem::path& path,
                                                          std::size_t maximum_bytes,
                                                          std::string_view label) {
    if (!valid_path(path) || !image_path_within_bounds(path_to_utf8(path))) {
        return invalid(std::string(label) + " must be a bounded absolute normalized local path.");
    }
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error) {
        if (error == std::errc::no_such_file_or_directory) {
            return OperationError{OperationErrorCode::not_found,
                                  "The selected " + std::string(label) + " was not found."};
        }
        return OperationError{OperationErrorCode::io_error,
                              "The selected " + std::string(label) + " could not be inspected."};
    }
    if (std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        return invalid("The selected " + std::string(label) +
                       " must be an ordinary local file without a symbolic link.");
    }
    const auto size = std::filesystem::file_size(path, error);
    if (error) {
        return OperationError{OperationErrorCode::io_error,
                              "The selected " + std::string(label) + " size could not be inspected."};
    }
    if (size == 0U || size > maximum_bytes) {
        return invalid("The selected " + std::string(label) +
                       " is empty or exceeds its configured byte limit.");
    }
    return true;
}

// The output must be a brand-new file in an existing directory. The worker enforces exclusive
// creation again, so a race cannot overwrite anything.
[[nodiscard]] OperationResult<bool> validate_new_output(const std::filesystem::path& path) {
    if (!valid_path(path) || !image_path_within_bounds(path_to_utf8(path))) {
        return invalid("Image output must be a bounded absolute normalized local path.");
    }
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (!error) {
        return invalid("Image output already exists; the worker never replaces a file.");
    }
    if (error != std::errc::no_such_file_or_directory) {
        return OperationError{OperationErrorCode::io_error, "The image output path could not be inspected."};
    }
    const auto parent = path.parent_path();
    if (parent.empty() || !std::filesystem::is_directory(parent, error) || error) {
        return invalid("The image output directory does not exist or is not a directory.");
    }
    return true;
}

[[nodiscard]] OperationResult<bool> validate_configuration(const ImageWorkerClientOptions& options) {
    if (!valid_path(options.executable) || options.timeout <= std::chrono::milliseconds::zero() ||
        options.timeout > std::chrono::minutes{5} || options.maximum_input_bytes == 0U ||
        options.maximum_input_bytes > kImageWorkerMaximumInputBytes || options.maximum_pixels == 0U ||
        options.maximum_pixels > kImageWorkerMaximumPixels || options.maximum_dimension == 0U ||
        options.maximum_dimension > kImageWorkerMaximumDimension || options.maximum_output_bytes == 0U ||
        options.maximum_output_bytes > kImageWorkerMaximumOutputBytes) {
        return invalid("Image worker configuration is outside its supported executable, time, or size bounds.");
    }
    return true;
}

struct WorkerTerminalError {
    OperationError error;
};

[[nodiscard]] OperationResult<WorkerTerminalError> decode_worker_error(std::string_view payload) {
    try {
        const auto value = Json::parse(payload.begin(), payload.end(), nullptr, true, false);
        if (!value.is_object() || value.size() != 3U || !value.contains("protocol_version") ||
            !value.contains("code") || !value.contains("message") ||
            !value.at("protocol_version").is_number_unsigned() ||
            value.at("protocol_version").get<std::uint64_t>() != kImageWorkerProtocolVersion ||
            !value.at("code").is_string() || !value.at("message").is_string()) {
            return protocol_error("Image worker returned an invalid error message.");
        }
        const auto& code = value.at("code").get_ref<const std::string&>();
        const auto& message = value.at("message").get_ref<const std::string&>();
        if (message.empty() || message.size() > 512U) {
            return protocol_error("Image worker returned an invalid error message.");
        }
        OperationErrorCode mapped = OperationErrorCode::internal_error;
        if (code == "invalid_input") mapped = OperationErrorCode::invalid_input;
        else if (code == "not_found") mapped = OperationErrorCode::not_found;
        else if (code == "permission_denied") mapped = OperationErrorCode::permission_denied;
        else if (code == "io_error") mapped = OperationErrorCode::io_error;
        else if (code == "cancelled") mapped = OperationErrorCode::cancelled;
        else if (code == "unsupported") mapped = OperationErrorCode::unsupported;
        else if (code != "internal_error") {
            return protocol_error("Image worker returned an unsupported error category.");
        }
        return WorkerTerminalError{OperationError{mapped, message}};
    } catch (const Json::exception&) {
        return protocol_error("Image worker returned invalid error JSON.");
    }
}

[[nodiscard]] OperationResult<WorkerExchangeResponse> exchange(
    const ImageWorkerClientOptions& options, std::string_view request_id, const Json& payload,
    std::stop_token cancellation) {
    auto config = validate_configuration(options);
    if (const auto* error = std::get_if<OperationError>(&config)) return *error;
    const auto serialized = payload.dump(-1, ' ', false, Json::error_handler_t::strict);
    if (serialized.size() > kWorkerProtocolMaximumJsonBytes) {
        return invalid("Image worker request exceeds the framed JSON size limit.");
    }
    platform::ProcessRunOptions process_options;
    process_options.maximum_stdout_bytes = kMaximumWorkerResponseBytes;
    process_options.timeout = options.timeout;
    return platform::run_worker_request(options.executable, {}, request_id, serialized, process_options,
                                        cancellation);
}

[[nodiscard]] OperationResult<WorkerExchangeResponse> terminal_result(
    const ImageWorkerClientOptions& options, std::string_view request_id, const Json& payload,
    std::stop_token cancellation) {
    auto response = exchange(options, request_id, payload, cancellation);
    if (const auto* failure = std::get_if<OperationError>(&response)) return *failure;
    auto result = std::get<WorkerExchangeResponse>(std::move(response));
    if (!result.progress_payloads_json.empty()) {
        return protocol_error("Image worker returned unexpected progress metadata.");
    }
    if (result.terminal_type == WorkerMessageType::cancel) {
        return OperationError{OperationErrorCode::cancelled, "The local image operation was cancelled."};
    }
    if (result.terminal_type == WorkerMessageType::error) {
        auto decoded = decode_worker_error(result.terminal_payload_json);
        if (const auto* failure = std::get_if<OperationError>(&decoded)) return *failure;
        return std::get<WorkerTerminalError>(std::move(decoded)).error;
    }
    if (result.terminal_type != WorkerMessageType::result) {
        return protocol_error("Image worker returned an unsupported terminal message.");
    }
    return result;
}

[[nodiscard]] OperationResult<bool> validate_request_id(std::string_view request_id) {
    if (request_id.empty() || request_id.size() > kWorkerProtocolMaximumRequestIdBytes) {
        return invalid("Image worker request ID is outside the supported bounds.");
    }
    return true;
}

} // namespace

ImageWorkerClient::ImageWorkerClient(ImageWorkerClientOptions options) : options_(std::move(options)) {
    if (!options_.executable.empty()) return;
    const auto application = platform::current_executable_path();
    const auto* application_path = std::get_if<std::filesystem::path>(&application);
    if (application_path == nullptr) return;
#if defined(_WIN32)
    constexpr auto worker_name = "nudglet-worker-image.exe";
#else
    constexpr auto worker_name = "nudglet-worker-image";
#endif
    options_.executable = application_path->parent_path() / worker_name;
}

OperationResult<ImageWorkerDecodedImage>
ImageWorkerClient::decode(const std::filesystem::path& image_path, std::string request_id,
                          std::stop_token cancellation) const {
    auto config = validate_configuration(options_);
    if (const auto* error = std::get_if<OperationError>(&config)) return *error;
    auto id = validate_request_id(request_id);
    if (const auto* error = std::get_if<OperationError>(&id)) return *error;
    auto input = validate_regular_input(image_path, options_.maximum_input_bytes, "image file");
    if (const auto* error = std::get_if<OperationError>(&input)) return *error;

    Json request{{"protocol_version", kImageWorkerProtocolVersion},
                 {"operation", "decode_rgb24"},
                 {"image_path", path_to_utf8(image_path)},
                 {"maximum_input_bytes", options_.maximum_input_bytes},
                 {"maximum_pixels", options_.maximum_pixels},
                 {"maximum_dimension", options_.maximum_dimension}};
    auto response = terminal_result(options_, request_id, request, cancellation);
    if (const auto* error = std::get_if<OperationError>(&response)) return *error;
    const auto& worker_response = std::get<WorkerExchangeResponse>(response);
    auto decoded = decode_image_worker_decoded_image(worker_response.terminal_payload_json);
    if (const auto* error = std::get_if<OperationError>(&decoded)) return *error;
    auto image = std::get<ImageWorkerDecodedImage>(std::move(decoded));
    if (image.width > options_.maximum_dimension || image.height > options_.maximum_dimension ||
        static_cast<std::size_t>(image.width) * image.height > options_.maximum_pixels) {
        return invalid("Image worker decode exceeds the configured client limits.");
    }
    return image;
}

OperationResult<ImageWorkerEncodedImage>
ImageWorkerClient::encode(const std::filesystem::path& pixel_path,
                          const std::filesystem::path& output_path, ImageWorkerPixelFormat pixel_format,
                          std::uint32_t width, std::uint32_t height, std::size_t row_stride,
                          std::string request_id, std::stop_token cancellation) const {
    auto config = validate_configuration(options_);
    if (const auto* error = std::get_if<OperationError>(&config)) return *error;
    auto id = validate_request_id(request_id);
    if (const auto* error = std::get_if<OperationError>(&id)) return *error;
    if (width == 0U || height == 0U || width > options_.maximum_dimension ||
        height > options_.maximum_dimension ||
        static_cast<std::size_t>(width) > options_.maximum_pixels / height) {
        return invalid("Image encode dimensions are outside the configured client limits.");
    }
    const auto minimum_row_bytes = static_cast<std::size_t>(width) *
                                   (pixel_format == ImageWorkerPixelFormat::rgb24 ? 3U : 4U);
    if (row_stride < minimum_row_bytes || row_stride > kImageWorkerMaximumPixelBytes ||
        static_cast<std::size_t>(height - 1U) > (kImageWorkerMaximumPixelBytes - minimum_row_bytes) / row_stride) {
        return invalid("Image encode row stride is outside the supported bounds.");
    }
    auto input = validate_regular_input(pixel_path, kImageWorkerMaximumPixelBytes, "pixel file");
    if (const auto* error = std::get_if<OperationError>(&input)) return *error;
    auto output = validate_new_output(output_path);
    if (const auto* error = std::get_if<OperationError>(&output)) return *error;

    Json request{{"protocol_version", kImageWorkerProtocolVersion},
                 {"operation", "encode_png"},
                 {"pixel_path", path_to_utf8(pixel_path)},
                 {"output_path", path_to_utf8(output_path)},
                 {"pixel_format", std::string(to_string(pixel_format))},
                 {"width", width},
                 {"height", height},
                 {"row_stride", row_stride},
                 {"maximum_output_bytes", options_.maximum_output_bytes}};
    auto response = terminal_result(options_, request_id, request, cancellation);
    if (const auto* error = std::get_if<OperationError>(&response)) return *error;
    const auto& worker_response = std::get<WorkerExchangeResponse>(response);
    auto decoded = decode_image_worker_encoded_image(worker_response.terminal_payload_json);
    if (const auto* error = std::get_if<OperationError>(&decoded)) return *error;
    auto image = std::get<ImageWorkerEncodedImage>(std::move(decoded));
    if (image.width != width || image.height != height ||
        image.output_bytes > options_.maximum_output_bytes) {
        return invalid("Image worker encode report does not match the request or configured limits.");
    }
    return image;
}

} // namespace nudglet::workers
