// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/exif_timestamp_corrector.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::ExifTimestampBatchReport;
using nudglet::diagnostics::ExifTimestampCorrectionOptions;
using nudglet::diagnostics::ExifTimestampImageInput;
using nudglet::diagnostics::ExifTimestampImageStatus;
using nudglet::diagnostics::correct_exif_timestamps_batch;
using nudglet::diagnostics::reverse_exif_timestamp_changes;

using Bytes = std::vector<std::byte>;

void append_byte(Bytes& bytes, std::uint8_t value) {
    bytes.push_back(static_cast<std::byte>(value));
}

void write_u16_le(Bytes& bytes, std::size_t offset, std::uint16_t value) {
    bytes[offset] = static_cast<std::byte>(value & 0xFFU);
    bytes[offset + 1U] = static_cast<std::byte>(value >> 8U);
}

void write_u32_le(Bytes& bytes, std::size_t offset, std::uint32_t value) {
    bytes[offset] = static_cast<std::byte>(value & 0xFFU);
    bytes[offset + 1U] = static_cast<std::byte>((value >> 8U) & 0xFFU);
    bytes[offset + 2U] = static_cast<std::byte>((value >> 16U) & 0xFFU);
    bytes[offset + 3U] = static_cast<std::byte>((value >> 24U) & 0xFFU);
}

void write_u16_be(Bytes& bytes, std::size_t offset, std::uint16_t value) {
    bytes[offset] = static_cast<std::byte>(value >> 8U);
    bytes[offset + 1U] = static_cast<std::byte>(value & 0xFFU);
}

void write_u32_be(Bytes& bytes, std::size_t offset, std::uint32_t value) {
    bytes[offset] = static_cast<std::byte>((value >> 24U) & 0xFFU);
    bytes[offset + 1U] = static_cast<std::byte>((value >> 16U) & 0xFFU);
    bytes[offset + 2U] = static_cast<std::byte>((value >> 8U) & 0xFFU);
    bytes[offset + 3U] = static_cast<std::byte>(value & 0xFFU);
}

void append_u16_be(Bytes& bytes, std::uint16_t value) {
    append_byte(bytes, static_cast<std::uint8_t>(value >> 8U));
    append_byte(bytes, static_cast<std::uint8_t>(value & 0xFFU));
}

void append_bytes(Bytes& bytes, std::string_view value) {
    for (const auto character : value) append_byte(bytes, static_cast<std::uint8_t>(character));
}

void write_entry(Bytes& tiff, std::size_t offset, std::uint16_t tag, std::uint16_t type,
                 std::uint32_t count, std::uint32_t value_or_offset) {
    write_u16_le(tiff, offset, tag);
    write_u16_le(tiff, offset + 2U, type);
    write_u32_le(tiff, offset + 4U, count);
    write_u32_le(tiff, offset + 8U, value_or_offset);
}

std::uint32_t append_tiff_ascii(Bytes& tiff, std::string_view value) {
    const auto offset = static_cast<std::uint32_t>(tiff.size());
    append_bytes(tiff, value);
    append_byte(tiff, 0U);
    return offset;
}

