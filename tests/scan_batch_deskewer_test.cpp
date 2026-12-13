// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/scan_batch_deskewer.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::ScanBatchDeskewReport;
using nudglet::diagnostics::ScanBatchPageView;
using nudglet::diagnostics::ScanDeskewerOptions;
using nudglet::diagnostics::ScanRasterPixelFormat;
using nudglet::diagnostics::ScanRasterView;
using nudglet::diagnostics::ScanTargetOrientation;
using nudglet::diagnostics::deskew_scan_batch;

ScanBatchDeskewReport report_of(const OperationResult<ScanBatchDeskewReport>& result) {
    REQUIRE(std::holds_alternative<ScanBatchDeskewReport>(result));
    return std::get<ScanBatchDeskewReport>(result);
}

OperationError error_of(const OperationResult<ScanBatchDeskewReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::vector<std::uint8_t> white_page(std::uint32_t width, std::uint32_t height) {
    return std::vector<std::uint8_t>(static_cast<std::size_t>(width) * height, 255U);
}

void set_luma(std::vector<std::uint8_t>& pixels, std::uint32_t width, std::uint32_t x, std::uint32_t y,
              std::uint8_t value) {
    pixels[static_cast<std::size_t>(y) * width + x] = value;
}

TEST_CASE("Scan batch deskewer applies explicit clockwise quarter turns to an RGBA preview") {
    const std::array<std::uint8_t, 24U> input_pixels{{
        255U, 0U, 0U, 255U, 0U, 255U, 0U, 255U, 0U, 0U, 255U, 255U,
        255U, 255U, 0U, 255U, 255U, 0U, 255U, 255U, 255U, 0U, 255U, 255U,
    }};
    const std::array<ScanBatchPageView, 1U> pages{{
        {{input_pixels, 3U, 2U, 0U, ScanRasterPixelFormat::rgba32}, "sheet-1", {}, 1U},
    }};
    ScanDeskewerOptions options;
    options.estimate_and_apply_deskew = false;
    options.detect_page_boundaries = false;

    const auto report = report_of(deskew_scan_batch(pages, options));
    REQUIRE(report.pages.size() == 1U);
    const auto& preview = report.pages.front();
    CHECK(preview.applied_clockwise_quarter_turns == 1U);
    CHECK(preview.output_width == 2U);
    CHECK(preview.output_height == 3U);
    REQUIRE(preview.preview_rgba.size() == 24U);
    // A clockwise turn maps [A B C; D E F] to [D A; E B; F C].
    CHECK(preview.preview_rgba[0U] == 255U);
    CHECK(preview.preview_rgba[1U] == 255U);
    CHECK(preview.preview_rgba[2U] == 0U);
    CHECK(preview.preview_rgba[4U] == 255U);
    CHECK(preview.preview_rgba[5U] == 0U);
    CHECK(preview.preview_rgba[6U] == 0U);
    CHECK(preview.preview_rgba[8U] == 255U);
    CHECK(preview.preview_rgba[9U] == 255U);
    CHECK(preview.preview_rgba[10U] == 255U);
    CHECK(preview.preview_rgba[3U] == 255U);
}

TEST_CASE("Scan batch deskewer uses target orientation only when no explicit rotation is supplied") {
    auto pixels = white_page(12U, 8U);
    const std::array<ScanBatchPageView, 1U> pages{{
        {{pixels, 12U, 8U, 0U, ScanRasterPixelFormat::luminance8}, "landscape", {}, {}},
    }};
    ScanDeskewerOptions options;
    options.target_orientation = ScanTargetOrientation::portrait;
    options.estimate_and_apply_deskew = false;
    options.detect_page_boundaries = false;
    const auto report = report_of(deskew_scan_batch(pages, options));
    CHECK(report.pages.front().applied_clockwise_quarter_turns == 1U);
    CHECK(report.pages.front().output_width == 8U);
    CHECK(report.pages.front().output_height == 12U);
}

TEST_CASE("Scan batch deskewer reports and applies a clear small skew in a candidate preview") {
    constexpr std::uint32_t width = 180U;
    constexpr std::uint32_t height = 120U;
    auto pixels = white_page(width, height);
    for (std::uint32_t line = 0U; line < 5U; ++line) {
        for (std::uint32_t x = 10U; x < width - 10U; ++x) {
            const auto center_y = 18U + line * 19U + (x - 10U) / 12U;
            for (std::uint32_t thickness = 0U; thickness < 3U; ++thickness) {
                set_luma(pixels, width, x, center_y + thickness, 0U);
            }
        }
    }
    const std::array<ScanBatchPageView, 1U> pages{{
        {{pixels, width, height, 0U, ScanRasterPixelFormat::luminance8}, "skewed-1", {}, {}},
    }};
    ScanDeskewerOptions options;
    options.detect_page_boundaries = false;
    options.minimum_deskew_confidence = 0.0;
    options.maximum_skew_degrees = 8.0;
    options.skew_search_step_degrees = 0.25;

    const auto report = report_of(deskew_scan_batch(pages, options));
    REQUIRE(report.pages.size() == 1U);
    const auto& preview = report.pages.front();
    CHECK(std::abs(preview.estimated_correction_degrees) > 0.5);
    CHECK(preview.deskew_applied);
    CHECK(preview.output_width > 0U);
    CHECK(preview.output_height > 0U);
    CHECK(preview.preview_rgba.size() == static_cast<std::size_t>(preview.output_width) *
                                             preview.output_height * 4U);
}

TEST_CASE("Scan batch deskewer conservatively detects page bounds and blank pages") {
    constexpr std::uint32_t width = 64U;
    constexpr std::uint32_t height = 80U;
    auto page = std::vector<std::uint8_t>(static_cast<std::size_t>(width) * height, 24U);
    for (std::uint32_t y = 8U; y < 72U; ++y) {
        std::fill_n(page.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(y) * width + 7U),
                    50U, 245U);
    }
    for (std::uint32_t y = 24U; y < 28U; ++y) {
        std::fill_n(page.begin() + static_cast<std::ptrdiff_t>(static_cast<std::size_t>(y) * width + 18U),
                    22U, 20U);
    }
    auto blank = white_page(width, height);
    const std::array<ScanBatchPageView, 2U> pages{{
        {{page, width, height, 0U, ScanRasterPixelFormat::luminance8}, "scan-1", 1U, {}},
        {{blank, width, height, 0U, ScanRasterPixelFormat::luminance8}, "scan-2", 2U, {}},
    }};
    ScanDeskewerOptions options;
    options.estimate_and_apply_deskew = false;
    options.foreground_threshold = 200U;

    const auto report = report_of(deskew_scan_batch(pages, options));
    REQUIRE(report.pages.size() == 2U);
    CHECK(report.pages[0].page_boundary_detected);
    CHECK(report.pages[0].page_boundary_confidence > 0.0);
    CHECK(report.pages[0].detected_page_bounds.width >= 48U);
    CHECK(report.pages[0].detected_page_bounds.height >= 60U);
    CHECK_FALSE(report.pages[0].is_blank_page);
    CHECK(report.pages[1].is_blank_page);
    CHECK(report.blank_page_count == 1U);
    CHECK(report.requires_review); // The featureless white page has no detectable contrasting page boundary.
}

