// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/screen_to_table_extractor.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::ScreenTableAxisMethod;
using nudglet::diagnostics::ScreenTableExportFormat;
using nudglet::diagnostics::ScreenTableExportOptions;
using nudglet::diagnostics::ScreenTableExtractionOptions;
using nudglet::diagnostics::ScreenTableFindingKind;
using nudglet::diagnostics::ScreenTableImageView;
using nudglet::diagnostics::ScreenTableInput;
using nudglet::diagnostics::ScreenTableRect;
using nudglet::diagnostics::ScreenTableReport;
using nudglet::diagnostics::edit_screen_table_cell;
using nudglet::diagnostics::export_screen_table;
using nudglet::diagnostics::extract_screen_table;
using nudglet::diagnostics::set_screen_table_header_row;

ScreenTableReport report_of(const OperationResult<ScreenTableReport>& result) {
    REQUIRE(std::holds_alternative<ScreenTableReport>(result));
    return std::get<ScreenTableReport>(result);
}

OperationError error_of(const OperationResult<ScreenTableReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::string string_of(const OperationResult<std::string>& result) {
    REQUIRE(std::holds_alternative<std::string>(result));
    return std::get<std::string>(result);
}

std::vector<std::uint8_t> white_image(std::uint32_t width, std::uint32_t height) {
    return std::vector<std::uint8_t>(static_cast<std::size_t>(width) * height * 3U, 255U);
}

void black_pixel(std::vector<std::uint8_t>& pixels, std::uint32_t width, std::uint32_t x,
                 std::uint32_t y) {
    const auto offset = (static_cast<std::size_t>(y) * width + x) * 3U;
    pixels[offset] = 0U;
    pixels[offset + 1U] = 0U;
    pixels[offset + 2U] = 0U;
}

void horizontal_line(std::vector<std::uint8_t>& pixels, std::uint32_t width, std::uint32_t y,
                     std::uint32_t left, std::uint32_t right) {
    for (std::uint32_t x = left; x < right; ++x) black_pixel(pixels, width, x, y);
}

void vertical_line(std::vector<std::uint8_t>& pixels, std::uint32_t width, std::uint32_t x,
                   std::uint32_t top, std::uint32_t bottom) {
    for (std::uint32_t y = top; y < bottom; ++y) black_pixel(pixels, width, x, y);
}

ScreenTableInput input_for(const std::vector<std::uint8_t>& pixels, std::uint32_t width,
                           std::uint32_t height, ScreenTableRect selected_region) {
    return ScreenTableInput{
        ScreenTableImageView{pixels, width, height, static_cast<std::size_t>(width) * 3U},
        selected_region};
}

TEST_CASE("Screen-to-table detects ruled cells, invokes injected OCR, and exports editable values") {
    constexpr std::uint32_t image_width = 100U;
    constexpr std::uint32_t image_height = 70U;
    auto pixels = white_image(image_width, image_height);
    constexpr ScreenTableRect crop{10U, 10U, 80U, 40U};
    for (const auto x : {10U, 50U, 90U}) vertical_line(pixels, image_width, x, 10U, 50U);
    for (const auto y : {10U, 30U, 50U}) horizontal_line(pixels, image_width, y, 10U, 90U);

    ScreenTableExtractionOptions options;
    std::size_t callback_count = 0U;
    options.ocr = [&callback_count, expected_width = image_width](
                       const ScreenTableImageView& image, ScreenTableRect region,
                       std::size_t maximum_bytes, std::stop_token) -> OperationResult<std::string> {
        ++callback_count;
        REQUIRE(image.width == expected_width);
        REQUIRE(maximum_bytes > 0U);
        if (region.x == 10U && region.y == 10U) return std::string("Name");
        if (region.x == 50U && region.y == 10U) return std::string("Amount");
        if (region.x == 10U && region.y == 30U) return std::string("Alice");
        if (region.x == 50U && region.y == 30U) return std::string("1,234.50");
        return OperationError{OperationErrorCode::internal_error, "unexpected cell"};
    };

    auto report = report_of(extract_screen_table(input_for(pixels, image_width, image_height, crop), options));
    CHECK(report.row_count == 2U);
    CHECK(report.column_count == 2U);
    CHECK(report.row_boundary_method == ScreenTableAxisMethod::ruled_lines);
    CHECK(report.column_boundary_method == ScreenTableAxisMethod::ruled_lines);
    CHECK(report.ocr_configured);
    CHECK(report.ocr_cells_attempted == 4U);
    CHECK(callback_count == 4U);
    REQUIRE(report.cells.size() == 4U);
    CHECK(report.cells[0U].pixel_region.x == 10U);
    CHECK(report.cells[0U].pixel_region.y == 10U);
    CHECK(report.cells[3U].text == "1,234.50");
    CHECK(report.cells[3U].numeric_value == 1234.5);
    CHECK(report.cells[3U].value_kind == nudglet::diagnostics::ScreenTableCellValueKind::decimal);
    REQUIRE(report.header_row_candidate.has_value());
    CHECK(*report.header_row_candidate == 1U);
    CHECK(report.cells[0U].header);
    CHECK(report.cells[1U].header);

    CHECK(string_of(export_screen_table(report, ScreenTableExportFormat::csv)) ==
          "Name,Amount\r\nAlice,\"1,234.50\"\r\n");
    CHECK(string_of(export_screen_table(report, ScreenTableExportFormat::tsv)) ==
          "Name\tAmount\r\nAlice\t1,234.50\r\n");
    const auto json = string_of(export_screen_table(report, ScreenTableExportFormat::json));
    CHECK(json.find("\"value\":1234.5") != std::string::npos);
    CHECK(json.find("\"pixel_region\":{\"x\":50,\"y\":30") != std::string::npos);

    REQUIRE(std::holds_alternative<bool>(edit_screen_table_cell(report, 2U, 2U, "1250.75")));
    CHECK(report.cells[3U].edited);
    CHECK(report.cells[3U].numeric_value == 1250.75);
    CHECK(string_of(export_screen_table(report, ScreenTableExportFormat::csv)) ==
          "Name,Amount\r\nAlice,1250.75\r\n");

    REQUIRE(std::holds_alternative<bool>(set_screen_table_header_row(report, 2U)));
    REQUIRE(std::holds_alternative<bool>(edit_screen_table_cell(report, 1U, 1U, "Label")));
    CHECK(report.header_row_candidate == 2U);
    CHECK_FALSE(report.cells[0U].header);
    CHECK(report.cells[2U].header);
}

TEST_CASE("Screen-to-table falls back to blank bands when text blocks have no ruling lines") {
    constexpr std::uint32_t width = 80U;
    constexpr std::uint32_t height = 48U;
    auto pixels = white_image(width, height);
    for (std::uint32_t y = 5U; y < 10U; ++y) {
        for (std::uint32_t x = 5U; x < 21U; ++x) black_pixel(pixels, width, x, y);
        for (std::uint32_t x = 55U; x < 71U; ++x) black_pixel(pixels, width, x, y);
    }
    for (std::uint32_t y = 27U; y < 32U; ++y) {
        for (std::uint32_t x = 5U; x < 21U; ++x) black_pixel(pixels, width, x, y);
        for (std::uint32_t x = 55U; x < 71U; ++x) black_pixel(pixels, width, x, y);
    }

    auto report = report_of(extract_screen_table(
        input_for(pixels, width, height, ScreenTableRect{0U, 0U, width, height})));
    CHECK(report.row_count == 2U);
    CHECK(report.column_count == 2U);
    CHECK(report.row_boundary_method == ScreenTableAxisMethod::whitespace_bands);
    CHECK(report.column_boundary_method == ScreenTableAxisMethod::whitespace_bands);
    CHECK(report.cells[0U].text.empty());
    CHECK_FALSE(report.ocr_configured);
}

TEST_CASE("Screen-to-table reports missing grid segments as review-only merged-cell candidates") {
    constexpr std::uint32_t width = 80U;
    constexpr std::uint32_t height = 40U;
    auto pixels = white_image(width, height);
    vertical_line(pixels, width, 0U, 0U, height);
    vertical_line(pixels, width, 40U, 20U, height);
    vertical_line(pixels, width, 79U, 0U, height);
    horizontal_line(pixels, width, 0U, 0U, width);
    horizontal_line(pixels, width, 20U, 0U, width);
    horizontal_line(pixels, width, 39U, 0U, width);

    const auto report = report_of(extract_screen_table(
        input_for(pixels, width, height, ScreenTableRect{0U, 0U, width, height})));
    CHECK(report.row_count == 2U);
    CHECK(report.column_count == 2U);
    REQUIRE(report.merged_cell_candidates.size() == 1U);
    CHECK(report.merged_cell_candidates[0U].first_row == 1U);
    CHECK(report.merged_cell_candidates[0U].last_row == 1U);
    CHECK(report.merged_cell_candidates[0U].first_column == 1U);
    CHECK(report.merged_cell_candidates[0U].last_column == 2U);
    CHECK(report.cells[0U].merged_cell_candidate);
    CHECK(report.cells[1U].merged_cell_candidate);
    REQUIRE(report.findings.size() == 1U);
    CHECK(report.findings[0U].kind == ScreenTableFindingKind::merged_cell_candidate);
}

TEST_CASE("Screen-to-table keeps callback failures private and enforces text and export bounds") {
    constexpr std::uint32_t width = 32U;
    constexpr std::uint32_t height = 20U;
    const auto pixels = white_image(width, height);
    ScreenTableExtractionOptions options;
    options.ocr = [](const ScreenTableImageView&, ScreenTableRect, std::size_t,
                     std::stop_token) -> OperationResult<std::string> {
        return OperationError{OperationErrorCode::io_error, "private OCR payload"};
    };
    auto report = report_of(extract_screen_table(
        input_for(pixels, width, height, ScreenTableRect{0U, 0U, width, height}), options));
    CHECK(report.ocr_cells_attempted == 1U);
    CHECK(report.ocr_cells_failed == 1U);
    const auto ocr_failure = std::find_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == ScreenTableFindingKind::ocr_failed;
    });
    REQUIRE(ocr_failure != report.findings.end());
    for (const auto& finding : report.findings)
        CHECK(finding.explanation.find("private OCR payload") == std::string::npos);

    ScreenTableExportOptions tiny_export;
    tiny_export.maximum_output_bytes = 1U;
    const auto export_result = export_screen_table(report, ScreenTableExportFormat::csv, tiny_export);
    REQUIRE(std::holds_alternative<OperationError>(export_result));
    CHECK(std::get<OperationError>(export_result).code == OperationErrorCode::invalid_input);

    ScreenTableExtractionOptions limited_ocr;
    limited_ocr.maximum_cell_text_bytes = 4U;
    limited_ocr.ocr = [](const ScreenTableImageView&, ScreenTableRect, std::size_t,
                         std::stop_token) -> OperationResult<std::string> {
        return std::string("12345");
    };
    const auto limited = report_of(extract_screen_table(
        input_for(pixels, width, height, ScreenTableRect{0U, 0U, width, height}), limited_ocr));
    CHECK(limited.ocr_output_limited);
    CHECK(limited.ocr_cells_failed == 1U);
    CHECK(limited.cells[0U].text.empty());
}

