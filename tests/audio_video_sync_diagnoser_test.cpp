// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/audio_video_sync_diagnoser.h"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstdint>
#include <stop_token>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::AudioVideoSyncAlignmentSample;
using nudglet::diagnostics::AudioVideoSyncFindingKind;
using nudglet::diagnostics::AudioVideoSyncFrameRate;
using nudglet::diagnostics::AudioVideoSyncInput;
using nudglet::diagnostics::AudioVideoSyncOptions;
using nudglet::diagnostics::AudioVideoSyncReport;
using nudglet::diagnostics::AudioVideoSyncStream;
using nudglet::diagnostics::AudioVideoSyncTimestampTrack;
using nudglet::diagnostics::kAudioVideoSyncHardMaximumTimestampMs;
using nudglet::diagnostics::diagnose_audio_video_sync;

const AudioVideoSyncReport& report_of(const nudglet::OperationResult<AudioVideoSyncReport>& result) {
    REQUIRE(std::holds_alternative<AudioVideoSyncReport>(result));
    return std::get<AudioVideoSyncReport>(result);
}

const OperationError& error_of(const nudglet::OperationResult<AudioVideoSyncReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

bool has_finding(const AudioVideoSyncReport& report, AudioVideoSyncFindingKind kind) {
    for (const auto& finding : report.findings) {
        if (finding.kind == kind) return true;
    }
    return false;
}

} // namespace

TEST_CASE("Audio/video synchronizer estimates constant offset and gives signed correction math") {
    AudioVideoSyncInput input;
    input.alignment_samples = {
        AudioVideoSyncAlignmentSample{1'000, 1'120, 2.0},
        AudioVideoSyncAlignmentSample{5'000, 5'120, 3.0},
        AudioVideoSyncAlignmentSample{10'000, 10'120, 1.5},
    };
    AudioVideoSyncOptions options;
    options.minimum_drift_span_ms = 5'000;

    const auto result = diagnose_audio_video_sync(input, options);
    const auto& report = report_of(result);

    REQUIRE(report.median_video_minus_audio_offset_ms.has_value());
    CHECK(*report.median_video_minus_audio_offset_ms == 120.0);
    CHECK(report.drift_estimate_available);
    CHECK_FALSE(report.progressive_drift_detected);
    CHECK(has_finding(report, AudioVideoSyncFindingKind::constant_offset));
    REQUIRE(report.maximum_caller_uncertainty_ms.has_value());
    CHECK(*report.maximum_caller_uncertainty_ms == 3.0);
    REQUIRE(report.correction.has_value());
    CHECK(report.correction->target == AudioVideoSyncStream::video);
    CHECK(report.correction->offset_ms == -120.0);
    CHECK(report.correction->drift_ppm == 0.0);
    CHECK(report.correction->timestamp_scale == std::nullopt);
}

