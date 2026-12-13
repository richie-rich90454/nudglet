// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/image_metadata_privacy_auditor.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::AuditedImageMetadataFormat;
using nudglet::diagnostics::ImageMetadataField;
using nudglet::diagnostics::ImageMetadataPrivacyAuditorOptions;
using nudglet::diagnostics::ImageMetadataPrivacyAuditorReport;
using nudglet::diagnostics::PngModificationTime;
using nudglet::diagnostics::audit_image_metadata_privacy;

void append_u16_be(std::vector<std::byte>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<std::byte>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<std::byte>(value & 0xFFU));
}

void append_u32_be(std::vector<std::byte>& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::byte>((value >> 24U) & 0xFFU));
    bytes.push_back(static_cast<std::byte>((value >> 16U) & 0xFFU));
    bytes.push_back(static_cast<std::byte>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<std::byte>(value & 0xFFU));
}

void append_u32_le(std::vector<std::byte>& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::byte>(value & 0xFFU));
    bytes.push_back(static_cast<std::byte>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<std::byte>((value >> 16U) & 0xFFU));
    bytes.push_back(static_cast<std::byte>((value >> 24U) & 0xFFU));
}

std::uint32_t read_u32_be(std::span<const std::byte> bytes, std::size_t offset) {
    return (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[offset])) << 24U) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[offset + 1U])) << 16U) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[offset + 2U])) << 8U) |
           static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[offset + 3U]));
}

void write_u16_le(std::vector<std::byte>& bytes, std::size_t offset, std::uint16_t value) {
    bytes[offset] = static_cast<std::byte>(value & 0xFFU);
    bytes[offset + 1U] = static_cast<std::byte>((value >> 8U) & 0xFFU);
}

void write_u32_le(std::vector<std::byte>& bytes, std::size_t offset, std::uint32_t value) {
    bytes[offset] = static_cast<std::byte>(value & 0xFFU);
    bytes[offset + 1U] = static_cast<std::byte>((value >> 8U) & 0xFFU);
    bytes[offset + 2U] = static_cast<std::byte>((value >> 16U) & 0xFFU);
    bytes[offset + 3U] = static_cast<std::byte>((value >> 24U) & 0xFFU);
}

void write_u16_order(std::vector<std::byte>& bytes, std::size_t offset, std::uint16_t value,
                     bool little) {
    bytes[offset] = static_cast<std::byte>(little ? (value & 0xFFU) : ((value >> 8U) & 0xFFU));
    bytes[offset + 1U] = static_cast<std::byte>(little ? ((value >> 8U) & 0xFFU) : (value & 0xFFU));
}

void write_u32_order(std::vector<std::byte>& bytes, std::size_t offset, std::uint32_t value,
                     bool little) {
    for (std::size_t index = 0U; index < 4U; ++index) {
        const auto shift = little ? index * 8U : (3U - index) * 8U;
        bytes[offset + index] = static_cast<std::byte>((value >> shift) & 0xFFU);
    }
}

std::uint32_t read_u32_le(std::span<const std::byte> bytes, std::size_t offset) {
    return static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[offset])) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[offset + 1U])) << 8U) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[offset + 2U])) << 16U) |
           (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes[offset + 3U])) << 24U);
}

void write_tiff_entry(std::vector<std::byte>& tiff, std::size_t offset, std::uint16_t tag,
                      std::uint16_t type, std::uint32_t count, std::uint32_t value_field) {
    write_u16_le(tiff, offset, tag);
    write_u16_le(tiff, offset + 2U, type);
    write_u32_le(tiff, offset + 4U, count);
    write_u32_le(tiff, offset + 8U, value_field);
}

void write_tiff_entry_order(std::vector<std::byte>& tiff, std::size_t offset, std::uint16_t tag,
                            std::uint16_t type, std::uint32_t count, std::uint32_t value_field,
                            bool little) {
    write_u16_order(tiff, offset, tag, little);
    write_u16_order(tiff, offset + 2U, type, little);
    write_u32_order(tiff, offset + 4U, count, little);
    write_u32_order(tiff, offset + 8U, value_field, little);
}

std::vector<std::byte> make_classic_tiff(bool little) {
    constexpr std::size_t ifd_offset = 8U;
    constexpr std::size_t entry_count = 9U;
    constexpr std::size_t data_offset = ifd_offset + 2U + entry_count * 12U + 4U;
    constexpr std::string_view make{"CameraX\0", 8U};
    constexpr std::string_view software{"PixelEdit\0", 10U};
    constexpr std::string_view timestamp{"2025:06:07 08:09:10\0", 20U};
    constexpr std::string_view description{"Private author\0", 15U};
    constexpr std::size_t make_offset = data_offset;
    constexpr std::size_t software_offset = make_offset + make.size();
    constexpr std::size_t timestamp_offset = software_offset + software.size();
    constexpr std::size_t description_offset = timestamp_offset + timestamp.size();
    constexpr std::size_t pixel_offset = description_offset + description.size();
    constexpr std::array<std::byte, 8U> pixels{std::byte{'P'}, std::byte{'I'}, std::byte{'X'}, std::byte{'E'},
                                                std::byte{'L'}, std::byte{'R'}, std::byte{'A'}, std::byte{'W'}};
    std::vector<std::byte> tiff(pixel_offset + pixels.size(), std::byte{0});
    tiff[0] = little ? std::byte{'I'} : std::byte{'M'};
    tiff[1] = tiff[0];
    write_u16_order(tiff, 2U, 42U, little);
    write_u32_order(tiff, 4U, static_cast<std::uint32_t>(ifd_offset), little);
    write_u16_order(tiff, ifd_offset, static_cast<std::uint16_t>(entry_count), little);
    auto entry = ifd_offset + 2U;
    write_tiff_entry_order(tiff, entry, 0x0100U, 4U, 1U, 512U, little); entry += 12U;
    write_tiff_entry_order(tiff, entry, 0x0101U, 4U, 1U, 384U, little); entry += 12U;
    write_tiff_entry_order(tiff, entry, 0x0103U, 3U, 1U, little ? 1U : 0x00010000U, little); entry += 12U;
    write_tiff_entry_order(tiff, entry, 0x010EU, 2U, static_cast<std::uint32_t>(description.size()),
                           static_cast<std::uint32_t>(description_offset), little); entry += 12U;
    write_tiff_entry_order(tiff, entry, 0x010FU, 2U, static_cast<std::uint32_t>(make.size()),
                           static_cast<std::uint32_t>(make_offset), little); entry += 12U;
    write_tiff_entry_order(tiff, entry, 0x0111U, 4U, 1U, static_cast<std::uint32_t>(pixel_offset), little); entry += 12U;
    write_tiff_entry_order(tiff, entry, 0x0117U, 4U, 1U, static_cast<std::uint32_t>(pixels.size()), little); entry += 12U;
    write_tiff_entry_order(tiff, entry, 0x0131U, 2U, static_cast<std::uint32_t>(software.size()),
                           static_cast<std::uint32_t>(software_offset), little); entry += 12U;
    write_tiff_entry_order(tiff, entry, 0x0132U, 2U, static_cast<std::uint32_t>(timestamp.size()),
                           static_cast<std::uint32_t>(timestamp_offset), little);
    write_u32_order(tiff, ifd_offset + 2U + entry_count * 12U, 0U, little);
    const auto copy_text = [&tiff](std::size_t offset, std::string_view value) {
        for (std::size_t index = 0U; index < value.size(); ++index) {
            tiff[offset + index] = static_cast<std::byte>(static_cast<unsigned char>(value[index]));
        }
    };
    copy_text(make_offset, make);
    copy_text(software_offset, software);
    copy_text(timestamp_offset, timestamp);
    copy_text(description_offset, description);
    std::copy(pixels.begin(), pixels.end(), tiff.begin() + static_cast<std::ptrdiff_t>(pixel_offset));
    return tiff;
}

