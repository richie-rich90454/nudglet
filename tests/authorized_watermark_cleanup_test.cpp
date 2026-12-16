// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/authorized_watermark_cleanup.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <variant>
#include <vector>

namespace {

using namespace nudglet::diagnostics;
using nudglet::OperationError;
using nudglet::OperationErrorCode;

struct RasterFixture {
    std::uint32_t width{5U};
    std::uint32_t height{5U};
    std::size_t stride{width * 3U + 7U};
    std::vector<std::uint8_t> rgb = std::vector<std::uint8_t>(stride * height, 0U);
    std::vector<std::uint8_t> alpha = std::vector<std::uint8_t>(width * height, 173U);

    RasterFixture() {
        for (std::uint32_t y = 0U; y < height; ++y) {
            for (std::uint32_t x = 0U; x < width; ++x) set_pixel(x, y, {100U, 100U, 100U});
        }
    }

    void set_pixel(std::uint32_t x, std::uint32_t y, std::array<std::uint8_t, 3U> color) {
        const auto offset = static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x) * 3U;
        std::copy(color.begin(), color.end(), rgb.begin() + static_cast<std::ptrdiff_t>(offset));
    }

    [[nodiscard]] std::array<std::uint8_t, 3U> pixel(std::uint32_t x, std::uint32_t y) const {
        const auto offset = static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x) * 3U;
        return {rgb[offset], rgb[offset + 1U], rgb[offset + 2U]};
    }

    [[nodiscard]] AuthorizedWatermarkRasterView view() const {
        return {width, height, stride, rgb, alpha};
    }
};

[[nodiscard]] std::vector<std::uint8_t> center_mask(std::uint32_t width = 5U,
                                                    std::uint32_t height = 5U,
                                                    std::uint8_t coverage = 255U) {
    std::vector<std::uint8_t> mask(static_cast<std::size_t>(width) * height, 0U);
    mask[static_cast<std::size_t>(height / 2U) * width + width / 2U] = coverage;
    return mask;
}

[[nodiscard]] AuthorizedWatermarkCleanupOptions authorized_options() {
    AuthorizedWatermarkCleanupOptions options;
    options.user_confirms_ownership_or_edit_permission = true;
    options.mask_dilation_radius = 0U;
    options.maximum_work_units = 100'000U;
    return options;
}

TEST_CASE("watermark cleanup requires explicit authority confirmation before editing") {
    RasterFixture raster;
    raster.set_pixel(2U, 2U, {255U, 0U, 0U});
    auto options = authorized_options();
    options.user_confirms_ownership_or_edit_permission = false;
    const auto result = cleanup_authorized_visible_watermark(raster.view(), center_mask(), options);
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(std::get<OperationError>(result).code == OperationErrorCode::permission_denied);
    CHECK(raster.pixel(2U, 2U) == std::array<std::uint8_t, 3U>{255U, 0U, 0U});
}

TEST_CASE("frontier inpainting repairs the manual region and supplies aligned before-after previews") {
    RasterFixture raster;
    raster.set_pixel(2U, 2U, {255U, 0U, 0U});
    const auto original = raster.rgb;
    auto options = authorized_options();
    options.method = AuthorizedWatermarkCleanupMethod::frontier_inpaint;
    const auto result = cleanup_authorized_visible_watermark(raster.view(), center_mask(), options);
    REQUIRE(std::holds_alternative<AuthorizedWatermarkCleanupResult>(result));
    const auto& repaired = std::get<AuthorizedWatermarkCleanupResult>(result);
    CHECK(repaired.width == raster.width);
    CHECK(repaired.height == raster.height);
    CHECK(repaired.rgb24_row_stride == raster.width * 3U);
    CHECK(repaired.repaired_pixel_count == 1U);
    CHECK(repaired.method == AuthorizedWatermarkCleanupMethod::frontier_inpaint);
    const auto center = (static_cast<std::size_t>(2U) * raster.width + 2U) * 3U;
    CHECK(repaired.rgb24[center] == 100U);
    CHECK(repaired.rgb24[center + 1U] == 100U);
    CHECK(repaired.rgb24[center + 2U] == 100U);
    CHECK(raster.rgb == original);
    CHECK(repaired.alpha8 == raster.alpha);
    CHECK(repaired.preview.width == 5U);
    CHECK(repaired.preview.height == 5U);
    CHECK(repaired.preview.before_rgba8.size() == 5U * 5U * 4U);
    CHECK(repaired.preview.after_rgba8.size() == repaired.preview.before_rgba8.size());
    const auto preview_center = (2U * 5U + 2U) * 4U;
    CHECK(repaired.preview.before_rgba8[preview_center] == 255U);
    CHECK(repaired.preview.after_rgba8[preview_center] == 100U);
    CHECK(repaired.preview.before_rgba8[preview_center + 3U] == 173U);
    CHECK(repaired.preview.after_rgba8[preview_center + 3U] == 173U);
    const auto untouched = (static_cast<std::size_t>(0U) * raster.width + 0U) * 3U;
    CHECK(std::equal(repaired.rgb24.begin() + static_cast<std::ptrdiff_t>(untouched),
                     repaired.rgb24.begin() + static_cast<std::ptrdiff_t>(untouched + 3U),
                     original.begin()));
}

