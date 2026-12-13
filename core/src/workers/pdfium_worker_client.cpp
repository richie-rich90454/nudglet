// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/pdfium_worker_client.h"

#include "nudglet/platform/worker_process.h"
#include "nudglet/workers/worker_exchange.h"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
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

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] bool valid_explicit_path(const std::filesystem::path& path) {
    if (path.empty() || !path.is_absolute() || path != path.lexically_normal()) return false;
    const auto utf8 = path_to_utf8(path);
    return utf8.size() <= 32'768U && utf8.find('\0') == std::string::npos;
}

[[nodiscard]] OperationResult<std::uint64_t> read_unsigned(const Json& object, std::string_view name) {
    const auto key = std::string(name);
    if (!object.is_object() || !object.contains(key)) return invalid("PDF worker response is incomplete.");
    const auto& value = object.at(key);
    if (value.is_number_unsigned()) return value.get<std::uint64_t>();
    if (value.is_number_integer()) {
        const auto signed_value = value.get<std::int64_t>();
        if (signed_value >= 0) return static_cast<std::uint64_t>(signed_value);
    }
    return invalid("PDF worker returned an invalid numeric field.");
}

[[nodiscard]] OperationResult<double> read_finite_number(const Json& object, std::string_view name) {
    const auto key = std::string(name);
    if (!object.is_object() || !object.contains(key) || !object.at(key).is_number()) {
        return invalid("PDF worker returned an invalid page dimension.");
    }
    const auto value = object.at(key).get<double>();
    if (!std::isfinite(value) || value <= 0.0) return invalid("PDF worker returned an invalid page dimension.");
    return value;
}

[[nodiscard]] OperationResult<double> read_bounded_coordinate(const Json& object,
                                                               std::string_view name,
                                                               bool must_be_positive) {
    const auto key = std::string(name);
    if (!object.is_object() || !object.contains(key) || !object.at(key).is_number())
        return invalid("PDF worker returned an invalid positioned-text coordinate.");
    const auto value = object.at(key).get<double>();
    if (!std::isfinite(value) || value < 0.0 || (must_be_positive && value == 0.0) ||
        value > 14'400.0) {
        return invalid("PDF worker returned an out-of-range positioned-text coordinate.");
    }
    return value;
}

[[nodiscard]] OperationResult<Json> parse_json_object(std::string_view json) {
    try {
        auto parsed = Json::parse(json.begin(), json.end(), nullptr, true, false);
        if (!parsed.is_object()) return invalid("PDF worker returned an invalid response.");
        return parsed;
    } catch (const Json::exception&) {
        return invalid("PDF worker returned an invalid response.");
    }
}

[[nodiscard]] OperationError map_worker_error(std::string_view code) {
    if (code == "invalid_input") return {OperationErrorCode::invalid_input, "PDFium rejected the bounded local input."};
    if (code == "not_found") return {OperationErrorCode::not_found, "The selected local PDF could not be opened."};
    if (code == "permission_denied") return {OperationErrorCode::permission_denied, "The selected local PDF or output location is not accessible."};
    if (code == "unsupported") return {OperationErrorCode::unsupported, "This PDF operation is unsupported for the selected document."};
    if (code == "cancelled") return {OperationErrorCode::cancelled, "The PDF operation was cancelled."};
    if (code == "internal_error") return {OperationErrorCode::internal_error, "The isolated PDFium worker could not complete the operation."};
    return {OperationErrorCode::io_error, "The isolated PDFium worker could not complete the operation."};
}

struct WorkerCall {
    Json result;
    std::size_t input_bytes{};
};

