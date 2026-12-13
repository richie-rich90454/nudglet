// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/podofo_searchable_pdf_worker_client.h"

#include "nudglet/platform/worker_process.h"
#include "nudglet/workers/worker_exchange.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <limits>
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
inline constexpr std::string_view kRequiredPodofoRelease{"1.1.3"};
inline constexpr std::size_t kMaximumWorkerResponseBytes = 8U << 20U;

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

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    std::u8string encoded;
    encoded.reserve(value.size());
    for (const auto character : value) {
        encoded.push_back(static_cast<char8_t>(static_cast<unsigned char>(character)));
    }
    return std::filesystem::path(encoded);
}

[[nodiscard]] bool valid_explicit_path(const std::filesystem::path& path) {
    if (path.empty() || !path.is_absolute() || path != path.lexically_normal()) return false;
    try {
        const auto utf8 = path_to_utf8(path);
        return !utf8.empty() && utf8.size() <= kPodofoSearchablePdfWorkerMaximumPathBytes &&
               utf8.find('\0') == std::string::npos;
    } catch (const std::filesystem::filesystem_error&) {
        return false;
    }
}

[[nodiscard]] bool is_pdf_path(const std::filesystem::path& path) {
    auto extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
        return static_cast<char>(value >= 'A' && value <= 'Z' ? value + ('a' - 'A') : value);
    });
    return extension == ".pdf";
}

[[nodiscard]] bool has_exact_keys(const Json& value, std::initializer_list<std::string_view> keys) {
    if (!value.is_object() || value.size() != keys.size()) return false;
    for (const auto key : keys) {
        if (!value.contains(std::string(key))) return false;
    }
    return true;
}

[[nodiscard]] bool unsigned_value(const Json& object, std::string_view name, std::uint64_t& result) {
    const auto key = std::string(name);
    if (!object.is_object() || !object.contains(key)) return false;
    const auto& value = object.at(key);
    if (value.is_number_unsigned()) {
        result = value.get<std::uint64_t>();
        return true;
    }
    if (!value.is_number_integer()) return false;
    const auto signed_value = value.get<std::int64_t>();
    if (signed_value < 0) return false;
    result = static_cast<std::uint64_t>(signed_value);
    return true;
}

[[nodiscard]] OperationResult<Json> parse_object(std::string_view encoded, std::string_view subject) {
    try {
        auto value = Json::parse(encoded.begin(), encoded.end(), nullptr, true, false);
        if (!value.is_object()) return protocol_error(std::string(subject) + " is not a JSON object.");
        return value;
    } catch (const Json::exception&) {
        return protocol_error(std::string(subject) + " is not valid JSON.");
    }
}

[[nodiscard]] OperationError map_worker_error(std::string_view code) {
    if (code == "invalid_input") return invalid("PoDoFo rejected the bounded local request.");
    if (code == "not_found") return {OperationErrorCode::not_found, "A selected local PDF or font file was not found."};
    if (code == "permission_denied") return {OperationErrorCode::permission_denied, "The selected local PDF, font, or output location is inaccessible."};
    if (code == "unsupported") return {OperationErrorCode::unsupported, "The selected PDF, geometry, font, or text is unsupported by the PoDoFo worker."};
    if (code == "cancelled") return {OperationErrorCode::cancelled, "Searchable PDF writing was cancelled."};
    if (code == "internal_error") return {OperationErrorCode::internal_error, "The isolated PoDoFo worker could not complete the operation."};
    return {OperationErrorCode::io_error, "The isolated PoDoFo worker returned an unsupported error."};
}

