// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/document_photo_rectifier.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::DocumentPhotoOrientation;
using nudglet::diagnostics::DocumentPhotoCornerDetection;
using nudglet::diagnostics::DocumentPhotoCornerDetectionOptions;
using nudglet::diagnostics::DocumentPhotoPoint;
using nudglet::diagnostics::DocumentPhotoQuadrilateral;
using nudglet::diagnostics::DocumentPhotoRasterView;
using nudglet::diagnostics::DocumentPhotoRectifierOptions;
using nudglet::diagnostics::DocumentPhotoRectifierResult;
using nudglet::diagnostics::rectify_document_photo;
using nudglet::diagnostics::detect_document_photo_quadrilateral;
using nudglet::diagnostics::encode_document_photo_preview_ppm;

DocumentPhotoRectifierResult result_of(const OperationResult<DocumentPhotoRectifierResult>& result) {
    REQUIRE(std::holds_alternative<DocumentPhotoRectifierResult>(result));
    return std::get<DocumentPhotoRectifierResult>(result);
}

OperationError error_of(const OperationResult<DocumentPhotoRectifierResult>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::vector<std::uint8_t> coordinate_image(std::uint32_t width, std::uint32_t height) {
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 3U);
    for (std::uint32_t y = 0U; y < height; ++y) {
        for (std::uint32_t x = 0U; x < width; ++x) {
            const auto offset = (static_cast<std::size_t>(y) * width + x) * 3U;
            pixels[offset] = static_cast<std::uint8_t>(x * 5U);
            pixels[offset + 1U] = static_cast<std::uint8_t>(y * 8U);
            pixels[offset + 2U] = 100U;
        }
    }
    return pixels;
}

TEST_CASE("Document rectifier produces a perspective-corrected RGB preview from selected corners") {
    constexpr std::uint32_t width = 32U;
    constexpr std::uint32_t height = 24U;
    const auto pixels = coordinate_image(width, height);
    const auto original = pixels;
    const DocumentPhotoRasterView image{pixels, width, height, static_cast<std::size_t>(width) * 3U};
    const DocumentPhotoQuadrilateral corners{{
        DocumentPhotoPoint{3.0, 2.0}, DocumentPhotoPoint{27.0, 4.0},
        DocumentPhotoPoint{25.0, 20.0}, DocumentPhotoPoint{5.0, 21.0},
    }};

    const auto result = result_of(rectify_document_photo(image, corners));
    CHECK(result.preview.width >= 20U);
    CHECK(result.preview.height >= 15U);
    CHECK(result.preview.row_stride == static_cast<std::size_t>(result.preview.width) * 3U);
    CHECK(result.preview.rgb24.size() == result.preview.row_stride * result.preview.height);
    CHECK(result.preview.rgb24[0U] == 15U);
    CHECK(result.preview.rgb24[1U] == 16U);
    const auto bottom_right = (static_cast<std::size_t>(result.preview.height - 1U) * result.preview.row_stride) +
                             static_cast<std::size_t>(result.preview.width - 1U) * 3U;
    CHECK(result.preview.rgb24[bottom_right] == 125U);
    CHECK(result.preview.rgb24[bottom_right + 1U] == 160U);
    CHECK(result.metadata.source_width == width);
    CHECK(result.metadata.source_height == height);
    CHECK(result.metadata.preview_width == result.preview.width);
    CHECK(result.metadata.preview_height == result.preview.height);
    CHECK(result.metadata.selected_corners.corners[2U].x == 25.0);
    CHECK(result.metadata.perspective_corrected);
    CHECK_FALSE(result.metadata.orientation_corrected);
    CHECK_FALSE(result.metadata.curvature_corrected);
    CHECK(result.metadata.review_recommended);
    CHECK(pixels == original);
}