[[nodiscard]] OperationResult<WorkerCall> call_worker(const PdfiumWorkerClientOptions& options,
                                                       const std::filesystem::path& input_pdf,
                                                       std::string_view operation, std::string request_id,
                                                       std::uint32_t page_index, std::uint32_t dpi,
                                                       const std::filesystem::path* output_artifact,
                                                       std::stop_token cancellation) {
    if (options.executable.empty()) {
        return OperationError{OperationErrorCode::unsupported,
                              "The source-built PDFium worker is not installed beside the application."};
    }
    if (!options.executable.is_absolute()) {
        return invalid("The PDFium worker executable path must be absolute.");
    }
    if (options.timeout <= std::chrono::milliseconds::zero() ||
        options.timeout > platform::kProcessDeadlineHardMaximum) {
        return invalid("PDFium worker timeout must be within the platform process deadline limit.");
    }
    if (options.maximum_input_bytes == 0U || options.maximum_input_bytes > kPdfiumWorkerMaximumInputBytes ||
        options.maximum_pages == 0U || options.maximum_pages > kPdfiumWorkerMaximumPages ||
        options.maximum_text_bytes == 0U || options.maximum_text_bytes > kPdfiumWorkerMaximumTextBytes ||
        options.maximum_render_dimension == 0U ||
        options.maximum_render_dimension > kPdfiumWorkerMaximumRenderDimension ||
        options.maximum_render_pixels == 0U || options.maximum_render_pixels > kPdfiumWorkerMaximumRenderPixels) {
        return invalid("PDFium worker limits exceed the supported hard bounds.");
    }
    if (!valid_explicit_path(input_pdf)) {
        return invalid("PDF input must be an absolute, normalized local path.");
    }
    if (request_id.empty() || request_id.size() > kWorkerProtocolMaximumRequestIdBytes) {
        return invalid("PDF worker request identifier is invalid.");
    }
    if (operation != "inspect" && operation != "extract_text" &&
        operation != "extract_text_layout" && operation != "render_rgb24") {
        return invalid("PDF worker operation is unsupported.");
    }
    if (operation == "render_rgb24" &&
        (dpi < kPdfiumWorkerMinimumDpi || dpi > kPdfiumWorkerMaximumDpi || output_artifact == nullptr)) {
        return invalid("PDF rendering requires a bounded DPI and an explicit output artifact path.");
    }
    if (output_artifact != nullptr && !valid_explicit_path(*output_artifact)) {
        return invalid("PDF output artifact must be an absolute, normalized local path.");
    }

    Json request;
    std::string payload;
    try {
        request = Json{{"operation", std::string(operation)},
                       {"input_path", path_to_utf8(input_pdf)},
                       {"maximum_input_bytes", options.maximum_input_bytes},
                       {"maximum_pages", options.maximum_pages},
                       {"maximum_text_bytes", options.maximum_text_bytes},
                       {"maximum_render_dimension", options.maximum_render_dimension},
                       {"maximum_render_pixels", options.maximum_render_pixels}};
        if (operation != "inspect") request["page_index"] = page_index;
        if (operation == "render_rgb24") {
            request["dpi"] = dpi;
            request["output_path"] = path_to_utf8(*output_artifact);
        }
        payload = request.dump(-1, ' ', false, Json::error_handler_t::strict);
    } catch (const Json::exception&) {
        return invalid("PDF input or output path cannot be represented as UTF-8.");
    }

    const std::vector<std::string> arguments{"--protocol-stdio-v1"};
    platform::ProcessRunOptions process_options;
    process_options.maximum_stdout_bytes = kWorkerExchangeMaximumResponseBytes;
    process_options.timeout = options.timeout;
    // Drain PDFium diagnostics without forwarding document-derived data into application logs.
    process_options.capture_standard_error = true;
    process_options.maximum_stderr_bytes = 1U;
    const auto exchange = platform::run_worker_request(options.executable, arguments, request_id, payload,
                                                       process_options, cancellation);
    if (const auto* error = std::get_if<OperationError>(&exchange)) return *error;

    const auto& response = std::get<WorkerExchangeResponse>(exchange);
    if (response.terminal_type == WorkerMessageType::error) {
        const auto error_json = parse_json_object(response.terminal_payload_json);
        if (const auto* parse_error = std::get_if<OperationError>(&error_json)) return *parse_error;
        const auto& error_object = std::get<Json>(error_json);
        if (!error_object.contains("error_code") || !error_object.at("error_code").is_string()) {
            return invalid("PDF worker returned an invalid error response.");
        }
        return map_worker_error(error_object.at("error_code").get_ref<const std::string&>());
    }
    if (response.terminal_type != WorkerMessageType::result) {
        return OperationError{OperationErrorCode::io_error, "PDF worker returned no usable result."};
    }
    const auto result_json = parse_json_object(response.terminal_payload_json);
    if (const auto* error = std::get_if<OperationError>(&result_json)) return *error;
    const auto& result = std::get<Json>(result_json);
    if (!result.contains("operation") || !result.at("operation").is_string() ||
        result.at("operation").get_ref<const std::string&>() != operation) {
        return invalid("PDF worker response did not match the requested operation.");
    }
    const auto input_bytes = read_unsigned(result, "input_bytes");
    if (const auto* error = std::get_if<OperationError>(&input_bytes)) return *error;
    if (std::get<std::uint64_t>(input_bytes) > options.maximum_input_bytes ||
        std::get<std::uint64_t>(input_bytes) > std::numeric_limits<std::size_t>::max()) {
        return invalid("PDF worker exceeded the configured local input bound.");
    }
    return WorkerCall{result, static_cast<std::size_t>(std::get<std::uint64_t>(input_bytes))};
}

