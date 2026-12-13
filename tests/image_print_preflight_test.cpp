// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/image_print_preflight.h"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <limits>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::diagnostics::ImagePrintPreflightRequest;
using nudglet::diagnostics::ImagePrintPreflightReport;
using nudglet::diagnostics::inspect_image_print_size;

ImagePrintPreflightReport report_of(const auto& result) {
    REQUIRE(std::holds_alternative<ImagePrintPreflightReport>(result));
    return std::get<ImagePrintPreflightReport>(result);
}

TEST_CASE("print preflight separates physical pixel resolution from DPI metadata") {
    const auto report = report_of(inspect_image_print_size({3000U, 2400U, 300.0, 300.0, 10.0, 8.0, 300.0}));
    CHECK(report.effective_ppi_x == 300.0);
    CHECK(report.effective_ppi_y == 300.0);
    CHECK(report.metadata_print_width_inches == 10.0);
    CHECK(report.metadata_print_height_inches == 8.0);
    CHECK(report.pixel_dimensions_are_sufficient);
    CHECK_FALSE(report.upscaling_required);
    CHECK_FALSE(report.resampling_quality_can_be_assessed);
}

TEST_CASE("print preflight reports upscaling dimensions without inventing quality scores") {
    const auto report = report_of(inspect_image_print_size({1000U, 800U, 72.0, 72.0, 10.0, 8.0, 300.0}));
    CHECK(report.effective_ppi_x == 100.0);
    CHECK(report.effective_ppi_y == 100.0);
    CHECK(report.required_pixel_width == 3000U);
    CHECK(report.required_pixel_height == 2400U);
    CHECK(report.horizontal_upscale_factor == 3.0);
    CHECK(report.vertical_upscale_factor == 3.0);
    CHECK(report.upscaling_required);
    CHECK_FALSE(report.pixel_dimensions_are_sufficient);
}

TEST_CASE("print preflight rejects incomplete, non-finite, and excessive measurements") {
    CHECK(std::holds_alternative<OperationError>(inspect_image_print_size({100U, 100U, {}, {}, 4.0, {}, 300.0})));
    CHECK(std::holds_alternative<OperationError>(inspect_image_print_size(
        {100U, 100U, {}, {}, 4.0, 4.0, std::numeric_limits<double>::infinity()})));
    CHECK(std::holds_alternative<OperationError>(inspect_image_print_size(
        {100U, 100U, {}, {}, 100'000.0, 100'000.0, 100'000.0})));
    const auto metadata_only = report_of(inspect_image_print_size({1000U, 500U, 200.0, 200.0, {}, {}, {}}));
    CHECK(metadata_only.metadata_print_width_inches == 5.0);
    CHECK_FALSE(metadata_only.effective_ppi_x.has_value());
}

} // namespace