TEST_CASE("soft mask coverage blends the repaired pixel and dilation exposes the applied area") {
    RasterFixture raster;
    raster.set_pixel(2U, 2U, {255U, 0U, 0U});
    auto soft_options = authorized_options();
    soft_options.method = AuthorizedWatermarkCleanupMethod::frontier_inpaint;
    const auto soft_result = cleanup_authorized_visible_watermark(raster.view(), center_mask(5U, 5U, 128U),
                                                                  soft_options);
    REQUIRE(std::holds_alternative<AuthorizedWatermarkCleanupResult>(soft_result));
    const auto& soft = std::get<AuthorizedWatermarkCleanupResult>(soft_result);
    CHECK(soft.rgb24[(2U * 5U + 2U) * 3U] > 100U);
    CHECK(soft.rgb24[(2U * 5U + 2U) * 3U] < 255U);

    auto dilated_options = authorized_options();
    dilated_options.method = AuthorizedWatermarkCleanupMethod::frontier_inpaint;
    dilated_options.mask_dilation_radius = 1U;
    const auto dilated_result = cleanup_authorized_visible_watermark(raster.view(), center_mask(), dilated_options);
    REQUIRE(std::holds_alternative<AuthorizedWatermarkCleanupResult>(dilated_result));
    const auto& dilated = std::get<AuthorizedWatermarkCleanupResult>(dilated_result);
    CHECK(dilated.repaired_pixel_count == 9U);
    CHECK(std::count_if(dilated.applied_mask.begin(), dilated.applied_mask.end(),
                        [](std::uint8_t value) { return value != 0U; }) == 9);
    CHECK(dilated.rgb24[(1U * 5U + 1U) * 3U] == 100U);
}

TEST_CASE("texture exemplar reconstructs from nearby unmasked texture") {
    RasterFixture raster;
    for (std::uint32_t y = 0U; y < raster.height; ++y) {
        for (std::uint32_t x = 0U; x < raster.width; ++x) {
            const auto shade = ((x + y) & 1U) == 0U ? 30U : 220U;
            raster.set_pixel(x, y, {static_cast<std::uint8_t>(shade), static_cast<std::uint8_t>(shade),
                                    static_cast<std::uint8_t>(shade)});
        }
    }
    raster.set_pixel(2U, 2U, {255U, 0U, 0U});
    auto options = authorized_options();
    options.method = AuthorizedWatermarkCleanupMethod::texture_exemplar;
    options.texture_patch_radius = 1U;
    options.texture_search_radius = 3U;
    const auto result = cleanup_authorized_visible_watermark(raster.view(), center_mask(), options);
    REQUIRE(std::holds_alternative<AuthorizedWatermarkCleanupResult>(result));
    const auto& repaired = std::get<AuthorizedWatermarkCleanupResult>(result);
    const auto red = repaired.rgb24[(2U * 5U + 2U) * 3U];
    CHECK((red == 30U || red == 220U));
    CHECK(repaired.method == AuthorizedWatermarkCleanupMethod::texture_exemplar);
}

TEST_CASE("harmonic diffusion interpolates a smooth region and leaves pixels outside the mask unchanged") {
    RasterFixture raster;
    raster.set_pixel(2U, 2U, {240U, 240U, 240U});
    const auto original_corner = raster.pixel(0U, 0U);
    auto options = authorized_options();
    options.method = AuthorizedWatermarkCleanupMethod::harmonic_diffusion;
    options.harmonic_iterations = 24U;
    const auto result = cleanup_authorized_visible_watermark(raster.view(), center_mask(), options);
    REQUIRE(std::holds_alternative<AuthorizedWatermarkCleanupResult>(result));
    const auto& repaired = std::get<AuthorizedWatermarkCleanupResult>(result);
    CHECK(repaired.rgb24[(2U * 5U + 2U) * 3U] == 100U);
    CHECK(repaired.rgb24[(2U * 5U + 2U) * 3U + 1U] == 100U);
    CHECK(repaired.rgb24[(2U * 5U + 2U) * 3U + 2U] == 100U);
    const auto corner = (0U * 5U + 0U) * 3U;
    CHECK(repaired.rgb24[corner] == original_corner[0]);
    CHECK(repaired.rgb24[corner + 1U] == original_corner[1]);
    CHECK(repaired.rgb24[corner + 2U] == original_corner[2]);
}

