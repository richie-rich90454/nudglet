// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/screen_to_table_extractor.h"
#include "nudglet/platform/screen_table_tesseract_ocr.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::diagnostics::ScreenTableImageView;
using nudglet::diagnostics::ScreenTableRect;
using nudglet::diagnostics::copy_screen_table_rgb24_crop;

TEST_CASE("Screen-to-table OCR crop copies only the selected RGB24 pixels and removes source padding") {
    constexpr std::uint32_t width = 4U;
    constexpr std::uint32_t height = 3U;
    constexpr std::size_t stride = 16U;
    std::vector<std::uint8_t> source(stride * height, 0xeeU);
    for (std::uint32_t y = 0U; y < height; ++y) {
        for (std::uint32_t x = 0U; x < width; ++x) {
            const auto offset = static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x) * 3U;
            source[offset] = static_cast<std::uint8_t>(10U * y + x);
            source[offset + 1U] = static_cast<std::uint8_t>(10U * y + x + 1U);
            source[offset + 2U] = static_cast<std::uint8_t>(10U * y + x + 2U);
        }
    }

    const auto copied = copy_screen_table_rgb24_crop(
        ScreenTableImageView{source, width, height, stride}, ScreenTableRect{1U, 1U, 2U, 2U});
    REQUIRE(std::holds_alternative<nudglet::diagnostics::ScreenTableRgb24Crop>(copied));
    const auto& crop = std::get<nudglet::diagnostics::ScreenTableRgb24Crop>(copied);
    CHECK(crop.width == 2U);
    CHECK(crop.height == 2U);
    CHECK(crop.row_stride == 6U);
    CHECK(crop.rgb24 == std::vector<std::uint8_t>{11U, 12U, 13U, 12U, 13U, 14U,
                                                  21U, 22U, 23U, 22U, 23U, 24U});
}

TEST_CASE("Screen-to-table OCR crop enforces geometry, backing-buffer, and worker-sized limits") {
    constexpr std::uint32_t width = 8U;
    constexpr std::uint32_t height = 6U;
    std::vector<std::uint8_t> source(static_cast<std::size_t>(width) * height * 3U, 0U);
    const ScreenTableImageView image{source, width, height, static_cast<std::size_t>(width) * 3U};

    CHECK(std::holds_alternative<nudglet::OperationError>(
        copy_screen_table_rgb24_crop(image, ScreenTableRect{7U, 0U, 2U, 1U})));
    CHECK(std::holds_alternative<nudglet::OperationError>(
        copy_screen_table_rgb24_crop(image, ScreenTableRect{0U, 0U, 4U, 4U}, 3U)));
    CHECK(std::holds_alternative<nudglet::OperationError>(
        copy_screen_table_rgb24_crop(image, ScreenTableRect{0U, 0U, 4U, 4U},
                                     nudglet::diagnostics::kScreenTableHardMaximumDimension, 8U)));

    auto truncated = image;
    truncated.rgb24 = std::span<const std::uint8_t>(source.data(), source.size() - 1U);
    CHECK(std::holds_alternative<nudglet::OperationError>(
        copy_screen_table_rgb24_crop(truncated, ScreenTableRect{0U, 0U, width, height})));
}

TEST_CASE("Screen-to-table local OCR provider rejects absent and duplicate language configuration") {
    nudglet::platform::ScreenTableLocalOcrOptions absent;
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::platform::ScreenTableLocalOcrProvider::create(std::move(absent))));

    nudglet::platform::ScreenTableLocalOcrOptions duplicate;
    duplicate.tessdata_directory = std::filesystem::temp_directory_path();
    duplicate.selected_languages = {"eng", "eng"};
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::platform::ScreenTableLocalOcrProvider::create(std::move(duplicate))));
}

} // namespace
