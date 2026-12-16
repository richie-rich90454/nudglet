// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/animated_image_integrity.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>

using namespace nudglet::diagnostics;

namespace {
void append_le16(std::string& output, std::uint16_t value) {
    output.push_back(static_cast<char>(value & 0xFFU));
    output.push_back(static_cast<char>(value >> 8U));
}

void append_le24(std::string& output, std::uint32_t value) {
    output.push_back(static_cast<char>(value & 0xFFU));
    output.push_back(static_cast<char>((value >> 8U) & 0xFFU));
    output.push_back(static_cast<char>((value >> 16U) & 0xFFU));
}

void append_be16(std::string& output, std::uint16_t value) {
    output.push_back(static_cast<char>(value >> 8U));
    output.push_back(static_cast<char>(value & 0xFFU));
}

void append_be32(std::string& output, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) output.push_back(static_cast<char>((value >> shift) & 0xFFU));
}

void append_le32(std::string& output, std::uint32_t value) {
    for (int shift = 0; shift <= 24; shift += 8) output.push_back(static_cast<char>((value >> shift) & 0xFFU));
}

std::uint32_t crc32(std::string_view input) {
    std::uint32_t crc = 0xFFFFFFFFU;
    for (const unsigned char byte : input) {
        crc ^= byte;
        for (unsigned bit = 0U; bit < 8U; ++bit) {
            crc = (crc >> 1U) ^ ((crc & 1U) != 0U ? 0xEDB88320U : 0U);
        }
    }
    return ~crc;
}

void png_chunk(std::string& output, std::string_view type, std::string_view payload) {
    append_be32(output, static_cast<std::uint32_t>(payload.size()));
    output.append(type);
    output.append(payload);
    append_be32(output, crc32(std::string(type) + std::string(payload)));
}

std::string gif_frame(std::uint16_t delay, std::uint8_t transparent_index = 0U) {
    std::string frame("\x21\xF9\x04", 3U);
    frame.push_back('\x0D'); // Restore previous, transparency enabled.
    append_le16(frame, delay);
    frame.push_back(static_cast<char>(transparent_index));
    frame.push_back('\0');
    frame.push_back('\x2C');
    append_le16(frame, 0U);
    append_le16(frame, 0U);
    append_le16(frame, 1U);
    append_le16(frame, 1U);
    frame.push_back('\0');
    frame.push_back('\x02');
    frame.append("\x02\x44\x01\0", 4U);
    return frame;
}

std::string make_gif() {
    std::string bytes("GIF89a", 6U);
    append_le16(bytes, 1U);
    append_le16(bytes, 1U);
    bytes.push_back('\x80');
    bytes.push_back('\0'); // Background color index.
    bytes.push_back('\0'); // Pixel aspect ratio.
    bytes.append("\0\0\0\xFF\xFF\xFF", 6U);
    bytes.append("\x21\xFF\x0BNETSCAPE2.0\x03\x01\0\0\0", 19U);
    bytes += gif_frame(0U, 5U);
    bytes += gif_frame(15U, 0U);
    bytes.push_back('\x3B');
    return bytes;
}

std::string make_valid_gif() {
    std::string bytes("GIF89a", 6U);
    append_le16(bytes, 1U);
    append_le16(bytes, 1U);
    bytes.push_back('\x80');
    bytes.push_back('\0'); // Background color index.
    bytes.push_back('\0'); // Pixel aspect ratio.
    bytes.append("\0\0\0\xFF\xFF\xFF", 6U);
    bytes.append("\x21\xFF\x0BNETSCAPE2.0\x03\x01\0\0\0", 19U);
    bytes += gif_frame(10U, 0U);
    bytes += gif_frame(10U, 0U);
    bytes.push_back('\x3B');
    return bytes;
}

std::string png_control(std::uint32_t sequence, std::uint32_t width, std::uint32_t height,
                        std::uint16_t delay_numerator, std::uint16_t delay_denominator,
                        std::uint8_t disposal, std::uint8_t blend) {
    std::string payload;
    append_be32(payload, sequence);
    append_be32(payload, width);
    append_be32(payload, height);
    append_be32(payload, 0U);
    append_be32(payload, 0U);
    append_be16(payload, delay_numerator);
    append_be16(payload, delay_denominator);
    payload.push_back(static_cast<char>(disposal));
    payload.push_back(static_cast<char>(blend));
    return payload;
}