[[nodiscard]] OperationResult<std::uint32_t> response_page_count(const Json& response,
                                                                  std::uint32_t maximum_pages) {
    const auto value = read_unsigned(response, "page_count");
    if (const auto* error = std::get_if<OperationError>(&value)) return *error;
    const auto count = std::get<std::uint64_t>(value);
    if (count == 0U || count > maximum_pages || count > std::numeric_limits<std::uint32_t>::max()) {
        return invalid("PDF worker returned a page count outside the configured bound.");
    }
    return static_cast<std::uint32_t>(count);
}

} // namespace

PdfiumWorkerClient::PdfiumWorkerClient(PdfiumWorkerClientOptions options) : options_(std::move(options)) {
    if (!options_.executable.empty()) return;
    const auto application = platform::current_executable_path();
    const auto* application_path = std::get_if<std::filesystem::path>(&application);
    if (application_path == nullptr) return;
#if defined(_WIN32)
    constexpr auto worker_name = "nudglet-worker-pdf.exe";
#else
    constexpr auto worker_name = "nudglet-worker-pdf";
#endif
    options_.executable = application_path->parent_path() / worker_name;
}

OperationResult<PdfiumDocumentInfo>
PdfiumWorkerClient::inspect_document(const std::filesystem::path& input_pdf, std::string request_id,
                                     std::stop_token cancellation) const {
    const auto call = call_worker(options_, input_pdf, "inspect", std::move(request_id), 0U, 0U, nullptr,
                                  cancellation);
    if (const auto* error = std::get_if<OperationError>(&call)) return *error;
    const auto& worker_call = std::get<WorkerCall>(call);
    const auto count = response_page_count(worker_call.result, options_.maximum_pages);
    if (const auto* error = std::get_if<OperationError>(&count)) return *error;
    const auto page_count = std::get<std::uint32_t>(count);
    if (!worker_call.result.contains("pages") || !worker_call.result.at("pages").is_array() ||
        worker_call.result.at("pages").size() != page_count) {
        return invalid("PDF worker returned incomplete page geometry.");
    }

    PdfiumDocumentInfo info;
    info.page_count = page_count;
    info.input_bytes = worker_call.input_bytes;
    info.pages.reserve(page_count);
    for (std::uint32_t index = 0U; index < page_count; ++index) {
        const auto& page = worker_call.result.at("pages").at(index);
        const auto page_index_value = read_unsigned(page, "page_index");
        if (const auto* error = std::get_if<OperationError>(&page_index_value)) return *error;
        const auto width = read_finite_number(page, "width_points");
        if (const auto* error = std::get_if<OperationError>(&width)) return *error;
        const auto height = read_finite_number(page, "height_points");
        if (const auto* error = std::get_if<OperationError>(&height)) return *error;
        if (std::get<std::uint64_t>(page_index_value) != index) {
            return invalid("PDF worker returned page geometry in an unexpected order.");
        }
        info.pages.push_back({index, std::get<double>(width), std::get<double>(height)});
    }
    return info;
}

OperationResult<PdfiumPageText>
PdfiumWorkerClient::extract_page_text(const std::filesystem::path& input_pdf, std::uint32_t page_index,
                                      std::string request_id, std::stop_token cancellation) const {
    const auto call = call_worker(options_, input_pdf, "extract_text", std::move(request_id), page_index, 0U,
                                  nullptr, cancellation);
    if (const auto* error = std::get_if<OperationError>(&call)) return *error;
    const auto& worker_call = std::get<WorkerCall>(call);
    const auto count = response_page_count(worker_call.result, options_.maximum_pages);
    if (const auto* error = std::get_if<OperationError>(&count)) return *error;
    const auto page_count = std::get<std::uint32_t>(count);
    if (page_index >= page_count) return invalid("PDF worker returned text for an unexpected page.");

    const auto response_page_index = read_unsigned(worker_call.result, "page_index");
    if (const auto* error = std::get_if<OperationError>(&response_page_index)) return *error;
    const auto character_count = read_unsigned(worker_call.result, "page_character_count");
    if (const auto* error = std::get_if<OperationError>(&character_count)) return *error;
    if (std::get<std::uint64_t>(response_page_index) != page_index ||
        !worker_call.result.contains("text_truncated") || !worker_call.result.at("text_truncated").is_boolean() ||
        !worker_call.result.contains("text_utf8") || !worker_call.result.at("text_utf8").is_string()) {
        return invalid("PDF worker returned an invalid text extraction result.");
    }
    auto text = worker_call.result.at("text_utf8").get<std::string>();
    if (text.size() > options_.maximum_text_bytes) return invalid("PDF worker exceeded the configured text bound.");
    const auto character_count_value = std::get<std::uint64_t>(character_count);
    return PdfiumPageText{page_index, page_count,
                          character_count_value <= std::numeric_limits<std::size_t>::max()
                              ? static_cast<std::size_t>(character_count_value)
                              : options_.maximum_text_bytes + 1U,
                          std::move(text), worker_call.result.at("text_truncated").get<bool>(),
                          worker_call.input_bytes};
}