TEST_CASE("harmonic diffusion ignores hidden RGB values under fully transparent pixels") {
    RasterFixture raster;
    raster.alpha.assign(raster.width * raster.height, 255U);
    raster.alpha[2U * raster.width + 1U] = 0U;
    raster.set_pixel(1U, 2U, {255U, 0U, 255U});
    raster.set_pixel(2U, 2U, {240U, 240U, 240U});
    auto options = authorized_options();
    options.method = AuthorizedWatermarkCleanupMethod::harmonic_diffusion;
    options.harmonic_iterations = 8U;
    const auto result = cleanup_authorized_visible_watermark(raster.view(), center_mask(), options);
    REQUIRE(std::holds_alternative<AuthorizedWatermarkCleanupResult>(result));
    const auto& repaired = std::get<AuthorizedWatermarkCleanupResult>(result);
    const auto center = (2U * raster.width + 2U) * 3U;
    CHECK(repaired.rgb24[center] == 100U);
    CHECK(repaired.rgb24[center + 1U] == 100U);
    CHECK(repaired.rgb24[center + 2U] == 100U);
    CHECK(repaired.alpha8[2U * raster.width + 1U] == 0U);
}

TEST_CASE("cleanup rejects empty, truncated, full-image, and malformed masks") {
    RasterFixture raster;
    auto options = authorized_options();
    const std::vector<std::uint8_t> empty(raster.width * raster.height, 0U);
    CHECK(std::holds_alternative<OperationError>(
        cleanup_authorized_visible_watermark(raster.view(), empty, options)));
    const std::vector<std::uint8_t> short_mask(2U, 255U);
    CHECK(std::holds_alternative<OperationError>(
        cleanup_authorized_visible_watermark(raster.view(), short_mask, options)));
    const std::vector<std::uint8_t> full_mask(raster.width * raster.height, 255U);
    CHECK(std::holds_alternative<OperationError>(
        cleanup_authorized_visible_watermark(raster.view(), full_mask, options)));

    auto view = raster.view();
    view.rgb24 = view.rgb24.first(view.rgb24.size() - 1U);
    CHECK(std::holds_alternative<OperationError>(
        cleanup_authorized_visible_watermark(view, center_mask(), options)));
}

TEST_CASE("cleanup bounds image geometry, alpha, method, and requested work") {
    RasterFixture raster;
    auto options = authorized_options();
    options.maximum_work_units = 1U;
    CHECK(std::holds_alternative<OperationError>(
        cleanup_authorized_visible_watermark(raster.view(), center_mask(), options)));

    options = authorized_options();
    options.texture_search_radius = kAuthorizedWatermarkCleanupMaximumSearchRadius + 1U;
    CHECK(std::holds_alternative<OperationError>(
        cleanup_authorized_visible_watermark(raster.view(), center_mask(), options)));

    options = authorized_options();
    options.method = static_cast<AuthorizedWatermarkCleanupMethod>(255);
    CHECK(std::holds_alternative<OperationError>(
        cleanup_authorized_visible_watermark(raster.view(), center_mask(), options)));

    options = authorized_options();
    auto view = raster.view();
    view.alpha8 = view.alpha8.first(view.alpha8.size() - 1U);
    CHECK(std::holds_alternative<OperationError>(
        cleanup_authorized_visible_watermark(view, center_mask(), options)));
}

TEST_CASE("cleanup observes cancellation before starting work") {
    RasterFixture raster;
    std::stop_source stop;
    stop.request_stop();
    const auto result = cleanup_authorized_visible_watermark(raster.view(), center_mask(), authorized_options(),
                                                              stop.get_token());
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(std::get<OperationError>(result).code == OperationErrorCode::cancelled);
}

TEST_CASE("method names are stable for capability reports") {
    CHECK(std::string(to_string(AuthorizedWatermarkCleanupMethod::frontier_inpaint)) == "frontier_inpaint");
    CHECK(std::string(to_string(AuthorizedWatermarkCleanupMethod::texture_exemplar)) == "texture_exemplar");
    CHECK(std::string(to_string(AuthorizedWatermarkCleanupMethod::harmonic_diffusion)) == "harmonic_diffusion");
    CHECK(std::string(to_string(static_cast<AuthorizedWatermarkCleanupMethod>(99))) == "unknown");
}

} // namespace