std::string make_apng(bool bad_sequence = false) {
    std::string bytes("\x89PNG\r\n\x1A\n", 8U);
    std::string ihdr;
    append_be32(ihdr, 1U);
    append_be32(ihdr, 1U);
    ihdr.append("\x08\x06\0\0\0", 5U);
    png_chunk(bytes, "IHDR", ihdr);
    std::string actl;
    append_be32(actl, 2U);
    append_be32(actl, 0U);
    png_chunk(bytes, "acTL", actl);
    png_chunk(bytes, "fcTL", png_control(0U, 1U, 1U, 0U, 100U, 2U, 0U));
    const std::string compressed("\x78\x9C\x63\x60\0\x02\0\0\x05\0\x01", 11U);
    png_chunk(bytes, "IDAT", compressed);
    png_chunk(bytes, "fcTL", png_control(bad_sequence ? 9U : 1U, 1U, 1U, 1U, 10U, 0U, 1U));
    std::string fdat;
    append_be32(fdat, bad_sequence ? 10U : 2U);
    fdat += compressed;
    png_chunk(bytes, "fdAT", fdat);
    png_chunk(bytes, "IEND", {});
    return bytes;
}

std::string make_static_png() {
    std::string bytes("\x89PNG\r\n\x1A\n", 8U);
    std::string ihdr;
    append_be32(ihdr, 1U);
    append_be32(ihdr, 1U);
    ihdr.append("\x08\x06\0\0\0", 5U);
    png_chunk(bytes, "IHDR", ihdr);
    const std::string compressed("\x78\x9C\x63\x60\0\x02\0\0\x05\0\x01", 11U);
    png_chunk(bytes, "IDAT", compressed);
    png_chunk(bytes, "IEND", {});
    return bytes;
}

std::string webp_chunk(std::string_view name, std::string_view payload) {
    std::string chunk(name);
    append_le32(chunk, static_cast<std::uint32_t>(payload.size()));
    chunk.append(payload);
    if ((payload.size() & 1U) != 0U) chunk.push_back('\0');
    return chunk;
}

std::string webp_frame(std::uint32_t duration) {
    std::string frame;
    append_le24(frame, 0U);
    append_le24(frame, 0U);
    append_le24(frame, 0U); // Width minus one.
    append_le24(frame, 0U); // Height minus one.
    append_le24(frame, duration);
    frame.push_back('\x02'); // No-blend (source) mode.
    std::string vp8l("\x2F\x00\x00\x00\x00", 5U);
    frame += webp_chunk("VP8L", vp8l);
    return webp_chunk("ANMF", frame);
}

std::string make_webp() {
    std::string body("WEBP", 4U);
    std::string extended(10U, '\0');
    extended[0] = '\x02'; // Animation flag.
    body += webp_chunk("VP8X", extended);
    std::string animation(6U, '\0');
    body += webp_chunk("ANIM", animation);
    body += webp_frame(0U);
    body += webp_frame(0U);
    std::string result("RIFF", 4U);
    append_le32(result, static_cast<std::uint32_t>(body.size()));
    result += body;
    return result;
}

bool has_finding(const AnimatedImageIntegrityReport& report, AnimatedImageFindingCode code) {
    for (const auto& finding : report.findings) if (finding.code == code) return true;
    return false;
}

std::filesystem::path temporary_file(std::string_view extension) {
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::filesystem::temp_directory_path() /
        ("nudglet-animated-image-" + std::to_string(nonce) + std::string(extension));
}

} // namespace

TEST_CASE("Animated image integrity reports GIF timing, disposal, palette, loop, and exact payload duplicates") {
    const auto inspected = inspect_animated_image_integrity(make_gif());
    REQUIRE(std::holds_alternative<AnimatedImageIntegrityReport>(inspected));
    const auto& report = std::get<AnimatedImageIntegrityReport>(inspected);
    CHECK(report.format == AnimatedImageFormat::gif);
    CHECK(report.canvas_width == 1U);
    CHECK(report.canvas_height == 1U);
    CHECK(report.global_palette_entries == 2U);
    CHECK(report.frames_examined == 2U);
    CHECK(report.loop_metadata_present);
    CHECK(report.loops_forever);
    REQUIRE(report.frames.size() == 2U);
    CHECK(report.frames[0].duration_ms == 0U);
    CHECK(report.frames[0].disposal == AnimatedImageDisposal::previous);
    CHECK(report.frames[1].duration_ms == 150U);
    CHECK(has_finding(report, AnimatedImageFindingCode::zero_duration));
    CHECK(has_finding(report, AnimatedImageFindingCode::palette_index_out_of_range));
    CHECK(has_finding(report, AnimatedImageFindingCode::duplicate_encoded_frame));
}

