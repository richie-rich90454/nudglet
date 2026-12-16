// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/image_color_profile_doctor.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <zlib.h>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::ImageColorProfileReport;
using nudglet::diagnostics::ImageColorProfileRgbResult;
using nudglet::diagnostics::ImageColorProfileRgbView;
using nudglet::diagnostics::ImageColorSpace;
using nudglet::diagnostics::ImageEmbeddedIccContainer;
using nudglet::diagnostics::ImageEmbeddedIccProfile;
using nudglet::diagnostics::convert_image_color_profile_rgb;
using nudglet::diagnostics::extract_image_embedded_icc_profile;
using nudglet::diagnostics::inspect_image_color_profile;

void write_be32(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint32_t value) {
    bytes[offset] = static_cast<std::uint8_t>(value >> 24U);
    bytes[offset + 1U] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
    bytes[offset + 2U] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    bytes[offset + 3U] = static_cast<std::uint8_t>(value & 0xFFU);
}

void replace_signature(std::vector<std::uint8_t>& bytes, std::size_t offset, std::string_view signature) {
    for (std::size_t index = 0U; index < signature.size(); ++index) {
        bytes[offset + index] = static_cast<std::uint8_t>(signature[index]);
    }
}

void append_be16(std::vector<std::uint8_t>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value >> 8U));
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

void append_be32(std::vector<std::uint8_t>& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value >> 24U));
    bytes.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

void append_signature(std::vector<std::uint8_t>& bytes, std::string_view signature) {
    for (const auto character : signature) bytes.push_back(static_cast<std::uint8_t>(character));
}

void append_le16(std::vector<std::uint8_t>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>(value >> 8U));
}

void append_le32(std::vector<std::uint8_t>& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>(value >> 24U));
}

std::vector<std::uint8_t> deflate_bytes(std::span<const std::uint8_t> input) {
    uLongf output_size = compressBound(static_cast<uLong>(input.size()));
    std::vector<std::uint8_t> output(static_cast<std::size_t>(output_size));
    REQUIRE(compress2(output.data(), &output_size, input.data(), static_cast<uLong>(input.size()),
                      Z_BEST_COMPRESSION) == Z_OK);
    output.resize(static_cast<std::size_t>(output_size));
    return output;
}

void append_png_chunk(std::vector<std::uint8_t>& png, std::string_view type,
                      std::span<const std::uint8_t> data) {
    append_be32(png, static_cast<std::uint32_t>(data.size()));
    const auto crc_start = png.size();
    append_signature(png, type);
    png.insert(png.end(), data.begin(), data.end());
    const auto crc = crc32(0L, png.data() + crc_start,
                           static_cast<uInt>(png.size() - crc_start));
    append_be32(png, static_cast<std::uint32_t>(crc));
}

std::vector<std::uint8_t> make_png(std::optional<std::span<const std::uint8_t>> profile,
                                   bool duplicate_iccp = false) {
    constexpr std::array<std::uint8_t, 8U> signature{137U, 80U, 78U, 71U, 13U, 10U, 26U, 10U};
    std::vector<std::uint8_t> png(signature.begin(), signature.end());
    std::array<std::uint8_t, 13U> ihdr{};
    ihdr[3U] = 1U;
    ihdr[7U] = 1U;
    ihdr[8U] = 8U;
    ihdr[9U] = 2U;
    append_png_chunk(png, "IHDR", ihdr);
    if (profile) {
        std::vector<std::uint8_t> iccp{'t', 'e', 's', 't', 0U, 0U};
        const auto compressed = deflate_bytes(*profile);
        iccp.insert(iccp.end(), compressed.begin(), compressed.end());
        append_png_chunk(png, "iCCP", iccp);
        if (duplicate_iccp) append_png_chunk(png, "iCCP", iccp);
    }
    const std::array<std::uint8_t, 4U> scanline{0U, 0U, 0U, 0U};
    const auto image_data = deflate_bytes(scanline);
    append_png_chunk(png, "IDAT", image_data);
    append_png_chunk(png, "IEND", {});
    return png;
}

