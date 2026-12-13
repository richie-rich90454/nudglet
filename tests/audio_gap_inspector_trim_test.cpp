// SPDX-License-Identifier: GPL-3.0-only
#include "../app/desktop/audio_gap_inspector_trim.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::AudioGapInspectorReport;
using nudglet::diagnostics::AudioTrimPreview;
using nudglet::desktop::make_audio_gap_trimmed_wave;

void append_u16(std::string& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<char>(value & 0xffU));
    bytes.push_back(static_cast<char>((value >> 8U) & 0xffU));
}

void append_u16_be(std::string& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<char>((value >> 8U) & 0xffU));
    bytes.push_back(static_cast<char>(value & 0xffU));
}

void append_u32(std::string& bytes, std::uint32_t value) {
    for (std::size_t index = 0U; index < 4U; ++index) {
        bytes.push_back(static_cast<char>((value >> (index * 8U)) & 0xffU));
    }
}

void append_u32_be(std::string& bytes, std::uint32_t value) {
    for (std::size_t index = 0U; index < 4U; ++index) {
        bytes.push_back(static_cast<char>((value >> ((3U - index) * 8U)) & 0xffU));
    }
}

void write_u64(std::string& bytes, std::size_t offset, std::uint64_t value) {
    for (std::size_t index = 0U; index < 8U; ++index) {
        bytes[offset + index] = static_cast<char>((value >> (index * 8U)) & 0xffU);
    }
}

void write_u32(std::string& bytes, std::size_t offset, std::uint32_t value) {
    for (std::size_t index = 0U; index < 4U; ++index) {
        bytes[offset + index] = static_cast<char>((value >> (index * 8U)) & 0xffU);
    }
}

std::uint32_t read_u32(std::string_view bytes, std::size_t offset) {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset])) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 1U])) << 8U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 2U])) << 16U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 3U])) << 24U);
}

std::uint32_t read_u32_be(std::string_view bytes, std::size_t offset) {
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset])) << 24U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 1U])) << 16U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 2U])) << 8U) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 3U]));
}

std::uint64_t read_u64(std::string_view bytes, std::size_t offset) {
    return static_cast<std::uint64_t>(read_u32(bytes, offset)) |
           (static_cast<std::uint64_t>(read_u32(bytes, offset + 4U)) << 32U);
}

void append_chunk(std::string& bytes, std::string_view name, std::string_view value) {
    bytes.append(name);
    append_u32(bytes, static_cast<std::uint32_t>(value.size()));
    bytes.append(value);
    if ((value.size() & 1U) != 0U) bytes.push_back('\0');
}

void append_chunk_be(std::string& bytes, std::string_view name, std::string_view value) {
    bytes.append(name);
    append_u32_be(bytes, static_cast<std::uint32_t>(value.size()));
    bytes.append(value);
    if ((value.size() & 1U) != 0U) bytes.push_back('\0');
}