[[nodiscard]] OperationResult<bool> validate_options(const PodofoSearchablePdfWorkerClientOptions& options) {
    if (!valid_explicit_path(options.executable) || options.timeout <= std::chrono::milliseconds::zero() ||
        options.timeout > std::chrono::minutes{10} || options.maximum_output_bytes == 0U ||
        options.maximum_output_bytes > kPodofoSearchablePdfWorkerMaximumOutputBytes || options.maximum_pages == 0U ||
        options.maximum_pages > kPodofoSearchablePdfWorkerMaximumPages || options.maximum_blocks_per_page == 0U ||
        options.maximum_blocks_per_page > kPodofoSearchablePdfWorkerMaximumBlocksPerPage ||
        options.maximum_total_blocks == 0U || options.maximum_total_blocks > kPodofoSearchablePdfWorkerMaximumBlocks ||
        options.maximum_text_bytes_per_block == 0U ||
        options.maximum_text_bytes_per_block > kPodofoSearchablePdfWorkerMaximumTextBytesPerBlock ||
        options.maximum_total_text_bytes == 0U ||
        options.maximum_total_text_bytes > kPodofoSearchablePdfWorkerMaximumTotalTextBytes) {
        return invalid("PoDoFo worker configuration exceeds a local executable, deadline, or hard size limit.");
    }
    return true;
}

[[nodiscard]] OperationResult<std::size_t> count_blocks(const PodofoSearchablePdfWorkerRequest& request,
                                                        const PodofoSearchablePdfWorkerClientOptions& options) {
    if (request.pages.empty() || request.pages.size() > options.maximum_pages ||
        request.maximum_output_bytes > options.maximum_output_bytes) {
        return invalid("PoDoFo request exceeds its configured page or output limits.");
    }
    std::size_t total = 0U;
    std::size_t total_text_bytes = 0U;
    for (const auto& page : request.pages) {
        if (page.blocks.size() > options.maximum_blocks_per_page ||
            page.blocks.size() > options.maximum_total_blocks - total) {
            return invalid("PoDoFo request exceeds its configured OCR block limits.");
        }
        total += page.blocks.size();
        for (const auto& block : page.blocks) {
            if (block.text.size() > options.maximum_text_bytes_per_block ||
                block.text.size() > options.maximum_total_text_bytes - total_text_bytes) {
                return invalid("PoDoFo request exceeds its configured OCR text block limit.");
            }
            total_text_bytes += block.text.size();
        }
    }
    return total;
}

[[nodiscard]] OperationResult<bool> deliver_progress(
    const WorkerExchangeResponse& response, std::size_t page_count,
    const PodofoSearchablePdfWorkerProgressCallback& callback) {
    std::size_t previous = 0U;
    for (const auto& encoded : response.progress_payloads_json) {
        const auto parsed = parse_object(encoded, "PoDoFo progress message");
        if (const auto* error = std::get_if<OperationError>(&parsed)) return *error;
        const auto& value = std::get<Json>(parsed);
        std::uint64_t completed{};
        std::uint64_t total{};
        if (!has_exact_keys(value, {"phase", "completed_pages", "total_pages"}) ||
            !value.at("phase").is_string() || value.at("phase").get_ref<const std::string&>() != "write_text_layer" ||
            !unsigned_value(value, "completed_pages", completed) ||
            !unsigned_value(value, "total_pages", total) || completed > total || total != page_count ||
            completed <= previous || completed > std::numeric_limits<std::size_t>::max()) {
            return protocol_error("PoDoFo worker progress is outside the configured page bounds.");
        }
        previous = static_cast<std::size_t>(completed);
        if (callback) {
            try {
                callback({previous, page_count});
            } catch (...) {
                return OperationError{OperationErrorCode::internal_error,
                                      "The PDF progress callback could not complete."};
            }
        }
    }
    return true;
}