TEST_CASE("Document rectifier applies explicit quarter-turn orientation") {
    constexpr std::uint32_t width = 24U;
    constexpr std::uint32_t height = 20U;
    const auto pixels = coordinate_image(width, height);
    const DocumentPhotoRasterView image{pixels, width, height, static_cast<std::size_t>(width) * 3U};
    const DocumentPhotoQuadrilateral corners{{
        DocumentPhotoPoint{2.0, 2.0}, DocumentPhotoPoint{21.0, 2.0},
        DocumentPhotoPoint{21.0, 17.0}, DocumentPhotoPoint{2.0, 17.0},
    }};
    DocumentPhotoRectifierOptions options;
    options.orientation = DocumentPhotoOrientation::clockwise_90;

    const auto result = result_of(rectify_document_photo(image, corners, options));
    CHECK(result.preview.width == 15U);
    CHECK(result.preview.height == 19U);
    CHECK(result.preview.rgb24[0U] == 10U);
    CHECK(result.preview.rgb24[1U] == 136U);
    CHECK(result.metadata.orientation == DocumentPhotoOrientation::clockwise_90);
    CHECK(result.metadata.orientation_corrected);
}

TEST_CASE("Document rectifier applies bounded independent inward page-edge sag") {
    constexpr std::uint32_t width = 64U;
    constexpr std::uint32_t height = 48U;
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 3U);
    for (std::uint32_t y = 0U; y < height; ++y) {
        for (std::uint32_t x = 0U; x < width; ++x) {
            const auto offset = (static_cast<std::size_t>(y) * width + x) * 3U;
            pixels[offset] = static_cast<std::uint8_t>(x);
            pixels[offset + 1U] = static_cast<std::uint8_t>(y * 3U);
            pixels[offset + 2U] = 90U;
        }
    }
    const DocumentPhotoRasterView image{pixels, width, height, static_cast<std::size_t>(width) * 3U};
    const DocumentPhotoQuadrilateral corners{{
        DocumentPhotoPoint{1.0, 1.0}, DocumentPhotoPoint{62.0, 1.0},
        DocumentPhotoPoint{62.0, 46.0}, DocumentPhotoPoint{1.0, 46.0},
    }};
    const auto uncorrected = result_of(rectify_document_photo(image, corners));
    DocumentPhotoRectifierOptions options;
    options.top_edge_sag_fraction = 0.10;
    options.bottom_edge_sag_fraction = 0.05;
    const auto corrected = result_of(rectify_document_photo(image, corners, options));
    const auto middle_x = static_cast<std::size_t>(corrected.preview.width / 2U);
    const auto top_offset = middle_x * 3U + 1U;
    const auto bottom_offset = static_cast<std::size_t>(corrected.preview.height - 1U) * corrected.preview.row_stride +
                               middle_x * 3U + 1U;
    const auto plain_top = middle_x * 3U + 1U;
    const auto plain_bottom = static_cast<std::size_t>(uncorrected.preview.height - 1U) * uncorrected.preview.row_stride +
                              middle_x * 3U + 1U;
    CHECK(corrected.metadata.curvature_corrected);
    CHECK(corrected.metadata.top_edge_sag_fraction == 0.10);
    CHECK(corrected.metadata.bottom_edge_sag_fraction == 0.05);
    CHECK(corrected.preview.rgb24[top_offset] > uncorrected.preview.rgb24[plain_top] + 5U);
    CHECK(corrected.preview.rgb24[bottom_offset] + 3U < uncorrected.preview.rgb24[plain_bottom]);
    CHECK(corrected.metadata.review_recommended);
}