OperationResult<PdfiumPageTextLayout> PdfiumWorkerClient::extract_page_text_layout(
    const std::filesystem::path& input_pdf, std::uint32_t page_index,
    std::string request_id, std::stop_token cancellation) const {
    const auto call = call_worker(options_, input_pdf, "extract_text_layout", std::move(request_id),
                                  page_index, 0U, nullptr, cancellation);
    if (const auto* error = std::get_if<OperationError>(&call)) return *error;
    const auto& worker_call = std::get<WorkerCall>(call);
    const auto count = response_page_count(worker_call.result, options_.maximum_pages);
    if (const auto* error = std::get_if<OperationError>(&count)) return *error;
    const auto page_count = std::get<std::uint32_t>(count);
    const auto response_page_index = read_unsigned(worker_call.result, "page_index");
    const auto page_width = read_finite_number(worker_call.result, "page_width_points");
    const auto page_height = read_finite_number(worker_call.result, "page_height_points");
    if (const auto* error = std::get_if<OperationError>(&response_page_index)) return *error;
    if (const auto* error = std::get_if<OperationError>(&page_width)) return *error;
    if (const auto* error = std::get_if<OperationError>(&page_height)) return *error;
    if (std::get<std::uint64_t>(response_page_index) != page_index || page_index >= page_count ||
        std::get<double>(page_width) > 14'400.0 || std::get<double>(page_height) > 14'400.0 ||
        !worker_call.result.contains("layout_truncated") ||
        !worker_call.result.at("layout_truncated").is_boolean() ||
        !worker_call.result.contains("spans") || !worker_call.result.at("spans").is_array() ||
        worker_call.result.at("spans").size() > kPdfiumWorkerMaximumLayoutSpans) {
        return invalid("PDF worker returned an invalid positioned-text response.");
    }

    PdfiumPageTextLayout layout;
    layout.page_index = page_index;
    layout.page_count = page_count;
    layout.input_bytes = worker_call.input_bytes;
    layout.page_width_points = std::get<double>(page_width);
    layout.page_height_points = std::get<double>(page_height);
    layout.truncated = worker_call.result.at("layout_truncated").get<bool>();
    layout.spans.reserve(worker_call.result.at("spans").size());
    std::size_t total_text_bytes = 0U;
    std::uint32_t previous_line = 0U;
    double previous_x = 0.0;
    bool have_previous_span = false;
    for (const auto& raw : worker_call.result.at("spans")) {
        if (!raw.is_object() || raw.size() != 6U ||
            !raw.contains("text_utf8") || !raw.at("text_utf8").is_string())
            return invalid("PDF worker returned an invalid positioned-text span.");
        auto text = raw.at("text_utf8").get<std::string>();
        const auto x = read_bounded_coordinate(raw, "x_points", false);
        const auto y = read_bounded_coordinate(raw, "y_points", false);
        const auto width = read_bounded_coordinate(raw, "width_points", true);
        const auto height = read_bounded_coordinate(raw, "height_points", true);
        const auto line = read_unsigned(raw, "line_index");
        for (const auto* value : {&x, &y, &width, &height})
            if (const auto* error = std::get_if<OperationError>(value)) return *error;
        if (const auto* error = std::get_if<OperationError>(&line)) return *error;
        const auto x_value = std::get<double>(x);
        const auto y_value = std::get<double>(y);
        const auto width_value = std::get<double>(width);
        const auto height_value = std::get<double>(height);
        const auto line_value = std::get<std::uint64_t>(line);
        if (text.empty() || text.size() > 4'096U ||
            text.size() > options_.maximum_text_bytes - std::min(total_text_bytes, options_.maximum_text_bytes) ||
            x_value > layout.page_width_points || y_value > layout.page_height_points ||
            width_value > layout.page_width_points - x_value + 1.0 ||
            height_value > layout.page_height_points - y_value + 1.0 ||
            line_value > std::numeric_limits<std::uint32_t>::max() ||
            line_value >= kPdfiumWorkerMaximumLayoutCharacters ||
            (have_previous_span &&
             (line_value < previous_line || (line_value == previous_line && x_value < previous_x)))) {
            return invalid("PDF worker returned positioned text outside the configured bounds.");
        }
        total_text_bytes += text.size();
        previous_line = static_cast<std::uint32_t>(line_value);
        previous_x = x_value;
        have_previous_span = true;
        layout.spans.push_back({std::move(text), x_value, y_value, width_value, height_value,
                                static_cast<std::uint32_t>(line_value)});
    }
    return layout;
}