Bytes make_tiff(bool with_offsets = true, std::string_view offset = "+02:00") {
    constexpr std::uint32_t primary_ifd = 8U;
    constexpr std::uint32_t exif_ifd = 38U;
    const std::uint16_t exif_entry_count = with_offsets ? 5U : 2U;
    const auto value_area = static_cast<std::size_t>(exif_ifd) + 2U +
                            static_cast<std::size_t>(exif_entry_count) * 12U + 4U;
    Bytes tiff(value_area, std::byte{0});
    tiff[0U] = static_cast<std::byte>('I');
    tiff[1U] = static_cast<std::byte>('I');
    write_u16_le(tiff, 2U, 42U);
    write_u32_le(tiff, 4U, primary_ifd);

    write_u16_le(tiff, primary_ifd, 2U);
    const auto primary_datetime_entry = static_cast<std::size_t>(primary_ifd) + 2U;
    write_entry(tiff, primary_datetime_entry, 0x0132U, 2U, 20U, 0U);
    write_entry(tiff, primary_datetime_entry + 12U, 0x8769U, 4U, 1U, exif_ifd);
    write_u32_le(tiff, primary_datetime_entry + 24U, 0U);

    write_u16_le(tiff, exif_ifd, exif_entry_count);
    const auto exif_entries = static_cast<std::size_t>(exif_ifd) + 2U;
    const auto original_entry = exif_entries;
    const auto digitized_entry = exif_entries + 12U;
    write_entry(tiff, original_entry, 0x9003U, 2U, 20U, 0U);
    write_entry(tiff, digitized_entry, 0x9004U, 2U, 20U, 0U);
    std::size_t next_entry = exif_entries + 24U;
    const auto datetime = append_tiff_ascii(tiff, "2024:01:01 00:00:00");
    const auto original = append_tiff_ascii(tiff, "2024:01:01 00:00:00");
    const auto digitized = append_tiff_ascii(tiff, "2024:01:01 00:00:00");
    write_u32_le(tiff, primary_datetime_entry + 8U, datetime);
    write_u32_le(tiff, original_entry + 8U, original);
    write_u32_le(tiff, digitized_entry + 8U, digitized);

    if (with_offsets) {
        const auto datetime_offset_entry = next_entry;
        const auto original_offset_entry = next_entry + 12U;
        const auto digitized_offset_entry = next_entry + 24U;
        write_entry(tiff, datetime_offset_entry, 0x9010U, 2U, 7U, 0U);
        write_entry(tiff, original_offset_entry, 0x9011U, 2U, 7U, 0U);
        write_entry(tiff, digitized_offset_entry, 0x9012U, 2U, 7U, 0U);
        next_entry += 36U;
        const auto datetime_offset = append_tiff_ascii(tiff, offset);
        const auto original_offset = append_tiff_ascii(tiff, offset);
        const auto digitized_offset = append_tiff_ascii(tiff, offset);
        write_u32_le(tiff, datetime_offset_entry + 8U, datetime_offset);
        write_u32_le(tiff, original_offset_entry + 8U, original_offset);
        write_u32_le(tiff, digitized_offset_entry + 8U, digitized_offset);
    }
    write_u32_le(tiff, next_entry, 0U);
    return tiff;
}

Bytes make_big_endian_tiff() {
    Bytes tiff(46U, std::byte{0});
    tiff[0U] = static_cast<std::byte>('M');
    tiff[1U] = static_cast<std::byte>('M');
    write_u16_be(tiff, 2U, 42U);
    write_u32_be(tiff, 4U, 8U);
    write_u16_be(tiff, 8U, 1U);
    write_u16_be(tiff, 10U, 0x0132U);
    write_u16_be(tiff, 12U, 2U);
    write_u32_be(tiff, 14U, 20U);
    write_u32_be(tiff, 18U, 26U);
    write_u32_be(tiff, 22U, 0U);
    constexpr std::string_view timestamp{"2024:01:01 00:00:00"};
    for (std::size_t index = 0U; index < timestamp.size(); ++index) {
        tiff[26U + index] = static_cast<std::byte>(timestamp[index]);
    }
    return tiff;
}

