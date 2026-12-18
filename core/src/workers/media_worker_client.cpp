// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/media_worker_client.h"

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

[[nodiscard]] bool valid_path(const std::filesystem::path& path, std::size_t maximum_bytes) {
    if (path.empty() || !path.is_absolute() || path != path.lexically_normal()) return false;
    const auto encoded = path_to_utf8(path);
    return !encoded.empty() && encoded.size() <= maximum_bytes && encoded.find('\0') == std::string::npos;
}

[[nodiscard]] OperationResult<bool> validate_media_input(const std::filesystem::path& media_path,
                                                        std::uint64_t maximum_bytes) {
    if (!valid_path(media_path, kMediaWorkerMaximumMediaPathBytes) ||
        !media_path_within_bounds(path_to_utf8(media_path))) {
        return invalid("Media input must be a bounded absolute normalized local path.");
    }
    std::error_code error;
    const auto status = std::filesystem::symlink_status(media_path, error);
    if (error) {
        if (error == std::errc::no_such_file_or_directory) {
            return OperationError{OperationErrorCode::not_found, "The selected media file was not found."};
        }
        return OperationError{OperationErrorCode::io_error,
                              "The selected media file could not be inspected."};
    }
    if (std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        return invalid("Media input must be an ordinary local file without a symbolic link.");
    }
    const auto size = std::filesystem::file_size(media_path, error);
    if (error) {
        return OperationError{OperationErrorCode::io_error,
                              "The selected media file size could not be inspected."};
    }
    if (size == 0U || size > maximum_bytes) {
        return invalid("The selected media file is empty or exceeds its configured byte limit.");
    }
    return true;
}

[[nodiscard]] OperationResult<bool> validate_configuration(const MediaWorkerClientOptions& options) {
    if (!valid_path(options.executable, kMediaWorkerMaximumMediaPathBytes) ||
        options.timeout <= std::chrono::milliseconds::zero() ||
        options.timeout > std::chrono::minutes{5} || options.maximum_input_bytes == 0U ||
        options.maximum_input_bytes > kMediaWorkerMaximumInputBytes || options.maximum_streams == 0U ||
        options.maximum_streams > kMediaWorkerMaximumStreams || options.maximum_probe_bytes == 0U ||
        options.maximum_probe_bytes > kMediaWorkerMaximumProbeBytes) {
        return invalid("Media worker configuration is outside its supported executable, time, or size bounds.");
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
            value.at("protocol_version").get<std::uint64_t>() != kMediaWorkerProtocolVersion ||
            !value.at("code").is_string() || !value.at("message").is_string()) {
            return protocol_error("Media worker returned an invalid error message.");
        }
        const auto& code = value.at("code").get_ref<const std::string&>();
        const auto& message = value.at("message").get_ref<const std::string&>();
        if (message.empty() || message.size() > 512U) {
            return protocol_error("Media worker returned an invalid error message.");
        }
        OperationErrorCode mapped = OperationErrorCode::internal_error;
        if (code == "invalid_input") mapped = OperationErrorCode::invalid_input;
        else if (code == "not_found") mapped = OperationErrorCode::not_found;
        else if (code == "permission_denied") mapped = OperationErrorCode::permission_denied;
        else if (code == "io_error") mapped = OperationErrorCode::io_error;
        else if (code == "cancelled") mapped = OperationErrorCode::cancelled;
        else if (code == "unsupported") mapped = OperationErrorCode::unsupported;
        else if (code != "internal_error") {
            return protocol_error("Media worker returned an unsupported error category.");
        }
        return WorkerTerminalError{OperationError{mapped, message}};
    } catch (const Json::exception&) {
        return protocol_error("Media worker returned invalid error JSON.");
    }
}

