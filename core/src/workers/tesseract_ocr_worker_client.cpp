// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/tesseract_ocr_worker_client.h"

#include "nudglet/platform/worker_process.h"
#include "nudglet/workers/worker_exchange.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::workers {
namespace {

using Json = nlohmann::json;

inline constexpr std::uint32_t kMinimumOcrDpi = 36U;
inline constexpr std::uint32_t kMaximumOcrDpi = 600U;
inline constexpr std::size_t kMaximumWorkerResponseBytes = 8U << 20U;

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError unavailable(std::string message) {
    return {OperationErrorCode::unsupported, std::move(message)};
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] bool valid_explicit_path(const std::filesystem::path& path, std::size_t maximum_bytes) {
    if (path.empty() || !path.is_absolute() || path != path.lexically_normal()) return false;
    const auto utf8 = path_to_utf8(path);
    return !utf8.empty() && utf8.size() <= maximum_bytes && utf8.find('\0') == std::string::npos;
}

[[nodiscard]] bool valid_language(std::string_view language) noexcept {
    if (language.empty() || language.size() > kTesseractOcrWorkerMaximumLanguageBytes) return false;
    for (const char character : language) {
        const auto byte = static_cast<unsigned char>(character);
        if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
              (byte >= '0' && byte <= '9') || byte == '_' || byte == '-')) return false;
    }
    return true;
}

[[nodiscard]] bool valid_geometry(const diagnostics::SearchablePdfPageGeometry& geometry) noexcept {
    const bool supported_rotation = geometry.rotation_degrees == 0U || geometry.rotation_degrees == 90U ||
                                    geometry.rotation_degrees == 180U || geometry.rotation_degrees == 270U;
    return supported_rotation && std::isfinite(geometry.display_width_points) &&
           std::isfinite(geometry.display_height_points) && geometry.display_width_points > 0.0 &&
           geometry.display_height_points > 0.0 &&
           geometry.display_width_points <= diagnostics::kSearchablePdfMakerMaximumPageDimensionPoints &&
           geometry.display_height_points <= diagnostics::kSearchablePdfMakerMaximumPageDimensionPoints;
}

[[nodiscard]] OperationResult<bool> validate_configuration(const TesseractOcrWorkerClientOptions& options) {
    if (!valid_explicit_path(options.executable, kTesseractOcrWorkerMaximumPathBytes) ||
        options.timeout <= std::chrono::milliseconds::zero() ||
        options.timeout > std::chrono::minutes{10} || options.maximum_dimension == 0U ||
        options.maximum_dimension > kTesseractOcrWorkerMaximumDimension || options.maximum_pixels == 0U ||
        options.maximum_pixels > kTesseractOcrWorkerMaximumPixels || options.maximum_image_bytes == 0U ||
        options.maximum_image_bytes > kTesseractOcrWorkerMaximumImageBytes) {
        return invalid("OCR worker configuration is outside the supported executable, time, or image bounds.");
    }
    return true;
}

[[nodiscard]] OperationResult<bool> validate_rgb24_artifact(const std::filesystem::path& path,
                                                            std::uint32_t width,
                                                            std::uint32_t height,
                                                            std::size_t stride,
                                                            const TesseractOcrWorkerClientOptions& options) {
    if (!valid_explicit_path(path, kTesseractOcrWorkerMaximumPathBytes) || width == 0U || height == 0U ||
        width > options.maximum_dimension || height > options.maximum_dimension ||
        static_cast<std::uint64_t>(width) * height > options.maximum_pixels ||
        width > std::numeric_limits<std::size_t>::max() / 3U || stride != static_cast<std::size_t>(width) * 3U ||
        height > std::numeric_limits<std::size_t>::max() / stride) {
        return invalid("OCR input must be a bounded, top-down, tightly packed RGB24 artifact with matching dimensions.");
    }
    const auto expected_size = static_cast<std::size_t>(height) * stride;
    if (expected_size == 0U || expected_size > options.maximum_image_bytes) {
        return invalid("OCR RGB24 input exceeds the configured image byte limit.");
    }

    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error) {
        if (error == std::errc::no_such_file_or_directory) {
            return OperationError{OperationErrorCode::not_found, "The rendered OCR image artifact was not found."};
        }
        return OperationError{OperationErrorCode::io_error, "The rendered OCR image artifact could not be inspected."};
    }
    if (std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        return invalid("OCR input must be a regular local image artifact without a symbolic link.");
    }
    const auto size = std::filesystem::file_size(path, error);
    if (error || size != expected_size) {
        return OperationError{OperationErrorCode::io_error,
                              "The rendered OCR image size does not match its declared RGB24 geometry."};
    }
    return true;
}