Bytes make_jpeg(bool with_offsets = true, std::string_view offset = "+02:00") {
    const auto tiff = make_tiff(with_offsets, offset);
    Bytes jpeg;
    append_byte(jpeg, 0xFFU); append_byte(jpeg, 0xD8U);
    append_byte(jpeg, 0xFFU); append_byte(jpeg, 0xE1U);
    const auto app1_length = static_cast<std::uint16_t>(2U + 6U + tiff.size());
    append_u16_be(jpeg, app1_length);
    append_bytes(jpeg, std::string_view{"Exif\0\0", 6U});
    jpeg.insert(jpeg.end(), tiff.begin(), tiff.end());

    // Structurally complete one-component JPEG frame and scan. The correction does not decode pixels.
    append_byte(jpeg, 0xFFU); append_byte(jpeg, 0xC0U); append_u16_be(jpeg, 11U);
    append_byte(jpeg, 8U); append_u16_be(jpeg, 1U); append_u16_be(jpeg, 1U);
    append_byte(jpeg, 1U); append_byte(jpeg, 1U); append_byte(jpeg, 0x11U); append_byte(jpeg, 0U);
    append_byte(jpeg, 0xFFU); append_byte(jpeg, 0xDAU); append_u16_be(jpeg, 8U);
    append_byte(jpeg, 1U); append_byte(jpeg, 1U); append_byte(jpeg, 0U);
    append_byte(jpeg, 0U); append_byte(jpeg, 63U); append_byte(jpeg, 0U);
    append_byte(jpeg, 0x11U); append_byte(jpeg, 0xFFU); append_byte(jpeg, 0x00U);
    append_byte(jpeg, 0x22U); append_byte(jpeg, 0xFFU); append_byte(jpeg, 0xD9U);
    return jpeg;
}

