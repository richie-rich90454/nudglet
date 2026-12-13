// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/table_rescue_raster_adapter.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::desktop::TableRescueRasterAdapterResult;
using nudglet::diagnostics::ScreenTableRect;
using nudglet::diagnostics::TableRescueSourceKind;

TableRescueRasterAdapterResult result_of(
    const OperationResult<TableRescueRasterAdapterResult>& result) {
    REQUIRE(std::holds_alternative<TableRescueRasterAdapterResult>(result));
    return std::get<TableRescueRasterAdapterResult>(result);
}

OperationError error_of(const OperationResult<TableRescueRasterAdapterResult>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::vector<std::uint8_t> white_image(std::uint32_t width, std::uint32_t height) {
    return std::vector<std::uint8_t>(static_cast<std::size_t>(width) * height * 3U, 255U);
}

void black_pixel(std::vector<std::uint8_t>& pixels, std::uint32_t width,
                 std::uint32_t x, std::uint32_t y) {
    const auto offset = (static_cast<std::size_t>(y) * width + x) * 3U;
    pixels[offset] = 0U;
    pixels[offset + 1U] = 0U;
    pixels[offset + 2U] = 0U;
}

void horizontal_line(std::vector<std::uint8_t>& pixels, std::uint32_t width,
                     std::uint32_t y, std::uint32_t left, std::uint32_t right) {
    for (std::uint32_t x = left; x < right; ++x) black_pixel(pixels, width, x, y);
}

void vertical_line(std::vector<std::uint8_t>& pixels, std::uint32_t width,
                   std::uint32_t x, std::uint32_t top, std::uint32_t bottom) {
    for (std::uint32_t y = top; y < bottom; ++y) black_pixel(pixels, width, x, y);
}

TEST_CASE("Table Rescue raster adapter preserves crop geometry and injected OCR text") {
    constexpr std::uint32_t width = 100U;
    constexpr std::uint32_t height = 70U;
    constexpr ScreenTableRect region{10U, 10U, 80U, 40U};
    auto pixels = white_image(width, height);
    for (const auto x : {10U, 50U, 90U}) vertical_line(pixels, width, x, 10U, 50U);
    for (const auto y : {10U, 30U, 50U}) horizontal_line(pixels, width, y, 10U, 90U);

    const nudglet::diagnostics::TableRescueSourceView source{
        "review-image", TableRescueSourceKind::screenshot, {}, pixels, width, height,
        static_cast<std::size_t>(width) * 3U};
    std::size_t callback_count = 0U;
    bool callback_received_original_raster = true;
    bool callback_received_full_image_coordinates = true;
    const nudglet::diagnostics::ScreenTableOcrCallback ocr =
        [&callback_count, &callback_received_original_raster,
         &callback_received_full_image_coordinates, width, height](
            const nudglet::diagnostics::ScreenTableImageView& image, ScreenTableRect cell,
            std::size_t max_bytes, std::stop_token) -> OperationResult<std::string> {
            ++callback_count;
            callback_received_original_raster = callback_received_original_raster &&
                image.width == width && image.height == height && image.rgb24.size() == width * height * 3U;
            callback_received_full_image_coordinates = callback_received_full_image_coordinates &&
                cell.x >= 10U && cell.x < 90U && cell.y >= 10U && cell.y < 50U;
            if (max_bytes == 0U) return OperationError{OperationErrorCode::invalid_input, "bad budget"};
            return std::string("reviewed OCR cell");
        };

    auto result = result_of(nudglet::desktop::adapt_table_rescue_raster(
        source, region, ocr, 1U, 4U));
    REQUIRE(result.candidates.size() == 1U);
    const auto& candidate = result.candidates.front();
    REQUIRE(candidate.rows.size() == 2U);
    REQUIRE(candidate.rows[0U].size() == 2U);
    CHECK(candidate.expected_column_count == 2U);
    CHECK(candidate.source_reference == "review-image");
    CHECK(callback_count == 4U);
    CHECK(callback_received_original_raster);
    CHECK(callback_received_full_image_coordinates);
    CHECK(candidate.rows[0U][0U].display_text == "reviewed OCR cell");
    CHECK_FALSE(candidate.rows[0U][0U].extraction_confidence.has_value());
    REQUIRE(candidate.rows[0U][0U].source_bounds.has_value());
    CHECK(candidate.rows[0U][0U].source_bounds->x == 10.0);
    CHECK(candidate.rows[0U][0U].source_bounds->y == 10.0);
    CHECK(candidate.rows[0U][0U].source_bounds->width == 40.0);
    CHECK(candidate.rows[0U][0U].source_bounds->height == 20.0);

    REQUIRE(candidate.row_boundaries.size() == 3U);
    CHECK(candidate.row_boundaries[0U].position == 10.0);
    CHECK(candidate.row_boundaries[1U].position == 30.0);
    CHECK(candidate.row_boundaries[2U].position == 50.0);
    REQUIRE(candidate.column_boundaries.size() == 3U);
    CHECK(candidate.column_boundaries[0U].position == 10.0);
    CHECK(candidate.column_boundaries[1U].position == 50.0);
    CHECK(candidate.column_boundaries[2U].position == 90.0);
    CHECK(candidate.row_boundaries[0U].confidence == 0.5);
    CHECK_FALSE(candidate.extraction_confidence.has_value());

    const auto notes = result.coverage_notes;
    REQUIRE(notes.size() == 6U);
    CHECK(std::any_of(notes.begin(), notes.end(), [](const std::string& note) {
        return note.find("ruled_lines") != std::string::npos;
    }));
    CHECK(std::any_of(notes.begin(), notes.end(), [](const std::string& note) {
        return note.find("attempted 4 cells, 0 failed") != std::string::npos;
    }));
    CHECK(std::none_of(notes.begin(), notes.end(), [](const std::string& note) {
        return note.find("reviewed OCR cell") != std::string::npos ||
               note.find("review-image") != std::string::npos;
    }));
}

TEST_CASE("Table Rescue raster adapter uses only injected OCR and keeps diagnostics source-free") {
    constexpr std::uint32_t width = 100U;
    constexpr std::uint32_t height = 70U;
    constexpr ScreenTableRect region{10U, 10U, 80U, 40U};
    auto pixels = white_image(width, height);
    for (const auto x : {10U, 50U, 90U}) vertical_line(pixels, width, x, 10U, 50U);
    for (const auto y : {10U, 30U, 50U}) horizontal_line(pixels, width, y, 10U, 90U);
    const nudglet::diagnostics::TableRescueSourceView source{
        "C:\\private\\customer-image.png", TableRescueSourceKind::screenshot, {}, pixels,
        width, height, static_cast<std::size_t>(width) * 3U};

    const auto failing_ocr = [](const nudglet::diagnostics::ScreenTableImageView&,
                                ScreenTableRect, std::size_t, std::stop_token)
        -> OperationResult<std::string> {
        return OperationError{OperationErrorCode::io_error,
                              "C:\\private\\customer-image.png secret recognized words"};
    };
    const auto result = result_of(nudglet::desktop::adapt_table_rescue_raster(
        source, region, failing_ocr, 1U, 4U));
    REQUIRE(result.candidates.size() == 1U);
    CHECK(result.candidates.front().rows[0U][0U].display_text.empty());
    CHECK(std::any_of(result.coverage_notes.begin(), result.coverage_notes.end(), [](const std::string& note) {
        return note.find("4 cells, 4 failed") != std::string::npos;
    }));
    CHECK(std::none_of(result.coverage_notes.begin(), result.coverage_notes.end(), [](const std::string& note) {
        return note.find("customer-image") != std::string::npos ||
               note.find("secret recognized words") != std::string::npos;
    }));

    const auto invalid_region = error_of(nudglet::desktop::adapt_table_rescue_raster(
        source, ScreenTableRect{90U, 60U, 20U, 20U}, {}, 1U, 4U));
    CHECK(invalid_region.code == OperationErrorCode::invalid_input);
    CHECK(invalid_region.message.find("customer-image") == std::string::npos);
    CHECK(invalid_region.message.find("secret recognized words") == std::string::npos);
}

TEST_CASE("Table Rescue raster adapter enforces limits and cancellation") {
    constexpr std::uint32_t width = 100U;
    constexpr std::uint32_t height = 70U;
    constexpr ScreenTableRect region{10U, 10U, 80U, 40U};
    auto pixels = white_image(width, height);
    for (const auto x : {10U, 50U, 90U}) vertical_line(pixels, width, x, 10U, 50U);
    for (const auto y : {10U, 30U, 50U}) horizontal_line(pixels, width, y, 10U, 90U);
    const nudglet::diagnostics::TableRescueSourceView source{
        "review-image", TableRescueSourceKind::image_report, {}, pixels, width, height,
        static_cast<std::size_t>(width) * 3U};
    std::size_t callback_count = 0U;
    const nudglet::diagnostics::ScreenTableOcrCallback ocr =
        [&callback_count](const nudglet::diagnostics::ScreenTableImageView&,
                          ScreenTableRect, std::size_t, std::stop_token) {
            ++callback_count;
            return OperationResult<std::string>{std::string("cell")};
        };

    const auto too_many_cells = error_of(nudglet::desktop::adapt_table_rescue_raster(
        source, region, ocr, 1U, 3U));
    CHECK(too_many_cells.code == OperationErrorCode::invalid_input);
    CHECK(callback_count == 0U);
    const auto no_candidates = error_of(nudglet::desktop::adapt_table_rescue_raster(
        source, region, ocr, 0U, 4U));
    CHECK(no_candidates.code == OperationErrorCode::invalid_input);
    CHECK(callback_count == 0U);

    std::stop_source during_ocr;
    const nudglet::diagnostics::ScreenTableOcrCallback cancelling_ocr =
        [&callback_count, &during_ocr](const nudglet::diagnostics::ScreenTableImageView&,
                                       ScreenTableRect, std::size_t, std::stop_token) {
            ++callback_count;
            during_ocr.request_stop();
            return OperationResult<std::string>{std::string("partial")};
        };
    const auto cancelled_during_ocr = error_of(nudglet::desktop::adapt_table_rescue_raster(
        source, region, cancelling_ocr, 1U, 4U, {}, during_ocr.get_token()));
    CHECK(cancelled_during_ocr.code == OperationErrorCode::cancelled);
    CHECK(callback_count == 1U);

    std::stop_source cancellation;
    cancellation.request_stop();
    callback_count = 0U;
    const auto cancelled = error_of(nudglet::desktop::adapt_table_rescue_raster(
        source, region, ocr, 1U, 4U, {}, cancellation.get_token()));
    CHECK(cancelled.code == OperationErrorCode::cancelled);
    CHECK(callback_count == 0U);
}

} // namespace