TEST_CASE("Document rectifier optionally normalizes paper and cleans near-white background") {
    constexpr std::uint32_t width = 48U;
    constexpr std::uint32_t height = 40U;
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 3U, 238U);
    for (std::uint32_t y = 15U; y < 24U; ++y) {
        for (std::uint32_t x = 10U; x < 35U; ++x) {
            const auto offset = (static_cast<std::size_t>(y) * width + x) * 3U;
            pixels[offset] = 20U;
            pixels[offset + 1U] = 20U;
            pixels[offset + 2U] = 20U;
        }
    }
    const DocumentPhotoRasterView image{pixels, width, height, static_cast<std::size_t>(width) * 3U};
    const DocumentPhotoQuadrilateral corners{{
        DocumentPhotoPoint{1.0, 1.0}, DocumentPhotoPoint{46.0, 1.0},
        DocumentPhotoPoint{46.0, 38.0}, DocumentPhotoPoint{1.0, 38.0},
    }};
    DocumentPhotoRectifierOptions options;
    options.illumination_correction_strength = 0.5;
    options.background_whiten_threshold = 238U;

    const auto result = result_of(rectify_document_photo(image, corners, options));
    CHECK(result.metadata.illumination_corrected);
    CHECK(result.metadata.background_cleanup_applied);
    CHECK(result.preview.rgb24[0U] == 255U);
    CHECK(result.preview.rgb24[1U] == 255U);
    CHECK(result.preview.rgb24[2U] == 255U);
    const auto text_offset = (static_cast<std::size_t>(14U) * result.preview.row_stride + 10U * 3U);
    CHECK(result.preview.rgb24[text_offset] < 80U);
}

TEST_CASE("Document rectifier rejects invalid quads, raster layouts, and limits") {
    constexpr std::uint32_t width = 20U;
    constexpr std::uint32_t height = 20U;
    const auto pixels = coordinate_image(width, height);
    const DocumentPhotoRasterView image{pixels, width, height, static_cast<std::size_t>(width) * 3U};
    const DocumentPhotoQuadrilateral valid{{
        DocumentPhotoPoint{1.0, 1.0}, DocumentPhotoPoint{18.0, 1.0},
        DocumentPhotoPoint{18.0, 18.0}, DocumentPhotoPoint{1.0, 18.0},
    }};
    auto crossed = valid;
    crossed.corners[1U] = {1.0, 18.0};
    CHECK(error_of(rectify_document_photo(image, crossed)).code == OperationErrorCode::invalid_input);

    const DocumentPhotoRasterView short_stride{pixels, width, height, 3U};
    CHECK(error_of(rectify_document_photo(short_stride, valid)).code == OperationErrorCode::invalid_input);

    DocumentPhotoRectifierOptions limited;
    limited.maximum_output_bytes = 64U;
    CHECK(error_of(rectify_document_photo(image, valid, limited)).code == OperationErrorCode::invalid_input);
    limited.maximum_output_bytes = nudglet::diagnostics::kDocumentPhotoRectifierMaximumBytes;
    limited.illumination_correction_strength = 0.9;
    CHECK(error_of(rectify_document_photo(image, valid, limited)).code == OperationErrorCode::invalid_input);
    limited.illumination_correction_strength = 0.0;
    limited.top_edge_sag_fraction = 0.16;
    CHECK(error_of(rectify_document_photo(image, valid, limited)).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Document rectifier honors cancellation") {
    constexpr std::uint32_t width = 12U;
    constexpr std::uint32_t height = 12U;
    const auto pixels = coordinate_image(width, height);
    const DocumentPhotoRasterView image{pixels, width, height, static_cast<std::size_t>(width) * 3U};
    const DocumentPhotoQuadrilateral corners{{
        DocumentPhotoPoint{1.0, 1.0}, DocumentPhotoPoint{10.0, 1.0},
        DocumentPhotoPoint{10.0, 10.0}, DocumentPhotoPoint{1.0, 10.0},
    }};
    std::stop_source cancellation;
    cancellation.request_stop();
    CHECK(error_of(rectify_document_photo(image, corners, {}, cancellation.get_token())).code ==
          OperationErrorCode::cancelled);
}

TEST_CASE("Document corner detection suggests a reviewable four-sided page boundary") {
    constexpr std::uint32_t width = 180U;
    constexpr std::uint32_t height = 140U;
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 3U, 28U);
    for (std::uint32_t y = 24U; y <= 116U; ++y) {
        const double t = static_cast<double>(y - 24U) / 92.0;
        const auto left = static_cast<std::uint32_t>(std::lround(38.0 + (25.0 - 38.0) * t));
        const auto right = static_cast<std::uint32_t>(std::lround(139.0 + (151.0 - 139.0) * t));
        for (std::uint32_t x = left; x <= right; ++x) {
            const auto offset = (static_cast<std::size_t>(y) * width + x) * 3U;
            pixels[offset] = 238U; pixels[offset + 1U] = 238U; pixels[offset + 2U] = 238U;
        }
    }
    const DocumentPhotoRasterView image{pixels, width, height, static_cast<std::size_t>(width) * 3U};

    const auto result = detect_document_photo_quadrilateral(image);
    REQUIRE(std::holds_alternative<DocumentPhotoCornerDetection>(result));
    const auto& detection = std::get<DocumentPhotoCornerDetection>(result);
    CHECK(detection.review_required);
    CHECK(detection.confidence > 0.0);
    CHECK(detection.confidence <= 1.0);
    CHECK(detection.edge_support > 0.0);
    CHECK(detection.quadrilateral.corners[0U].x >= 25.0);
    CHECK(detection.quadrilateral.corners[0U].x <= 52.0);
    CHECK(detection.quadrilateral.corners[0U].y >= 12.0);
    CHECK(detection.quadrilateral.corners[0U].y <= 40.0);
    CHECK(detection.quadrilateral.corners[2U].x >= 120.0);
    CHECK(detection.quadrilateral.corners[2U].x <= 160.0);
    CHECK(detection.quadrilateral.corners[2U].y >= 98.0);
    CHECK(detection.quadrilateral.corners[2U].y <= 132.0);
}

