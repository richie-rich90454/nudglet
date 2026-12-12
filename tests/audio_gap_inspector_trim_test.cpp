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

void append_u32(std::string& bytes, std::uint32_t value) {
    for (std::size_t index = 0U; index < 4U; ++index) {
        bytes.push_back(static_cast<char>((value >> (index * 8U)) & 0xffU));
    }
}

void append_chunk(std::string& bytes, std::string_view name, std::string_view value) {
    bytes.append(name);
    append_u32(bytes, static_cast<std::uint32_t>(value.size()));
    bytes.append(value);
    if ((value.size() & 1U) != 0U) bytes.push_back('\0');
}

std::string make_wave(std::string_view samples) {
    std::string body = "WAVE";
    std::string format;
    append_u16(format, 1U);
    append_u16(format, 1U);
    append_u32(format, 8'000U);
    append_u32(format, 8'000U);
    append_u16(format, 1U);
    append_u16(format, 8U);
    append_chunk(body, "fmt ", format);
    append_chunk(body, "JUNK", "odd");
    append_chunk(body, "data", samples);
    append_chunk(body, "LIST", "tag");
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

} // namespace