std::vector<std::uint8_t> make_jpeg(std::span<const std::uint8_t> profile,
                                   bool reverse_fragments = true,
                                   bool duplicate_first = false,
                                   bool omit_fragment = false) {
    std::vector<std::uint8_t> jpeg{0xFFU, 0xD8U};
    jpeg.insert(jpeg.end(), {0xFFU, 0xC0U, 0U, 11U, 8U, 0U, 1U, 0U, 1U, 1U, 1U, 17U, 0U});
    const auto split = profile.size() / 2U;
    const auto append_fragment = [&jpeg, profile](std::uint8_t sequence, std::uint8_t count,
                                                   std::size_t begin, std::size_t end) {
        const auto segment_size = 2U + 14U + (end - begin);
        jpeg.push_back(0xFFU);
        jpeg.push_back(0xE2U);
        append_be16(jpeg, static_cast<std::uint16_t>(segment_size));
        append_signature(jpeg, "ICC_PROFILE");
        jpeg.push_back(0U);
        jpeg.push_back(sequence);
        jpeg.push_back(count);
        jpeg.insert(jpeg.end(), profile.begin() + static_cast<std::ptrdiff_t>(begin),
                    profile.begin() + static_cast<std::ptrdiff_t>(end));
    };
    if (reverse_fragments) {
        if (omit_fragment) {
            append_fragment(2U, 2U, split, profile.size());
        } else {
            append_fragment(2U, 2U, split, profile.size());
            append_fragment(1U, 2U, 0U, split);
            if (duplicate_first) append_fragment(1U, 2U, 0U, split);
        }
    } else {
        append_fragment(1U, 1U, 0U, profile.size());
    }
    jpeg.insert(jpeg.end(), {0xFFU, 0xDAU, 0U, 8U, 1U, 1U, 0U, 0U, 63U, 0U,
                             0U, 0xFFU, 0xD9U});
    return jpeg;
}

std::vector<std::uint8_t> make_jpeg_without_profile() {
    return {0xFFU, 0xD8U, 0xFFU, 0xC0U, 0U, 11U, 8U, 0U, 1U, 0U, 1U, 1U, 1U, 17U, 0U,
            0xFFU, 0xDAU, 0U, 8U, 1U, 1U, 0U, 0U, 63U, 0U, 0U, 0xFFU, 0xD9U};
}

std::vector<std::uint8_t> make_webp(std::span<const std::uint8_t> profile,
                                   bool duplicate_profile = false) {
    std::vector<std::uint8_t> webp;
    append_signature(webp, "RIFF");
    append_le32(webp, 0U);
    append_signature(webp, "WEBP");
    const auto append_chunk = [&webp, profile]() {
        append_signature(webp, "ICCP");
        append_le32(webp, static_cast<std::uint32_t>(profile.size()));
        webp.insert(webp.end(), profile.begin(), profile.end());
        if ((profile.size() & 1U) != 0U) webp.push_back(0U);
    };
    append_chunk();
    if (duplicate_profile) append_chunk();
    append_signature(webp, "VP8 ");
    append_le32(webp, 1U);
    webp.push_back(0U);
    webp.push_back(0U);
    // RIFF stores its size little-endian.
    const auto riff_size = static_cast<std::uint32_t>(webp.size() - 8U);
    webp[4U] = static_cast<std::uint8_t>(riff_size & 0xFFU);
    webp[5U] = static_cast<std::uint8_t>((riff_size >> 8U) & 0xFFU);
    webp[6U] = static_cast<std::uint8_t>((riff_size >> 16U) & 0xFFU);
    webp[7U] = static_cast<std::uint8_t>(riff_size >> 24U);
    return webp;
}

std::vector<std::uint8_t> make_webp_without_profile() {
    std::vector<std::uint8_t> webp;
    append_signature(webp, "RIFF");
    append_le32(webp, 0U);
    append_signature(webp, "WEBP");
    append_signature(webp, "VP8 ");
    append_le32(webp, 1U);
    webp.push_back(0U);
    webp.push_back(0U);
    const auto riff_size = static_cast<std::uint32_t>(webp.size() - 8U);
    webp[4U] = static_cast<std::uint8_t>(riff_size & 0xFFU);
    webp[5U] = static_cast<std::uint8_t>((riff_size >> 8U) & 0xFFU);
    webp[6U] = static_cast<std::uint8_t>((riff_size >> 16U) & 0xFFU);
    webp[7U] = static_cast<std::uint8_t>(riff_size >> 24U);
    return webp;
}

