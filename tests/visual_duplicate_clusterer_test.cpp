// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/visual_duplicate_clusterer.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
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
using nudglet::diagnostics::VisualDuplicateClassification;
using nudglet::diagnostics::VisualDuplicateOptions;
using nudglet::diagnostics::VisualDuplicateRaster;
using nudglet::diagnostics::VisualDuplicateReport;
using nudglet::diagnostics::cluster_visual_duplicates;

VisualDuplicateReport report_of(const OperationResult<VisualDuplicateReport>& result) {
    REQUIRE(std::holds_alternative<VisualDuplicateReport>(result));
    return std::get<VisualDuplicateReport>(result);
}

OperationError error_of(const OperationResult<VisualDuplicateReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::vector<std::uint8_t> patterned_image(std::uint32_t width, std::uint32_t height,
                                         std::uint8_t brightness_offset = 0U) {
    std::vector<std::uint8_t> pixels(static_cast<std::size_t>(width) * height * 3U);
    for (std::uint32_t y = 0U; y < height; ++y) {
        for (std::uint32_t x = 0U; x < width; ++x) {
            const auto tile = ((x / 8U + y / 6U) % 2U) * 31U;
            const auto red = static_cast<std::uint8_t>(42U + ((x * 5U + y * 3U + tile) % 150U));
            const auto green = static_cast<std::uint8_t>(35U + ((x * 3U + y * 7U + tile) % 155U));
            const auto blue = static_cast<std::uint8_t>(40U + ((x * 9U + y * 2U + tile) % 160U));
            const auto offset = (static_cast<std::size_t>(y) * width + x) * 3U;
            pixels[offset] = static_cast<std::uint8_t>(red + brightness_offset);
            pixels[offset + 1U] = static_cast<std::uint8_t>(green + brightness_offset);
            pixels[offset + 2U] = static_cast<std::uint8_t>(blue + brightness_offset);
        }
    }
    return pixels;
}

TEST_CASE("Visual duplicate fingerprints are deterministic and group a brightness-shifted copy") {
    constexpr std::uint32_t width = 64U;
    constexpr std::uint32_t height = 48U;
    const auto original = patterned_image(width, height);
    const auto adjusted = patterned_image(width, height, 1U);
    REQUIRE(original != adjusted);
    const std::array<VisualDuplicateRaster, 2U> images{{
        {"original", original, width, height, static_cast<std::size_t>(width) * 3U},
        {"brightness-adjusted", adjusted, width, height, static_cast<std::size_t>(width) * 3U},
    }};

    const auto first = report_of(cluster_visual_duplicates(images));
    const auto repeated = report_of(cluster_visual_duplicates(images));
    REQUIRE(first.images.size() == 2U);
    REQUIRE(repeated.images.size() == 2U);
    for (std::size_t image = 0U; image < first.images.size(); ++image) {
        CHECK(first.images[image].fingerprints == repeated.images[image].fingerprints);
        CHECK(first.images[image].low_detail == repeated.images[image].low_detail);
    }
    REQUIRE(first.candidate_pairs.size() == 1U);
    CHECK(first.candidate_pairs[0U].hamming_distance == 0U);
    CHECK(first.candidate_pairs[0U].classification == VisualDuplicateClassification::likely_match);
    CHECK(first.likely_pair_count == 1U);
    CHECK(first.uncertain_pair_count == 0U);
    REQUIRE(first.clusters.size() == 1U);
    REQUIRE(first.clusters[0U].image_indexes.size() == 2U);
    CHECK(first.clusters[0U].image_indexes[0U] == 0U);
    CHECK(first.clusters[0U].image_indexes[1U] == 1U);
    REQUIRE(first.clusters[0U].likely_pair_indexes.size() == 1U);
    CHECK(first.clusters[0U].likely_pair_indexes[0U] == 0U);
    CHECK_FALSE(first.clusters_may_be_incomplete);
}

TEST_CASE("Visual duplicate fingerprints label flat-image collisions as uncertain") {
    constexpr std::uint32_t width = 40U;
    constexpr std::uint32_t height = 24U;
    std::vector<std::uint8_t> flat_a(static_cast<std::size_t>(width) * height * 3U, 128U);
    std::vector<std::uint8_t> flat_b(flat_a.size(), 129U);
    const std::array<VisualDuplicateRaster, 2U> images{{
        {"flat-a", flat_a, width, height, static_cast<std::size_t>(width) * 3U},
        {"flat-b", flat_b, width, height, static_cast<std::size_t>(width) * 3U},
    }};

    const auto report = report_of(cluster_visual_duplicates(images));
    REQUIRE(report.images.size() == 2U);
    CHECK(report.images[0U].low_detail);
    CHECK(report.images[1U].low_detail);
    REQUIRE(report.candidate_pairs.size() == 1U);
    CHECK(report.candidate_pairs[0U].hamming_distance == 0U);
    CHECK(report.candidate_pairs[0U].classification == VisualDuplicateClassification::uncertain_match);
    CHECK(report.uncertain_pair_count == 1U);
    CHECK(report.clusters.empty());
}

TEST_CASE("Visual duplicate analysis rejects bad raster layouts and source identities") {
    const std::vector<std::uint8_t> too_short(5U, 0U);
    const std::array<VisualDuplicateRaster, 1U> short_input{{
        {"short", too_short, 2U, 2U, 6U},
    }};
    CHECK(error_of(cluster_visual_duplicates(short_input)).code == OperationErrorCode::invalid_input);

    const std::array<VisualDuplicateRaster, 1U> oversized{{
        {"large", too_short, nudglet::diagnostics::kVisualDuplicateHardMaximumDimension + 1U,
         1U, 0U},
    }};
    CHECK(error_of(cluster_visual_duplicates(oversized)).code == OperationErrorCode::invalid_input);

    const std::vector<std::uint8_t> pixels(12U * 12U * 3U, 127U);
    const std::array<VisualDuplicateRaster, 2U> repeated_reference{{
        {"same-reference", pixels, 12U, 12U, 36U},
        {"same-reference", pixels, 12U, 12U, 36U},
    }};
    CHECK(error_of(cluster_visual_duplicates(repeated_reference)).code == OperationErrorCode::invalid_input);

    VisualDuplicateOptions limited;
    limited.maximum_total_pixels = 100U;
    const std::array<VisualDuplicateRaster, 1U> over_total{{
        {"over-total", pixels, 12U, 12U, 36U},
    }};
    CHECK(error_of(cluster_visual_duplicates(over_total, limited)).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Visual duplicate analysis honors cancellation and pair-work limits") {
    constexpr std::uint32_t width = 32U;
    constexpr std::uint32_t height = 24U;
    const auto first = patterned_image(width, height);
    const auto second = patterned_image(width, height, 1U);
    const auto third = patterned_image(width, height, 2U);
    const std::array<VisualDuplicateRaster, 3U> images{{
        {"first", first, width, height, static_cast<std::size_t>(width) * 3U},
        {"second", second, width, height, static_cast<std::size_t>(width) * 3U},
        {"third", third, width, height, static_cast<std::size_t>(width) * 3U},
    }};

    std::stop_source stop;
    stop.request_stop();
    CHECK(error_of(cluster_visual_duplicates(images, {}, stop.get_token())).code ==
          OperationErrorCode::cancelled);

    VisualDuplicateOptions comparison_limit;
    comparison_limit.maximum_pair_comparisons = 1U;
    const auto partially_compared = report_of(cluster_visual_duplicates(images, comparison_limit));
    CHECK(partially_compared.pair_comparisons == 1U);
    CHECK(partially_compared.pair_comparisons_truncated);
    CHECK(partially_compared.clusters_may_be_incomplete);

    VisualDuplicateOptions result_limit;
    result_limit.maximum_candidate_pairs = 1U;
    const auto pair_limited = report_of(cluster_visual_duplicates(images, result_limit));
    CHECK(pair_limited.candidate_pairs.size() == 1U);
    CHECK(pair_limited.candidate_pairs_truncated);
    CHECK(pair_limited.clusters_may_be_incomplete);
}

} // namespace