std::vector<std::byte> make_classic_tiff_with_blob(bool little, std::uint16_t metadata_tag,
                                                    std::string_view blob) {
    constexpr std::size_t ifd_offset = 8U;
    constexpr std::size_t entry_count = 6U;
    constexpr std::size_t blob_offset = ifd_offset + 2U + entry_count * 12U + 4U;
    constexpr std::array<std::byte, 8U> pixels{std::byte{'T'}, std::byte{'I'}, std::byte{'F'}, std::byte{'F'},
                                                std::byte{'P'}, std::byte{'I'}, std::byte{'X'}, std::byte{'!'}};
    const auto pixel_offset = blob_offset + blob.size();
    std::vector<std::byte> tiff(pixel_offset + pixels.size(), std::byte{0});
    tiff[0] = little ? std::byte{'I'} : std::byte{'M'};
    tiff[1] = tiff[0];
    write_u16_order(tiff, 2U, 42U, little);
    write_u32_order(tiff, 4U, static_cast<std::uint32_t>(ifd_offset), little);
    write_u16_order(tiff, ifd_offset, static_cast<std::uint16_t>(entry_count), little);
    auto entry = ifd_offset + 2U;
    write_tiff_entry_order(tiff, entry, 0x0100U, 4U, 1U, 32U, little); entry += 12U;
    write_tiff_entry_order(tiff, entry, 0x0101U, 4U, 1U, 24U, little); entry += 12U;
    write_tiff_entry_order(tiff, entry, 0x0103U, 3U, 1U, little ? 1U : 0x00010000U, little); entry += 12U;
    write_tiff_entry_order(tiff, entry, 0x0111U, 4U, 1U, static_cast<std::uint32_t>(pixel_offset), little); entry += 12U;
    write_tiff_entry_order(tiff, entry, 0x0117U, 4U, 1U, static_cast<std::uint32_t>(pixels.size()), little); entry += 12U;
    write_tiff_entry_order(tiff, entry, metadata_tag, 7U, static_cast<std::uint32_t>(blob.size()),
                           static_cast<std::uint32_t>(blob_offset), little);
    write_u32_order(tiff, ifd_offset + 2U + entry_count * 12U, 0U, little);
    for (std::size_t index = 0U; index < blob.size(); ++index) {
        tiff[blob_offset + index] = static_cast<std::byte>(static_cast<unsigned char>(blob[index]));
    }
    std::copy(pixels.begin(), pixels.end(), tiff.begin() + static_cast<std::ptrdiff_t>(pixel_offset));
    return tiff;
}

void append_tiff_rational(std::vector<std::byte>& tiff, std::uint32_t numerator,
                          std::uint32_t denominator) {
    const auto append_u32_le = [&tiff](std::uint32_t value) {
        tiff.push_back(static_cast<std::byte>(value & 0xFFU));
        tiff.push_back(static_cast<std::byte>((value >> 8U) & 0xFFU));
        tiff.push_back(static_cast<std::byte>((value >> 16U) & 0xFFU));
        tiff.push_back(static_cast<std::byte>((value >> 24U) & 0xFFU));
    };
    append_u32_le(numerator);
    append_u32_le(denominator);
}

std::vector<std::byte> make_exif_tiff() {
    constexpr std::size_t primary_ifd = 8U;
    constexpr std::size_t exif_ifd = primary_ifd + 2U + 2U * 12U + 4U;
    constexpr std::size_t gps_ifd = exif_ifd + 2U + 3U * 12U + 4U;
    constexpr std::size_t thumbnail_ifd = gps_ifd + 2U + 4U * 12U + 4U;
    constexpr std::size_t data_start = thumbnail_ifd + 2U + 2U * 12U + 4U;
    constexpr std::uint32_t timestamp_offset = static_cast<std::uint32_t>(data_start);
    constexpr std::uint32_t software_offset = timestamp_offset + 20U;
    constexpr std::uint32_t gps_latitude_offset = software_offset + 9U;
    constexpr std::uint32_t gps_longitude_offset = gps_latitude_offset + 24U;
    constexpr std::uint32_t gps_time_offset = gps_longitude_offset + 24U;
    constexpr std::uint32_t thumbnail_data_offset = gps_time_offset + 24U;

    std::vector<std::byte> tiff(data_start, std::byte{0});
    tiff[0] = std::byte{'I'};
    tiff[1] = std::byte{'I'};
    write_u16_le(tiff, 2U, 42U);
    write_u32_le(tiff, 4U, static_cast<std::uint32_t>(primary_ifd));
    write_u16_le(tiff, primary_ifd, 2U);
    write_tiff_entry(tiff, primary_ifd + 2U, 0x8769U, 4U, 1U, static_cast<std::uint32_t>(exif_ifd));
    write_tiff_entry(tiff, primary_ifd + 14U, 0x8825U, 4U, 1U, static_cast<std::uint32_t>(gps_ifd));
    write_u32_le(tiff, primary_ifd + 26U, static_cast<std::uint32_t>(thumbnail_ifd));

    write_u16_le(tiff, exif_ifd, 3U);
    write_tiff_entry(tiff, exif_ifd + 2U, 0xA431U, 2U, 4U,
                     static_cast<std::uint32_t>('S') | (static_cast<std::uint32_t>('N') << 8U) |
                         (static_cast<std::uint32_t>('1') << 16U) | (static_cast<std::uint32_t>('2') << 24U));
    write_tiff_entry(tiff, exif_ifd + 14U, 0x9003U, 2U, 20U, timestamp_offset);
    write_tiff_entry(tiff, exif_ifd + 26U, 0x0131U, 2U, 9U, software_offset);
    write_u32_le(tiff, exif_ifd + 38U, 0U);

    write_u16_le(tiff, gps_ifd, 4U);
    write_tiff_entry(tiff, gps_ifd + 2U, 0x0001U, 2U, 2U,
                     static_cast<std::uint32_t>('N'));
    write_tiff_entry(tiff, gps_ifd + 14U, 0x0002U, 5U, 3U, gps_latitude_offset);
    write_tiff_entry(tiff, gps_ifd + 26U, 0x0004U, 5U, 3U, gps_longitude_offset);
    write_tiff_entry(tiff, gps_ifd + 38U, 0x0007U, 5U, 3U, gps_time_offset);
    write_u32_le(tiff, gps_ifd + 50U, 0U);

    write_u16_le(tiff, thumbnail_ifd, 2U);
    write_tiff_entry(tiff, thumbnail_ifd + 2U, 0x0201U, 4U, 1U, thumbnail_data_offset);
    write_tiff_entry(tiff, thumbnail_ifd + 14U, 0x0202U, 4U, 1U, 8U);
    write_u32_le(tiff, thumbnail_ifd + 26U, 0U);

    constexpr std::string_view timestamp{"2024:01:02 03:04:05\0", 20U};
    constexpr std::string_view software{"CamSuite\0", 9U};
    for (const char value : timestamp) tiff.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    for (const char value : software) tiff.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    append_tiff_rational(tiff, 37U, 1U);
    append_tiff_rational(tiff, 48U, 1U);
    append_tiff_rational(tiff, 12U, 1U);
    append_tiff_rational(tiff, 122U, 1U);
    append_tiff_rational(tiff, 2U, 1U);
    append_tiff_rational(tiff, 10U, 1U);
    append_tiff_rational(tiff, 15U, 1U);
    append_tiff_rational(tiff, 1U, 1U);
    append_tiff_rational(tiff, 0U, 1U);
    tiff.insert(tiff.end(), {std::byte{0xFF}, std::byte{0xD8}, std::byte{1}, std::byte{2},
                             std::byte{3}, std::byte{4}, std::byte{0xFF}, std::byte{0xD9}});
    return tiff;
}