std::vector<std::uint8_t> make_tiff(std::span<const std::uint8_t> profile,
                                   bool little_endian = true,
                                   bool duplicate_profile_tag = false) {
    std::vector<std::uint8_t> tiff;
    const auto append16 = [&tiff, little_endian](std::uint16_t value) {
        if (little_endian) append_le16(tiff, value);
        else append_be16(tiff, value);
    };
    const auto append32 = [&tiff, little_endian](std::uint32_t value) {
        if (little_endian) append_le32(tiff, value);
        else append_be32(tiff, value);
    };
    append_signature(tiff, little_endian ? "II" : "MM");
    append16(42U);
    append32(8U);
    append16(duplicate_profile_tag ? 2U : 1U);
    const auto payload_offset = static_cast<std::uint32_t>(duplicate_profile_tag ? 38U : 26U);
    for (std::size_t index = 0U; index < (duplicate_profile_tag ? 2U : 1U); ++index) {
        append16(34'675U);
        append16(7U);
        append32(static_cast<std::uint32_t>(profile.size()));
        append32(payload_offset);
    }
    append32(0U);
    tiff.insert(tiff.end(), profile.begin(), profile.end());
    return tiff;
}

std::vector<std::uint8_t> make_tiff_without_profile(bool little_endian = true) {
    std::vector<std::uint8_t> tiff;
    append_signature(tiff, little_endian ? "II" : "MM");
    if (little_endian) {
        append_le16(tiff, 42U);
        append_le32(tiff, 8U);
        append_le16(tiff, 0U);
        append_le32(tiff, 0U);
    } else {
        append_be16(tiff, 42U);
        append_be32(tiff, 8U);
        append_be16(tiff, 0U);
        append_be32(tiff, 0U);
    }
    return tiff;
}

void append_xyz(std::vector<std::uint8_t>& bytes, double x, double y, double z) {
    append_signature(bytes, "XYZ ");
    append_be32(bytes, 0U);
    const auto fixed = [](double value) {
        const auto converted = static_cast<std::int32_t>(value * 65536.0);
        return static_cast<std::uint32_t>(converted);
    };
    append_be32(bytes, fixed(x));
    append_be32(bytes, fixed(y));
    append_be32(bytes, fixed(z));
}

void append_curve(std::vector<std::uint8_t>& bytes, bool gamma_two) {
    append_signature(bytes, "curv");
    append_be32(bytes, 0U);
    append_be32(bytes, gamma_two ? 1U : 0U);
    if (gamma_two) append_be16(bytes, 512U); // u8Fixed8 gamma 2.0
}

std::vector<std::uint8_t> make_rgb_profile(bool gamma_two = false,
                                           std::string_view color_space = "RGB ") {
    std::vector<std::uint8_t> bytes(128U, 0U);
    bytes[8U] = 4U;
    for (std::size_t index = 0U; index < 4U; ++index) {
        bytes[12U + index] = static_cast<std::uint8_t>("mntr"[index]);
        bytes[16U + index] = static_cast<std::uint8_t>(color_space[index]);
        bytes[20U + index] = static_cast<std::uint8_t>("XYZ "[index]);
    }
    for (std::size_t index = 0U; index < 4U; ++index)
        bytes[36U + index] = static_cast<std::uint8_t>("acsp"[index]);

    constexpr std::array<std::string_view, 6U> names{"rXYZ", "gXYZ", "bXYZ", "rTRC", "gTRC", "bTRC"};
    append_be32(bytes, static_cast<std::uint32_t>(names.size()));
    const std::size_t records_begin = 132U;
    bytes.resize(records_begin + names.size() * 12U, 0U);
    std::vector<std::vector<std::uint8_t>> data;
    data.emplace_back(); append_xyz(data.back(), 1.0, 0.0, 0.0);
    data.emplace_back(); append_xyz(data.back(), 0.0, 1.0, 0.0);
    data.emplace_back(); append_xyz(data.back(), 0.0, 0.0, 1.0);
    for (std::size_t index = 0U; index < 3U; ++index) {
        data.emplace_back(); append_curve(data.back(), gamma_two);
    }
    std::size_t offset = records_begin + names.size() * 12U;
    for (std::size_t index = 0U; index < names.size(); ++index) {
        const auto record = records_begin + index * 12U;
        for (std::size_t character = 0U; character < 4U; ++character)
            bytes[record + character] = static_cast<std::uint8_t>(names[index][character]);
        write_be32(bytes, record + 4U, static_cast<std::uint32_t>(offset));
        write_be32(bytes, record + 8U, static_cast<std::uint32_t>(data[index].size()));
        bytes.insert(bytes.end(), data[index].begin(), data[index].end());
        offset += data[index].size();
        // ICC tag data elements begin on 4-byte boundaries.
        const auto padding = (4U - (offset & 3U)) & 3U;
        bytes.insert(bytes.end(), padding, 0U);
        offset += padding;
    }
    write_be32(bytes, 0U, static_cast<std::uint32_t>(bytes.size()));
    return bytes;
}

} // namespace