void append_u32_be(Bytes& bytes, std::uint32_t value) {
    append_byte(bytes, static_cast<std::uint8_t>((value >> 24U) & 0xFFU));
    append_byte(bytes, static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
    append_byte(bytes, static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    append_byte(bytes, static_cast<std::uint8_t>(value & 0xFFU));
}

std::uint32_t png_crc32(const Bytes& bytes, std::size_t offset, std::size_t length) {
    std::uint32_t crc = 0xFFFFFFFFU;
    for (std::size_t index = 0U; index < length; ++index) {
        crc ^= std::to_integer<std::uint8_t>(bytes[offset + index]);
        for (unsigned int bit = 0U; bit < 8U; ++bit) {
            const auto mask = static_cast<std::uint32_t>(0U - (crc & 1U));
            crc = (crc >> 1U) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

void append_png_chunk(Bytes& png, std::string_view type, const Bytes& payload) {
    append_u32_be(png, static_cast<std::uint32_t>(payload.size()));
    const auto type_offset = png.size();
    append_bytes(png, type);
    png.insert(png.end(), payload.begin(), payload.end());
    append_u32_be(png, png_crc32(png, type_offset, type.size() + payload.size()));
}

Bytes make_png() {
    Bytes png;
    append_bytes(png, std::string_view{"\x89PNG\r\n\x1a\n", 8U});
    Bytes ihdr;
    append_u32_be(ihdr, 1U);
    append_u32_be(ihdr, 1U);
    append_byte(ihdr, 8U);
    append_byte(ihdr, 0U);
    append_byte(ihdr, 0U);
    append_byte(ihdr, 0U);
    append_byte(ihdr, 0U);
    append_png_chunk(png, "IHDR", ihdr);
    append_png_chunk(png, "eXIf", make_tiff());
    const Bytes image_data{std::byte{0x78}, std::byte{0x01}, std::byte{0x01}, std::byte{0x02},
                           std::byte{0x00}, std::byte{0xFD}, std::byte{0xFF}, std::byte{0x00},
                           std::byte{0x00}, std::byte{0x00}, std::byte{0x02}, std::byte{0x00},
                           std::byte{0x01}};
    append_png_chunk(png, "IDAT", image_data);
    append_png_chunk(png, "IEND", {});
    return png;
}

void append_u32_le(Bytes& bytes, std::uint32_t value) {
    append_byte(bytes, static_cast<std::uint8_t>(value & 0xFFU));
    append_byte(bytes, static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    append_byte(bytes, static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
    append_byte(bytes, static_cast<std::uint8_t>((value >> 24U) & 0xFFU));
}

void append_webp_chunk(Bytes& webp, std::string_view type, const Bytes& payload) {
    append_bytes(webp, type);
    append_u32_le(webp, static_cast<std::uint32_t>(payload.size()));
    webp.insert(webp.end(), payload.begin(), payload.end());
    if ((payload.size() & 1U) != 0U) append_byte(webp, 0U);
}

Bytes make_webp() {
    Bytes chunks;
    Bytes extended_header(10U, std::byte{0});
    extended_header[0U] = std::byte{0x08}; // VP8X EXIF metadata-present feature bit.
    append_webp_chunk(chunks, "VP8X", extended_header);
    Bytes frame_header{std::byte{0xE0}, std::byte{0}, std::byte{0}, std::byte{0x9D}, std::byte{0x01},
                       std::byte{0x2A}, std::byte{1}, std::byte{0}, std::byte{1}, std::byte{0},
                       std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
                       std::byte{0}, std::byte{0}};
    append_webp_chunk(chunks, "VP8 ", frame_header);
    Bytes exif;
    append_bytes(exif, std::string_view{"Exif\0\0", 6U});
    const auto tiff = make_tiff();
    exif.insert(exif.end(), tiff.begin(), tiff.end());
    append_webp_chunk(chunks, "EXIF", exif);

    Bytes webp;
    append_bytes(webp, "RIFF");
    append_u32_le(webp, static_cast<std::uint32_t>(4U + chunks.size()));
    append_bytes(webp, "WEBP");
    webp.insert(webp.end(), chunks.begin(), chunks.end());
    return webp;
}

} // namespace

TEST_CASE("EXIF timestamp correction applies explicit timezone, DST, drift, and calendar corrections") {
    ExifTimestampCorrectionOptions options;
    options.source_daylight_saving_adjustment_minutes = 60;
    options.target_timezone_offset_minutes = -300;
    options.target_daylight_saving_adjustment_minutes = 30;
    options.camera_clock_drift_seconds = 30;
    options.correction_seconds = 60;
    options.date_correction_days = 1;
    const auto source = make_jpeg();

    const auto result = correct_exif_timestamps_batch({ExifTimestampImageInput{"sample.jpg", source}}, options);
    REQUIRE(std::holds_alternative<ExifTimestampBatchReport>(result));
    const auto& batch = std::get<ExifTimestampBatchReport>(result);
    REQUIRE(batch.images.size() == 1U);
    const auto& image = batch.images.front();
    CHECK(image.status == ExifTimestampImageStatus::corrected);
    CHECK(image.changed_timestamp_count == 3U);
    CHECK(image.changes.size() == 3U);
    CHECK(image.unrelated_bytes_preserved);
    CHECK(image.corrected_values_verified);
    for (const auto& change : image.changes) {
        CHECK(change.before_timestamp == "2024:01:01 00:00:00");
        CHECK(change.after_timestamp == "2024:01:01 16:30:30");
        CHECK(change.before_offset == "+02:00");
        CHECK(change.after_offset == "-04:30");
        CHECK(change.source_offset_minutes == 180);
        CHECK(change.target_offset_minutes == -270);
    }

    const auto undone = reverse_exif_timestamp_changes(image, image.corrected_bytes);
    REQUIRE(std::holds_alternative<std::vector<std::byte>>(undone));
    CHECK(std::get<std::vector<std::byte>>(undone) == source);
}

TEST_CASE("EXIF correction refuses timezone ambiguity and permits an explicit source fallback") {
    const auto source = make_jpeg(false);
    const auto ambiguous = correct_exif_timestamps_batch({ExifTimestampImageInput{"no-offset.jpg", source}});
    REQUIRE(std::holds_alternative<ExifTimestampBatchReport>(ambiguous));
    const auto& failed = std::get<ExifTimestampBatchReport>(ambiguous).images.front();
    CHECK(failed.status == ExifTimestampImageStatus::failed);
    CHECK(failed.error.find("source timezone") != std::string::npos);
    CHECK(failed.corrected_bytes.empty());

    ExifTimestampCorrectionOptions options;
    options.source_timezone_offset_minutes = 120;
    options.correction_seconds = 3600;
    const auto corrected = correct_exif_timestamps_batch({ExifTimestampImageInput{"fallback.jpg", source}}, options);
    REQUIRE(std::holds_alternative<ExifTimestampBatchReport>(corrected));
    const auto& image = std::get<ExifTimestampBatchReport>(corrected).images.front();
    REQUIRE(image.status == ExifTimestampImageStatus::corrected);
    REQUIRE(image.changes.size() == 3U);
    CHECK(image.changes.front().before_timestamp == "2024:01:01 00:00:00");
    CHECK(image.changes.front().after_timestamp == "2024:01:01 01:00:00");
    CHECK_FALSE(image.changes.front().before_offset.has_value());
    CHECK_FALSE(image.changes.front().after_offset.has_value());
}

TEST_CASE("EXIF correction rejects malformed offset values and retains an exact no-op image") {
    const auto malformed = correct_exif_timestamps_batch(
        {ExifTimestampImageInput{"malformed.jpg", make_jpeg(true, "+99:00")}});
    REQUIRE(std::holds_alternative<ExifTimestampBatchReport>(malformed));
    CHECK(std::get<ExifTimestampBatchReport>(malformed).images.front().status == ExifTimestampImageStatus::failed);

    const auto source = make_jpeg();
    const auto unchanged = correct_exif_timestamps_batch({ExifTimestampImageInput{"unchanged.jpg", source}});
    REQUIRE(std::holds_alternative<ExifTimestampBatchReport>(unchanged));
    const auto& image = std::get<ExifTimestampBatchReport>(unchanged).images.front();
    CHECK(image.status == ExifTimestampImageStatus::unchanged);
    CHECK(image.changes.empty());
    CHECK(image.corrected_bytes == source);
    CHECK(image.source_sha256 == image.corrected_sha256);
    CHECK(image.unrelated_bytes_preserved);
    CHECK(image.corrected_values_verified);
}

TEST_CASE("EXIF undo requires exact corrected bytes and the recorded timestamp values") {
    ExifTimestampCorrectionOptions options;
    options.source_timezone_offset_minutes = 120;
    options.correction_seconds = 1;
    const auto corrected = correct_exif_timestamps_batch(
        {ExifTimestampImageInput{"tamper.jpg", make_jpeg(false)}}, options);
    REQUIRE(std::holds_alternative<ExifTimestampBatchReport>(corrected));
    const auto& image = std::get<ExifTimestampBatchReport>(corrected).images.front();
    REQUIRE(image.status == ExifTimestampImageStatus::corrected);
    auto modified = image.corrected_bytes;
    modified.back() ^= std::byte{1};
    const auto undo = reverse_exif_timestamp_changes(image, modified);
    REQUIRE(std::holds_alternative<OperationError>(undo));
    CHECK(std::get<OperationError>(undo).code == OperationErrorCode::invalid_input);
}

TEST_CASE("EXIF timestamp correction supports TIFF, PNG eXIf, and WebP EXIF containers reversibly") {
    ExifTimestampCorrectionOptions options;
    options.target_timezone_offset_minutes = -300;
    options.target_daylight_saving_adjustment_minutes = 60;
    std::vector<ExifTimestampImageInput> inputs;
    inputs.push_back({"sample.tiff", make_tiff()});
    inputs.push_back({"sample.png", make_png()});
    inputs.push_back({"sample.webp", make_webp()});

    const auto result = correct_exif_timestamps_batch(inputs, options);
    REQUIRE(std::holds_alternative<ExifTimestampBatchReport>(result));
    const auto& batch = std::get<ExifTimestampBatchReport>(result);
    REQUIRE(batch.images.size() == inputs.size());
    CHECK(batch.corrected_count == inputs.size());
    CHECK(batch.images[0].format == nudglet::diagnostics::ExifTimestampImageFormat::tiff);
    CHECK(batch.images[1].format == nudglet::diagnostics::ExifTimestampImageFormat::png);
    CHECK(batch.images[2].format == nudglet::diagnostics::ExifTimestampImageFormat::webp);
    for (std::size_t index = 0U; index < batch.images.size(); ++index) {
        const auto& image = batch.images[index];
        CHECK(image.status == ExifTimestampImageStatus::corrected);
        CHECK(image.changes.size() == 3U);
        CHECK(image.unrelated_bytes_preserved);
        CHECK(image.corrected_values_verified);
        for (const auto& change : image.changes) {
            CHECK(change.before_timestamp == "2024:01:01 00:00:00");
            CHECK(change.after_timestamp == "2023:12:31 18:00:00");
            CHECK(change.before_offset == "+02:00");
            CHECK(change.after_offset == "-04:00");
            CHECK(change.source_offset_minutes == 120);
            CHECK(change.target_offset_minutes == -240);
        }
        const auto undone = reverse_exif_timestamp_changes(image, image.corrected_bytes);
        REQUIRE(std::holds_alternative<Bytes>(undone));
        CHECK(std::get<Bytes>(undone) == inputs[index].bytes);
    }
}

TEST_CASE("EXIF timezone and DST corrections remain explicit across a calendar boundary") {
    ExifTimestampCorrectionOptions options;
    options.source_daylight_saving_adjustment_minutes = 60;
    options.target_timezone_offset_minutes = -300;
    options.target_daylight_saving_adjustment_minutes = 60;
    const auto result = correct_exif_timestamps_batch(
        {ExifTimestampImageInput{"manual-dst.jpg", make_jpeg()}}, options);
    REQUIRE(std::holds_alternative<ExifTimestampBatchReport>(result));
    const auto& image = std::get<ExifTimestampBatchReport>(result).images.front();
    REQUIRE(image.status == ExifTimestampImageStatus::corrected);
    REQUIRE(image.changes.size() == 3U);
    CHECK(image.changes.front().after_timestamp == "2023:12:31 17:00:00");
    CHECK(image.changes.front().source_offset_minutes == 180);
    CHECK(image.changes.front().target_offset_minutes == -240);
}

TEST_CASE("Standalone big-endian TIFF timestamp correction uses an explicit source timezone") {
    ExifTimestampCorrectionOptions options;
    options.source_timezone_offset_minutes = -90;
    options.correction_seconds = 60;
    const auto source = make_big_endian_tiff();
    const auto result = correct_exif_timestamps_batch(
        {ExifTimestampImageInput{"big-endian.tif", source}}, options);
    REQUIRE(std::holds_alternative<ExifTimestampBatchReport>(result));
    const auto& image = std::get<ExifTimestampBatchReport>(result).images.front();
    REQUIRE(image.status == ExifTimestampImageStatus::corrected);
    CHECK(image.format == nudglet::diagnostics::ExifTimestampImageFormat::tiff);
    REQUIRE(image.changes.size() == 1U);
    CHECK(image.changes.front().after_timestamp == "2024:01:01 00:01:00");
    const auto undone = reverse_exif_timestamp_changes(image, image.corrected_bytes);
    REQUIRE(std::holds_alternative<Bytes>(undone));
    CHECK(std::get<Bytes>(undone) == source);
}

TEST_CASE("EXIF timestamp correction rejects corrupt PNG checksums and mismatched WebP lengths") {
    auto broken_png = make_png();
    broken_png.back() ^= std::byte{1};
    const auto png_result = correct_exif_timestamps_batch(
        {ExifTimestampImageInput{"bad-checksum.png", std::move(broken_png)}});
    REQUIRE(std::holds_alternative<ExifTimestampBatchReport>(png_result));
    const auto& png_report = std::get<ExifTimestampBatchReport>(png_result).images.front();
    CHECK(png_report.status == ExifTimestampImageStatus::failed);
    CHECK(png_report.error.find("checksum") != std::string::npos);
    CHECK(png_report.corrected_bytes.empty());

    auto broken_webp = make_webp();
    broken_webp[4U] ^= std::byte{1};
    const auto webp_result = correct_exif_timestamps_batch(
        {ExifTimestampImageInput{"bad-length.webp", std::move(broken_webp)}});
    REQUIRE(std::holds_alternative<ExifTimestampBatchReport>(webp_result));
    const auto& webp_report = std::get<ExifTimestampBatchReport>(webp_result).images.front();
    CHECK(webp_report.status == ExifTimestampImageStatus::failed);
    CHECK(webp_report.error.find("RIFF length") != std::string::npos);
    CHECK(webp_report.corrected_bytes.empty());
}