TEST_CASE("Screen-to-table rejects invalid buffers and crop coordinates and honors cancellation") {
    constexpr std::uint32_t width = 24U;
    constexpr std::uint32_t height = 18U;
    const auto pixels = white_image(width, height);
    const auto valid = input_for(pixels, width, height, ScreenTableRect{0U, 0U, width, height});

    const auto outside_crop = input_for(pixels, width, height, ScreenTableRect{20U, 0U, 8U, 18U});
    CHECK(error_of(extract_screen_table(outside_crop)).code == OperationErrorCode::invalid_input);

    auto short_stride = valid;
    short_stride.image.row_stride = static_cast<std::size_t>(width) * 3U - 1U;
    CHECK(error_of(extract_screen_table(short_stride)).code == OperationErrorCode::invalid_input);

    std::stop_source stop;
    stop.request_stop();
    CHECK(error_of(extract_screen_table(valid, {}, stop.get_token())).code == OperationErrorCode::cancelled);

    ScreenTableExportOptions export_options;
    const auto cancelled_export = export_screen_table(
        report_of(extract_screen_table(valid)), ScreenTableExportFormat::json, export_options, stop.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled_export));
    CHECK(std::get<OperationError>(cancelled_export).code == OperationErrorCode::cancelled);
}

} // namespace