TEST_CASE("ICC profile inspection distinguishes valid RGB profiles and assignment mismatch") {
    const auto profile = make_rgb_profile();
    const auto rgb = inspect_image_color_profile(profile, ImageColorSpace::rgb);
    REQUIRE(std::holds_alternative<ImageColorProfileReport>(rgb));
    const auto& report = std::get<ImageColorProfileReport>(rgb);
    CHECK(report.structurally_valid);
    CHECK(report.data_color_space == "RGB ");
    CHECK(report.connection_space == "XYZ ");
    CHECK(report.rgb_matrix_trc_transform_supported);
    CHECK(report.assignment_mismatch == false);

    const auto gray = inspect_image_color_profile(profile, ImageColorSpace::gray);
    REQUIRE(std::holds_alternative<ImageColorProfileReport>(gray));
    CHECK(std::get<ImageColorProfileReport>(gray).assignment_mismatch == true);

    auto version_two = make_rgb_profile();
    version_two[8U] = 2U;
    const auto v2_result = inspect_image_color_profile(version_two);
    REQUIRE(std::holds_alternative<ImageColorProfileReport>(v2_result));
    CHECK(std::get<ImageColorProfileReport>(v2_result).rgb_matrix_trc_transform_supported);
}

TEST_CASE("ICC RGB matrix and TRC conversion uses explicit profiles and preserves row padding") {
    const auto source_profile = make_rgb_profile(true);
    const auto target_profile = make_rgb_profile(false);
    const std::array<std::uint8_t, 5U> pixels{128U, 128U, 128U, 17U, 29U};
    const auto result = convert_image_color_profile_rgb(
        ImageColorProfileRgbView{1U, 1U, pixels.size(), pixels}, source_profile, target_profile);
    REQUIRE(std::holds_alternative<ImageColorProfileRgbResult>(result));
    const auto& converted = std::get<ImageColorProfileRgbResult>(result);
    CHECK(converted.rgb24[0U] >= 63U);
    CHECK(converted.rgb24[0U] <= 65U);
    CHECK(converted.rgb24[1U] == converted.rgb24[0U]);
    CHECK(converted.rgb24[2U] == converted.rgb24[0U]);
    CHECK(converted.rgb24[3U] == 17U);
    CHECK(converted.rgb24[4U] == 29U);
}

TEST_CASE("ICC profile parsing and conversion reject malformed and unsupported inputs") {
    auto malformed = make_rgb_profile();
    malformed[36U] = static_cast<std::uint8_t>('x');
    const auto invalid_result = inspect_image_color_profile(malformed);
    REQUIRE(std::holds_alternative<OperationError>(invalid_result));
    CHECK(std::get<OperationError>(invalid_result).code == OperationErrorCode::invalid_input);

    auto invalid_tag = make_rgb_profile();
    write_be32(invalid_tag, 136U, static_cast<std::uint32_t>(invalid_tag.size() + 4U));
    const auto invalid_tag_result = inspect_image_color_profile(invalid_tag);
    REQUIRE(std::holds_alternative<OperationError>(invalid_tag_result));
    CHECK(std::get<OperationError>(invalid_tag_result).code == OperationErrorCode::invalid_input);

    const auto cmyk_profile = make_rgb_profile(false, "CMYK");
    const auto report_result = inspect_image_color_profile(cmyk_profile);
    REQUIRE(std::holds_alternative<ImageColorProfileReport>(report_result));
    CHECK_FALSE(std::get<ImageColorProfileReport>(report_result).rgb_matrix_trc_transform_supported);

    const std::array<std::uint8_t, 3U> pixels{10U, 20U, 30U};
    const auto unsupported_result = convert_image_color_profile_rgb(
        ImageColorProfileRgbView{1U, 1U, pixels.size(), pixels}, cmyk_profile, make_rgb_profile());
    REQUIRE(std::holds_alternative<OperationError>(unsupported_result));
    CHECK(std::get<OperationError>(unsupported_result).code == OperationErrorCode::unsupported);
}