TEST_CASE("Scan batch deskewer removes only isolated pixels when cleanup is explicitly enabled") {
    constexpr std::uint32_t width = 24U;
    constexpr std::uint32_t height = 24U;
    auto pixels = white_page(width, height);
    set_luma(pixels, width, 4U, 4U, 0U);
    set_luma(pixels, width, 10U, 10U, 0U);
    set_luma(pixels, width, 11U, 10U, 0U);
    const std::array<ScanBatchPageView, 1U> pages{{
        {{pixels, width, height, 0U, ScanRasterPixelFormat::luminance8}, "speckles", {}, {}},
    }};
    ScanDeskewerOptions options;
    options.detect_page_boundaries = false;
    options.estimate_and_apply_deskew = false;
    options.remove_isolated_speckles = true;
    options.minimum_foreground_pixels_for_nonblank = 1U;

    const auto report = report_of(deskew_scan_batch(pages, options));
    REQUIRE(report.pages.size() == 1U);
    const auto& preview = report.pages.front();
    CHECK(preview.isolated_speckles_removed == 1U);
    const auto isolated = (static_cast<std::size_t>(4U) * width + 4U) * 4U;
    const auto connected = (static_cast<std::size_t>(10U) * width + 10U) * 4U;
    CHECK(preview.preview_rgba[isolated] == 255U);
    CHECK(preview.preview_rgba[connected] == 0U);
    CHECK_FALSE(preview.is_blank_page);
}