[[nodiscard]] OperationError worker_protocol_error(std::string message) {
    return {OperationErrorCode::io_error, std::move(message)};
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
            value.at("protocol_version").get<std::uint64_t>() != kTesseractOcrWorkerProtocolVersion ||
            !value.at("code").is_string() || !value.at("message").is_string()) {
            return worker_protocol_error("OCR worker returned an invalid error message.");
        }
        const auto& code = value.at("code").get_ref<const std::string&>();
        const auto& message = value.at("message").get_ref<const std::string&>();
        if (message.empty() || message.size() > 512U) {
            return worker_protocol_error("OCR worker returned an invalid error message.");
        }
        OperationErrorCode mapped = OperationErrorCode::internal_error;
        if (code == "invalid_input") mapped = OperationErrorCode::invalid_input;
        else if (code == "not_found") mapped = OperationErrorCode::not_found;
        else if (code == "permission_denied") mapped = OperationErrorCode::permission_denied;
        else if (code == "io_error") mapped = OperationErrorCode::io_error;
        else if (code == "cancelled") mapped = OperationErrorCode::cancelled;
        else if (code == "unsupported") mapped = OperationErrorCode::unsupported;
        else if (code != "internal_error") {
            return worker_protocol_error("OCR worker returned an unsupported error category.");
        }
        return WorkerTerminalError{OperationError{mapped, message}};
    } catch (const Json::exception&) {
        return worker_protocol_error("OCR worker returned invalid error JSON.");
    }
}

[[nodiscard]] OperationResult<WorkerExchangeResponse> exchange(
    const TesseractOcrWorkerClientOptions& options, std::string_view request_id,
    const Json& payload, std::stop_token cancellation) {
    auto config = validate_configuration(options);
    if (const auto* error = std::get_if<OperationError>(&config)) return *error;
    std::vector<std::string> arguments;
    platform::ProcessRunOptions process_options;
    process_options.maximum_stdout_bytes = kMaximumWorkerResponseBytes;
    process_options.timeout = options.timeout;
    const auto serialized = payload.dump(-1, ' ', false, Json::error_handler_t::strict);
    if (serialized.size() > kWorkerProtocolMaximumJsonBytes) {
        return invalid("OCR worker request exceeds the framed JSON limit.");
    }
    return platform::run_worker_request(options.executable, arguments, request_id, serialized,
                                        process_options, cancellation);
}

[[nodiscard]] OperationResult<bool> deliver_progress(const WorkerExchangeResponse& response,
                                                     const TesseractOcrProgressCallback& callback) {
    std::uint64_t previous = 0U;
    for (const auto& encoded : response.progress_payloads_json) {
        try {
            const auto value = Json::parse(encoded.begin(), encoded.end(), nullptr, true, false);
            if (!value.is_object() || value.size() != 2U || !value.contains("percent") ||
                !value.contains("stage") || !value.at("percent").is_number_unsigned() ||
                !value.at("stage").is_string()) {
                return worker_protocol_error("OCR worker returned malformed progress metadata.");
            }
            const auto percent = value.at("percent").get<std::uint64_t>();
            const auto& stage = value.at("stage").get_ref<const std::string&>();
            if (percent > 100U || percent < previous || stage.empty() || stage.size() > 48U) {
                return worker_protocol_error("OCR worker progress is outside supported bounds.");
            }
            previous = percent;
            if (callback) callback(static_cast<std::uint32_t>(percent));
        } catch (const Json::exception&) {
            return worker_protocol_error("OCR worker returned invalid progress JSON.");
        } catch (...) {
            return OperationError{OperationErrorCode::internal_error,
                                  "The OCR progress callback could not complete."};
        }
    }
    return true;
}

[[nodiscard]] OperationResult<WorkerExchangeResponse> terminal_result(
    const TesseractOcrWorkerClientOptions& options, std::string_view request_id,
    const Json& payload, std::stop_token cancellation,
    const TesseractOcrProgressCallback& progress = {}) {
    auto response = exchange(options, request_id, payload, cancellation);
    if (const auto* error = std::get_if<OperationError>(&response)) return *error;
    auto exchange_response = std::get<WorkerExchangeResponse>(std::move(response));
    auto delivered = deliver_progress(exchange_response, progress);
    if (const auto* error = std::get_if<OperationError>(&delivered)) return *error;
    if (exchange_response.terminal_type == WorkerMessageType::cancel) {
        return OperationError{OperationErrorCode::cancelled, "The local OCR operation was cancelled."};
    }
    if (exchange_response.terminal_type == WorkerMessageType::error) {
        auto error = decode_worker_error(exchange_response.terminal_payload_json);
        if (const auto* parse_error = std::get_if<OperationError>(&error)) return *parse_error;
        return std::get<WorkerTerminalError>(std::move(error)).error;
    }
    if (exchange_response.terminal_type != WorkerMessageType::result) {
        return worker_protocol_error("OCR worker returned an unsupported terminal message.");
    }
    return exchange_response;
}

} // namespace

TesseractOcrWorkerClient::TesseractOcrWorkerClient(TesseractOcrWorkerClientOptions options)
    : options_(std::move(options)) {
    if (!options_.executable.empty()) return;
    const auto application = platform::current_executable_path();
    const auto* application_path = std::get_if<std::filesystem::path>(&application);
    if (application_path == nullptr) return;
#if defined(_WIN32)
    constexpr auto worker_name = "nudglet-worker-ocr.exe";
#else
    constexpr auto worker_name = "nudglet-worker-ocr";
#endif
    options_.executable = application_path->parent_path() / worker_name;
}

