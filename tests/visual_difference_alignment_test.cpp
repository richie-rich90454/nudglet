// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/visual_difference_alignment.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <stop_token>
#include <string>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::VisualDifferenceAffineTransform;
using nudglet::diagnostics::VisualDifferenceAlignmentMode;
using nudglet::diagnostics::VisualDifferenceOptions;
using nudglet::diagnostics::VisualDifferencePixelFormat;
using nudglet::diagnostics::VisualDifferencePreviewMode;
using nudglet::diagnostics::VisualDifferencePreview;
using nudglet::diagnostics::VisualDifferenceRasterView;
using nudglet::diagnostics::VisualDifferenceReport;
using nudglet::diagnostics::compare_visual_difference;
using nudglet::diagnostics::write_visual_difference_preview_ppm;

VisualDifferenceReport report_of(const OperationResult<VisualDifferenceReport>& result) {
    REQUIRE(std::holds_alternative<VisualDifferenceReport>(result));
    return std::get<VisualDifferenceReport>(result);
}

OperationError error_of(const OperationResult<VisualDifferenceReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::vector<std::uint8_t> make_noise(std::uint32_t width, std::uint32_t height) {
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 3U);
    std::uint32_t state = 0x92D68CA2U;
    for (auto& value : pixels) {
        state ^= state << 13U;
        state ^= state >> 17U;
        state ^= state << 5U;
        value = static_cast<std::uint8_t>(state >> 24U);
    }
    return pixels;
}

std::vector<std::uint8_t> translate_rgb(std::span<const std::uint8_t> source,
                                       std::uint32_t width, std::uint32_t height,
                                       std::int32_t shift_x, std::int32_t shift_y) {
    std::vector<std::uint8_t> output(static_cast<std::size_t>(width) * height * 3U, 0U);
    for (std::uint32_t y = 0U; y < height; ++y) {
        for (std::uint32_t x = 0U; x < width; ++x) {
            const auto target_x = static_cast<std::int32_t>(x) + shift_x;
            const auto target_y = static_cast<std::int32_t>(y) + shift_y;
            if (target_x < 0 || target_y < 0 || target_x >= static_cast<std::int32_t>(width) ||
                target_y >= static_cast<std::int32_t>(height)) continue;
            const auto from = (static_cast<std::size_t>(y) * width + x) * 3U;
            const auto to = (static_cast<std::size_t>(target_y) * width + static_cast<std::size_t>(target_x)) * 3U;
            std::copy_n(source.begin() + static_cast<std::ptrdiff_t>(from), 3U,
                        output.begin() + static_cast<std::ptrdiff_t>(to));
        }
    }
    return output;
}

TEST_CASE("Visual difference reports identical RGB rasters and fills a review heatmap") {
    constexpr std::uint32_t width = 32U;
    constexpr std::uint32_t height = 24U;
    const auto pixels = make_noise(width, height);
    const VisualDifferenceRasterView first{pixels, width, height, static_cast<std::size_t>(width) * 3U,
                                           VisualDifferencePixelFormat::rgb24};
    const VisualDifferenceRasterView second{pixels, width, height, static_cast<std::size_t>(width) * 3U,
                                            VisualDifferencePixelFormat::rgb24};

    const auto report = report_of(compare_visual_difference(first, second));
    CHECK(report.metadata.total_reference_pixels == static_cast<std::size_t>(width) * height);
    CHECK(report.metadata.compared_pixels == report.metadata.total_reference_pixels);
    CHECK(report.metadata.uncovered_pixels == 0U);
    CHECK(report.metadata.comparison_coverage_fraction == 1.0);
    CHECK(report.metadata.mean_absolute_difference == 0.0);
    CHECK(report.metadata.differing_pixel_fraction == 0.0);
    CHECK(report.preview.width == width);
    CHECK(report.preview.height == height);
    CHECK(report.preview.rgb24.size() == static_cast<std::size_t>(width) * height * 3U);
    CHECK(report.preview.rgb24[0U] == 0U);
    CHECK_FALSE(report.metadata.semantic_comparison_performed);
    CHECK(report.metadata.structural_comparison_performed);
    CHECK(report.metadata.structural_compared_pixels == report.metadata.compared_pixels);
    CHECK(report.metadata.occupancy_grid_similarity == 1.0);
    CHECK(report.metadata.row_projection_similarity == 1.0);
    CHECK(report.metadata.column_projection_similarity == 1.0);
    CHECK(report.metadata.luminance_ssim_similarity == 1.0);
    CHECK(report.metadata.luminance_ssim_difference == 0.0);
    CHECK(report.metadata.review_recommended);
}