TEST_CASE("Scan batch deskewer centers foreground on normalized margins only in its preview") {
    constexpr std::uint32_t width = 20U;
    constexpr std::uint32_t height = 20U;
    auto pixels = white_page(width, height);
    for (std::uint32_t y = 7U; y < 13U; ++y) {
        for (std::uint32_t x = 5U; x < 15U; ++x) {
            set_luma(pixels, width, x, y, 0U);
        }
    }
    const auto original = pixels;
    const std::array<ScanBatchPageView, 1U> pages{{
        {{pixels, width, height, 0U, ScanRasterPixelFormat::luminance8}, "margin", {}, {}},
    }};
    ScanDeskewerOptions options;
    options.detect_page_boundaries = false;
    options.estimate_and_apply_deskew = false;
    options.normalize_margins = true;
    options.target_margin_ratio = 0.10;

    const auto report = report_of(deskew_scan_batch(pages, options));
    const auto& preview = report.pages.front();
    CHECK(preview.output_width == width);
    CHECK(preview.output_height == height);
    CHECK(preview.measured_margins.left == 2U);
    CHECK(preview.measured_margins.right == 2U);
    CHECK(pixels == original);
}

TEST_CASE("Scan batch deskewer suggests order without reordering pages") {
    auto first_pixels = white_page(8U, 8U);
    auto second_pixels = white_page(8U, 8U);
    auto third_pixels = white_page(8U, 8U);
    const std::array<ScanBatchPageView, 3U> pages{{
        {{first_pixels, 8U, 8U, 0U, ScanRasterPixelFormat::luminance8}, "page-10", {}, {}},
        {{second_pixels, 8U, 8U, 0U, ScanRasterPixelFormat::luminance8}, "page-2", {}, {}},
        {{third_pixels, 8U, 8U, 0U, ScanRasterPixelFormat::luminance8}, "page-1", {}, {}},
    }};
    ScanDeskewerOptions options;
    options.detect_page_boundaries = false;
    options.estimate_and_apply_deskew = false;

    const auto report = report_of(deskew_scan_batch(pages, options));
    CHECK(report.page_order_basis == nudglet::diagnostics::ScanPageOrderBasis::numeric_source_labels);
    CHECK((report.suggested_page_order == std::vector<std::size_t>{2U, 1U, 0U}));
    REQUIRE(report.pages.size() == 3U);
    CHECK(report.pages[0].input_index == 0U);
    CHECK(report.pages[1].input_index == 1U);
    CHECK(report.pages[2].input_index == 2U);
}

TEST_CASE("Scan batch deskewer validates raster bounds and observes cancellation") {
    const std::vector<std::uint8_t> too_short(15U, 0U);
    const std::array<ScanBatchPageView, 1U> invalid_pages{{
        {{too_short, 4U, 4U, 4U, ScanRasterPixelFormat::luminance8}, "short", {}, {}},
    }};
    CHECK(error_of(deskew_scan_batch(invalid_pages)).code == OperationErrorCode::invalid_input);

    const auto pixels = white_page(8U, 8U);
    const std::array<ScanBatchPageView, 1U> valid_pages{{
        {{pixels, 8U, 8U, 0U, ScanRasterPixelFormat::luminance8}, "valid", {}, {}},
    }};
    std::stop_source stop_source;
    stop_source.request_stop();
    CHECK(error_of(deskew_scan_batch(valid_pages, {}, stop_source.get_token())).code ==
          OperationErrorCode::cancelled);
}

} // namespace