TEST_CASE("ICC inspection reports valid profiles whose transform form is unsupported") {
    auto lut_profile = make_rgb_profile();
    replace_signature(lut_profile, 132U, "A2B0");
    const auto lut_result = inspect_image_color_profile(lut_profile, ImageColorSpace::rgb);
    REQUIRE(std::holds_alternative<ImageColorProfileReport>(lut_result));
    const auto& lut_report = std::get<ImageColorProfileReport>(lut_result);
    CHECK(lut_report.structurally_valid);
    CHECK_FALSE(lut_report.rgb_matrix_trc_transform_supported);
    CHECK(lut_report.assignment_mismatch == false);
    CHECK(lut_report.transform_limitation.find("LUT") != std::string::npos);

    auto old_version_profile = make_rgb_profile();
    old_version_profile[8U] = 3U;
    const auto version_result = inspect_image_color_profile(old_version_profile);
    REQUIRE(std::holds_alternative<ImageColorProfileReport>(version_result));
    CHECK(std::get<ImageColorProfileReport>(version_result).structurally_valid);
    CHECK_FALSE(std::get<ImageColorProfileReport>(version_result).rgb_matrix_trc_transform_supported);

    const auto uncomparable_result = inspect_image_color_profile(make_rgb_profile(), ImageColorSpace::indexed);
    REQUIRE(std::holds_alternative<ImageColorProfileReport>(uncomparable_result));
    CHECK_FALSE(std::get<ImageColorProfileReport>(uncomparable_result).assignment_mismatch.has_value());
}

TEST_CASE("ICC conversion rejects invalid raster strides and truncated buffers") {
    const auto profile = make_rgb_profile();
    const std::array<std::uint8_t, 3U> pixels{10U, 20U, 30U};
    const auto short_stride = convert_image_color_profile_rgb(
        ImageColorProfileRgbView{1U, 1U, 2U, pixels}, profile, profile);
    REQUIRE(std::holds_alternative<OperationError>(short_stride));
    CHECK(std::get<OperationError>(short_stride).code == OperationErrorCode::invalid_input);

    const auto truncated = convert_image_color_profile_rgb(
        ImageColorProfileRgbView{2U, 1U, 6U, pixels}, profile, profile);
    REQUIRE(std::holds_alternative<OperationError>(truncated));
    CHECK(std::get<OperationError>(truncated).code == OperationErrorCode::invalid_input);
}