OperationResult<TesseractOcrWorkerAvailability>
TesseractOcrWorkerClient::list_installed_languages(const std::filesystem::path& tessdata_directory,
                                                   std::string request_id,
                                                   std::stop_token cancellation) const {
    auto config = validate_configuration(options_);
    if (const auto* error = std::get_if<OperationError>(&config)) return *error;
    if (!valid_explicit_path(tessdata_directory, kTesseractOcrWorkerMaximumTessdataPathBytes)) {
        return invalid("Tessdata location must be a bounded absolute local directory path.");
    }
    Json request{{"protocol_version", kTesseractOcrWorkerProtocolVersion},
                 {"operation", "list_languages"},
                 {"tessdata_directory", path_to_utf8(tessdata_directory)}};
    auto response = terminal_result(options_, request_id, request, cancellation);
    if (const auto* error = std::get_if<OperationError>(&response)) return *error;
    const auto& result = std::get<WorkerExchangeResponse>(response);
    return decode_tesseract_ocr_worker_availability(result.terminal_payload_json);
}

OperationResult<diagnostics::SearchablePdfOcrPage>
TesseractOcrWorkerClient::recognize_rgb24_page(
    const std::filesystem::path& rgb24_artifact, std::uint32_t width_pixels,
    std::uint32_t height_pixels, std::size_t row_stride_bytes, std::uint32_t source_dpi,
    const std::filesystem::path& tessdata_directory,
    const diagnostics::SearchablePdfPageGeometry& page_geometry,
    const std::vector<std::string>& selected_languages, std::string request_id,
    const TesseractOcrProgressCallback& progress, std::stop_token cancellation) const {
    auto config = validate_configuration(options_);
    if (const auto* error = std::get_if<OperationError>(&config)) return *error;
    if (source_dpi < kMinimumOcrDpi || source_dpi > kMaximumOcrDpi || !valid_geometry(page_geometry) ||
        !valid_explicit_path(tessdata_directory, kTesseractOcrWorkerMaximumTessdataPathBytes)) {
        return invalid("OCR page geometry, resolution, or tessdata path is outside supported bounds.");
    }
    if (selected_languages.empty() || selected_languages.size() > kTesseractOcrWorkerMaximumLanguages) {
        return invalid("Select at least one and no more than the supported number of local OCR languages.");
    }
    std::set<std::string> unique_languages;
    for (const auto& language : selected_languages) {
        if (!valid_language(language) || !unique_languages.insert(language).second) {
            return invalid("Selected OCR languages must be unique, bounded Tesseract language identifiers.");
        }
    }
    auto image_check = validate_rgb24_artifact(rgb24_artifact, width_pixels, height_pixels,
                                               row_stride_bytes, options_);
    if (const auto* error = std::get_if<OperationError>(&image_check)) return *error;

    Json request{{"protocol_version", kTesseractOcrWorkerProtocolVersion},
                 {"operation", "recognize_rgb24"},
                 {"input_path", path_to_utf8(rgb24_artifact)},
                 {"width", width_pixels},
                 {"height", height_pixels},
                 {"stride", row_stride_bytes},
                 {"dpi", source_dpi},
                 {"tessdata_directory", path_to_utf8(tessdata_directory)},
                 {"languages", selected_languages}};
    auto response = terminal_result(options_, request_id, request, cancellation, progress);
    if (const auto* error = std::get_if<OperationError>(&response)) return *error;
    const auto& worker_response = std::get<WorkerExchangeResponse>(response);
    auto decoded = decode_tesseract_ocr_worker_result(worker_response.terminal_payload_json,
                                                       width_pixels, height_pixels, selected_languages);
    if (const auto* error = std::get_if<OperationError>(&decoded)) return *error;
    const auto& raw = std::get<TesseractOcrWorkerResult>(decoded);

    diagnostics::SearchablePdfOcrPage page;
    page.state = raw.no_text ? diagnostics::SearchablePdfOcrPageState::no_text
                             : diagnostics::SearchablePdfOcrPageState::complete;
    page.blocks.reserve(raw.blocks.size());
    const auto x_scale = page_geometry.display_width_points / width_pixels;
    const auto y_scale = page_geometry.display_height_points / height_pixels;
    for (const auto& raw_block : raw.blocks) {
        diagnostics::SearchablePdfOcrBlock block;
        block.block_id = "ocr-" + std::to_string(static_cast<std::uint64_t>(raw_block.reading_order) + 1U);
        block.text = raw_block.text;
        block.x_points = static_cast<double>(raw_block.left_pixels) * x_scale;
        block.y_points = static_cast<double>(raw_block.top_pixels) * y_scale;
        block.width_points = static_cast<double>(raw_block.right_pixels - raw_block.left_pixels) * x_scale;
        block.height_points = static_cast<double>(raw_block.bottom_pixels - raw_block.top_pixels) * y_scale;
        block.reading_order = raw_block.reading_order;
        block.confidence = raw_block.confidence;
        block.language_tag = raw_block.language_tag;
        page.blocks.push_back(std::move(block));
    }
    return page;
}

} // namespace nudglet::workers