void append_jpeg_segment(std::vector<std::byte>& jpeg, std::uint8_t marker,
                         std::span<const std::byte> payload) {
    jpeg.push_back(std::byte{0xFF});
    jpeg.push_back(static_cast<std::byte>(marker));
    append_u16_be(jpeg, static_cast<std::uint16_t>(payload.size() + 2U));
    jpeg.insert(jpeg.end(), payload.begin(), payload.end());
}

std::vector<std::byte> make_jpeg_with_metadata(std::span<const std::byte> metadata_payload,
                                               std::uint8_t metadata_marker = 0xE1U) {
    std::vector<std::byte> jpeg{std::byte{0xFF}, std::byte{0xD8}};
    append_jpeg_segment(jpeg, metadata_marker, metadata_payload);
    const std::array<std::byte, 9U> frame{std::byte{8}, std::byte{0}, std::byte{1}, std::byte{0},
                                          std::byte{1}, std::byte{1}, std::byte{1}, std::byte{0x11},
                                          std::byte{0}};
    append_jpeg_segment(jpeg, 0xC0U, frame);
    const std::array<std::byte, 6U> scan{std::byte{1}, std::byte{1}, std::byte{0},
                                         std::byte{0}, std::byte{63}, std::byte{0}};
    append_jpeg_segment(jpeg, 0xDAU, scan);
    jpeg.insert(jpeg.end(), {std::byte{0x12}, std::byte{0xFF}, std::byte{0x00}, std::byte{0x34},
                             std::byte{0xFF}, std::byte{0xD9}});
    return jpeg;
}

std::vector<std::byte> make_exif_jpeg() {
    const auto tiff = make_exif_tiff();
    std::vector<std::byte> payload{std::byte{'E'}, std::byte{'x'}, std::byte{'i'},
                                   std::byte{'f'}, std::byte{0}, std::byte{0}};
    payload.insert(payload.end(), tiff.begin(), tiff.end());
    return make_jpeg_with_metadata(payload);
}

std::uint32_t png_crc(std::string_view type, std::span<const std::byte> data) {
    std::uint32_t crc = 0xFFFF'FFFFU;
    const auto consume = [&crc](std::uint8_t value) {
        crc ^= value;
        for (unsigned int bit = 0U; bit < 8U; ++bit) {
            crc = (crc & 1U) != 0U ? (crc >> 1U) ^ 0xEDB8'8320U : crc >> 1U;
        }
    };
    for (const char value : type) consume(static_cast<std::uint8_t>(static_cast<unsigned char>(value)));
    for (const auto value : data) consume(std::to_integer<std::uint8_t>(value));
    return crc ^ 0xFFFF'FFFFU;
}

void append_png_chunk(std::vector<std::byte>& png, std::string_view type,
                      std::span<const std::byte> data) {
    append_u32_be(png, static_cast<std::uint32_t>(data.size()));
    const auto type_offset = png.size();
    for (const char value : type) png.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    png.insert(png.end(), data.begin(), data.end());
    append_u32_be(png, png_crc(type, data));
    REQUIRE(png.size() > type_offset);
}

std::vector<std::byte> make_png(std::span<const std::byte> exif = {}) {
    std::vector<std::byte> png{std::byte{0x89}, std::byte{'P'}, std::byte{'N'}, std::byte{'G'},
                               std::byte{0x0D}, std::byte{0x0A}, std::byte{0x1A}, std::byte{0x0A}};
    const std::array<std::byte, 13U> header{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
                                            std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
                                            std::byte{8}, std::byte{2}, std::byte{0}, std::byte{0}, std::byte{0}};
    append_png_chunk(png, "IHDR", header);
    if (!exif.empty()) append_png_chunk(png, "eXIf", exif);
    const std::array<std::byte, 19U> software{std::byte{'S'}, std::byte{'o'}, std::byte{'f'}, std::byte{'t'},
                                              std::byte{'w'}, std::byte{'a'}, std::byte{'r'}, std::byte{'e'},
                                              std::byte{0}, std::byte{'P'}, std::byte{'h'}, std::byte{'o'},
                                              std::byte{'t'}, std::byte{'o'}, std::byte{'S'}, std::byte{'u'},
                                              std::byte{'i'}, std::byte{'t'}, std::byte{'e'}};
    append_png_chunk(png, "tEXt", software);
    const std::array<std::byte, 7U> time{std::byte{0x07}, std::byte{0xE8}, std::byte{1},
                                         std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}};
    append_png_chunk(png, "tIME", time);
    const std::array<std::byte, 4U> pixels{std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44}};
    append_png_chunk(png, "IDAT", pixels);
    append_png_chunk(png, "IEND", {});
    return png;
}

std::vector<std::byte> deflate_stored(std::string_view plain) {
    std::vector<std::byte> compressed{std::byte{0x78}, std::byte{0x01}};
    std::uint32_t adler_a = 1U;
    std::uint32_t adler_b{};
    std::size_t offset{};
    while (offset < plain.size()) {
        const auto count = std::min<std::size_t>(plain.size() - offset, 65'535U);
        const bool final_block = offset + count == plain.size();
        compressed.push_back(final_block ? std::byte{0x01} : std::byte{0x00});
        const auto length = static_cast<std::uint16_t>(count);
        const auto inverse = static_cast<std::uint16_t>(~length);
        compressed.push_back(static_cast<std::byte>(length & 0xFFU));
        compressed.push_back(static_cast<std::byte>((length >> 8U) & 0xFFU));
        compressed.push_back(static_cast<std::byte>(inverse & 0xFFU));
        compressed.push_back(static_cast<std::byte>((inverse >> 8U) & 0xFFU));
        for (std::size_t index = 0U; index < count; ++index) {
            const auto value = static_cast<unsigned char>(plain[offset + index]);
            compressed.push_back(static_cast<std::byte>(value));
            adler_a = (adler_a + value) % 65'521U;
            adler_b = (adler_b + adler_a) % 65'521U;
        }
        offset += count;
    }
    if (plain.empty()) compressed.insert(compressed.end(), {std::byte{0x01}, std::byte{0}, std::byte{0},
                                                             std::byte{0xFF}, std::byte{0xFF}});
    append_u32_be(compressed, (adler_b << 16U) | adler_a);
    return compressed;
}

std::vector<std::byte> make_png_with_compressed_xmp(std::span<const std::byte> compressed,
                                                    std::uint8_t compression_flag = 1U) {
    std::vector<std::byte> png{std::byte{0x89}, std::byte{'P'}, std::byte{'N'}, std::byte{'G'},
                               std::byte{0x0D}, std::byte{0x0A}, std::byte{0x1A}, std::byte{0x0A}};
    const std::array<std::byte, 13U> header{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
                                            std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
                                            std::byte{8}, std::byte{2}, std::byte{0}, std::byte{0}, std::byte{0}};
    append_png_chunk(png, "IHDR", header);
    std::vector<std::byte> itxt;
    constexpr std::string_view keyword{"XML:com.adobe.xmp"};
    for (const char value : keyword) itxt.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    itxt.push_back(std::byte{0});
    itxt.push_back(static_cast<std::byte>(compression_flag));
    itxt.push_back(std::byte{0});
    itxt.push_back(std::byte{0});
    itxt.push_back(std::byte{0});
    itxt.insert(itxt.end(), compressed.begin(), compressed.end());
    append_png_chunk(png, "iTXt", itxt);
    const std::array<std::byte, 4U> pixels{std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0x44}};
    append_png_chunk(png, "IDAT", pixels);
    append_png_chunk(png, "IEND", {});
    return png;
}