std::string make_format(bool big_endian = false) {
    std::string format;
    if (big_endian) {
        append_u16_be(format, 1U);
        append_u16_be(format, 1U);
        append_u32_be(format, 8'000U);
        append_u32_be(format, 8'000U);
        append_u16_be(format, 1U);
        append_u16_be(format, 8U);
    } else {
        append_u16(format, 1U);
        append_u16(format, 1U);
        append_u32(format, 8'000U);
        append_u32(format, 8'000U);
        append_u16(format, 1U);
        append_u16(format, 8U);
    }
    return format;
}

std::string make_wave(std::string_view samples) {
    std::string body = "WAVE";
    const std::string format = make_format();
    append_chunk(body, "fmt ", format);
    append_chunk(body, "JUNK", "odd");
    append_chunk(body, "data", samples);
    append_chunk(body, "LIST", "tag");
    std::string wave = "RIFF";
    append_u32(wave, static_cast<std::uint32_t>(body.size()));
    wave.append(body);
    return wave;
}

std::string make_rifx(std::string_view samples) {
    std::string body = "WAVE";
    const std::string format = make_format(true);
    append_chunk_be(body, "fmt ", format);
    append_chunk_be(body, "JUNK", "odd");
    append_chunk_be(body, "data", samples);
    append_chunk_be(body, "LIST", "tag");
    std::string wave = "RIFX";
    append_u32_be(wave, static_cast<std::uint32_t>(body.size()));
    wave.append(body);
    return wave;
}

std::string make_rf64(std::string_view samples) {
    std::string wave = "RF64";
    append_u32(wave, 0xffffffffU);
    wave.append("WAVE");
    std::string ds64(28U, '\0');
    append_chunk(wave, "ds64", ds64);
    const std::string format = make_format();
    append_chunk(wave, "fmt ", format);
    append_chunk(wave, "JUNK", "odd");
    wave.append("data");
    append_u32(wave, 0xffffffffU);
    wave.append(samples);
    if ((samples.size() & 1U) != 0U) wave.push_back('\0');
    append_chunk(wave, "LIST", "tag");
    write_u64(wave, 20U, wave.size() - 8U);
    write_u64(wave, 28U, samples.size());
    write_u64(wave, 36U, samples.size());
    return wave;
}

std::string make_repeated_chunks_wave() {
    std::string body = "WAVE";
    const std::string format = make_format();
    append_chunk(body, "fmt ", format);
    append_chunk(body, "JUNK", "one");
    append_chunk(body, "fmt ", format);
    append_chunk(body, "data", "AB");
    append_chunk(body, "LIST", "meta");
    append_chunk(body, "data", "CDE");
    append_chunk(body, "LIST", "end");
    std::string wave = "RIFF";
    append_u32(wave, static_cast<std::uint32_t>(body.size()));
    wave.append(body);
    return wave;
}

std::string make_conflicting_format_wave() {
    std::string body = "WAVE";
    const std::string first_format = make_format();
    std::string second_format = first_format;
    write_u32(second_format, 4U, 16'000U);
    write_u32(second_format, 8U, 16'000U);
    append_chunk(body, "fmt ", first_format);
    append_chunk(body, "fmt ", second_format);
    append_chunk(body, "data", "ABCDE");
    std::string wave = "RIFF";
    append_u32(wave, static_cast<std::uint32_t>(body.size()));
    wave.append(body);
    return wave;
}

std::string make_extensible_wave(std::string_view samples) {
    std::string format;
    append_u16(format, 0xfffeU);
    append_u16(format, 1U);
    append_u32(format, 8'000U);
    append_u32(format, 8'000U);
    append_u16(format, 1U);
    append_u16(format, 8U);
    append_u16(format, 22U);
    append_u16(format, 8U);
    append_u32(format, 1U);
    append_u32(format, 1U);
    format.append("\0\0\x10\0\x80\0\0\xaa\0\x38\x9b\x71", 12U);
    std::string body = "WAVE";
    append_chunk(body, "fmt ", format);
    append_chunk(body, "JUNK", "extended");
    append_chunk(body, "data", samples);
    std::string wave = "RIFF";
    append_u32(wave, static_cast<std::uint32_t>(body.size()));
    wave.append(body);
    return wave;
}

AudioGapInspectorReport report_for(std::string_view wave, std::uint64_t start, std::uint64_t end,
                                   std::uint64_t frame_count) {
    const auto analysis = nudglet::diagnostics::inspect_audio_gaps(wave);
    REQUIRE(std::holds_alternative<AudioGapInspectorReport>(analysis));
    auto report = std::get<AudioGapInspectorReport>(analysis);
    report.sample_data_bytes = static_cast<std::size_t>(frame_count);
    report.channels = 1U;
    report.bits_per_sample = 8U;
    report.frame_count = frame_count;
    report.trim_preview = AudioTrimPreview{start, end, start, end, start, frame_count - end};
    return report;
}

OperationError error_of(const OperationResult<std::string>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

TEST_CASE("Audio trim export keeps surrounding WAVE chunks and repairs RIFF sizes and padding") {
    const std::string samples{"ABCDE", 5U};
    const auto wave = make_wave(samples);
    const auto original = wave;
    const auto report = report_for(wave, 1U, 4U, 5U);

    const auto result = make_audio_gap_trimmed_wave(wave, report);
    REQUIRE(std::holds_alternative<std::string>(result));
    const auto& trimmed = std::get<std::string>(result);
    CHECK(trimmed != wave);
    CHECK(wave == original);
    CHECK(trimmed.substr(0U, 4U) == "RIFF");
    CHECK(trimmed.substr(8U, 4U) == "WAVE");
    CHECK(trimmed.substr(12U + 24U, 4U) == "JUNK");

    std::size_t cursor = 12U;
    bool found_data = false;
    bool found_following_list = false;
    while (cursor + 8U <= trimmed.size()) {
        const auto size = static_cast<std::uint32_t>(static_cast<unsigned char>(trimmed[cursor + 4U])) |
                          (static_cast<std::uint32_t>(static_cast<unsigned char>(trimmed[cursor + 5U])) << 8U) |
                          (static_cast<std::uint32_t>(static_cast<unsigned char>(trimmed[cursor + 6U])) << 16U) |
                          (static_cast<std::uint32_t>(static_cast<unsigned char>(trimmed[cursor + 7U])) << 24U);
        const auto payload = cursor + 8U;
        if (trimmed.compare(cursor, 4U, "data") == 0) {
            found_data = true;
            CHECK(size == 3U);
            CHECK(trimmed.substr(payload, size) == "BCD");
            CHECK(trimmed[payload + size] == '\0');
        } else if (trimmed.compare(cursor, 4U, "LIST") == 0) {
            found_following_list = true;
            CHECK(trimmed.substr(payload, size) == "tag");
        }
        cursor = payload + size + (size & 1U);
    }
    CHECK(found_data);
    CHECK(found_following_list);
    const auto declared_size = static_cast<std::uint32_t>(static_cast<unsigned char>(trimmed[4U])) |
                               (static_cast<std::uint32_t>(static_cast<unsigned char>(trimmed[5U])) << 8U) |
                               (static_cast<std::uint32_t>(static_cast<unsigned char>(trimmed[6U])) << 16U) |
                               (static_cast<std::uint32_t>(static_cast<unsigned char>(trimmed[7U])) << 24U);
    CHECK(declared_size + 8U == trimmed.size());
}

TEST_CASE("Audio trim export rejects absent, stale, and invalid trim previews") {
    const auto wave = make_wave("ABCDE");
    auto missing = report_for(wave, 1U, 4U, 5U);
    missing.trim_preview.reset();
    CHECK(error_of(make_audio_gap_trimmed_wave(wave, missing)).code == OperationErrorCode::invalid_input);

    auto stale = report_for(wave, 1U, 4U, 5U);
    CHECK(error_of(make_audio_gap_trimmed_wave(wave + "stale", stale)).code ==
          OperationErrorCode::invalid_input);

    const auto same_size_different_audio = make_wave("VWXYZ");
    REQUIRE(same_size_different_audio.size() == wave.size());
    CHECK(error_of(make_audio_gap_trimmed_wave(same_size_different_audio, stale)).code ==
          OperationErrorCode::invalid_input);

    auto out_of_range = report_for(wave, 1U, 8U, 5U);
    CHECK(error_of(make_audio_gap_trimmed_wave(wave, out_of_range)).code ==
          OperationErrorCode::invalid_input);
}

TEST_CASE("Audio trim export preserves RIFX byte order and updates big-endian sizes") {
    const auto wave = make_rifx("ABCDE");
    auto report = report_for(wave, 1U, 4U, 5U);
    REQUIRE(report.trim_output_supported);
    REQUIRE(report.container_format == "RIFX/WAVE");

    const auto result = make_audio_gap_trimmed_wave(wave, report);
    REQUIRE(std::holds_alternative<std::string>(result));
    const auto& trimmed = std::get<std::string>(result);
    CHECK(trimmed.substr(0U, 4U) == "RIFX");
    CHECK(read_u32_be(trimmed, 4U) + 8U == trimmed.size());
    CHECK(trimmed.substr(8U, 4U) == "WAVE");

    std::size_t cursor = 12U;
    bool found_data = false;
    bool found_list = false;
    while (cursor + 8U <= trimmed.size()) {
        const auto size = read_u32_be(trimmed, cursor + 4U);
        const auto payload = cursor + 8U;
        if (trimmed.compare(cursor, 4U, "data") == 0) {
            found_data = true;
            CHECK(size == 3U);
            CHECK(trimmed.substr(payload, size) == "BCD");
            CHECK(trimmed[payload + size] == '\0');
        } else if (trimmed.compare(cursor, 4U, "LIST") == 0) {
            found_list = true;
            CHECK(trimmed.substr(payload, size) == "tag");
        }
        cursor = payload + size + (size & 1U);
    }
    CHECK(found_data);
    CHECK(found_list);
}

TEST_CASE("Audio trim export preserves RF64 and repairs ds64 size and frame counts") {
    const auto wave = make_rf64("ABCDE");
    auto report = report_for(wave, 1U, 4U, 5U);
    REQUIRE(report.trim_output_supported);
    REQUIRE(report.container_format == "RF64/WAVE");

    const auto result = make_audio_gap_trimmed_wave(wave, report);
    REQUIRE(std::holds_alternative<std::string>(result));
    const auto& trimmed = std::get<std::string>(result);
    CHECK(trimmed.substr(0U, 4U) == "RF64");
    CHECK(read_u32(trimmed, 4U) == 0xffffffffU);
    CHECK(trimmed.substr(8U, 4U) == "WAVE");
    CHECK(trimmed.substr(12U, 4U) == "ds64");
    CHECK(read_u64(trimmed, 20U) + 8U == trimmed.size());
    CHECK(read_u64(trimmed, 28U) == 3U);
    CHECK(read_u64(trimmed, 36U) == 3U);

    std::size_t cursor = 12U;
    bool found_data = false;
    bool found_following_list = false;
    while (cursor + 8U <= trimmed.size()) {
        const auto size_field = read_u32(trimmed, cursor + 4U);
        const bool is_rf64_data = trimmed.compare(cursor, 4U, "data") == 0;
        const std::size_t size = is_rf64_data ? 3U : size_field;
        const auto payload = cursor + 8U;
        if (is_rf64_data) {
            found_data = true;
            CHECK(size_field == 0xffffffffU);
            CHECK(trimmed.substr(payload, size) == "BCD");
            CHECK(trimmed[payload + size] == '\0');
        } else if (trimmed.compare(cursor, 4U, "LIST") == 0) {
            found_following_list = true;
            CHECK(trimmed.substr(payload, size_field) == "tag");
        }
        cursor = payload + size + (size & 1U);
    }
    CHECK(found_data);
    CHECK(found_following_list);
}

TEST_CASE("Audio trim export keeps repeated format and data chunks in place") {
    const auto wave = make_repeated_chunks_wave();
    const auto original = wave;
    auto report = report_for(wave, 1U, 4U, 5U);
    REQUIRE(report.trim_output_supported);

    const auto result = make_audio_gap_trimmed_wave(wave, report);
    REQUIRE(std::holds_alternative<std::string>(result));
    const auto& trimmed = std::get<std::string>(result);
    CHECK(wave == original);
    CHECK(trimmed.substr(0U, 4U) == "RIFF");
    CHECK(read_u32(trimmed, 4U) + 8U == trimmed.size());

    std::size_t cursor = 12U;
    std::size_t format_count{};
    std::size_t data_count{};
    bool found_junk = false;
    bool found_metadata = false;
    while (cursor + 8U <= trimmed.size()) {
        const auto size = read_u32(trimmed, cursor + 4U);
        const auto payload = cursor + 8U;
        if (trimmed.compare(cursor, 4U, "fmt ") == 0) {
            ++format_count;
        } else if (trimmed.compare(cursor, 4U, "data") == 0) {
            ++data_count;
            if (data_count == 1U) {
                CHECK(size == 1U);
                CHECK(trimmed.substr(payload, size) == "B");
                CHECK(trimmed[payload + size] == '\0');
            } else if (data_count == 2U) {
                CHECK(size == 2U);
                CHECK(trimmed.substr(payload, size) == "CD");
            }
        } else if (trimmed.compare(cursor, 4U, "JUNK") == 0) {
            found_junk = trimmed.substr(payload, size) == "one";
        } else if (trimmed.compare(cursor, 4U, "LIST") == 0 && size == 4U) {
            found_metadata = trimmed.substr(payload, size) == "meta";
        }
        cursor = payload + size + (size & 1U);
    }
    CHECK(format_count == 2U);
    CHECK(data_count == 2U);
    CHECK(found_junk);
    CHECK(found_metadata);
}

TEST_CASE("Audio trim export preserves WAVE_FORMAT_EXTENSIBLE format bytes") {
    const auto wave = make_extensible_wave("ABCDE");
    const auto report = report_for(wave, 1U, 4U, 5U);
    REQUIRE(report.trim_output_supported);
    REQUIRE(report.sample_encoding == nudglet::diagnostics::AudioSampleEncoding::pcm_unsigned_8);

    const auto result = make_audio_gap_trimmed_wave(wave, report);
    REQUIRE(std::holds_alternative<std::string>(result));
    const auto& trimmed = std::get<std::string>(result);
    const auto format_size = read_u32(wave, 16U);
    CHECK(trimmed.substr(12U, 8U + format_size + (format_size & 1U)) ==
          wave.substr(12U, 8U + format_size + (format_size & 1U)));
    CHECK(trimmed.substr(0U, 4U) == "RIFF");
    CHECK(read_u32(trimmed, 4U) + 8U == trimmed.size());
}

TEST_CASE("Audio gap analysis does not enable trimming for conflicting repeated format chunks") {
    const auto wave = make_conflicting_format_wave();
    const auto analysis = nudglet::diagnostics::inspect_audio_gaps(wave);
    const auto* report = std::get_if<AudioGapInspectorReport>(&analysis);
    CHECK((report == nullptr || !report->trim_output_supported));
}

} // namespace
