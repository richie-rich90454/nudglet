// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/scroll_capture_stitcher.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::OwnedScrollCaptureFrame;
using nudglet::diagnostics::PdfRasterExportOptions;
using nudglet::diagnostics::ScrollCaptureFrameProvider;
using nudglet::diagnostics::ScrollCapturePixelFormat;
using nudglet::diagnostics::ScrollCaptureStitchReport;
using nudglet::diagnostics::ScrollCaptureFrameView;
using nudglet::diagnostics::ScrollStitchOptions;
using nudglet::diagnostics::StitchedScrollImage;
using nudglet::diagnostics::capture_and_stitch_scroll;
using nudglet::diagnostics::make_scroll_pdf_export_plan;
using nudglet::diagnostics::rerender_scroll_capture_with_seams;
using nudglet::diagnostics::stitch_scroll_capture_frames;

ScrollCaptureStitchReport report_of(const OperationResult<ScrollCaptureStitchReport>& result) {
    REQUIRE(std::holds_alternative<ScrollCaptureStitchReport>(result));
    return std::get<ScrollCaptureStitchReport>(result);
}

OperationError error_of(const OperationResult<ScrollCaptureStitchReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::vector<std::uint8_t> make_scrolling_content(std::uint32_t width, std::uint32_t height) {
    std::vector<std::uint8_t> content(static_cast<std::size_t>(width) * height);
    std::uint32_t value = 0x12345678U;
    for (auto& pixel : content) {
        value ^= value << 13U;
        value ^= value >> 17U;
        value ^= value << 5U;
        pixel = static_cast<std::uint8_t>(value >> 24U);
    }
    return content;
}

std::vector<std::uint8_t> crop_luminance(const std::vector<std::uint8_t>& content,
                                        std::uint32_t content_width, std::uint32_t top,
                                        std::uint32_t width, std::uint32_t height,
                                        std::uint32_t left = 0U) {
    std::vector<std::uint8_t> crop(static_cast<std::size_t>(width) * height);
    for (std::uint32_t y = 0U; y < height; ++y) {
        const auto source = static_cast<std::size_t>(top + y) * content_width + left;
        const auto target = static_cast<std::size_t>(y) * width;
        std::copy_n(content.begin() + static_cast<std::ptrdiff_t>(source), width,
                    crop.begin() + static_cast<std::ptrdiff_t>(target));
    }
    return crop;
}

class VectorFrameProvider final : public ScrollCaptureFrameProvider {
public:
    explicit VectorFrameProvider(std::vector<OwnedScrollCaptureFrame> frames) : frames_(std::move(frames)) {}

    OperationResult<std::optional<OwnedScrollCaptureFrame>>
    capture_next_frame(std::size_t frame_index, std::stop_token cancellation) override {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "fake capture cancelled"};
        }
        if (frame_index >= frames_.size()) {
            return std::optional<OwnedScrollCaptureFrame>{};
        }
        return std::optional<OwnedScrollCaptureFrame>{frames_[frame_index]};
    }

private:
    std::vector<OwnedScrollCaptureFrame> frames_;
};

TEST_CASE("Scrolling stitcher aligns ordered overlapping captures and corrects the seam") {
    constexpr std::uint32_t width = 48U;
    constexpr std::uint32_t frame_height = 96U;
    constexpr std::uint32_t source_height = 150U;
    constexpr std::uint32_t scroll_advance = 54U;
    const auto content = make_scrolling_content(width, source_height);
    const auto first = crop_luminance(content, width, 0U, width, frame_height);
    const auto second = crop_luminance(content, width, scroll_advance, width, frame_height);
    const std::array<ScrollCaptureFrameView, 2U> frames{{
        {first, width, frame_height, width, ScrollCapturePixelFormat::luminance8},
        {second, width, frame_height, width, ScrollCapturePixelFormat::luminance8},
    }};

    const auto report = report_of(stitch_scroll_capture_frames(frames));
    CHECK_FALSE(report.requires_review);
    CHECK(report.input_frame_count == 2U);
    CHECK(report.rendered_frame_count == 2U);
    REQUIRE(report.alignments.size() == 1U);
    CHECK(report.alignments[0].vertical_advance == scroll_advance);
    CHECK(report.alignments[0].overlap_height == frame_height - scroll_advance);
    CHECK(report.alignments[0].alignment_confidence > 0.9);
    CHECK(report.alignments[0].seam_row_in_current_frame < report.alignments[0].overlap_height);
    REQUIRE(report.image.has_value());
    CHECK(report.image->width == width);
    CHECK(report.image->height == source_height);

    for (std::uint32_t y = 0U; y < source_height; ++y) {
        for (std::uint32_t x = 0U; x < width; ++x) {
            const auto output = static_cast<std::size_t>(y) * report.image->row_stride +
                                static_cast<std::size_t>(x) * 4U;
            CHECK(report.image->rgba_pixels[output] == content[static_cast<std::size_t>(y) * width + x]);
            CHECK(report.image->rgba_pixels[output + 3U] == 255U);
        }
    }
}