TEST_CASE("Audio/video synchronizer estimates progressive drift and targets either stream") {
    AudioVideoSyncInput input;
    input.alignment_samples = {
        AudioVideoSyncAlignmentSample{0, 100, 0.5},
        AudioVideoSyncAlignmentSample{5'000, 5'200, 0.5},
        AudioVideoSyncAlignmentSample{10'000, 10'300, 0.5},
    };
    AudioVideoSyncOptions options;
    options.minimum_drift_span_ms = 9'000;
    options.minimum_progressive_drift_ppm = 10'000.0;

    const auto result = diagnose_audio_video_sync(input, options);
    const auto& report = report_of(result);

    REQUIRE(report.fitted_drift_ppm.has_value());
    CHECK(std::abs(*report.fitted_drift_ppm - 20'000.0) < 0.01);
    CHECK(report.progressive_drift_detected);
    CHECK(has_finding(report, AudioVideoSyncFindingKind::progressive_drift));
    REQUIRE(report.correction.has_value());
    CHECK(std::abs(report.correction->offset_ms + 200.0) < 0.01);
    CHECK(std::abs(report.correction->drift_ppm + 20'000.0) < 0.01);

    options.correction_target = AudioVideoSyncStream::audio;
    const auto audio_target_result = diagnose_audio_video_sync(input, options);
    const auto& audio_target_report = report_of(audio_target_result);
    REQUIRE(audio_target_report.correction.has_value());
    CHECK(audio_target_report.correction->target == AudioVideoSyncStream::audio);
    CHECK(std::abs(audio_target_report.correction->offset_ms - 200.0) < 0.01);
    CHECK(std::abs(audio_target_report.correction->drift_ppm - 20'000.0) < 0.01);
}

TEST_CASE("Audio/video synchronizer reports cadence irregularity and timestamp gaps") {
    AudioVideoSyncInput input;
    input.declared_video_frame_rate = AudioVideoSyncFrameRate{25U, 1U};
    input.video_timestamps = AudioVideoSyncTimestampTrack{{0, 40, 80, 120, 200}, std::nullopt};

    const auto result = diagnose_audio_video_sync(input);
    const auto& report = report_of(result);

    CHECK(report.variable_frame_rate_complication_detected);
    CHECK(has_finding(report, AudioVideoSyncFindingKind::variable_frame_rate));
    CHECK(has_finding(report, AudioVideoSyncFindingKind::timestamp_gap));
    REQUIRE(report.video_frame_interval_coefficient_of_variation.has_value());
    CHECK(*report.video_frame_interval_coefficient_of_variation > 0.05);
    REQUIRE(report.observed_average_video_frames_per_second.has_value());
    CHECK(std::abs(*report.observed_average_video_frames_per_second - 20.0) < 0.01);
}

TEST_CASE("Audio/video synchronizer diagnoses frame-rate mismatch and gives time-base scale") {
    AudioVideoSyncInput input;
    input.declared_video_frame_rate = AudioVideoSyncFrameRate{30U, 1U};
    input.expected_video_frame_rate = AudioVideoSyncFrameRate{25U, 1U};

    const auto result = diagnose_audio_video_sync(input);
    const auto& report = report_of(result);

    CHECK(report.frame_rate_mismatch_detected);
    CHECK(has_finding(report, AudioVideoSyncFindingKind::frame_rate_mismatch));
    REQUIRE(report.frame_rate_timestamp_scale.has_value());
    CHECK(std::abs(*report.frame_rate_timestamp_scale - 1.2) < 0.000001);
    REQUIRE(report.correction.has_value());
    REQUIRE(report.correction->timestamp_scale.has_value());
    CHECK(std::abs(*report.correction->timestamp_scale - 1.2) < 0.000001);
}

TEST_CASE("Audio/video synchronizer identifies duplicate and backward timestamps") {
    AudioVideoSyncInput input;
    input.audio_timestamps = AudioVideoSyncTimestampTrack{{0, 10, 10, 8, 18}, 10.0};

    const auto result = diagnose_audio_video_sync(input);
    const auto& report = report_of(result);

    CHECK(has_finding(report, AudioVideoSyncFindingKind::duplicate_timestamp));
    CHECK(has_finding(report, AudioVideoSyncFindingKind::non_monotonic_timestamp));
    CHECK_FALSE(report.timestamp_coverage_complete);
}

TEST_CASE("Audio/video synchronizer validates bounds and honors cancellation") {
    AudioVideoSyncInput invalid_timestamp;
    invalid_timestamp.alignment_samples.push_back(
        AudioVideoSyncAlignmentSample{kAudioVideoSyncHardMaximumTimestampMs + 1, 0, 0.0});
    const auto invalid = diagnose_audio_video_sync(invalid_timestamp);
    REQUIRE(std::holds_alternative<OperationError>(invalid));
    CHECK(error_of(invalid).code == OperationErrorCode::invalid_input);

    std::stop_source cancelled;
    cancelled.request_stop();
    const auto stopped = diagnose_audio_video_sync({}, {}, cancelled.get_token());
    REQUIRE(std::holds_alternative<OperationError>(stopped));
    CHECK(error_of(stopped).code == OperationErrorCode::cancelled);
}