[[nodiscard]] OperationResult<WorkerExchangeResponse> exchange(
    const MediaWorkerClientOptions& options, std::string_view request_id, const Json& payload,
    std::stop_token cancellation) {
    auto config = validate_configuration(options);
    if (const auto* error = std::get_if<OperationError>(&config)) return *error;
    const auto serialized = payload.dump(-1, ' ', false, Json::error_handler_t::strict);
    if (serialized.size() > kWorkerProtocolMaximumJsonBytes) {
        return invalid("Media worker request exceeds the framed JSON size limit.");
    }
    platform::ProcessRunOptions process_options;
    process_options.maximum_stdout_bytes = kMaximumWorkerResponseBytes;
    process_options.timeout = options.timeout;
    return platform::run_worker_request(options.executable, {}, request_id, serialized, process_options,
                                        cancellation);
}

[[nodiscard]] OperationResult<WorkerExchangeResponse> terminal_result(
    const MediaWorkerClientOptions& options, std::string_view request_id, const Json& payload,
    std::stop_token cancellation) {
    auto response = exchange(options, request_id, payload, cancellation);
    if (const auto* failure = std::get_if<OperationError>(&response)) return *failure;
    auto result = std::get<WorkerExchangeResponse>(std::move(response));
    if (!result.progress_payloads_json.empty()) {
        return protocol_error("Media worker returned unexpected progress metadata.");
    }
    if (result.terminal_type == WorkerMessageType::cancel) {
        return OperationError{OperationErrorCode::cancelled, "The local media probe was cancelled."};
    }
    if (result.terminal_type == WorkerMessageType::error) {
        auto decoded = decode_worker_error(result.terminal_payload_json);
        if (const auto* failure = std::get_if<OperationError>(&decoded)) return *failure;
        return std::get<WorkerTerminalError>(std::move(decoded)).error;
    }
    if (result.terminal_type != WorkerMessageType::result) {
        return protocol_error("Media worker returned an unsupported terminal message.");
    }
    return result;
}

} // namespace

MediaWorkerClient::MediaWorkerClient(MediaWorkerClientOptions options) : options_(std::move(options)) {
    if (!options_.executable.empty()) return;
    const auto application = platform::current_executable_path();
    const auto* application_path = std::get_if<std::filesystem::path>(&application);
    if (application_path == nullptr) return;
#if defined(_WIN32)
    constexpr auto worker_name = "nudglet-worker-media.exe";
#else
    constexpr auto worker_name = "nudglet-worker-media";
#endif
    options_.executable = application_path->parent_path() / worker_name;
}

OperationResult<MediaWorkerProbe>
MediaWorkerClient::probe(const std::filesystem::path& media_path, std::string request_id,
                         std::stop_token cancellation) const {
    auto config = validate_configuration(options_);
    if (const auto* error = std::get_if<OperationError>(&config)) return *error;
    if (request_id.empty() || request_id.size() > kWorkerProtocolMaximumRequestIdBytes) {
        return invalid("Media worker request ID is outside the supported bounds.");
    }
    auto input = validate_media_input(media_path, options_.maximum_input_bytes);
    if (const auto* error = std::get_if<OperationError>(&input)) return *error;

    Json request{{"protocol_version", kMediaWorkerProtocolVersion},
                 {"operation", "probe"},
                 {"media_path", path_to_utf8(media_path)},
                 {"maximum_probe_bytes", options_.maximum_probe_bytes}};
    auto response = terminal_result(options_, request_id, request, cancellation);
    if (const auto* error = std::get_if<OperationError>(&response)) return *error;
    const auto& worker_response = std::get<WorkerExchangeResponse>(response);
    auto decoded = decode_media_worker_probe(worker_response.terminal_payload_json);
    if (const auto* error = std::get_if<OperationError>(&decoded)) return *error;
    auto probe = std::get<MediaWorkerProbe>(std::move(decoded));
    if (probe.streams.size() > options_.maximum_streams) {
        return invalid("Media worker probe exceeds the configured client limits.");
    }
    return probe;
}

} // namespace nudglet::workers