TEST_CASE("ICC conversion observes cancellation before pixel work") {
    std::stop_source cancellation;
    cancellation.request_stop();
    const std::array<std::uint8_t, 3U> pixels{1U, 2U, 3U};
    const auto result = convert_image_color_profile_rgb(
        ImageColorProfileRgbView{1U, 1U, pixels.size(), pixels}, make_rgb_profile(), make_rgb_profile(), {},
        cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(std::get<OperationError>(result).code == OperationErrorCode::cancelled);
}

TEST_CASE("Embedded ICC extraction reassembles JPEG and reads PNG, WebP, and both classic TIFF byte orders") {
    const auto expected = make_rgb_profile();
    const auto jpeg = extract_image_embedded_icc_profile(make_jpeg(expected));
    REQUIRE(std::holds_alternative<std::optional<ImageEmbeddedIccProfile>>(jpeg));
    REQUIRE(std::get<std::optional<ImageEmbeddedIccProfile>>(jpeg).has_value());
    CHECK(std::get<std::optional<ImageEmbeddedIccProfile>>(jpeg)->container == ImageEmbeddedIccContainer::jpeg);
    CHECK(std::get<std::optional<ImageEmbeddedIccProfile>>(jpeg)->profile == expected);

    const auto png_bytes = make_png(std::span<const std::uint8_t>{expected});
    const auto png = extract_image_embedded_icc_profile(png_bytes);
    REQUIRE(std::holds_alternative<std::optional<ImageEmbeddedIccProfile>>(png));
    REQUIRE(std::get<std::optional<ImageEmbeddedIccProfile>>(png).has_value());
    CHECK(std::get<std::optional<ImageEmbeddedIccProfile>>(png)->container == ImageEmbeddedIccContainer::png);
    CHECK(std::get<std::optional<ImageEmbeddedIccProfile>>(png)->profile == expected);

    const auto webp_bytes = make_webp(expected);
    const auto webp = extract_image_embedded_icc_profile(webp_bytes);
    REQUIRE(std::holds_alternative<std::optional<ImageEmbeddedIccProfile>>(webp));
    REQUIRE(std::get<std::optional<ImageEmbeddedIccProfile>>(webp).has_value());
    CHECK(std::get<std::optional<ImageEmbeddedIccProfile>>(webp)->container == ImageEmbeddedIccContainer::webp);
    CHECK(std::get<std::optional<ImageEmbeddedIccProfile>>(webp)->profile == expected);

    for (const bool little_endian : {true, false}) {
        const auto tiff_bytes = make_tiff(expected, little_endian);
        const auto tiff = extract_image_embedded_icc_profile(tiff_bytes);
        REQUIRE(std::holds_alternative<std::optional<ImageEmbeddedIccProfile>>(tiff));
        REQUIRE(std::get<std::optional<ImageEmbeddedIccProfile>>(tiff).has_value());
        CHECK(std::get<std::optional<ImageEmbeddedIccProfile>>(tiff)->container == ImageEmbeddedIccContainer::tiff);
        CHECK(std::get<std::optional<ImageEmbeddedIccProfile>>(tiff)->profile == expected);
    }
}

TEST_CASE("Embedded ICC extraction distinguishes a missing profile from unsupported containers") {
    const auto jpeg_without_profile = make_jpeg_without_profile();
    const auto jpeg = extract_image_embedded_icc_profile(jpeg_without_profile);
    REQUIRE(std::holds_alternative<std::optional<ImageEmbeddedIccProfile>>(jpeg));
    CHECK_FALSE(std::get<std::optional<ImageEmbeddedIccProfile>>(jpeg).has_value());

    const auto png_bytes = make_png(std::nullopt);
    const auto png = extract_image_embedded_icc_profile(png_bytes);
    REQUIRE(std::holds_alternative<std::optional<ImageEmbeddedIccProfile>>(png));
    CHECK_FALSE(std::get<std::optional<ImageEmbeddedIccProfile>>(png).has_value());

    const auto webp_bytes = make_webp_without_profile();
    const auto webp = extract_image_embedded_icc_profile(webp_bytes);
    REQUIRE(std::holds_alternative<std::optional<ImageEmbeddedIccProfile>>(webp));
    CHECK_FALSE(std::get<std::optional<ImageEmbeddedIccProfile>>(webp).has_value());

    const auto tiff_bytes = make_tiff_without_profile();
    const auto tiff = extract_image_embedded_icc_profile(tiff_bytes);
    REQUIRE(std::holds_alternative<std::optional<ImageEmbeddedIccProfile>>(tiff));
    CHECK_FALSE(std::get<std::optional<ImageEmbeddedIccProfile>>(tiff).has_value());

    const std::array<std::uint8_t, 8U> unsupported_bytes{'B', 'M', 0U, 0U, 0U, 0U, 0U, 0U};
    const auto unsupported = extract_image_embedded_icc_profile(unsupported_bytes);
    REQUIRE(std::holds_alternative<OperationError>(unsupported));
    CHECK(std::get<OperationError>(unsupported).code == OperationErrorCode::unsupported);
}

TEST_CASE("Embedded ICC extraction rejects malformed, duplicate, conflicting, and over-limit data") {
    const auto profile = make_rgb_profile();

    const auto duplicate_jpeg = extract_image_embedded_icc_profile(make_jpeg(profile, true, true));
    REQUIRE(std::holds_alternative<OperationError>(duplicate_jpeg));
    CHECK(std::get<OperationError>(duplicate_jpeg).code == OperationErrorCode::invalid_input);

    const auto incomplete_jpeg = extract_image_embedded_icc_profile(make_jpeg(profile, true, false, true));
    REQUIRE(std::holds_alternative<OperationError>(incomplete_jpeg));
    CHECK(std::get<OperationError>(incomplete_jpeg).code == OperationErrorCode::invalid_input);

    auto conflicting_jpeg_bytes = make_jpeg(profile);
    // Make the sequence-2 fragment claim three fragments; the sequence set is now conflicting/incomplete.
    for (std::size_t index = 2U; index + 14U < conflicting_jpeg_bytes.size(); ++index) {
        if (conflicting_jpeg_bytes[index] == 'I' && conflicting_jpeg_bytes[index + 1U] == 'C' &&
            conflicting_jpeg_bytes[index + 10U] == 'E' && conflicting_jpeg_bytes[index + 11U] == 0U) {
            conflicting_jpeg_bytes[index + 13U] = 3U;
            break;
        }
    }
    const auto conflicting_jpeg = extract_image_embedded_icc_profile(conflicting_jpeg_bytes);
    REQUIRE(std::holds_alternative<OperationError>(conflicting_jpeg));
    CHECK(std::get<OperationError>(conflicting_jpeg).code == OperationErrorCode::invalid_input);

    auto bad_png_bytes = make_png(std::span<const std::uint8_t>{profile});
    bad_png_bytes[bad_png_bytes.size() - 1U] ^= 1U;
    const auto bad_png = extract_image_embedded_icc_profile(bad_png_bytes);
    REQUIRE(std::holds_alternative<OperationError>(bad_png));
    CHECK(std::get<OperationError>(bad_png).code == OperationErrorCode::invalid_input);

    const auto duplicate_png = extract_image_embedded_icc_profile(
        make_png(std::span<const std::uint8_t>{profile}, true));
    REQUIRE(std::holds_alternative<OperationError>(duplicate_png));
    CHECK(std::get<OperationError>(duplicate_png).code == OperationErrorCode::invalid_input);

    const auto duplicate_webp = extract_image_embedded_icc_profile(make_webp(profile, true));
    REQUIRE(std::holds_alternative<OperationError>(duplicate_webp));
    CHECK(std::get<OperationError>(duplicate_webp).code == OperationErrorCode::invalid_input);

    const auto duplicate_tiff = extract_image_embedded_icc_profile(make_tiff(profile, true, true));
    REQUIRE(std::holds_alternative<OperationError>(duplicate_tiff));
    CHECK(std::get<OperationError>(duplicate_tiff).code == OperationErrorCode::invalid_input);

    auto invalid_profile = profile;
    write_be32(invalid_profile, 136U, static_cast<std::uint32_t>(invalid_profile.size() + 1U));
    const auto bad_tiff = extract_image_embedded_icc_profile(make_tiff(invalid_profile));
    REQUIRE(std::holds_alternative<OperationError>(bad_tiff));
    CHECK(std::get<OperationError>(bad_tiff).code == OperationErrorCode::invalid_input);

    std::vector<std::uint8_t> expanded_profile((4U << 20U) + 1U, 0U);
    write_be32(expanded_profile, 0U, static_cast<std::uint32_t>(expanded_profile.size()));
    replace_signature(expanded_profile, 36U, "acsp");
    const auto oversized_png = extract_image_embedded_icc_profile(
        make_png(std::span<const std::uint8_t>{expanded_profile}));
    REQUIRE(std::holds_alternative<OperationError>(oversized_png));
    CHECK(std::get<OperationError>(oversized_png).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Embedded ICC extraction reports BigTIFF as unsupported and observes cancellation and limits") {
    const std::array<std::uint8_t, 8U> big_tiff{'I', 'I', 43U, 0U, 8U, 0U, 0U, 0U};
    const auto unsupported = extract_image_embedded_icc_profile(big_tiff);
    REQUIRE(std::holds_alternative<OperationError>(unsupported));
    CHECK(std::get<OperationError>(unsupported).code == OperationErrorCode::unsupported);

    const auto profile = make_rgb_profile();
    const auto jpeg_bytes = make_jpeg(profile, false);
    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = extract_image_embedded_icc_profile(jpeg_bytes, {}, cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    CHECK(std::get<OperationError>(cancelled).code == OperationErrorCode::cancelled);

    nudglet::diagnostics::ImageEmbeddedIccExtractionOptions small_profile_limit;
    small_profile_limit.maximum_profile_bytes = 128U;
    const auto over_profile_limit = extract_image_embedded_icc_profile(jpeg_bytes, small_profile_limit);
    REQUIRE(std::holds_alternative<OperationError>(over_profile_limit));
    CHECK(std::get<OperationError>(over_profile_limit).code == OperationErrorCode::invalid_input);

    nudglet::diagnostics::ImageEmbeddedIccExtractionOptions small_container_limit;
    small_container_limit.maximum_container_bytes = 8U;
    const auto over_container_limit = extract_image_embedded_icc_profile(jpeg_bytes, small_container_limit);
    REQUIRE(std::holds_alternative<OperationError>(over_container_limit));
    CHECK(std::get<OperationError>(over_container_limit).code == OperationErrorCode::invalid_input);
}
