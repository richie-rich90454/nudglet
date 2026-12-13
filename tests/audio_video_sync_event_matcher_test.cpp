// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/audio_video_sync_event_matcher.h"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <stop_token>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::AudioVideoSyncEventMatchReport;
using nudglet::diagnostics::AudioVideoSyncEventMatcherOptions;
using nudglet::diagnostics::AudioVideoSyncPcmInput;
using nudglet::diagnostics::AudioVideoSyncRgbFrame;
using nudglet::diagnostics::extract_and_match_audio_video_sync_events;

struct RgbFixture {
    std::vector<std::vector<std::uint8_t>> pixels;
    std::vector<AudioVideoSyncRgbFrame> frames;
};

RgbFixture make_rgb_frames(const std::vector<std::int64_t>& transition_times_ms,
                           std::int64_t final_time_ms) {
    constexpr std::uint32_t kWidth = 8U;
    constexpr std::uint32_t kHeight = 8U;
    constexpr std::size_t kComponents = static_cast<std::size_t>(kWidth) * kHeight * 3U;
    const auto frame_count = static_cast<std::size_t>(final_time_ms / 100) + 1U;
    RgbFixture fixture;
    fixture.pixels.reserve(frame_count);
    fixture.frames.reserve(frame_count);
    bool white = false;
    std::size_t transition_index = 0U;
    for (std::size_t index = 0U; index < frame_count; ++index) {
        const auto time_ms = static_cast<std::int64_t>(index) * 100;
        if (transition_index < transition_times_ms.size() &&
            time_ms >= transition_times_ms[transition_index]) {
            white = !white;
            ++transition_index;
        }
        fixture.pixels.emplace_back(kComponents, white ? 255U : 0U);
    }
    for (std::size_t index = 0U; index < frame_count; ++index) {
        fixture.frames.push_back(AudioVideoSyncRgbFrame{
            static_cast<std::int64_t>(index) * 100, kWidth, kHeight,
            std::span<const std::uint8_t>(fixture.pixels[index])});
    }
    return fixture;
}

std::vector<float> make_pcm(const std::vector<std::int64_t>& transient_times_ms,
                            std::int64_t duration_ms) {
    constexpr std::uint32_t kSampleRate = 8'000U;
    const auto frame_count = static_cast<std::size_t>(duration_ms) * kSampleRate / 1'000U;
    std::vector<float> samples(frame_count, 0.0F);
    for (const auto time_ms : transient_times_ms) {
        const auto sample_index = static_cast<std::size_t>(time_ms) * kSampleRate / 1'000U;
        if (sample_index < samples.size()) samples[sample_index] = 0.9F;
    }
    return samples;
}

const AudioVideoSyncEventMatchReport& report_of(
    const nudglet::OperationResult<AudioVideoSyncEventMatchReport>& result) {
    REQUIRE(std::holds_alternative<AudioVideoSyncEventMatchReport>(result));
    return std::get<AudioVideoSyncEventMatchReport>(result);
}

const OperationError& error_of(
    const nudglet::OperationResult<AudioVideoSyncEventMatchReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

} // namespace

TEST_CASE("Audio/video event matcher extracts transient and motion patterns with signed alignment") {
    const auto pcm = make_pcm({500, 1'500, 3'000}, 4'000);
    const auto rgb = make_rgb_frames({600, 1'600, 3'100}, 3'200);
    const AudioVideoSyncPcmInput audio{std::span<const float>(pcm), 8'000U, 1U, 0};
    AudioVideoSyncEventMatcherOptions options;
    options.match_tolerance_ms = 120.0;

    const auto result = extract_and_match_audio_video_sync_events(audio, rgb.frames, options);
    const auto& report = report_of(result);

    REQUIRE(report.audio_events.size() == 3U);
    REQUIRE(report.video_events.size() == 3U);
    REQUIRE(report.matched_events.size() == 3U);
    REQUIRE(report.median_video_minus_audio_offset_ms.has_value());
    CHECK(*report.median_video_minus_audio_offset_ms == 95.0);
    CHECK(report.audio_candidate_coverage == 1.0);
    CHECK(report.video_candidate_coverage == 1.0);
    CHECK(report.confidence > 0.8);
    CHECK(report.sufficient_evidence);
    CHECK_FALSE(report.ambiguous);
    CHECK(report.matched_events.front().alignment.uncertainty_ms == 175.0);
}

TEST_CASE("Audio/video event matcher marks a repeated event pattern as ambiguous") {
    const auto pcm = make_pcm({500, 1'500, 2'500, 3'500, 4'500}, 5'000);
    const auto rgb = make_rgb_frames({600, 1'600, 2'600, 3'600, 4'600}, 5'000);
    const AudioVideoSyncPcmInput audio{std::span<const float>(pcm), 8'000U, 1U, 0};
    AudioVideoSyncEventMatcherOptions options;
    options.match_tolerance_ms = 120.0;

    const auto result = extract_and_match_audio_video_sync_events(audio, rgb.frames, options);
    const auto& report = report_of(result);

    REQUIRE(report.matched_events.size() == 5U);
    CHECK(report.ambiguous);
    CHECK(report.ambiguity_score >= options.ambiguity_match_ratio);
}

TEST_CASE("Audio/video event matcher rejects malformed normalized PCM") {
    std::vector<float> pcm(8'000U, 0.0F);
    pcm[32U] = 1.1F;
    const auto rgb = make_rgb_frames({}, 1'000);
    const AudioVideoSyncPcmInput audio{std::span<const float>(pcm), 8'000U, 1U, 0};

    const auto result = extract_and_match_audio_video_sync_events(audio, rgb.frames);

    CHECK(error_of(result).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Audio/video event matcher cancellation is reported before processing") {
    const auto pcm = make_pcm({500}, 1'000);
    const auto rgb = make_rgb_frames({600}, 1'000);
    const AudioVideoSyncPcmInput audio{std::span<const float>(pcm), 8'000U, 1U, 0};
    std::stop_source source;
    source.request_stop();

    const auto result = extract_and_match_audio_video_sync_events(audio, rgb.frames, {},
                                                                  source.get_token());

    CHECK(error_of(result).code == OperationErrorCode::cancelled);
}

TEST_CASE("Audio/video event matcher enforces its hard input and event limits") {
    std::vector<float> pcm(8'000U, 0.0F);
    const auto rgb = make_rgb_frames({}, 1'000);
    const AudioVideoSyncPcmInput audio{std::span<const float>(pcm), 7'999U, 1U, 0};

    const auto result = extract_and_match_audio_video_sync_events(audio, rgb.frames);

    CHECK(error_of(result).code == OperationErrorCode::invalid_input);
}
