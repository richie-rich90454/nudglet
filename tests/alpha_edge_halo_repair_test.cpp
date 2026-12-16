// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/alpha_edge_halo_repair.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <variant>
#include <vector>

namespace {

using namespace nudglet::diagnostics;

struct SmallImage {
    std::uint32_t width{3U};
    std::uint32_t height{3U};
    std::vector<std::uint8_t> rgb = std::vector<std::uint8_t>(27U, 0U);
    std::vector<std::uint8_t> alpha = std::vector<std::uint8_t>(9U, 0U);

    SmallImage() {
        set_pixel(1U, 1U, {200U, 30U, 20U}, 255U);
        // This is approximately a half-transparent red pixel composited over white.
        set_pixel(2U, 1U, {228U, 143U, 138U}, 128U);
    }

    void set_pixel(std::uint32_t x, std::uint32_t y,
                   const std::array<std::uint8_t, 3U>& color, std::uint8_t opacity) {
        const auto pixel = static_cast<std::size_t>(y) * width + x;
        rgb[pixel * 3U] = color[0U];
        rgb[pixel * 3U + 1U] = color[1U];
        rgb[pixel * 3U + 2U] = color[2U];
        alpha[pixel] = opacity;
    }

    [[nodiscard]] AlphaEdgeRasterView view() const {
        return {width, height, static_cast<std::size_t>(width) * 3U, rgb, alpha};
    }
};

} // namespace

TEST_CASE("Alpha Edge Repair detects likely matte contamination and previews multiple backgrounds") {
    SmallImage source;
    const auto original_rgb = source.rgb;
    const auto original_alpha = source.alpha;

    const auto outcome = inspect_and_repair_alpha_edges(source.view());
    REQUIRE(std::holds_alternative<AlphaEdgeRepairResult>(outcome));
    const auto& result = std::get<AlphaEdgeRepairResult>(outcome);
    REQUIRE(result.report.source_pixels_decoded);
    REQUIRE(result.report.partial_alpha_pixels == 1U);
    REQUIRE(result.report.suspected_white_matte_pixels == 1U);
    REQUIRE(result.report.suspected_black_matte_pixels == 0U);
    REQUIRE(result.report.suspected_color_fringe_pixels == 1U);
    REQUIRE_FALSE(result.report.repair_applied);
    REQUIRE(result.previews[0U].background == AlphaEdgeBackground::light);
    REQUIRE(result.previews[1U].background == AlphaEdgeBackground::dark);
    REQUIRE(result.previews[2U].background == AlphaEdgeBackground::checkerboard);
    for (const auto& preview : result.previews) {
        REQUIRE(preview.width == source.width);
        REQUIRE(preview.height == source.height);
        REQUIRE(preview.rgb24.size() == static_cast<std::size_t>(preview.width) * preview.height * 3U);
    }
    REQUIRE(source.rgb == original_rgb);
    REQUIRE(source.alpha == original_alpha);
}

TEST_CASE("Alpha Edge Repair removes a caller-selected matte and preserves source alpha") {
    SmallImage source;
    AlphaEdgeRepairOptions options;
    options.known_matte = AlphaEdgeMatteColor{255U, 255U, 255U};

    const auto outcome = inspect_and_repair_alpha_edges(source.view(), options);
    REQUIRE(std::holds_alternative<AlphaEdgeRepairResult>(outcome));
    const auto& result = std::get<AlphaEdgeRepairResult>(outcome);
    const auto edge_offset = (static_cast<std::size_t>(1U) * source.width + 2U) * 3U;
    REQUIRE(result.report.repair_applied);
    REQUIRE(result.report.known_matte.has_value());
    REQUIRE(result.alpha8 == source.alpha);
    REQUIRE(result.rgb24[edge_offset] == 201U);
    // The header documents decontamination only as an estimate: with alpha/255 and
    // nearest rounding these are (143 - 127) * 255 / 128 = 31.875 -> 32 and
    // (138 - 127) * 255 / 128 = 21.914 -> 22.
    REQUIRE(result.rgb24[edge_offset + 1U] == 32U);
    REQUIRE(result.rgb24[edge_offset + 2U] == 22U);
    REQUIRE(source.rgb[edge_offset] == 228U);
}

TEST_CASE("Alpha Edge Repair unpremultiplies only when the caller selects premultiplied input") {
    SmallImage source;
    source.set_pixel(2U, 1U, {100U, 15U, 10U}, 128U);
    AlphaEdgeRepairOptions options;
    options.input_alpha_storage = AlphaEdgeStorage::premultiplied;

    const auto outcome = inspect_and_repair_alpha_edges(source.view(), options);
    REQUIRE(std::holds_alternative<AlphaEdgeRepairResult>(outcome));
    const auto& result = std::get<AlphaEdgeRepairResult>(outcome);
    const auto edge_offset = (static_cast<std::size_t>(1U) * source.width + 2U) * 3U;
    REQUIRE(result.report.input_alpha_storage == AlphaEdgeStorage::premultiplied);
    REQUIRE(result.report.suspected_premultiplied_pixels == 1U);
    REQUIRE(result.report.repair_applied);
    REQUIRE(result.rgb24[edge_offset] == 199U);
    REQUIRE(result.rgb24[edge_offset + 1U] == 30U);
    REQUIRE(result.rgb24[edge_offset + 2U] == 20U);
    REQUIRE(result.alpha8[(static_cast<std::size_t>(1U) * source.width) + 2U] == 128U);
}

TEST_CASE("Alpha Edge Repair bleeds visible edge color into transparent pixels without changing alpha") {
    const std::vector<std::uint8_t> rgb{70U, 20U, 10U, 0U, 0U, 0U};
    const std::vector<std::uint8_t> alpha{255U, 0U};
    const AlphaEdgeRasterView source{2U, 1U, 6U, rgb, alpha};
    AlphaEdgeRepairOptions options;
    options.transparent_color_bleed_radius = 1U;

    const auto outcome = inspect_and_repair_alpha_edges(source, options);
    REQUIRE(std::holds_alternative<AlphaEdgeRepairResult>(outcome));
    const auto& result = std::get<AlphaEdgeRepairResult>(outcome);
    REQUIRE(result.report.repair_applied);
    REQUIRE(result.rgb24 == std::vector<std::uint8_t>{70U, 20U, 10U, 70U, 20U, 10U});
    REQUIRE(result.alpha8 == alpha);
}

TEST_CASE("Alpha Edge Repair rejects malformed image planes and honors cancellation") {
    SmallImage source;
    auto malformed = source.view();
    malformed.rgb24_row_stride = 1U;
    const auto invalid_result = inspect_and_repair_alpha_edges(malformed);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(invalid_result));

    std::stop_source stop;
    stop.request_stop();
    const auto cancelled_result = inspect_and_repair_alpha_edges(source.view(), {}, stop.get_token());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(cancelled_result));
    REQUIRE(std::get<nudglet::OperationError>(cancelled_result).code ==
            nudglet::OperationErrorCode::cancelled);
}
