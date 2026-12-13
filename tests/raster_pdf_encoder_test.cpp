// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/raster_pdf_encoder.h"

#include <catch2/catch_test_macros.hpp>
#include <zlib.h>

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::diagnostics::RasterPdfEncoderOptions;
using nudglet::diagnostics::RasterPdfPageView;
using nudglet::diagnostics::encode_raster_pdf;

[[nodiscard]] std::vector<std::uint8_t> decode_first_image_stream(std::span<const std::uint8_t> pdf) {
    const std::string_view text(reinterpret_cast<const char*>(pdf.data()), pdf.size());
    const auto filter = text.find("/Filter /FlateDecode /Length ");
    if (filter == std::string_view::npos) return {};
    const auto length_start = filter + std::string_view("/Filter /FlateDecode /Length ").size();
    const auto marker = text.find(" 0 R >>\nstream\n", length_start);
    if (marker == std::string_view::npos) return {};
    std::size_t length_object{};
    const auto parsed_object = std::from_chars(text.data() + length_start, text.data() + marker, length_object);
    if (parsed_object.ec != std::errc{} || parsed_object.ptr != text.data() + marker) return {};
    const auto length_object_header = std::to_string(length_object) + " 0 obj\n";
    const auto length_object_position = text.find(length_object_header);
    if (length_object_position == std::string_view::npos) return {};
    const auto length_value_start = length_object_position + length_object_header.size();
    const auto length_value_end = text.find("\nendobj\n", length_value_start);
    if (length_value_end == std::string_view::npos) return {};
    std::size_t length{};
    const auto parsed_length = std::from_chars(text.data() + length_value_start,
                                               text.data() + length_value_end, length);
    if (parsed_length.ec != std::errc{} || parsed_length.ptr != text.data() + length_value_end) return {};
    const auto stream_start = marker + std::string_view(" 0 R >>\nstream\n").size();
    if (stream_start > pdf.size() || length > pdf.size() - stream_start) return {};
    std::vector<std::uint8_t> decoded(6U);
    uLongf decoded_size = static_cast<uLongf>(decoded.size());
    const auto status = uncompress(decoded.data(), &decoded_size, pdf.data() + stream_start,
                                   static_cast<uLong>(length));
    if (status != Z_OK || decoded_size != decoded.size()) return {};
    return decoded;
}

} // namespace

TEST_CASE("Raster PDF encoder writes a bounded lossless page and composites alpha", "[raster-pdf]") {
    const std::array<std::uint8_t, 8U> pixels{
        255U, 0U, 0U, 0U,
        0U, 100U, 200U, 128U};
    const std::array<RasterPdfPageView, 1U> pages{{RasterPdfPageView{
        pixels, 2U, 1U, 8U, 0U, 0U, 2U, 1U,
        612.0, 792.0, 36.0, 36.0, 540.0, 270.0}}};
    RasterPdfEncoderOptions options;
    options.opaque_background = {10U, 20U, 30U};

    const auto encoded = encode_raster_pdf(pages, options);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(encoded));
    const auto& pdf = std::get<std::vector<std::uint8_t>>(encoded);
    REQUIRE(pdf.size() > 15U);
    REQUIRE(std::string_view(reinterpret_cast<const char*>(pdf.data()), 8U) == "%PDF-1.7");
    const std::string_view text(reinterpret_cast<const char*>(pdf.data()), pdf.size());
    REQUIRE(text.find("/Count 1 /Kids [3 0 R ") != std::string_view::npos);
    REQUIRE(text.find("/Filter /FlateDecode") != std::string_view::npos);
    const auto decoded = decode_first_image_stream(pdf);
    REQUIRE((decoded == std::vector<std::uint8_t>{255U, 255U, 255U, 5U, 60U, 115U}));
}

TEST_CASE("Raster PDF encoder supports multiple page references", "[raster-pdf]") {
    const std::array<std::uint8_t, 4U> pixel{1U, 2U, 3U, 255U};
    const std::array<RasterPdfPageView, 2U> pages{{
        RasterPdfPageView{pixel, 1U, 1U, 4U, 0U, 0U, 1U, 1U,
                          612.0, 792.0, 0.0, 0.0, 612.0, 792.0},
        RasterPdfPageView{pixel, 1U, 1U, 4U, 0U, 0U, 1U, 1U,
                          612.0, 792.0, 0.0, 0.0, 612.0, 792.0}}};

    const auto encoded = encode_raster_pdf(pages);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(encoded));
    const auto& pdf = std::get<std::vector<std::uint8_t>>(encoded);
    const std::string_view text(reinterpret_cast<const char*>(pdf.data()), pdf.size());
    REQUIRE(text.find("/Count 2 /Kids [3 0 R 7 0 R ") != std::string_view::npos);
    REQUIRE(text.find("/MediaBox [0 0 612 792]") != std::string_view::npos);
}

TEST_CASE("Raster PDF encoder rejects invalid slices, output overflow, and cancellation", "[raster-pdf]") {
    const std::array<std::uint8_t, 4U> pixel{1U, 2U, 3U, 255U};
    auto page = RasterPdfPageView{pixel, 1U, 1U, 4U, 1U, 0U, 1U, 1U,
                                  612.0, 792.0, 0.0, 0.0, 612.0, 792.0};
    auto invalid = encode_raster_pdf(std::span<const RasterPdfPageView>(&page, 1U));
    REQUIRE(std::holds_alternative<OperationError>(invalid));

    page.source_x = 0U;
    RasterPdfEncoderOptions small_limit;
    small_limit.maximum_output_bytes = 32U;
    auto too_small = encode_raster_pdf(std::span<const RasterPdfPageView>(&page, 1U), small_limit);
    REQUIRE(std::holds_alternative<OperationError>(too_small));

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto stopped = encode_raster_pdf(std::span<const RasterPdfPageView>(&page, 1U), {},
                                           cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(stopped));
    REQUIRE(std::get<OperationError>(stopped).code == nudglet::OperationErrorCode::cancelled);
}