std::vector<std::byte> make_jpeg_with_app1_segments(const std::vector<std::vector<std::byte>>& payloads) {
    std::vector<std::byte> jpeg{std::byte{0xFF}, std::byte{0xD8}};
    for (const auto& payload : payloads) append_jpeg_segment(jpeg, 0xE1U, payload);
    const std::array<std::byte, 9U> frame{std::byte{8}, std::byte{0}, std::byte{1}, std::byte{0},
                                          std::byte{1}, std::byte{1}, std::byte{1}, std::byte{0x11},
                                          std::byte{0}};
    append_jpeg_segment(jpeg, 0xC0U, frame);
    const std::array<std::byte, 6U> scan{std::byte{1}, std::byte{1}, std::byte{0},
                                         std::byte{0}, std::byte{63}, std::byte{0}};
    append_jpeg_segment(jpeg, 0xDAU, scan);
    jpeg.insert(jpeg.end(), {std::byte{0x12}, std::byte{0xFF}, std::byte{0x00}, std::byte{0x34},
                             std::byte{0xFF}, std::byte{0xD9}});
    return jpeg;
}

std::vector<std::byte> make_standard_xmp(std::string_view guid) {
    constexpr std::string_view prefix{"http://ns.adobe.com/xap/1.0/\0", 29U};
    const std::string xml = "<x:xmpmeta><rdf:RDF><rdf:Description xmpNote:HasExtendedXMP=\"" +
                            std::string(guid) + "\"/></rdf:RDF></x:xmpmeta>";
    std::vector<std::byte> payload;
    for (const char value : prefix) payload.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    for (const char value : xml) payload.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    return payload;
}

std::vector<std::byte> make_extended_xmp(std::string_view guid, std::uint32_t full_length,
                                         std::uint32_t packet_offset, std::string_view data) {
    constexpr std::string_view prefix{"http://ns.adobe.com/xmp/extension/\0", 35U};
    std::vector<std::byte> payload;
    for (const char value : prefix) payload.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    for (const char value : guid) payload.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    append_u32_be(payload, full_length);
    append_u32_be(payload, packet_offset);
    for (const char value : data) payload.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    return payload;
}

void append_webp_chunk(std::vector<std::byte>& webp, std::string_view type,
                       std::span<const std::byte> data) {
    for (const char value : type) webp.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    append_u32_le(webp, static_cast<std::uint32_t>(data.size()));
    webp.insert(webp.end(), data.begin(), data.end());
    if ((data.size() & 1U) != 0U) webp.push_back(std::byte{0});
}

