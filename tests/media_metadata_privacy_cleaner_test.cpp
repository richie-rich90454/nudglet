// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/media_metadata_privacy_cleaner.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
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
using nudglet::OperationResult;
using nudglet::diagnostics::MediaMetadataPrivacyCleanerReport;
using nudglet::diagnostics::MetadataMediaFormat;
using nudglet::diagnostics::MetadataRemovalSelection;
using nudglet::diagnostics::inspect_and_clean_media_metadata;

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

std::uint32_t crc32(std::string_view type, std::span<const std::byte> data) {
    std::uint32_t crc = 0xFFFF'FFFFU;
    const auto consume = [&crc](std::uint8_t value) {
        crc ^= value;
        for (unsigned int bit = 0U; bit < 8U; ++bit) {
            crc = (crc & 1U) != 0U ? (crc >> 1U) ^ 0xEDB8'8320U : crc >> 1U;
        }
    };
    for (const char character : type) {
        consume(static_cast<std::uint8_t>(static_cast<unsigned char>(character)));
    }
    for (const auto value : data) {
        consume(std::to_integer<std::uint8_t>(value));
    }
    return crc ^ 0xFFFF'FFFFU;
}

void append_png_chunk(std::vector<std::byte>& png, std::string_view type,
                      std::span<const std::byte> data) {
    REQUIRE(type.size() == 4U);
    append_u32_be(png, static_cast<std::uint32_t>(data.size()));
    const auto type_offset = png.size();
    for (const char character : type) {
        png.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
    }
    png.insert(png.end(), data.begin(), data.end());
    append_u32_be(png, crc32(type, data));
    CHECK(png.size() > type_offset);
}

std::vector<std::byte> compress_text(std::string_view value) {
    uLongf compressed_size = compressBound(static_cast<uLong>(value.size()));
    std::vector<std::byte> compressed(static_cast<std::size_t>(compressed_size));
    const int result = compress2(reinterpret_cast<Bytef*>(compressed.data()), &compressed_size,
                                 reinterpret_cast<const Bytef*>(value.data()),
                                 static_cast<uLong>(value.size()), Z_BEST_SPEED);
    REQUIRE(result == Z_OK);
    compressed.resize(static_cast<std::size_t>(compressed_size));
    return compressed;
}

void append_text_bytes(std::vector<std::byte>& bytes, std::string_view value) {
    for (const char character : value) {
        bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
    }
}