TEST_CASE("Visual difference reports foreground occupancy structure after alignment") {
    constexpr std::uint32_t width = 64U;
    constexpr std::uint32_t height = 64U;
    std::vector<std::uint8_t> first(static_cast<std::size_t>(width) * height * 3U, 255U);
    std::vector<std::uint8_t> second = first;
    for (std::uint32_t y = 8U; y < 56U; ++y) {
        for (std::uint32_t x = 10U; x < 14U; ++x) {
            const auto offset = (static_cast<std::size_t>(y) * width + x) * 3U;
            std::fill_n(first.begin() + static_cast<std::ptrdiff_t>(offset), 3U, 0U);
        }
        for (std::uint32_t x = 46U; x < 50U; ++x) {
            const auto offset = (static_cast<std::size_t>(y) * width + x) * 3U;
            std::fill_n(second.begin() + static_cast<std::ptrdiff_t>(offset), 3U, 0U);
        }
    }
    const VisualDifferenceRasterView reference{first, width, height, width * 3U};
    const VisualDifferenceRasterView comparison{second, width, height, width * 3U};
    const auto report = report_of(compare_visual_difference(reference, comparison));
    CHECK(report.metadata.structural_comparison_performed);
    CHECK(report.metadata.reference_foreground_fraction == report.metadata.comparison_foreground_fraction);
    CHECK(report.metadata.row_projection_similarity == 1.0);
    CHECK(report.metadata.column_projection_similarity < 1.0);
    CHECK(report.metadata.occupancy_grid_similarity < 1.0);
    CHECK(report.metadata.luminance_ssim_similarity < 1.0);
    CHECK(report.metadata.luminance_ssim_difference > 0.0);
}

TEST_CASE("Visual difference compares explicitly supplied UTF-8 text lines without semantic claims") {
    constexpr std::uint32_t width = 16U;
    constexpr std::uint32_t height = 16U;
    const auto pixels = make_noise(width, height);
    const VisualDifferenceRasterView image{pixels, width, height, width * 3U};
    const std::array<std::string_view, 3U> reference_lines{{"Name  Here", "Amount 10", "Status OK"}};
    const std::array<std::string_view, 3U> comparison_lines{{"Name Here", "Amount 11", "Status OK"}};
    VisualDifferenceOptions options;
    options.text_evidence = {true, true, reference_lines, comparison_lines};

    const auto report = report_of(compare_visual_difference(image, image, options));
    CHECK_FALSE(report.metadata.semantic_comparison_performed);
    CHECK(report.metadata.text_metrics.evidence_available);
    CHECK_FALSE(report.metadata.text_metrics.exact_text_match);
    CHECK(report.metadata.text_metrics.matched_line_count == 2U);
    CHECK(report.metadata.text_metrics.removed_line_count == 1U);
    CHECK(report.metadata.text_metrics.added_line_count == 1U);
    CHECK(report.metadata.text_metrics.matching_line_fraction == (2.0 / 3.0));

    const std::array<std::string_view, 3U> exact_lines{{"Name Here", "Amount 10", "Status OK"}};
    options.text_evidence = {true, true, reference_lines, exact_lines};
    const auto exact = report_of(compare_visual_difference(image, image, options));
    CHECK(exact.metadata.text_metrics.exact_text_match);
    CHECK(exact.metadata.text_metrics.matched_line_count == 3U);
}