[[nodiscard]] OperationResult<PodofoSearchablePdfWorkerResult> decode_result(
    std::string_view encoded, const PodofoSearchablePdfWorkerRequest& request,
    const std::filesystem::path& expected_output_path, const PodofoSearchablePdfWorkerClientOptions& options,
    std::size_t expected_blocks) {
    const auto parsed = parse_object(encoded, "PoDoFo result");
    if (const auto* error = std::get_if<OperationError>(&parsed)) return *error;
    const auto& value = std::get<Json>(parsed);
    if (!has_exact_keys(value, {"operation", "protocol_version", "podofo_api_release", "source_bytes",
                                "output_bytes", "page_count", "text_block_count", "no_text_page_count",
                                "output_path", "original_page_content_retained", "text_rendering_mode",
                                "visual_preservation_independently_verified", "limitations"}) ||
        !value.at("operation").is_string() || value.at("operation").get_ref<const std::string&>() != "add_searchable_text" ||
        !value.at("protocol_version").is_number_unsigned() ||
        value.at("protocol_version").get<std::uint64_t>() != kPodofoSearchablePdfWorkerProtocolVersion ||
        !value.at("podofo_api_release").is_string() ||
        value.at("podofo_api_release").get_ref<const std::string&>() != kRequiredPodofoRelease ||
        !value.at("output_path").is_string() ||
        value.at("output_path").get_ref<const std::string&>() != path_to_utf8(expected_output_path) ||
        !value.at("original_page_content_retained").is_boolean() ||
        !value.at("original_page_content_retained").get<bool>() ||
        !value.at("text_rendering_mode").is_string() ||
        value.at("text_rendering_mode").get_ref<const std::string&>() != "invisible" ||
        !value.at("visual_preservation_independently_verified").is_boolean() ||
        value.at("visual_preservation_independently_verified").get<bool>() ||
        !value.at("limitations").is_array() || value.at("limitations").empty() ||
        value.at("limitations").size() > 16U) {
        return protocol_error("PoDoFo worker result did not match the pinned protocol and release.");
    }

    std::uint64_t protocol_version{};
    std::uint64_t source_bytes{};
    std::uint64_t output_bytes{};
    std::uint64_t page_count{};
    std::uint64_t block_count{};
    std::uint64_t no_text_page_count{};
    if (!unsigned_value(value, "protocol_version", protocol_version) ||
        !unsigned_value(value, "source_bytes", source_bytes) ||
        !unsigned_value(value, "output_bytes", output_bytes) ||
        !unsigned_value(value, "page_count", page_count) ||
        !unsigned_value(value, "text_block_count", block_count) ||
        !unsigned_value(value, "no_text_page_count", no_text_page_count) || source_bytes == 0U ||
        source_bytes > kPodofoSearchablePdfWorkerMaximumInputBytes || output_bytes == 0U ||
        output_bytes > request.maximum_output_bytes || output_bytes > options.maximum_output_bytes ||
        page_count != request.pages.size() || block_count != expected_blocks ||
        no_text_page_count > page_count || source_bytes > std::numeric_limits<std::size_t>::max() ||
        output_bytes > std::numeric_limits<std::size_t>::max() || page_count > std::numeric_limits<std::size_t>::max() ||
        block_count > std::numeric_limits<std::size_t>::max() ||
        no_text_page_count > std::numeric_limits<std::size_t>::max()) {
        return protocol_error("PoDoFo worker reported counts outside the configured request bounds.");
    }
    PodofoSearchablePdfWorkerResult result;
    result.podofo_api_release = kRequiredPodofoRelease;
    result.source_bytes = static_cast<std::size_t>(source_bytes);
    result.output_bytes = static_cast<std::size_t>(output_bytes);
    result.page_count = static_cast<std::size_t>(page_count);
    result.text_block_count = static_cast<std::size_t>(block_count);
    result.no_text_page_count = static_cast<std::size_t>(no_text_page_count);
    result.output_path = expected_output_path;
    result.original_page_content_retained = true;
    result.text_is_invisible = true;
    result.visual_preservation_independently_verified = false;
    for (const auto& item : value.at("limitations")) {
        if (!item.is_string()) return protocol_error("PoDoFo worker limitations were malformed.");
        auto limitation = item.get<std::string>();
        if (limitation.empty() || limitation.size() > 512U) {
            return protocol_error("PoDoFo worker limitations exceeded their response bounds.");
        }
        result.limitations.push_back(std::move(limitation));
    }
    return result;
}

} // namespace

PodofoSearchablePdfWorkerClient::PodofoSearchablePdfWorkerClient(
    PodofoSearchablePdfWorkerClientOptions options)
    : options_(std::move(options)) {
    if (!options_.executable.empty()) return;
    const auto application = platform::current_executable_path();
    const auto* application_path = std::get_if<std::filesystem::path>(&application);
    if (application_path == nullptr) return;
#if defined(_WIN32)
    constexpr auto worker_name = "nudglet-worker-podofo.exe";
#else
    constexpr auto worker_name = "nudglet-worker-podofo";
#endif
    options_.executable = application_path->parent_path() / worker_name;
}