OperationResult<PdfiumRenderedPage>
PdfiumWorkerClient::render_page_rgb24(const std::filesystem::path& input_pdf, std::uint32_t page_index,
                                      std::uint32_t dpi, const std::filesystem::path& output_artifact,
                                      std::string request_id, std::stop_token cancellation) const {
    const auto call = call_worker(options_, input_pdf, "render_rgb24", std::move(request_id), page_index, dpi,
                                  &output_artifact, cancellation);
    if (const auto* error = std::get_if<OperationError>(&call)) return *error;
    const auto& worker_call = std::get<WorkerCall>(call);
    const auto count = response_page_count(worker_call.result, options_.maximum_pages);
    if (const auto* error = std::get_if<OperationError>(&count)) return *error;
    const auto page_count = std::get<std::uint32_t>(count);
    if (page_index >= page_count) return invalid("PDF worker returned a render for an unexpected page.");

    const auto response_page_index = read_unsigned(worker_call.result, "page_index");
    const auto width = read_unsigned(worker_call.result, "width_pixels");
    const auto height = read_unsigned(worker_call.result, "height_pixels");
    const auto row_stride = read_unsigned(worker_call.result, "row_stride_bytes");
    const auto byte_count = read_unsigned(worker_call.result, "byte_count");
    const auto response_dpi = read_unsigned(worker_call.result, "dpi");
    for (const auto* value : {&response_page_index, &width, &height, &row_stride, &byte_count, &response_dpi}) {
        if (const auto* error = std::get_if<OperationError>(value)) return *error;
    }
    const auto width_value = std::get<std::uint64_t>(width);
    const auto height_value = std::get<std::uint64_t>(height);
    if (!worker_call.result.contains("pixel_format") || !worker_call.result.at("pixel_format").is_string() ||
        worker_call.result.at("pixel_format").get_ref<const std::string&>() != "rgb24" ||
        std::get<std::uint64_t>(response_page_index) != page_index || std::get<std::uint64_t>(response_dpi) != dpi ||
        width_value == 0U || height_value == 0U || width_value > options_.maximum_render_dimension ||
        height_value > options_.maximum_render_dimension ||
        width_value > options_.maximum_render_pixels / height_value ||
        width_value > std::numeric_limits<std::uint64_t>::max() / 3U ||
        width_value * 3U != std::get<std::uint64_t>(row_stride) ||
        height_value > std::numeric_limits<std::uint64_t>::max() / std::get<std::uint64_t>(row_stride) ||
        height_value * std::get<std::uint64_t>(row_stride) != std::get<std::uint64_t>(byte_count)) {
        return invalid("PDF worker returned render dimensions or byte counts outside the configured bounds.");
    }
    if (std::get<std::uint64_t>(byte_count) > std::numeric_limits<std::size_t>::max()) {
        return invalid("PDF render artifact is too large for this process.");
    }
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(output_artifact, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        return OperationError{OperationErrorCode::io_error, "PDFium did not produce a regular render artifact."};
    }
    const auto actual_bytes = std::filesystem::file_size(output_artifact, filesystem_error);
    if (filesystem_error || actual_bytes != std::get<std::uint64_t>(byte_count)) {
        return OperationError{OperationErrorCode::io_error, "PDFium render artifact size did not match its metadata."};
    }
    return PdfiumRenderedPage{page_index,
                              page_count,
                              static_cast<std::uint32_t>(width_value),
                              static_cast<std::uint32_t>(height_value),
                              dpi,
                              static_cast<std::size_t>(std::get<std::uint64_t>(row_stride)),
                              static_cast<std::size_t>(std::get<std::uint64_t>(byte_count)),
                              output_artifact};
}

} // namespace nudglet::workers