std::vector<std::byte> make_png(bool include_unknown_critical = false, bool include_exif = false,
                                bool include_compressed_text = false,
                                std::string_view compressed_location_value = "37.7749,-122.4194") {
    std::vector<std::byte> png{std::byte{0x89}, std::byte{'P'}, std::byte{'N'}, std::byte{'G'},
                               std::byte{0x0D}, std::byte{0x0A}, std::byte{0x1A}, std::byte{0x0A}};
    const std::array<std::byte, 13U> ihdr{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
                                          std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
                                          std::byte{8}, std::byte{2}, std::byte{0}, std::byte{0}, std::byte{0}};
    append_png_chunk(png, "IHDR", ihdr);
    if (include_unknown_critical) {
        const std::array<std::byte, 1U> opaque{std::byte{0x42}};
        append_png_chunk(png, "ABCD", opaque);
    }
    if (include_exif) {
        const std::array<std::byte, 14U> exif{std::byte{'I'}, std::byte{'I'}, std::byte{42}, std::byte{0},
                                             std::byte{8}, std::byte{0}, std::byte{0}, std::byte{0},
                                             std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
                                             std::byte{0}, std::byte{0}};
        append_png_chunk(png, "eXIf", exif);
    }
    const std::array<std::byte, 22U> software{
        std::byte{'S'}, std::byte{'o'}, std::byte{'f'}, std::byte{'t'}, std::byte{'w'}, std::byte{'a'},
        std::byte{'r'}, std::byte{'e'}, std::byte{0}, std::byte{'C'}, std::byte{'a'}, std::byte{'m'},
        std::byte{'e'}, std::byte{'r'}, std::byte{'a'}, std::byte{'S'}, std::byte{'u'}, std::byte{'i'},
        std::byte{'t'}, std::byte{'e'}, std::byte{0}, std::byte{'!'}};
    append_png_chunk(png, "tEXt", software);
    const std::array<std::byte, 23U> comment{
        std::byte{'C'}, std::byte{'o'}, std::byte{'m'}, std::byte{'m'}, std::byte{'e'}, std::byte{'n'},
        std::byte{'t'}, std::byte{0}, std::byte{'S'}, std::byte{'e'}, std::byte{'c'}, std::byte{'r'},
        std::byte{'e'}, std::byte{'t'}, std::byte{' '}, std::byte{'n'}, std::byte{'o'}, std::byte{'t'},
        std::byte{'e'}, std::byte{0}, std::byte{'x'}, std::byte{'y'}, std::byte{'z'}};
    append_png_chunk(png, "tEXt", comment);
    if (include_compressed_text) {
        auto compressed_software = compress_text("CameraSuite");
        std::vector<std::byte> ztxt;
        append_text_bytes(ztxt, "Software");
        ztxt.push_back(std::byte{0});
        ztxt.push_back(std::byte{0});
        ztxt.insert(ztxt.end(), compressed_software.begin(), compressed_software.end());
        append_png_chunk(png, "zTXt", ztxt);

        auto compressed_location = compress_text(compressed_location_value);
        std::vector<std::byte> itxt;
        append_text_bytes(itxt, "Location");
        itxt.insert(itxt.end(), {std::byte{0}, std::byte{1}, std::byte{0}, std::byte{0}, std::byte{0}});
        itxt.insert(itxt.end(), compressed_location.begin(), compressed_location.end());
        append_png_chunk(png, "iTXt", itxt);
    }
    const std::array<std::byte, 7U> time{std::byte{0x07}, std::byte{0xE8}, std::byte{1},
                                         std::byte{2}, std::byte{3}, std::byte{4}, std::byte{5}};
    append_png_chunk(png, "tIME", time);
    // A 1x1 RGB scanline encoded as a zlib stream with one uncompressed DEFLATE block.
    const std::array<std::byte, 15U> image_data{std::byte{0x78}, std::byte{0x01}, std::byte{0x01},
                                                std::byte{0x04}, std::byte{0x00}, std::byte{0xFB},
                                                std::byte{0xFF}, std::byte{0x00}, std::byte{0x00},
                                                std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
                                                std::byte{0x00}, std::byte{0x00}, std::byte{0x01}};
    append_png_chunk(png, "IDAT", image_data);
    append_png_chunk(png, "IEND", {});
    return png;
}

void append_jpeg_segment(std::vector<std::byte>& jpeg, std::uint8_t marker,
                         std::span<const std::byte> payload) {
    jpeg.push_back(std::byte{0xFF});
    jpeg.push_back(static_cast<std::byte>(marker));
    append_u16_be(jpeg, static_cast<std::uint16_t>(payload.size() + 2U));
    jpeg.insert(jpeg.end(), payload.begin(), payload.end());
}