TEST_CASE("Visual difference rejects malformed explicit UTF-8 text evidence") {
    const std::vector<std::uint8_t> pixels(16U * 16U * 3U, 42U);
    const VisualDifferenceRasterView image{pixels, 16U, 16U, 48U};
    const std::array<std::string_view, 1U> invalid_line{{std::string_view("\xC0\xAF", 2U)}};
    VisualDifferenceOptions options;
    options.text_evidence = {true, true, invalid_line, invalid_line};
    CHECK(error_of(compare_visual_difference(image, image, options)).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Visual difference identifies pixel and region changes") {
    constexpr std::uint32_t width = 16U;
    constexpr std::uint32_t height = 16U;
    auto reference_pixels = std::vector<std::uint8_t>(static_cast<std::size_t>(width) * height * 3U, 20U);
    auto comparison_pixels = reference_pixels;
    constexpr std::uint32_t changed_x = 10U;
    constexpr std::uint32_t changed_y = 9U;
    const auto changed_offset = (static_cast<std::size_t>(changed_y) * width + changed_x) * 3U;
    comparison_pixels[changed_offset] = 250U;
    comparison_pixels[changed_offset + 1U] = 20U;
    comparison_pixels[changed_offset + 2U] = 20U;
    const VisualDifferenceRasterView first{reference_pixels, width, height, width * 3U};
    const VisualDifferenceRasterView second{comparison_pixels, width, height, width * 3U};
    VisualDifferenceOptions options;
    options.region_columns = 4U;
    options.region_rows = 4U;

    const auto report = report_of(compare_visual_difference(first, second, options));
    CHECK(report.metadata.compared_pixels == static_cast<std::size_t>(width) * height);
    CHECK(report.metadata.differing_pixel_fraction > 0.0);
    CHECK(report.metadata.differing_pixel_fraction < 0.01);
    CHECK(report.metadata.maximum_absolute_difference == 77U);
    REQUIRE(report.regions.size() == 16U);
    const auto region_index = (static_cast<std::size_t>(changed_y) * options.region_rows / height) *
                              options.region_columns +
                              static_cast<std::size_t>(changed_x) * options.region_columns / width;
    CHECK(report.regions[region_index].differing_pixel_fraction > 0.0);
    const auto preview_offset = (static_cast<std::size_t>(changed_y) * width + changed_x) * 3U;
    CHECK(report.preview.rgb24[preview_offset] > report.preview.rgb24[preview_offset + 1U]);
}

TEST_CASE("Visual difference estimates bounded translation and records coverage and confidence") {
    constexpr std::uint32_t width = 96U;
    constexpr std::uint32_t height = 80U;
    const auto reference_pixels = make_noise(width, height);
    constexpr std::int32_t shift_x = 4;
    constexpr std::int32_t shift_y = 2;
    const auto comparison_pixels = translate_rgb(reference_pixels, width, height, shift_x, shift_y);
    const VisualDifferenceRasterView first{reference_pixels, width, height, width * 3U};
    const VisualDifferenceRasterView second{comparison_pixels, width, height, width * 3U};
    VisualDifferenceOptions options;
    options.alignment_mode = VisualDifferenceAlignmentMode::estimate_translation;
    options.maximum_translation_pixels = 12;

    const auto report = report_of(compare_visual_difference(first, second, options));
    REQUIRE(report.metadata.estimated_translation_x.has_value());
    REQUIRE(report.metadata.estimated_translation_y.has_value());
    CHECK(*report.metadata.estimated_translation_x == shift_x);
    CHECK(*report.metadata.estimated_translation_y == shift_y);
    REQUIRE(report.metadata.alignment_confidence.has_value());
    CHECK(*report.metadata.alignment_confidence >= options.minimum_alignment_confidence);
    CHECK(report.metadata.alignment_applied);
    CHECK(report.metadata.applied_alignment.x_offset == shift_x);
    CHECK(report.metadata.applied_alignment.y_offset == shift_y);
    CHECK(report.metadata.uncovered_pixels > 0U);
    CHECK(report.metadata.mean_absolute_difference == 0.0);
    CHECK(report.metadata.comparison_coverage_fraction < 1.0);
}

TEST_CASE("Visual difference accepts caller affine alignment and exports an overlay preview") {
    constexpr std::uint32_t width = 24U;
    constexpr std::uint32_t height = 20U;
    const auto reference_pixels = make_noise(width, height);
    const auto comparison_pixels = translate_rgb(reference_pixels, width, height, 2, 0);
    const VisualDifferenceRasterView first{reference_pixels, width, height, width * 3U};
    const VisualDifferenceRasterView second{comparison_pixels, width, height, width * 3U};
    VisualDifferenceOptions options;
    options.alignment_mode = VisualDifferenceAlignmentMode::supplied_affine;
    options.supplied_alignment = VisualDifferenceAffineTransform{1.0, 0.0, 2.0, 0.0, 1.0, 0.0};
    options.preview_mode = VisualDifferencePreviewMode::overlay;
    options.overlay_comparison_opacity = 0.25;

    const auto report = report_of(compare_visual_difference(first, second, options));
    CHECK(report.metadata.alignment_applied);
    CHECK(report.metadata.applied_alignment.x_offset == 2.0);
    CHECK(report.metadata.mean_absolute_difference == 0.0);
    CHECK(report.preview.width == width);
    CHECK(report.preview.height == height);
    CHECK(report.metadata.alignment_review_required);
}

TEST_CASE("Visual difference rejects unsupported formats, invalid dimensions, and invalid affine transforms") {
    const std::vector<std::uint8_t> pixels(16U * 16U * 3U, 0U);
    const VisualDifferenceRasterView first{pixels, 16U, 16U, 48U};
    auto unsupported = first;
    unsupported.pixel_format = static_cast<VisualDifferencePixelFormat>(255);
    CHECK(error_of(compare_visual_difference(unsupported, first)).code == OperationErrorCode::unsupported);

    const VisualDifferenceRasterView short_buffer{std::span<const std::uint8_t>(pixels).first(8U), 16U, 16U, 48U};
    CHECK(error_of(compare_visual_difference(short_buffer, first)).code == OperationErrorCode::invalid_input);

    VisualDifferenceOptions invalid_affine;
    invalid_affine.alignment_mode = VisualDifferenceAlignmentMode::supplied_affine;
    invalid_affine.supplied_alignment.xx = 0.0;
    invalid_affine.supplied_alignment.yy = 0.0;
    CHECK(error_of(compare_visual_difference(first, first, invalid_affine)).code == OperationErrorCode::invalid_input);

    VisualDifferenceOptions invalid_regions;
    invalid_regions.region_columns = nudglet::diagnostics::kVisualDifferenceMaximumRegionAxis + 1U;
    CHECK(error_of(compare_visual_difference(first, first, invalid_regions)).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Visual difference honors cancellation") {
    const std::vector<std::uint8_t> pixels(16U * 16U * 3U, 42U);
    const VisualDifferenceRasterView image{pixels, 16U, 16U, 48U};
    std::stop_source cancellation;
    cancellation.request_stop();
    CHECK(error_of(compare_visual_difference(image, image, {}, cancellation.get_token())).code ==
          OperationErrorCode::cancelled);
}

TEST_CASE("Visual difference PPM preview export is exclusive and read-back verified") {
    const auto unique = std::chrono::high_resolution_clock::now().time_since_epoch().count();
    const auto directory = std::filesystem::temp_directory_path() /
        ("nudglet_visual_difference_preview_" + std::to_string(unique));
    REQUIRE(std::filesystem::create_directory(directory));
    const auto destination = directory / "preview.ppm";
    VisualDifferencePreview preview;
    preview.width = 2U;
    preview.height = 1U;
    preview.row_stride = 6U;
    preview.rgb24 = {255U, 0U, 0U, 0U, 255U, 0U};

    const auto exported = write_visual_difference_preview_ppm(destination, preview);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::VisualDifferencePreviewExportResult>(exported));
    CHECK(std::get<nudglet::diagnostics::VisualDifferencePreviewExportResult>(exported).readback_verified);
    const auto read_bytes = [&destination] {
        std::ifstream input(destination, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    };
    const std::string expected("P6\n2 1\n255\n\xFF\x00\x00\x00\xFF\x00", 17U);
    CHECK(read_bytes() == expected);

    const auto no_overwrite = write_visual_difference_preview_ppm(destination, preview);
    REQUIRE(std::holds_alternative<OperationError>(no_overwrite));
    CHECK(std::get<OperationError>(no_overwrite).code == OperationErrorCode::invalid_input);
    CHECK(read_bytes() == expected);

    std::stop_source cancelled;
    cancelled.request_stop();
    const auto cancelled_export = write_visual_difference_preview_ppm(directory / "cancelled.ppm", preview,
                                                                        cancelled.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled_export));
    CHECK(std::get<OperationError>(cancelled_export).code == OperationErrorCode::cancelled);
    CHECK_FALSE(std::filesystem::exists(directory / "cancelled.ppm"));
    std::filesystem::remove_all(directory);
}

} // namespace
