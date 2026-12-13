// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/scan_batch_deskewer_pdf.h"

#include <catch2/catch_test_macros.hpp>
#include <zlib.h>

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <stop_token>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::ScanBatchDeskewReport;
using nudglet::diagnostics::ScanBatchPdfExportOptions;
using nudglet::diagnostics::ScanPageDeskewResult;
using nudglet::diagnostics::encode_scan_batch_deskewer_pdf;

std::vector<std::uint8_t> pdf_of(const OperationResult<std::vector<std::uint8_t>>& result) {
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(result));
    return std::get<std::vector<std::uint8_t>>(result);
}

OperationError error_of(const OperationResult<std::vector<std::uint8_t>>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::vector<std::uint8_t> decode_image(std::span<const std::uint8_t> pdf, std::size_t image_object,
                                       std::size_t length_object, std::size_t expected_bytes) {
    const std::string_view text(reinterpret_cast<const char*>(pdf.data()), pdf.size());
    const auto image_header = std::to_string(image_object) + " 0 obj\n";
    const auto image_position = text.find(image_header);
    if (image_position == std::string_view::npos) return {};
    const auto stream_marker = text.find("\nstream\n", image_position);
    if (stream_marker == std::string_view::npos) return {};
    const auto stream_start = stream_marker + std::string_view("\nstream\n").size();
    const auto length_header = std::to_string(length_object) + " 0 obj\n";
    const auto length_position = text.find(length_header);
    if (length_position == std::string_view::npos) return {};
    const auto length_start = length_position + length_header.size();
    const auto length_end = text.find("\nendobj\n", length_start);
    if (length_end == std::string_view::npos) return {};
    std::size_t compressed_bytes{};
    const auto parsed = std::from_chars(text.data() + length_start, text.data() + length_end, compressed_bytes);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + length_end ||
        stream_start > pdf.size() || compressed_bytes > pdf.size() - stream_start) return {};
    std::vector<std::uint8_t> decoded(expected_bytes);
    uLongf decoded_size = static_cast<uLongf>(decoded.size());
    if (uncompress(decoded.data(), &decoded_size, pdf.data() + stream_start,
                   static_cast<uLong>(compressed_bytes)) != Z_OK || decoded_size != expected_bytes) return {};
    return decoded;
}

TEST_CASE("Scan deskewer PDF export preserves input order and finalized rotation and crop dimensions") {
    ScanBatchDeskewReport report;
    report.input_page_count = 2U;
    // The suggestion is intentionally different: export must not apply it automatically.
    report.suggested_page_order = {1U, 0U};

    ScanPageDeskewResult first;
    first.input_index = 0U;
    first.output_width = 2U;
    first.output_height = 1U;
    first.applied_clockwise_quarter_turns = 1U;
    first.page_boundary_detected = true;
    first.preview_rgba = {255U, 0U, 0U, 255U, 0U, 255U, 0U, 255U};
    ScanPageDeskewResult second;
    second.input_index = 1U;
    // This preview's dimensions represent an already-applied crop and orientation.
    second.output_width = 1U;
    second.output_height = 2U;
    second.applied_clockwise_quarter_turns = 3U;
    second.preview_rgba = {0U, 0U, 255U, 255U, 255U, 255U, 0U, 255U};
    report.pages = {first, second};

    ScanBatchPdfExportOptions options;
    options.dpi = 72.0;
    const auto encoded = pdf_of(encode_scan_batch_deskewer_pdf(report, options));
    const std::string_view text(reinterpret_cast<const char*>(encoded.data()), encoded.size());
    REQUIRE(text.starts_with("%PDF-1.7"));
    CHECK(text.find("/Count 2 /Kids [3 0 R 7 0 R ") != std::string_view::npos);
    CHECK(text.find("/MediaBox [0 0 2 1]") != std::string_view::npos);
    CHECK(text.find("/MediaBox [0 0 1 2]") != std::string_view::npos);
    CHECK(text.find("/Width 2 /Height 1") != std::string_view::npos);
    CHECK(text.find("/Width 1 /Height 2") != std::string_view::npos);
    CHECK(text.find("/Font") == std::string_view::npos);
    CHECK(text.find("BT\n") == std::string_view::npos);
    CHECK((decode_image(encoded, 4U, 6U, 6U) ==
           std::vector<std::uint8_t>{255U, 0U, 0U, 0U, 255U, 0U}));
    CHECK((decode_image(encoded, 8U, 10U, 6U) ==
           std::vector<std::uint8_t>{0U, 0U, 255U, 255U, 255U, 0U}));
}

TEST_CASE("Scan deskewer PDF export rejects incomplete or reordered reports and invalid resolution") {
    ScanBatchDeskewReport report;
    report.input_page_count = 1U;
    ScanPageDeskewResult page;
    page.input_index = 0U;
    page.output_width = 1U;
    page.output_height = 1U;
    page.preview_rgba = {10U, 20U, 30U, 255U};
    report.pages = {page};

    auto reordered = report;
    reordered.pages.front().input_index = 1U;
    CHECK(error_of(encode_scan_batch_deskewer_pdf(reordered)).code == OperationErrorCode::invalid_input);

    auto incomplete = report;
    incomplete.pages.front().preview_rgba.pop_back();
    CHECK(error_of(encode_scan_batch_deskewer_pdf(incomplete)).code == OperationErrorCode::invalid_input);

    ScanBatchPdfExportOptions invalid_dpi;
    invalid_dpi.dpi = 0.0;
    CHECK(error_of(encode_scan_batch_deskewer_pdf(report, invalid_dpi)).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Scan deskewer PDF export propagates cancellation") {
    ScanBatchDeskewReport report;
    report.input_page_count = 1U;
    ScanPageDeskewResult page;
    page.input_index = 0U;
    page.output_width = 1U;
    page.output_height = 1U;
    page.preview_rgba = {10U, 20U, 30U, 255U};
    report.pages = {page};

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto result = encode_scan_batch_deskewer_pdf(report, {}, cancellation.get_token());
    CHECK(error_of(result).code == OperationErrorCode::cancelled);
}

} // namespace