TEST_CASE("Document corner detection rejects featureless images and remains cancellable") {
    constexpr std::uint32_t width = 48U;
    constexpr std::uint32_t height = 40U;
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 3U, 128U);
    const DocumentPhotoRasterView image{pixels, width, height, static_cast<std::size_t>(width) * 3U};
    const auto no_edges = detect_document_photo_quadrilateral(image);
    REQUIRE(std::holds_alternative<OperationError>(no_edges));
    CHECK(std::get<OperationError>(no_edges).code == OperationErrorCode::unsupported);

    DocumentPhotoCornerDetectionOptions invalid_options;
    invalid_options.maximum_analysis_dimension = 64U;
    const auto invalid = detect_document_photo_quadrilateral(image, invalid_options);
    REQUIRE(std::holds_alternative<OperationError>(invalid));
    CHECK(std::get<OperationError>(invalid).code == OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto stopped = detect_document_photo_quadrilateral(image, {}, cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(stopped));
    CHECK(std::get<OperationError>(stopped).code == OperationErrorCode::cancelled);
}

TEST_CASE("Rectified document preview encodes to bounded packed binary PPM") {
    const nudglet::diagnostics::RectifiedDocumentPreview preview{
        2U, 2U, 8U, {1U, 2U, 3U, 4U, 5U, 6U, 99U, 99U,
                     21U, 22U, 23U, 24U, 25U, 26U, 99U, 99U}};
    const auto encoded = encode_document_photo_preview_ppm(preview);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(encoded));
    const auto& bytes = std::get<std::vector<std::uint8_t>>(encoded);
    const std::string header = "P6\n2 2\n255\n";
    REQUIRE(bytes.size() == header.size() + 12U);
    CHECK(std::equal(header.begin(), header.end(), bytes.begin()));
    CHECK(bytes[header.size()] == 1U);
    CHECK(bytes[header.size() + 6U] == 21U);

    const auto limited = encode_document_photo_preview_ppm(preview, header.size() + 11U);
    CHECK(std::holds_alternative<OperationError>(limited));
    std::stop_source cancellation;
    cancellation.request_stop();
    const auto stopped = encode_document_photo_preview_ppm(preview,
        nudglet::diagnostics::kDocumentPhotoRectifierMaximumPreviewBytes, cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(stopped));
    CHECK(std::get<OperationError>(stopped).code == OperationErrorCode::cancelled);
}

} // namespace