std::vector<std::byte> make_jpeg() {
    std::vector<std::byte> jpeg{std::byte{0xFF}, std::byte{0xD8}};
    const std::array<std::byte, 6U> exif{std::byte{'E'}, std::byte{'x'}, std::byte{'i'},
                                        std::byte{'f'}, std::byte{0}, std::byte{0}};
    append_jpeg_segment(jpeg, 0xE1U, exif);
    const std::array<std::byte, 6U> comment{std::byte{'P'}, std::byte{'r'}, std::byte{'i'},
                                           std::byte{'v'}, std::byte{'a'}, std::byte{'t'}};
    append_jpeg_segment(jpeg, 0xFEU, comment);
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

MediaMetadataPrivacyCleanerReport report_of(const OperationResult<MediaMetadataPrivacyCleanerReport>& result) {
    REQUIRE(std::holds_alternative<MediaMetadataPrivacyCleanerReport>(result));
    return std::get<MediaMetadataPrivacyCleanerReport>(result);
}

OperationError error_of(const OperationResult<MediaMetadataPrivacyCleanerReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

bool contains_bytes(std::span<const std::byte> bytes, std::string_view text) {
    return std::search(bytes.begin(), bytes.end(), text.begin(), text.end(), [](std::byte left, char right) {
        return std::to_integer<unsigned char>(left) == static_cast<unsigned char>(right);
    }) != bytes.end();
}

TEST_CASE("PNG cleaner removes selected fields while preserving unrelated comments and opaque image data") {
    const auto png = make_png();
    MetadataRemovalSelection selection;
    selection.recording_software = true;
    selection.timestamps = true;
    const auto report = report_of(inspect_and_clean_media_metadata(png, selection));

    CHECK(report.format == MetadataMediaFormat::png);
    CHECK(report.input_bytes == png.size());
    CHECK(report.changed);
    CHECK(report.removed_block_count == 2U);
    CHECK(report.removed_byte_count > 0U);
    CHECK(report.cleaned_bytes.size() + report.removed_byte_count == png.size());
    CHECK_FALSE(contains_bytes(report.cleaned_bytes, "CameraSuite"));
    CHECK(report.findings[2].block_type == "PNG modification time");
    CHECK(contains_bytes(report.cleaned_bytes, "Secret note"));
    CHECK(contains_bytes(report.cleaned_bytes, "IDAT"));
    CHECK(report.selection_fully_applied);
    CHECK_FALSE(report.embedded_image_payloads_inspected);
    REQUIRE(report.findings.size() == 3U);
    CHECK(report.findings[0].removed);
    CHECK_FALSE(report.findings[1].removed);
    CHECK(report.findings[2].removed);
    CHECK(report.findings[0].block_type == "PNG text metadata");
}

TEST_CASE("PNG inspection is read-only without a selection and never returns text values as diagnostics") {
    const auto png = make_png();
    const auto report = report_of(inspect_and_clean_media_metadata(png));

    CHECK(report.format == MetadataMediaFormat::png);
    CHECK_FALSE(report.changed);
    CHECK(report.output_bytes == png.size());
    CHECK(report.cleaned_bytes == png);
    CHECK(report.removed_block_count == 0U);
    for (const auto& finding : report.findings) {
        CHECK(finding.block_type.find("Secret") == std::string_view::npos);
        CHECK(finding.block_type.find("CameraSuite") == std::string_view::npos);
    }
}

TEST_CASE("PNG zTXt and compressed iTXt streams are boundedly validated and selected values stay private") {
    const auto png = make_png(false, false, true);
    MetadataRemovalSelection selection;
    selection.location = true;
    const auto report = report_of(inspect_and_clean_media_metadata(png, selection));

    CHECK(report.compressed_png_text_streams_validated == 2U);
    CHECK(report.removed_block_count == 1U);
    REQUIRE(report.findings.size() == 5U);
    CHECK(report.findings[2].block_type == "PNG compressed text metadata");
    CHECK_FALSE(report.findings[2].removed);
    CHECK(report.findings[3].block_type == "PNG international text metadata");
    CHECK(report.findings[3].removed);
    CHECK(contains_bytes(report.cleaned_bytes, "Software"));
    CHECK_FALSE(contains_bytes(report.cleaned_bytes, "Location"));
    CHECK_FALSE(contains_bytes(report.cleaned_bytes, "37.7749,-122.4194"));
    CHECK(report.selection_fully_applied);
}

TEST_CASE("PNG compressed text expansion is capped before any cleaned output is returned") {
    const std::string oversized(
        nudglet::diagnostics::kMediaMetadataPrivacyCleanerMaximumExpandedTextStreamBytes + 1U, 'x');
    const auto png = make_png(false, false, true, oversized);
    const auto error = error_of(inspect_and_clean_media_metadata(png));
    CHECK(error.code == OperationErrorCode::invalid_input);
}

TEST_CASE("JPEG cleaner removes full EXIF and comment segments without changing scan data") {
    const auto jpeg = make_jpeg();
    MetadataRemovalSelection selection;
    selection.location = true;
    const auto report = report_of(inspect_and_clean_media_metadata(jpeg, selection));

    CHECK(report.format == MetadataMediaFormat::jpeg);
    CHECK(report.changed);
    CHECK(report.removed_block_count == 2U);
    CHECK(report.cleaned_bytes.size() + report.removed_byte_count == jpeg.size());
    REQUIRE(report.findings.size() == 2U);
    CHECK(report.findings[0].block_type == "JPEG EXIF block");
    CHECK(report.findings[0].removed);
    CHECK(report.findings[1].block_type == "JPEG comment");
    CHECK(report.findings[1].removed);
    const std::array<std::byte, 6U> preserved_entropy{std::byte{0x12}, std::byte{0xFF}, std::byte{0x00},
                                                      std::byte{0x34}, std::byte{0xFF}, std::byte{0xD9}};
    CHECK(std::search(report.cleaned_bytes.begin(), report.cleaned_bytes.end(), preserved_entropy.begin(),
                      preserved_entropy.end()) != report.cleaned_bytes.end());
    CHECK(report.selection_fully_applied);
}

TEST_CASE("PNG privacy-field selections remove the whole EXIF chunk conservatively") {
    const auto png = make_png(false, true);
    MetadataRemovalSelection selection;
    selection.location = true;
    const auto report = report_of(inspect_and_clean_media_metadata(png, selection));

    REQUIRE(report.findings.size() == 4U);
    CHECK(report.findings[0].block_type == "PNG eXIf metadata");
    CHECK(report.findings[0].removed);
    CHECK(report.removed_block_count == 1U);
    CHECK(report.selection_fully_applied);
    CHECK(report.cleaned_bytes.size() + report.removed_byte_count == png.size());
}

TEST_CASE("JPEG inspection without removal preserves the exact source byte stream") {
    const auto jpeg = make_jpeg();
    const auto report = report_of(inspect_and_clean_media_metadata(jpeg));

    CHECK(report.format == MetadataMediaFormat::jpeg);
    CHECK_FALSE(report.changed);
    CHECK(report.cleaned_bytes == jpeg);
    CHECK(report.findings.size() == 2U);
    CHECK_FALSE(report.findings[0].removed);
    CHECK_FALSE(report.findings[1].removed);
}

TEST_CASE("Cleaner reports unclassified critical PNG data that it must preserve") {
    const auto png = make_png(true);
    MetadataRemovalSelection selection;
    selection.other_metadata = true;
    const auto report = report_of(inspect_and_clean_media_metadata(png, selection));

    CHECK(report.unclassified_metadata_retained_count == 1U);
    CHECK_FALSE(report.selection_fully_applied);
    CHECK(contains_bytes(report.cleaned_bytes, "ABCD"));
    CHECK_FALSE(report.embedded_image_payloads_inspected);
}

TEST_CASE("Cleaner rejects malformed CRCs and unsupported formats and honors bounds and cancellation") {
    auto corrupt_png = make_png();
    corrupt_png[corrupt_png.size() - 5U] ^= std::byte{0x01};
    CHECK(error_of(inspect_and_clean_media_metadata(corrupt_png)).code == OperationErrorCode::invalid_input);

    auto truncated_jpeg = make_jpeg();
    truncated_jpeg.pop_back();
    CHECK(error_of(inspect_and_clean_media_metadata(truncated_jpeg)).code == OperationErrorCode::invalid_input);

    const std::array<std::byte, 4U> unknown{std::byte{'n'}, std::byte{'o'}, std::byte{'p'}, std::byte{'e'}};
    CHECK(error_of(inspect_and_clean_media_metadata(unknown)).code == OperationErrorCode::unsupported);

    const auto png = make_png();
    nudglet::diagnostics::MediaMetadataPrivacyCleanerOptions small_limit;
    small_limit.maximum_input_bytes = 1U;
    CHECK(error_of(inspect_and_clean_media_metadata(png, {}, small_limit)).code ==
          OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    CHECK(error_of(inspect_and_clean_media_metadata(png, {}, {}, cancellation.get_token())).code ==
          OperationErrorCode::cancelled);
}

} // namespace