TEST_CASE("Animated image integrity reports APNG timing, disposal, loop, and sequence failures") {
    const auto inspected = inspect_animated_image_integrity(make_apng());
    REQUIRE(std::holds_alternative<AnimatedImageIntegrityReport>(inspected));
    const auto& report = std::get<AnimatedImageIntegrityReport>(inspected);
    CHECK(report.format == AnimatedImageFormat::apng);
    CHECK(report.declared_frame_count == 2U);
    CHECK(report.frames_examined == 2U);
    CHECK(report.loops_forever);
    REQUIRE(report.frames.size() == 2U);
    CHECK(report.frames[0].duration_ms == 0U);
    CHECK(report.frames[0].disposal == AnimatedImageDisposal::previous);
    CHECK(report.frames[1].blend == AnimatedImageBlend::over);
    CHECK(has_finding(report, AnimatedImageFindingCode::duplicate_encoded_frame));
    CHECK(has_finding(report, AnimatedImageFindingCode::zero_duration));

    const auto malformed = inspect_animated_image_integrity(make_apng(true));
    REQUIRE(std::holds_alternative<AnimatedImageIntegrityReport>(malformed));
    CHECK(has_finding(std::get<AnimatedImageIntegrityReport>(malformed),
                      AnimatedImageFindingCode::invalid_sequence_number));
}

TEST_CASE("Animated image integrity reports WebP frame durations, disposal, loops, and duplicates") {
    const auto inspected = inspect_animated_image_integrity(make_webp());
    REQUIRE(std::holds_alternative<AnimatedImageIntegrityReport>(inspected));
    const auto& report = std::get<AnimatedImageIntegrityReport>(inspected);
    CHECK(report.format == AnimatedImageFormat::webp);
    CHECK(report.frames_examined == 2U);
    CHECK(report.loop_count == 0U);
    CHECK(report.loops_forever);
    CHECK(report.frames[0].duration_ms == 0U);
    CHECK(report.frames[0].blend == AnimatedImageBlend::source);
    CHECK(has_finding(report, AnimatedImageFindingCode::duplicate_encoded_frame));
    CHECK(has_finding(report, AnimatedImageFindingCode::zero_duration));
}

TEST_CASE("Animated image integrity bounds input and frame work and observes cancellation") {
    const auto gif = make_gif();
    AnimatedImageIntegrityOptions byte_limit;
    byte_limit.maximum_input_bytes = gif.size() - 1U;
    const auto oversized = inspect_animated_image_integrity(gif, byte_limit);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(oversized));

    AnimatedImageIntegrityOptions frame_limit;
    frame_limit.maximum_frames = 1U;
    const auto limited = inspect_animated_image_integrity(gif, frame_limit);
    REQUIRE(std::holds_alternative<AnimatedImageIntegrityReport>(limited));
    CHECK_FALSE(std::get<AnimatedImageIntegrityReport>(limited).metadata_scan_complete);
    CHECK(has_finding(std::get<AnimatedImageIntegrityReport>(limited), AnimatedImageFindingCode::frame_limit_reached));

    std::stop_source stopped;
    stopped.request_stop();
    const auto cancelled_result = inspect_animated_image_integrity(gif, {}, stopped.get_token());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(cancelled_result));
    CHECK(std::get<nudglet::OperationError>(cancelled_result).code == nudglet::OperationErrorCode::cancelled);
}

TEST_CASE("Animated image file inspection performs bounded GIF decoding") {
    const auto path = temporary_file(".gif");
    const auto gif = make_valid_gif();
    {
        std::ofstream output(path, std::ios::binary);
        REQUIRE(output.good());
        output.write(gif.data(), static_cast<std::streamsize>(gif.size()));
        REQUIRE(output.good());
    }
    const auto inspected = inspect_animated_image_file(path);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    REQUIRE(std::holds_alternative<AnimatedImageIntegrityReport>(inspected));
    const auto& report = std::get<AnimatedImageIntegrityReport>(inspected);
    CHECK(report.decode_status == AnimatedImageDecodeStatus::complete);
    CHECK(report.decoded_frame_count == 2U);
    CHECK(has_finding(report, AnimatedImageFindingCode::duplicate_decoded_frame));
}

TEST_CASE("Animated image integrity explicitly rejects unsupported static and unknown formats") {
    const auto static_png = inspect_animated_image_integrity(make_static_png());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(static_png));
    CHECK(std::get<nudglet::OperationError>(static_png).code == nudglet::OperationErrorCode::unsupported);
    std::string static_webp("RIFF\x04\0\0\0WEBP", 12U);
    const auto unsupported = inspect_animated_image_integrity(static_webp);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(unsupported));
    CHECK(std::get<nudglet::OperationError>(unsupported).code == nudglet::OperationErrorCode::unsupported);
    const auto unknown = inspect_animated_image_integrity("not-an-animation");
    REQUIRE(std::holds_alternative<nudglet::OperationError>(unknown));
    CHECK(std::get<nudglet::OperationError>(unknown).code == nudglet::OperationErrorCode::unsupported);
}