OperationResult<PodofoSearchablePdfWorkerResult>
PodofoSearchablePdfWorkerClient::add_invisible_text(
    const PodofoSearchablePdfWorkerRequest& request, std::string request_id,
    const PodofoSearchablePdfWorkerProgressCallback& progress, std::stop_token cancellation) const {
    auto options_valid = validate_options(options_);
    if (const auto* error = std::get_if<OperationError>(&options_valid)) return *error;
    if (options_.executable.empty()) {
        return OperationError{OperationErrorCode::unsupported,
                              "The local PoDoFo PDF writer worker is not installed beside the application."};
    }
    if (request_id.empty() || request_id.size() > kWorkerProtocolMaximumRequestIdBytes) {
        return invalid("PoDoFo worker request identifier is invalid.");
    }
    if (!valid_explicit_path(path_from_utf8(request.input_path_utf8)) ||
        !valid_explicit_path(path_from_utf8(request.output_path_utf8)) ||
        !valid_explicit_path(path_from_utf8(request.font_path_utf8))) {
        return invalid("PoDoFo source, output, and font paths must be absolute, normalized local paths.");
    }
    const auto input_path = path_from_utf8(request.input_path_utf8);
    const auto output_path = path_from_utf8(request.output_path_utf8);
    const auto font_path = path_from_utf8(request.font_path_utf8);
    if (!is_pdf_path(input_path) || !is_pdf_path(output_path) || input_path == output_path ||
        output_path.filename().empty() || font_path == input_path || font_path == output_path) {
        return invalid("PoDoFo source and output must be distinct PDF paths with a separate local font file.");
    }
    if (request.maximum_output_bytes == 0U || request.maximum_output_bytes > options_.maximum_output_bytes) {
        return invalid("PoDoFo output byte limit exceeds the configured worker client bound.");
    }
    const auto blocks = count_blocks(request, options_);
    if (const auto* error = std::get_if<OperationError>(&blocks)) return *error;
    const auto encoded_request = encode_podofo_searchable_pdf_worker_request(request);
    if (const auto* error = std::get_if<OperationError>(&encoded_request)) return *error;

    platform::ProcessRunOptions process_options;
    process_options.maximum_stdout_bytes = kMaximumWorkerResponseBytes;
    process_options.capture_standard_error = false;
    process_options.timeout = options_.timeout;
    const std::vector<std::string> arguments{"--protocol-stdio-v1"};
    const auto exchange = platform::run_worker_request(options_.executable, arguments, request_id,
                                                       std::get<std::string>(encoded_request),
                                                       process_options, cancellation);
    if (const auto* error = std::get_if<OperationError>(&exchange)) return *error;
    const auto& response = std::get<WorkerExchangeResponse>(exchange);
    const auto progress_result = deliver_progress(response, request.pages.size(), progress);
    if (const auto* error = std::get_if<OperationError>(&progress_result)) return *error;
    if (response.terminal_type == WorkerMessageType::cancel) {
        return OperationError{OperationErrorCode::cancelled, "Searchable PDF writing was cancelled."};
    }
    if (response.terminal_type == WorkerMessageType::error) {
        const auto parsed = parse_object(response.terminal_payload_json, "PoDoFo worker error");
        if (const auto* error = std::get_if<OperationError>(&parsed)) return *error;
        const auto& value = std::get<Json>(parsed);
        std::uint64_t protocol_version{};
        if (!has_exact_keys(value, {"protocol_version", "code", "message"}) ||
            !unsigned_value(value, "protocol_version", protocol_version) ||
            protocol_version != kPodofoSearchablePdfWorkerProtocolVersion || !value.at("code").is_string() ||
            !value.at("message").is_string() || value.at("message").get_ref<const std::string&>().empty() ||
            value.at("message").get_ref<const std::string&>().size() > 512U) {
            return protocol_error("PoDoFo worker returned an invalid bounded error response.");
        }
        return map_worker_error(value.at("code").get_ref<const std::string&>());
    }
    if (response.terminal_type != WorkerMessageType::result) {
        return protocol_error("PoDoFo worker returned no usable result.");
    }
    return decode_result(response.terminal_payload_json, request, output_path, options_,
                         std::get<std::size_t>(blocks));
}

} // namespace nudglet::workers