std::vector<std::byte> make_webp(std::span<const std::byte> exif = {}) {
    std::vector<std::byte> webp{std::byte{'R'}, std::byte{'I'}, std::byte{'F'}, std::byte{'F'},
                                std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
                                std::byte{'W'}, std::byte{'E'}, std::byte{'B'}, std::byte{'P'}};
    const std::array<std::byte, 10U> extended{exif.empty() ? std::byte{0} : std::byte{0x08},
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
        std::byte{0}, std::byte{0}, std::byte{0}};
    append_webp_chunk(webp, "VP8X", extended);
    if (!exif.empty()) append_webp_chunk(webp, "EXIF", exif);
    const std::array<std::byte, 5U> image{std::byte{0x2F}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
    append_webp_chunk(webp, "VP8L", image);
    write_u32_le(webp, 4U, static_cast<std::uint32_t>(webp.size() - 8U));
    return webp;
}

ImageMetadataPrivacyAuditorReport report_of(const OperationResult<ImageMetadataPrivacyAuditorReport>& result) {
    REQUIRE(std::holds_alternative<ImageMetadataPrivacyAuditorReport>(result));
    return std::get<ImageMetadataPrivacyAuditorReport>(result);
}

OperationError error_of(const OperationResult<ImageMetadataPrivacyAuditorReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

bool contains_bytes(std::span<const std::byte> bytes, std::string_view text) {
    return std::search(bytes.begin(), bytes.end(), text.begin(), text.end(), [](std::byte left, char right) {
        return std::to_integer<unsigned char>(left) == static_cast<unsigned char>(right);
    }) != bytes.end();
}

const nudglet::diagnostics::ImageMetadataPrivacyFinding* find_field(
    const ImageMetadataPrivacyAuditorReport& report, ImageMetadataField field) {
    const auto found = std::find_if(report.findings.begin(), report.findings.end(),
                                    [field](const auto& finding) { return finding.field == field; });
    return found == report.findings.end() ? nullptr : &*found;
}

TEST_CASE("JPEG EXIF audit identifies privacy fields without exposing metadata values") {
    const auto jpeg = make_exif_jpeg();
    const auto report = report_of(audit_image_metadata_privacy(jpeg));

    CHECK(report.format == AuditedImageMetadataFormat::jpeg);
    CHECK(report.input_bytes == jpeg.size());
    CHECK(report.preview_bytes == jpeg.size());
    CHECK(report.preview_bytes_data == jpeg);
    CHECK(report.metadata_scan_complete == false);
    CHECK(report.gps_item_count >= 3U);
    CHECK(report.device_identifier_item_count == 1U);
    CHECK(report.timestamp_item_count >= 2U);
    CHECK(report.editing_software_item_count == 1U);
    CHECK(report.embedded_thumbnail_count == 1U);
    CHECK_FALSE(report.embedded_thumbnail_pixels_inspected);
    CHECK_FALSE(report.exif_maker_notes_decoded);
    CHECK_FALSE(report.metadata_values_exposed);
    REQUIRE(find_field(report, ImageMetadataField::gps_coordinates) != nullptr);
    REQUIRE(find_field(report, ImageMetadataField::camera_serial_number) != nullptr);
    REQUIRE(find_field(report, ImageMetadataField::capture_timestamp) != nullptr);
    REQUIRE(find_field(report, ImageMetadataField::editing_software) != nullptr);
    REQUIRE(find_field(report, ImageMetadataField::embedded_thumbnail) != nullptr);
    for (const auto& finding : report.findings) {
        CHECK(finding.source.find("SN12") == std::string_view::npos);
        CHECK(finding.source.find("CamSuite") == std::string_view::npos);
        CHECK(finding.source.find("2024") == std::string_view::npos);
    }
}

TEST_CASE("Classic little-endian TIFF classifies private tags and removes selected values without changing pixels") {
    const auto tiff = make_classic_tiff(true);
    const auto audited = report_of(audit_image_metadata_privacy(tiff));

    CHECK(audited.format == AuditedImageMetadataFormat::tiff);
    CHECK(audited.preview_bytes_data == tiff);
    CHECK(audited.metadata_scan_complete);
    CHECK(audited.device_identifier_item_count == 1U);
    CHECK(audited.timestamp_item_count == 1U);
    CHECK(audited.editing_software_item_count == 1U);
    CHECK(audited.comment_item_count == 1U);
    CHECK_FALSE(audited.metadata_values_exposed);
    for (const auto& finding : audited.findings) {
        CHECK(finding.source.find("CameraX") == std::string_view::npos);
        CHECK(finding.source.find("2025:06:07") == std::string_view::npos);
        CHECK(finding.source.find("PixelEdit") == std::string_view::npos);
    }

    ImageMetadataPrivacyAuditorOptions options;
    options.removal.device_identifiers = true;
    const auto cleaned = report_of(audit_image_metadata_privacy(tiff, options));
    CHECK(cleaned.selected_removals_fully_applied);
    CHECK(cleaned.preview_bytes_data.size() == tiff.size());
    CHECK(std::to_integer<std::uint8_t>(cleaned.preview_bytes_data[8U]) == 8U);
    CHECK_FALSE(contains_bytes(cleaned.preview_bytes_data, "CameraX"));
    CHECK(contains_bytes(cleaned.preview_bytes_data, "PixelEdit"));
    CHECK(contains_bytes(cleaned.preview_bytes_data, "Private author"));
    const std::array<std::byte, 8U> pixels{std::byte{'P'}, std::byte{'I'}, std::byte{'X'}, std::byte{'E'},
                                            std::byte{'L'}, std::byte{'R'}, std::byte{'A'}, std::byte{'W'}};
    CHECK(std::search(cleaned.preview_bytes_data.begin(), cleaned.preview_bytes_data.end(),
                      pixels.begin(), pixels.end()) != cleaned.preview_bytes_data.end());
    CHECK(tiff == make_classic_tiff(true));
}

TEST_CASE("Classic big-endian TIFF timestamps are classified and selectively scrubbed") {
    const auto tiff = make_classic_tiff(false);
    const auto audited = report_of(audit_image_metadata_privacy(tiff));
    CHECK(audited.format == AuditedImageMetadataFormat::tiff);
    CHECK(audited.timestamp_item_count == 1U);
    CHECK(audited.preview_bytes_data == tiff);

    ImageMetadataPrivacyAuditorOptions options;
    options.removal.timestamps = true;
    const auto cleaned = report_of(audit_image_metadata_privacy(tiff, options));
    CHECK(cleaned.selected_removals_fully_applied);
    CHECK(cleaned.preview_bytes_data[8U] == std::byte{0});
    CHECK(cleaned.preview_bytes_data[9U] == std::byte{8});
    CHECK_FALSE(contains_bytes(cleaned.preview_bytes_data, "2025:06:07"));
    CHECK(contains_bytes(cleaned.preview_bytes_data, "CameraX"));
    const std::array<std::byte, 8U> pixels{std::byte{'P'}, std::byte{'I'}, std::byte{'X'}, std::byte{'E'},
                                            std::byte{'L'}, std::byte{'R'}, std::byte{'A'}, std::byte{'W'}};
    CHECK(std::search(cleaned.preview_bytes_data.begin(), cleaned.preview_bytes_data.end(),
                      pixels.begin(), pixels.end()) != cleaned.preview_bytes_data.end());
}

TEST_CASE("TIFF XMP and IPTC tags are inspected and removed without touching raster payload") {
    constexpr std::string_view xmp{"<x:xmpmeta><exif:GPSLatitude>private</exif:GPSLatitude>"
                                   "<dc:description>Private note</dc:description></x:xmpmeta>"};
    const auto xmp_tiff = make_classic_tiff_with_blob(true, 0x02BCU, xmp);
    const auto xmp_report = report_of(audit_image_metadata_privacy(xmp_tiff));
    CHECK(xmp_report.gps_item_count == 1U);
    CHECK(xmp_report.comment_item_count == 1U);
    ImageMetadataPrivacyAuditorOptions xmp_options;
    xmp_options.removal.location = true;
    const auto cleaned_xmp = report_of(audit_image_metadata_privacy(xmp_tiff, xmp_options));
    CHECK(cleaned_xmp.selected_removals_fully_applied);
    CHECK_FALSE(contains_bytes(cleaned_xmp.preview_bytes_data, "GPSLatitude"));
    CHECK_FALSE(contains_bytes(cleaned_xmp.preview_bytes_data, "Private note"));
    CHECK(contains_bytes(cleaned_xmp.preview_bytes_data, "TIFFPIX!"));
    CHECK(cleaned_xmp.block_level_removal_may_remove_unselected_metadata);

    const std::array<std::byte, 10U> iptc_bytes{std::byte{0x1C}, std::byte{0x02}, std::byte{0x5A},
        std::byte{0}, std::byte{5}, std::byte{'P'}, std::byte{'a'}, std::byte{'r'}, std::byte{'i'}, std::byte{'s'}};
    const std::string_view iptc(reinterpret_cast<const char*>(iptc_bytes.data()), iptc_bytes.size());
    const auto iptc_tiff = make_classic_tiff_with_blob(false, 0x83BBU, iptc);
    const auto iptc_report = report_of(audit_image_metadata_privacy(iptc_tiff));
    CHECK(iptc_report.gps_item_count == 1U);
    ImageMetadataPrivacyAuditorOptions iptc_options;
    iptc_options.removal.location = true;
    const auto cleaned_iptc = report_of(audit_image_metadata_privacy(iptc_tiff, iptc_options));
    CHECK(cleaned_iptc.selected_removals_fully_applied);
    CHECK_FALSE(contains_bytes(cleaned_iptc.preview_bytes_data, "Paris"));
    CHECK(contains_bytes(cleaned_iptc.preview_bytes_data, "TIFFPIX!"));
}

TEST_CASE("Malformed classic TIFF and BigTIFF remain opaque and unchanged") {
    const std::array<std::byte, 8U> malformed{std::byte{'I'}, std::byte{'I'}, std::byte{42}, std::byte{0},
        std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF}, std::byte{0x7F}};
    const auto malformed_report = report_of(audit_image_metadata_privacy(malformed));
    CHECK(malformed_report.format == AuditedImageMetadataFormat::tiff);
    CHECK_FALSE(malformed_report.metadata_scan_complete);
    CHECK(malformed_report.preview_bytes_data == std::vector<std::byte>(malformed.begin(), malformed.end()));
    CHECK(malformed_report.opaque_metadata_block_count > 0U);

    const std::array<std::byte, 16U> big_tiff{std::byte{'M'}, std::byte{'M'}, std::byte{0}, std::byte{43},
        std::byte{0}, std::byte{8}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{8}};
    ImageMetadataPrivacyAuditorOptions options;
    options.removal.all_supported_metadata = true;
    const auto big_report = report_of(audit_image_metadata_privacy(big_tiff, options));
    CHECK(big_report.format == AuditedImageMetadataFormat::tiff);
    CHECK_FALSE(big_report.metadata_scan_complete);
    CHECK_FALSE(big_report.selected_removals_fully_applied);
    CHECK(big_report.preview_bytes_data == std::vector<std::byte>(big_tiff.begin(), big_tiff.end()));
    CHECK(big_report.opaque_metadata_block_count > 0U);
}

TEST_CASE("Selecting a JPEG privacy category removes its containing EXIF segment in the preview") {
    const auto jpeg = make_exif_jpeg();
    ImageMetadataPrivacyAuditorOptions options;
    options.removal.location = true;
    const auto report = report_of(audit_image_metadata_privacy(jpeg, options));

    CHECK(report.input_bytes == jpeg.size());
    CHECK(report.preview_bytes < jpeg.size());
    CHECK(report.preview_bytes_data.size() == report.preview_bytes);
    CHECK_FALSE(contains_bytes(report.preview_bytes_data, "Exif"));
    CHECK_FALSE(contains_bytes(report.preview_bytes_data, "CamSuite"));
    CHECK_FALSE(contains_bytes(report.preview_bytes_data, "SN12"));
    CHECK(report.selected_removals_fully_applied);
    CHECK(report.block_level_removal_may_remove_unselected_metadata);
    CHECK(report.image_payload_bytes_preserved);
    const std::array<std::byte, 6U> entropy{std::byte{0x12}, std::byte{0xFF}, std::byte{0},
                                            std::byte{0x34}, std::byte{0xFF}, std::byte{0xD9}};
    CHECK(std::search(report.preview_bytes_data.begin(), report.preview_bytes_data.end(),
                      entropy.begin(), entropy.end()) != report.preview_bytes_data.end());
    CHECK(contains_bytes(jpeg, "CamSuite"));
}

TEST_CASE("JPEG XMP and IPTC metadata are classified and removable as whole application segments") {
    constexpr std::string_view xmp{"<x:xmpmeta><exif:GPSLatitude>hidden</exif:GPSLatitude>"
                                   "<exif:DateTimeOriginal>hidden</exif:DateTimeOriginal>"
                                   "<xmp:CreatorTool>hidden</xmp:CreatorTool>"
                                   "<dc:description>private comment</dc:description></x:xmpmeta>"};
    std::vector<std::byte> xmp_payload;
    constexpr std::string_view xmp_prefix{"http://ns.adobe.com/xap/1.0/\0", 29U};
    for (const char value : xmp_prefix) xmp_payload.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    for (const char value : xmp) xmp_payload.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    auto xmp_jpeg = make_jpeg_with_metadata(xmp_payload);
    const auto xmp_report = report_of(audit_image_metadata_privacy(xmp_jpeg));
    CHECK(xmp_report.gps_item_count == 1U);
    CHECK(xmp_report.timestamp_item_count == 1U);
    CHECK(xmp_report.editing_software_item_count == 1U);
    CHECK(xmp_report.comment_item_count == 1U);
    CHECK(xmp_report.retained_unknown_metadata_may_contain_private_data);
    ImageMetadataPrivacyAuditorOptions xmp_removal;
    xmp_removal.removal.location = true;
    const auto stripped_xmp = report_of(audit_image_metadata_privacy(xmp_jpeg, xmp_removal));
    CHECK_FALSE(contains_bytes(stripped_xmp.preview_bytes_data, "GPSLatitude"));

    constexpr std::array<std::byte, 13U> jpeg_comment{std::byte{'P'}, std::byte{'r'}, std::byte{'i'},
                                                      std::byte{'v'}, std::byte{'a'}, std::byte{'t'},
                                                      std::byte{'e'}, std::byte{' '}, std::byte{'n'},
                                                      std::byte{'o'}, std::byte{'t'}, std::byte{'e'},
                                                      std::byte{'!'}};
    const auto comment_jpeg = make_jpeg_with_metadata(jpeg_comment, 0xFEU);
    const auto comment_report = report_of(audit_image_metadata_privacy(comment_jpeg));
    CHECK(comment_report.comment_item_count == 1U);
    ImageMetadataPrivacyAuditorOptions comment_removal;
    comment_removal.removal.comments_and_authorship = true;
    const auto cleaned_comment = report_of(audit_image_metadata_privacy(comment_jpeg, comment_removal));
    CHECK_FALSE(contains_bytes(cleaned_comment.preview_bytes_data, "Private note"));

    std::vector<std::byte> iim{std::byte{0x1C}, std::byte{2}, std::byte{90}, std::byte{0}, std::byte{5},
                               std::byte{'P'}, std::byte{'a'}, std::byte{'r'}, std::byte{'i'}, std::byte{'s'},
                               std::byte{0x1C}, std::byte{2}, std::byte{55}, std::byte{0}, std::byte{8},
                               std::byte{'2'}, std::byte{'0'}, std::byte{'2'}, std::byte{'4'}, std::byte{'0'},
                               std::byte{'1'}, std::byte{'0'}, std::byte{'2'}};
    std::vector<std::byte> photoshop{std::byte{'P'}, std::byte{'h'}, std::byte{'o'}, std::byte{'t'},
                                     std::byte{'o'}, std::byte{'s'}, std::byte{'h'}, std::byte{'o'},
                                     std::byte{'p'}, std::byte{' '}, std::byte{'3'}, std::byte{'.'},
                                     std::byte{'0'}, std::byte{0}, std::byte{'8'}, std::byte{'B'},
                                     std::byte{'I'}, std::byte{'M'}, std::byte{4}, std::byte{4},
                                     std::byte{0}, std::byte{0}};
    append_u32_be(photoshop, static_cast<std::uint32_t>(iim.size()));
    photoshop.insert(photoshop.end(), iim.begin(), iim.end());
    if ((iim.size() & 1U) != 0U) photoshop.push_back(std::byte{0});
    auto iptc_jpeg = make_jpeg_with_metadata(photoshop, 0xEDU);
    ImageMetadataPrivacyAuditorOptions location_options;
    location_options.removal.location = true;
    const auto iptc_report = report_of(audit_image_metadata_privacy(iptc_jpeg, location_options));
    CHECK(iptc_report.gps_item_count >= 1U);
    CHECK(iptc_report.timestamp_item_count >= 1U);
    CHECK(iptc_report.selected_removals_fully_applied);
    CHECK_FALSE(contains_bytes(iptc_report.preview_bytes_data, "Paris"));
}

TEST_CASE("Compressed PNG iTXt XMP is bounded, scanned without exposing values, and removable") {
    constexpr std::string_view secret{"37.77,private-location"};
    const std::string xml = "<x:xmpmeta><exif:GPSLatitude>" + std::string(secret) +
                            "</exif:GPSLatitude></x:xmpmeta>";
    const auto compressed = deflate_stored(xml);
    const auto png = make_png_with_compressed_xmp(compressed);
    const auto report = report_of(audit_image_metadata_privacy(png));

    CHECK(report.format == AuditedImageMetadataFormat::png);
    CHECK(report.gps_item_count == 1U);
    CHECK_FALSE(report.metadata_scan_complete);
    CHECK_FALSE(report.metadata_values_exposed);
    for (const auto& finding : report.findings) CHECK(finding.source.find(secret) == std::string_view::npos);

    ImageMetadataPrivacyAuditorOptions removal;
    removal.removal.location = true;
    const auto cleaned = report_of(audit_image_metadata_privacy(png, removal));
    CHECK(cleaned.selected_removals_fully_applied);
    CHECK_FALSE(contains_bytes(cleaned.preview_bytes_data, secret));
    CHECK_FALSE(contains_bytes(cleaned.preview_bytes_data, "iTXt"));
}

TEST_CASE("Malformed and over-limit compressed PNG XMP fail closed without leaking values") {
    const std::array<std::byte, 4U> malformed_zlib{std::byte{0x78}, std::byte{0x01},
                                                   std::byte{0xFF}, std::byte{0xFF}};
    CHECK(error_of(audit_image_metadata_privacy(make_png_with_compressed_xmp(malformed_zlib))).code ==
          OperationErrorCode::invalid_input);

    std::string oversized(1U << 20U, 'x');
    oversized.replace(0U, 25U, "<exif:GPSLatitude>private</exif:GPSLatitude>");
    const auto oversized_compressed = deflate_stored(oversized);
    const auto oversized_png = make_png_with_compressed_xmp(oversized_compressed);
    const auto report = report_of(audit_image_metadata_privacy(oversized_png));
    CHECK_FALSE(report.metadata_scan_complete);
    CHECK(report.gps_item_count == 0U);
    CHECK_FALSE(report.metadata_values_exposed);
    CHECK(report.retained_unknown_metadata_may_contain_private_data);
    for (const auto& finding : report.findings) CHECK(finding.source.find("private") == std::string_view::npos);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto valid_compressed = deflate_stored("<x:xmpmeta/>");
    CHECK(error_of(audit_image_metadata_privacy(make_png_with_compressed_xmp(valid_compressed), {},
                                                cancellation.get_token())).code == OperationErrorCode::cancelled);
}

TEST_CASE("JPEG extended XMP reassembles by standard GUID, accepts exact duplicate chunks, and strips as a group") {
    constexpr std::string_view guid{"0123456789ABCDEF0123456789ABCDEF"};
    constexpr std::string_view secret{"secret-location-value"};
    const std::string xml = "<x:xmpmeta><exif:GPSLatitude>" + std::string(secret) +
                            "</exif:GPSLatitude></x:xmpmeta>";
    const auto split = xml.size() / 2U;
    const auto first = xml.substr(0U, split);
    const auto second = xml.substr(split);
    const auto standard = make_standard_xmp(guid);
    const auto tail = make_extended_xmp(guid, static_cast<std::uint32_t>(xml.size()),
                                        static_cast<std::uint32_t>(split), second);
    const auto head = make_extended_xmp(guid, static_cast<std::uint32_t>(xml.size()), 0U, first);
    const auto jpeg = make_jpeg_with_app1_segments({standard, tail, head, head});

    ImageMetadataPrivacyAuditorOptions complete_scan;
    complete_scan.xmp_values_inspected_by_caller = true;
    const auto report = report_of(audit_image_metadata_privacy(jpeg, complete_scan));
    CHECK(report.gps_item_count == 1U);
    CHECK(report.metadata_scan_complete);
    CHECK_FALSE(report.metadata_values_exposed);
    for (const auto& finding : report.findings) CHECK(finding.source.find(secret) == std::string_view::npos);

    complete_scan.removal.location = true;
    const auto cleaned = report_of(audit_image_metadata_privacy(jpeg, complete_scan));
    CHECK(cleaned.selected_removals_fully_applied);
    CHECK_FALSE(contains_bytes(cleaned.preview_bytes_data, "http://ns.adobe.com/xmp/extension/"));
    CHECK_FALSE(contains_bytes(cleaned.preview_bytes_data, "http://ns.adobe.com/xap/1.0/"));
    CHECK_FALSE(contains_bytes(cleaned.preview_bytes_data, secret));
}

TEST_CASE("JPEG extended XMP gaps, conflicting duplicates, and missing GUID references remain opaque") {
    constexpr std::string_view guid{"ABCDEF0123456789ABCDEF0123456789"};
    const std::string xml = "<x:xmpmeta><exif:GPSLatitude>private</exif:GPSLatitude></x:xmpmeta>";
    const auto standard = make_standard_xmp(guid);
    const auto partial = make_extended_xmp(guid, static_cast<std::uint32_t>(xml.size()), 0U,
                                           std::string_view(xml).substr(0U, xml.size() / 2U));
    const auto gap_report = report_of(audit_image_metadata_privacy(make_jpeg_with_app1_segments({standard, partial})));
    CHECK_FALSE(gap_report.metadata_scan_complete);
    CHECK(gap_report.gps_item_count == 0U);
    CHECK(gap_report.opaque_metadata_block_count > 0U);
    CHECK_FALSE(gap_report.metadata_values_exposed);

    auto conflicting = std::string_view(xml).substr(0U, xml.size() / 2U);
    std::string different(conflicting);
    different[0] = different[0] == '<' ? '!' : '<';
    const auto overlap_a = make_extended_xmp(guid, static_cast<std::uint32_t>(xml.size()), 0U, conflicting);
    const auto overlap_b = make_extended_xmp(guid, static_cast<std::uint32_t>(xml.size()), 0U, different);
    const auto conflict_report = report_of(audit_image_metadata_privacy(
        make_jpeg_with_app1_segments({standard, overlap_a, overlap_b})));
    CHECK_FALSE(conflict_report.metadata_scan_complete);
    CHECK(conflict_report.gps_item_count == 0U);
    CHECK(conflict_report.opaque_metadata_block_count > 0U);

    const auto missing_report = report_of(audit_image_metadata_privacy(make_jpeg_with_app1_segments({standard})));
    CHECK_FALSE(missing_report.metadata_scan_complete);
    CHECK_FALSE(missing_report.metadata_values_exposed);

    constexpr std::string_view extension_prefix{"http://ns.adobe.com/xmp/extension/\0", 35U};
    std::vector<std::byte> truncated_extension;
    for (const char value : extension_prefix) {
        truncated_extension.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    }
    truncated_extension.push_back(std::byte{'A'});
    CHECK(error_of(audit_image_metadata_privacy(make_jpeg_with_app1_segments({truncated_extension}))).code ==
          OperationErrorCode::invalid_input);

    const auto over_limit_chunk = make_extended_xmp(guid, (1U << 20U) + 1U, 0U, "<x");
    const auto over_limit_report = report_of(audit_image_metadata_privacy(
        make_jpeg_with_app1_segments({standard, over_limit_chunk})));
    CHECK_FALSE(over_limit_report.metadata_scan_complete);
    CHECK(over_limit_report.opaque_metadata_block_count > 0U);
    CHECK_FALSE(over_limit_report.metadata_values_exposed);
}

TEST_CASE("JPEG XMP DTDs and entity declarations are retained opaque and never resolved") {
    constexpr std::string_view payload{
        "<!DOCTYPE x:xmpmeta [<!ENTITY hidden 'secret-value'>]>"
        "<x:xmpmeta><exif:GPSLatitude>&hidden;</exif:GPSLatitude></x:xmpmeta>"};
    constexpr std::string_view prefix{"http://ns.adobe.com/xap/1.0/\0", 29U};
    std::vector<std::byte> xmp;
    for (const char value : prefix) xmp.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    for (const char value : payload) xmp.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    const auto report = report_of(audit_image_metadata_privacy(make_jpeg_with_metadata(xmp)));

    CHECK_FALSE(report.metadata_scan_complete);
    CHECK(report.gps_item_count == 0U);
    CHECK(report.retained_unknown_metadata_may_contain_private_data);
    CHECK_FALSE(report.metadata_values_exposed);
    for (const auto& finding : report.findings) CHECK(finding.source.find("secret-value") == std::string_view::npos);

    constexpr std::string_view malformed_xml{"<x:xmpmeta><exif:GPSLatitude>private-value"};
    std::vector<std::byte> malformed_packet;
    for (const char value : prefix) malformed_packet.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    for (const char value : malformed_xml) {
        malformed_packet.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    }
    const auto malformed_report = report_of(audit_image_metadata_privacy(make_jpeg_with_metadata(malformed_packet)));
    CHECK_FALSE(malformed_report.metadata_scan_complete);
    CHECK(malformed_report.gps_item_count == 1U);
    CHECK(malformed_report.retained_unknown_metadata_may_contain_private_data);
    CHECK_FALSE(malformed_report.metadata_values_exposed);
    for (const auto& finding : malformed_report.findings) {
        CHECK(finding.source.find("private-value") == std::string_view::npos);
    }
}

TEST_CASE("PNG selected removal and correction alter only bounded metadata previews") {
    const auto png = make_png();
    ImageMetadataPrivacyAuditorOptions removal;
    removal.removal.editing_software = true;
    const auto removed = report_of(audit_image_metadata_privacy(png, removal));
    CHECK(removed.format == AuditedImageMetadataFormat::png);
    CHECK(removed.preview_bytes < png.size());
    CHECK_FALSE(contains_bytes(removed.preview_bytes_data, "PhotoSuite"));
    CHECK(contains_bytes(removed.preview_bytes_data, "tIME"));
    CHECK(removed.selected_removals_fully_applied);
    CHECK(removed.potentially_sensitive_metadata_remains);
    CHECK(removed.image_payload_bytes_preserved);
    CHECK(png == make_png());

    ImageMetadataPrivacyAuditorOptions correction;
    correction.correct_png_modification_time = true;
    correction.png_modification_time = PngModificationTime{2025U, 12U, 31U, 23U, 59U, 58U};
    const auto corrected = report_of(audit_image_metadata_privacy(png, correction));
    CHECK(corrected.correction_applied);
    CHECK(corrected.input_bytes == png.size());
    CHECK(corrected.preview_bytes == png.size());
    CHECK(corrected.preview_bytes_data != png);
    CHECK(png == make_png());
    const std::array<std::byte, 4U> time_marker{std::byte{'t'}, std::byte{'I'}, std::byte{'M'}, std::byte{'E'}};
    const auto time_chunk = std::search(corrected.preview_bytes_data.begin(), corrected.preview_bytes_data.end(),
                                        time_marker.begin(), time_marker.end());
    REQUIRE(time_chunk != corrected.preview_bytes_data.end());
    const auto type_offset = static_cast<std::size_t>(time_chunk - corrected.preview_bytes_data.begin());
    const auto data_offset = type_offset + 4U;
    CHECK(corrected.preview_bytes_data[data_offset] == std::byte{0x07});
    CHECK(corrected.preview_bytes_data[data_offset + 1U] == std::byte{0xE9});
    CHECK(corrected.preview_bytes_data[data_offset + 2U] == std::byte{12});
    CHECK(corrected.preview_bytes_data[data_offset + 3U] == std::byte{31});
    const auto corrected_crc = png_crc("tIME", std::span<const std::byte>(corrected.preview_bytes_data)
                                                       .subspan(type_offset + 4U, 7U));
    CHECK(read_u32_be(corrected.preview_bytes_data, data_offset + 7U) == corrected_crc);
}

TEST_CASE("All supported PNG metadata removal preserves IDAT while removing metadata chunks") {
    const auto png = make_png();
    ImageMetadataPrivacyAuditorOptions options;
    options.removal.all_supported_metadata = true;
    const auto report = report_of(audit_image_metadata_privacy(png, options));
    CHECK(report.preview_bytes < png.size());
    CHECK_FALSE(contains_bytes(report.preview_bytes_data, "tEXt"));
    CHECK_FALSE(contains_bytes(report.preview_bytes_data, "tIME"));
    CHECK(contains_bytes(report.preview_bytes_data, "IDAT"));
    CHECK(report.selected_removals_fully_applied);
}

TEST_CASE("PNG eXIf uses the bounded TIFF auditor and selective removal preview") {
    const auto tiff = make_exif_tiff();
    const auto png = make_png(tiff);
    const auto report = report_of(audit_image_metadata_privacy(png));
    CHECK(report.format == AuditedImageMetadataFormat::png);
    CHECK(report.gps_item_count >= 3U);
    CHECK(report.device_identifier_item_count == 1U);
    CHECK(report.embedded_thumbnail_count == 1U);
    CHECK(contains_bytes(png, "SN12"));

    ImageMetadataPrivacyAuditorOptions options;
    options.removal.device_identifiers = true;
    const auto cleaned = report_of(audit_image_metadata_privacy(png, options));
    CHECK(cleaned.selected_removals_fully_applied);
    CHECK_FALSE(contains_bytes(cleaned.preview_bytes_data, "SN12"));
    CHECK(contains_bytes(cleaned.preview_bytes_data, "IDAT"));
}

TEST_CASE("WebP EXIF metadata is classified and removed with RIFF size and VP8X flags updated") {
    const auto tiff = make_exif_tiff();
    const auto webp = make_webp(tiff);
    const auto report = report_of(audit_image_metadata_privacy(webp));
    CHECK(report.format == AuditedImageMetadataFormat::webp);
    CHECK(report.input_bytes == webp.size());
    CHECK(report.preview_bytes == webp.size());
    CHECK(report.preview_bytes_data == webp);
    CHECK(report.gps_item_count >= 3U);
    CHECK_FALSE(report.metadata_values_exposed);

    ImageMetadataPrivacyAuditorOptions options;
    options.removal.location = true;
    const auto cleaned = report_of(audit_image_metadata_privacy(webp, options));
    CHECK(cleaned.selected_removals_fully_applied);
    CHECK(cleaned.preview_bytes < webp.size());
    CHECK_FALSE(contains_bytes(cleaned.preview_bytes_data, "EXIF"));
    CHECK(read_u32_le(cleaned.preview_bytes_data, 4U) == cleaned.preview_bytes_data.size() - 8U);
    CHECK((std::to_integer<std::uint8_t>(cleaned.preview_bytes_data[20U]) & 0x08U) == 0U);
    CHECK(contains_bytes(cleaned.preview_bytes_data, "VP8L"));
    CHECK(cleaned.image_payload_bytes_preserved);
    CHECK(contains_bytes(webp, "SN12"));
}

TEST_CASE("JPEG JFXX thumbnails are identified and can be removed from the preview") {
    std::vector<std::byte> jfxx{std::byte{'J'}, std::byte{'F'}, std::byte{'X'}, std::byte{'X'},
                                std::byte{0}, std::byte{0x10}, std::byte{0xFF}, std::byte{0xD8},
                                std::byte{0x12}, std::byte{0x34}, std::byte{0xFF}, std::byte{0xD9}};
    const auto jpeg = make_jpeg_with_metadata(jfxx, 0xE0U);
    const auto report = report_of(audit_image_metadata_privacy(jpeg));
    CHECK(report.embedded_thumbnail_count == 1U);
    CHECK_FALSE(report.metadata_scan_complete);
    CHECK_FALSE(report.embedded_thumbnail_pixels_inspected);

    ImageMetadataPrivacyAuditorOptions options;
    options.removal.all_supported_metadata = true;
    const auto cleaned = report_of(audit_image_metadata_privacy(jpeg, options));
    CHECK_FALSE(contains_bytes(cleaned.preview_bytes_data, "JFXX"));
    CHECK(cleaned.selected_removals_fully_applied);
}

TEST_CASE("Malformed streams, unsupported formats, oversized input, and invalid corrections are rejected") {
    auto corrupt_png = make_png();
    corrupt_png[corrupt_png.size() - 5U] ^= std::byte{1};
    CHECK(error_of(audit_image_metadata_privacy(corrupt_png)).code == OperationErrorCode::invalid_input);

    const std::array<std::byte, 8U> malformed_tiff{std::byte{'I'}, std::byte{'I'}, std::byte{42}, std::byte{0},
                                                   std::byte{0xFF}, std::byte{0xFF}, std::byte{0xFF}, std::byte{0x7F}};
    std::vector<std::byte> malformed_exif{std::byte{'E'}, std::byte{'x'}, std::byte{'i'},
                                          std::byte{'f'}, std::byte{0}, std::byte{0}};
    malformed_exif.insert(malformed_exif.end(), malformed_tiff.begin(), malformed_tiff.end());
    CHECK(error_of(audit_image_metadata_privacy(make_jpeg_with_metadata(malformed_exif))).code ==
          OperationErrorCode::invalid_input);

    const std::array<std::byte, 6U> gif{std::byte{'G'}, std::byte{'I'}, std::byte{'F'},
                                        std::byte{'8'}, std::byte{'9'}, std::byte{'a'}};
    CHECK(error_of(audit_image_metadata_privacy(gif)).code == OperationErrorCode::unsupported);

    ImageMetadataPrivacyAuditorOptions small_limit;
    small_limit.maximum_input_bytes = 8U;
    CHECK(error_of(audit_image_metadata_privacy(make_png(), small_limit)).code == OperationErrorCode::invalid_input);

    ImageMetadataPrivacyAuditorOptions invalid_time;
    invalid_time.correct_png_modification_time = true;
    invalid_time.png_modification_time = PngModificationTime{2025U, 2U, 29U, 12U, 0U, 0U};
    CHECK(error_of(audit_image_metadata_privacy(make_png(), invalid_time)).code == OperationErrorCode::invalid_input);

    std::vector<std::byte> minimal_xmp{std::byte{'x'}};
    const auto jpeg = make_jpeg_with_metadata(minimal_xmp);
    ImageMetadataPrivacyAuditorOptions jpeg_correction;
    jpeg_correction.correct_png_modification_time = true;
    CHECK(error_of(audit_image_metadata_privacy(jpeg, jpeg_correction)).code == OperationErrorCode::unsupported);
    CHECK(error_of(audit_image_metadata_privacy(make_webp(), jpeg_correction)).code == OperationErrorCode::unsupported);
}

TEST_CASE("Cancellation is honored before parsing and output never mutates the caller's input") {
    const auto png = make_png();
    std::stop_source cancellation;
    cancellation.request_stop();
    CHECK(error_of(audit_image_metadata_privacy(png, {}, cancellation.get_token())).code ==
          OperationErrorCode::cancelled);
    CHECK(png == make_png());
}

} // namespace
