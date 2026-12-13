// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/audio_speaker_diarizer.h"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <optional>
#include <stop_token>
#include <string>
#include <variant>
#include <vector>

namespace {

using namespace nudglet;
using namespace nudglet::diagnostics;

constexpr std::uint32_t kRate = kAudioSpeakerDiarizerSampleRate;
constexpr std::uint64_t kSegmentMs = 1'200U;

void append_synthetic_voice(std::vector<float>& samples, double fundamental_hz, double amplitude = 0.5) {
    const std::size_t count = static_cast<std::size_t>(kSegmentMs * kRate / 1'000U);
    samples.reserve(samples.size() + count);
    for (std::size_t index = 0U; index < count; ++index) {
        const double time = static_cast<double>(index) / static_cast<double>(kRate);
        const double fundamental = std::sin(2.0 * std::numbers::pi * fundamental_hz * time);
        const double second_harmonic = std::sin(2.0 * std::numbers::pi * fundamental_hz * 2.0 * time);
        const double third_harmonic = std::sin(2.0 * std::numbers::pi * fundamental_hz * 3.0 * time);
        samples.push_back(static_cast<float>(amplitude * (fundamental + 0.3 * second_harmonic +
                                                           0.12 * third_harmonic)));
    }
}

std::vector<AudioTranscriptionSegment> alternating_speakers() {
    return {{0U, 1'200U, "first voice", std::nullopt},
            {1'200U, 2'400U, "second voice", std::nullopt},
            {2'400U, 3'600U, "first voice again", std::nullopt},
            {3'600U, 4'800U, "second voice again", std::nullopt}};
}

TEST_CASE("Acoustic speaker grouping reuses stable labels across alternating voice signatures") {
    std::vector<float> samples;
    append_synthetic_voice(samples, 125.0);
    append_synthetic_voice(samples, 230.0);
    append_synthetic_voice(samples, 125.0);
    append_synthetic_voice(samples, 230.0);
    const auto segments = alternating_speakers();

    const auto grouped = diarize_audio_segments(samples, kRate, segments, 4U);
    REQUIRE(std::holds_alternative<AudioSpeakerDiarizationResult>(grouped));
    const auto& result = std::get<AudioSpeakerDiarizationResult>(grouped);
    REQUIRE(result.speaker_ids.size() == segments.size());
    REQUIRE(result.assigned_segment_count == 4U);
    REQUIRE(result.speaker_count == 2U);
    REQUIRE(result.speaker_ids[0].has_value());
    REQUIRE(result.speaker_ids[1].has_value());
    CHECK(*result.speaker_ids[0] == *result.speaker_ids[2]);
    CHECK(*result.speaker_ids[1] == *result.speaker_ids[3]);
    CHECK(*result.speaker_ids[0] != *result.speaker_ids[1]);
}

TEST_CASE("Acoustic speaker grouping does not assign labels to short or unvoiced segments") {
    std::vector<float> samples(4U * static_cast<std::size_t>(kSegmentMs * kRate / 1'000U), 0.0F);
    std::vector<AudioTranscriptionSegment> segments{
        {0U, 350U, "too short", std::nullopt},
        {1'200U, 2'400U, "silence", std::nullopt},
    };

    const auto grouped = diarize_audio_segments(samples, kRate, segments, 2U);
    REQUIRE(std::holds_alternative<AudioSpeakerDiarizationResult>(grouped));
    const auto& result = std::get<AudioSpeakerDiarizationResult>(grouped);
    REQUIRE(result.speaker_ids.size() == 2U);
    CHECK_FALSE(result.speaker_ids[0].has_value());
    CHECK_FALSE(result.speaker_ids[1].has_value());
    CHECK(result.assigned_segment_count == 0U);
    CHECK(result.speaker_count == 0U);
}

TEST_CASE("Acoustic speaker grouping is bounded and cancellable") {
    std::vector<float> samples;
    append_synthetic_voice(samples, 135.0);
    const std::vector<AudioTranscriptionSegment> segments{{0U, 1'200U, "voice", std::nullopt}};
    CHECK(std::holds_alternative<OperationError>(diarize_audio_segments(samples, kRate, segments, 0U)));

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = diarize_audio_segments(samples, kRate, segments, 1U, cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    CHECK(std::get<OperationError>(cancelled).code == OperationErrorCode::cancelled);
}

} // namespace
