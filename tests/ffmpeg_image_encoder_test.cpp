// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/ffmpeg_image_encoder.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

namespace {

std::uint32_t read_u32_be(const std::vector<std::uint8_t>& bytes, std::size_t offset) {
    return (static_cast<std::uint32_t>(bytes[offset]) << 24U) |
           (static_cast<std::uint32_t>(bytes[offset + 1U]) << 16U) |
           (static_cast<std::uint32_t>(bytes[offset + 2U]) << 8U) |
           static_cast<std::uint32_t>(bytes[offset + 3U]);
}

} // namespace

TEST_CASE("RGBA PNG encoding preserves dimensions and transparent pixels") {
    const std::array<std::uint8_t, 8U> pixels{255U, 0U, 0U, 255U, 0U, 255U, 0U, 0U};
    const nudglet::diagnostics::RgbaRasterView view{2U, 1U, 8U, pixels};
    const auto encoded = nudglet::diagnostics::encode_raster_png(view);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(encoded));
    const auto& bytes = std::get<std::vector<std::uint8_t>>(encoded);
    REQUIRE(bytes.size() >= 33U);
    constexpr std::array<std::uint8_t, 8U> signature{137U, 80U, 78U, 71U, 13U, 10U, 26U, 10U};
    CHECK(std::equal(signature.begin(), signature.end(), bytes.begin()));
    CHECK(read_u32_be(bytes, 16U) == 2U);
    CHECK(read_u32_be(bytes, 20U) == 1U);
    CHECK(bytes[25U] == 6U);
}

TEST_CASE("RGBA PNG encoding rejects incomplete or excessive buffers") {
    const std::array<std::uint8_t, 7U> short_pixels{};
    const nudglet::diagnostics::RgbaRasterView short_view{2U, 1U, 8U, short_pixels};
    CHECK(std::holds_alternative<nudglet::OperationError>(nudglet::diagnostics::encode_raster_png(short_view)));

    const std::array<std::uint8_t, 8U> pixels{};
    const nudglet::diagnostics::RgbaRasterView view{2U, 1U, 8U, pixels};
    CHECK(std::holds_alternative<nudglet::OperationError>(nudglet::diagnostics::encode_raster_png(view, 1U)));
}