TEST_CASE("Scrolling stitcher marks repeated captures and avoids appending duplicate pixels") {
    constexpr std::uint32_t width = 32U;
    constexpr std::uint32_t height = 64U;
    const auto pixels = make_scrolling_content(width, height);
    const std::array<ScrollCaptureFrameView, 2U> frames{{
        {pixels, width, height, width, ScrollCapturePixelFormat::luminance8},
        {pixels, width, height, width, ScrollCapturePixelFormat::luminance8},
    }};
    const auto report = report_of(stitch_scroll_capture_frames(frames));
    CHECK_FALSE(report.requires_review);
    REQUIRE(report.alignments.size() == 1U);
    CHECK(report.alignments[0].duplicate_section);
    CHECK(report.alignments[0].collapsed_as_duplicate);
    CHECK(report.alignments[0].duplicate_of_frame == 0U);
    CHECK(report.rendered_frame_count == 1U);
    REQUIRE(report.image.has_value());
    CHECK(report.image->height == height);
}

TEST_CASE("Scrolling stitcher re-renders a manually selected seam within the overlap") {
    constexpr std::uint32_t width = 1U;
    constexpr std::uint32_t height = 4U;
    const std::array<std::uint8_t, 4U> first{10U, 20U, 30U, 40U};
    const std::array<std::uint8_t, 4U> second{99U, 88U, 50U, 60U};
    const std::array<ScrollCaptureFrameView, 2U> frames{{
        {first, width, height, width, ScrollCapturePixelFormat::luminance8},
        {second, width, height, width, ScrollCapturePixelFormat::luminance8},
    }};
    ScrollCaptureStitchReport alignment;
    alignment.input_frame_count = frames.size();
    alignment.alignments.push_back({0U, 1U, 0, 2U, 2U, 1U, 0.95, 0.0, false, false, std::nullopt, false});

    const std::array<std::uint32_t, 1U> use_current_frame_from_start{0U};
    const auto adjusted = rerender_scroll_capture_with_seams(frames, alignment, use_current_frame_from_start);
    REQUIRE(std::holds_alternative<StitchedScrollImage>(adjusted));
    const auto& image = std::get<StitchedScrollImage>(adjusted);
    CHECK(image.height == 6U);
    CHECK(image.rgba_pixels[2U * image.row_stride] == 99U);
    CHECK(image.rgba_pixels[3U * image.row_stride] == 88U);
    CHECK(image.rgba_pixels[4U * image.row_stride] == 50U);

    const std::array<std::uint32_t, 1U> outside_overlap{3U};
    const auto invalid = rerender_scroll_capture_with_seams(frames, alignment, outside_overlap);
    REQUIRE(std::holds_alternative<OperationError>(invalid));
    CHECK(std::get<OperationError>(invalid).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Scrolling stitcher estimates and applies small horizontal viewport drift") {
    constexpr std::uint32_t source_width = 70U;
    constexpr std::uint32_t source_height = 120U;
    constexpr std::uint32_t frame_width = 40U;
    constexpr std::uint32_t frame_height = 80U;
    const auto content = make_scrolling_content(source_width, source_height);
    const auto first = crop_luminance(content, source_width, 0U, frame_width, frame_height, 10U);
    const auto second = crop_luminance(content, source_width, 30U, frame_width, frame_height, 13U);
    const std::array<ScrollCaptureFrameView, 2U> frames{{
        {first, frame_width, frame_height, frame_width, ScrollCapturePixelFormat::luminance8},
        {second, frame_width, frame_height, frame_width, ScrollCapturePixelFormat::luminance8},
    }};

    const auto report = report_of(stitch_scroll_capture_frames(frames));
    CHECK_FALSE(report.requires_review);
    REQUIRE(report.alignments.size() == 1U);
    CHECK(report.alignments[0].horizontal_shift == 3);
    REQUIRE(report.image.has_value());
    CHECK(report.image->width == frame_width + 3U);
    CHECK(report.image->height == source_height - 10U);
}

TEST_CASE("Scrolling stitcher withholds a stitched image when matches are ambiguous") {
    constexpr std::uint32_t width = 80U;
    constexpr std::uint32_t height = 80U;
    auto first = make_scrolling_content(width, height);
    auto second = make_scrolling_content(width, height);
    std::fill(second.begin(), second.end(), 127U);
    const std::array<ScrollCaptureFrameView, 2U> frames{{
        {first, width, height, width, ScrollCapturePixelFormat::luminance8},
        {second, width, height, width, ScrollCapturePixelFormat::luminance8},
    }};
    const auto report = report_of(stitch_scroll_capture_frames(frames));
    CHECK(report.requires_review);
    CHECK_FALSE(report.image.has_value());
    REQUIRE(report.alignments.size() == 1U);
    CHECK(report.alignments[0].requires_review);
}

TEST_CASE("Scrolling stitcher validates dimensions, buffer bounds, and cancellation") {
    const std::vector<std::uint8_t> too_short(8U, 0U);
    const std::array<ScrollCaptureFrameView, 1U> short_frame{{
        {too_short, 4U, 4U, 4U, ScrollCapturePixelFormat::rgba32},
    }};
    CHECK(error_of(stitch_scroll_capture_frames(short_frame)).code == OperationErrorCode::invalid_input);

    const std::vector<std::uint8_t> valid_pixels(16U * 16U, 127U);
    const std::array<ScrollCaptureFrameView, 1U> valid_frame{{
        {valid_pixels, 16U, 16U, 16U, ScrollCapturePixelFormat::luminance8},
    }};
    std::stop_source stop_source;
    stop_source.request_stop();
    CHECK(error_of(stitch_scroll_capture_frames(valid_frame, {}, stop_source.get_token())).code ==
          OperationErrorCode::cancelled);
}

TEST_CASE("Guided capture provider is bounded and leaves platform capture outside the stitcher") {
    constexpr std::uint32_t width = 16U;
    constexpr std::uint32_t height = 24U;
    auto content = make_scrolling_content(width, 36U);
    auto first = crop_luminance(content, width, 0U, width, height);
    auto second = crop_luminance(content, width, 12U, width, height);
    std::vector<OwnedScrollCaptureFrame> captured{
        {std::move(first), width, height, width, ScrollCapturePixelFormat::luminance8},
        {std::move(second), width, height, width, ScrollCapturePixelFormat::luminance8},
    };
    VectorFrameProvider provider(std::move(captured));
    ScrollStitchOptions options;
    options.maximum_frames = 2U;
    const auto report = report_of(capture_and_stitch_scroll(provider, options));
    CHECK(report.input_frame_count == 2U);
    CHECK(report.capture_frame_limit_reached);
    CHECK(report.image.has_value());
}

TEST_CASE("PDF export plan exposes page raster slices without claiming to encode a PDF") {
    StitchedScrollImage image;
    image.width = 200U;
    image.height = 1'000U;
    image.row_stride = static_cast<std::size_t>(image.width) * 4U;
    image.rgba_pixels.resize(image.row_stride * image.height, 255U);
    PdfRasterExportOptions options;
    options.overlap_points = 18.0;
    const auto result = make_scroll_pdf_export_plan(image, options);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::PdfRasterExportPlan>(result));
    const auto& plan = std::get<nudglet::diagnostics::PdfRasterExportPlan>(result);
    CHECK(plan.pages.size() > 1U);
    CHECK(plan.pages.size() <= options.maximum_pages);
    CHECK(plan.pages.front().source_y == 0U);
    CHECK(plan.pages.front().source_width == image.width);
    CHECK(plan.pages.back().source_y + plan.pages.back().source_height >= image.height);
    CHECK(plan.pages.front().content_width_points <= options.page_width_points - 2.0 * options.margin_points);
}

} // namespace
