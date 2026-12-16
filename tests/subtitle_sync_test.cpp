// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/subtitle_sync.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::SubtitleSyncAnchorPoint;
using nudglet::diagnostics::SubtitleSyncFormat;
using nudglet::diagnostics::SubtitleSyncMediaTiming;
using nudglet::diagnostics::SubtitleSyncOptions;
using nudglet::diagnostics::SubtitleSyncReport;
using nudglet::diagnostics::SubtitleSyncTimingSample;
using nudglet::diagnostics::SubtitleSyncTransform;
using nudglet::diagnostics::SubtitleTimingStream;
using nudglet::diagnostics::synchronize_subtitles;

const SubtitleSyncReport& report_of(const nudglet::OperationResult<SubtitleSyncReport>& result) {
    REQUIRE(std::holds_alternative<SubtitleSyncReport>(result));
    return std::get<SubtitleSyncReport>(result);
}

const OperationError& error_of(const nudglet::OperationResult<SubtitleSyncReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

} // namespace

TEST_CASE("Subtitle synchronizer applies constant offsets and preserves cue order and payload") {
    const std::string input =
        "1\r\n00:00:01,000 --> 00:00:02,000\r\nFirst line --> spoken text\r\n\r\n"
        "2\r\n00:00:03,000 --> 00:00:04,000\r\nSecond cue\r\n";
    SubtitleSyncOptions options;
    options.transform = SubtitleSyncTransform::constant_offset;
    options.offset_ms = 1'000;

    const auto result = synchronize_subtitles(input, options);
    const auto& report = report_of(result);

    CHECK(report.format == SubtitleSyncFormat::srt);
    CHECK(report.cue_count == 2U);
    CHECK(report.cues_modified == 2U);
    REQUIRE(report.preview_available);
    CHECK(report.preview_utf8.find("00:00:02,000 --> 00:00:03,000") != std::string::npos);
    CHECK(report.preview_utf8.find("00:00:04,000 --> 00:00:05,000") != std::string::npos);
    CHECK(report.preview_utf8.find("First line --> spoken text") != std::string::npos);
    CHECK(report.preview_utf8.find("Second cue") != std::string::npos);
    REQUIRE(report.cue_timings.size() == 2U);
    CHECK(report.cue_timings[0].cue_index == 1U);
    CHECK(report.cue_timings[1].cue_index == 2U);
    CHECK(report.cue_timings[0].correction_applied);
    CHECK(report.cue_timings[0].timestamp_changed);
}

TEST_CASE("Subtitle synchronizer applies progressive drift and a constant offset") {
    const std::string input = "1\n00:00:10,000 --> 00:00:12,000\nDrifted cue\n";
    SubtitleSyncOptions options;
    options.transform = SubtitleSyncTransform::progressive_drift;
    options.offset_ms = 100;
    options.drift_ppm = 100'000;

    const auto result = synchronize_subtitles(input, options);
    const auto& report = report_of(result);

    REQUIRE(report.preview_available);
    CHECK(report.preview_utf8.find("00:00:11,100 --> 00:00:13,300") != std::string::npos);
    REQUIRE(report.cue_timings.size() == 1U);
    CHECK(report.cue_timings.front().adjusted_start_ms == 11'100);
    CHECK(report.cue_timings.front().adjusted_end_ms == 13'300);
}

TEST_CASE("Subtitle synchronizer interpolates between explicit anchor points") {
    const std::string input = "1\n00:00:05,000 --> 00:00:06,000\nAnchored cue\n";
    SubtitleSyncOptions options;
    options.transform = SubtitleSyncTransform::anchor_points;
    options.anchor_points = {{0, 1'000}, {10'000, 11'000}, {20'000, 13'000}};

    const auto result = synchronize_subtitles(input, options);
    const auto& report = report_of(result);

    REQUIRE(report.preview_available);
    CHECK(report.preview_utf8.find("00:00:06,000 --> 00:00:07,000") != std::string::npos);
    CHECK(report.preview_utf8.find("Anchored cue") != std::string::npos);
    REQUIRE(report.cue_timings.size() == 1U);
    CHECK(report.cue_timings.front().adjusted_start_ms == 6'000);
    CHECK(report.cue_timings.front().adjusted_end_ms == 7'000);
}

TEST_CASE("Subtitle synchronizer converts frame rates in WebVTT without changing identifiers or settings") {
    const std::string input = "WEBVTT\n\nchapter-a\n00:00:02.000 --> 00:00:04.000 align:start\nTitle\n";
    SubtitleSyncOptions options;
    options.format = SubtitleSyncFormat::webvtt;
    options.transform = SubtitleSyncTransform::frame_rate_conversion;
    options.source_frame_rate = {25U, 1U};
    options.target_frame_rate = {50U, 1U};

    const auto result = synchronize_subtitles(input, options);
    const auto& report = report_of(result);

    REQUIRE(report.preview_available);
    CHECK(report.format == SubtitleSyncFormat::webvtt);
    CHECK(report.preview_utf8.find("chapter-a\r\n00:00:01.000 --> 00:00:02.000 align:start") != std::string::npos);
    CHECK(report.preview_utf8.find("Title") != std::string::npos);
    REQUIRE(report.cue_timings.size() == 1U);
    CHECK(report.cue_timings.front().adjusted_start_ms == 1'000);
    CHECK(report.cue_timings.front().adjusted_end_ms == 2'000);
}

TEST_CASE("Subtitle synchronizer reports optional audio and video timing suggestions") {
    const std::string input = "1\n00:00:01,000 --> 00:00:02,000\nSample\n";
    SubtitleSyncOptions options;
    SubtitleSyncMediaTiming media;
    media.audio_duration_ms = 10'000;
    media.video_duration_ms = 9'900;
    media.alignment_samples = {
        SubtitleSyncTimingSample{1'000, 1'100, 1'050},
        SubtitleSyncTimingSample{5'000, 5'200, 5'100},
    };
    options.media_timing = media;

    const auto result = synchronize_subtitles(input, options);
    const auto& report = report_of(result);

    REQUIRE(report.audio_video_duration_difference_ms.has_value());
    CHECK(*report.audio_video_duration_difference_ms == 100);
    REQUIRE(report.timing_suggestions.size() == 2U);
    CHECK(report.timing_suggestions[0].stream == SubtitleTimingStream::audio);
    CHECK(report.timing_suggestions[0].suggested_offset_ms == 150);
    REQUIRE(report.timing_suggestions[0].suggested_drift_ppm.has_value());
    CHECK(*report.timing_suggestions[0].suggested_drift_ppm == 25'000);
    CHECK(report.timing_suggestions[1].stream == SubtitleTimingStream::video);
    CHECK(report.timing_suggestions[1].suggested_offset_ms == 75);
    REQUIRE(report.timing_suggestions[1].suggested_drift_ppm.has_value());
    CHECK(*report.timing_suggestions[1].suggested_drift_ppm == 12'500);
    REQUIRE(report.median_audio_video_offset_difference_ms.has_value());
    CHECK(*report.median_audio_video_offset_difference_ms == 75);
}

TEST_CASE("Subtitle synchronizer retains source order and leaves negative corrected cues unchanged") {
    const std::string input =
        "1\n00:00:03,000 --> 00:00:04,000\nLater cue\n\n"
        "2\n00:00:01,000 --> 00:00:02,000\nEarlier cue\n";
    SubtitleSyncOptions options;
    options.transform = SubtitleSyncTransform::constant_offset;
    options.offset_ms = -2'000;

    const auto result = synchronize_subtitles(input, options);
    const auto& report = report_of(result);

    REQUIRE(report.preview_available);
    CHECK(report.preview_utf8.find("00:00:03,000 --> 00:00:04,000") == std::string::npos);
    CHECK(report.preview_utf8.find("Later cue") < report.preview_utf8.find("Earlier cue"));
    CHECK_FALSE(report.correction_complete);
    REQUIRE(report.cue_timings.size() == 2U);
    CHECK(report.cue_timings[0].correction_applied);
    CHECK(report.cue_timings[0].adjusted_start_ms == 1'000);
    CHECK_FALSE(report.cue_timings[1].correction_applied);
    CHECK(report.cue_timings[1].adjusted_start_ms == 1'000);
}

TEST_CASE("Subtitle synchronizer preserves malformed cue blocks and reports value-free findings") {
    const std::string input = "1\nnot-a-time --> 00:00:02,000\nPrivate dialogue\n";
    const auto result = synchronize_subtitles(input);
    const auto& report = report_of(result);

    CHECK_FALSE(report.correction_complete);
    REQUIRE(report.preview_available);
    CHECK(report.preview_utf8.find("not-a-time --> 00:00:02,000") != std::string::npos);
    CHECK(report.preview_utf8.find("Private dialogue") != std::string::npos);
    REQUIRE_FALSE(report.findings.empty());
    CHECK(report.findings.front().explanation.find("Private dialogue") == std::string::npos);
}

TEST_CASE("Subtitle synchronizer enforces limits, rejects invalid anchors, and honors cancellation") {
    SubtitleSyncOptions line_limit;
    line_limit.maximum_line_bytes = 4U;
    const auto too_long = synchronize_subtitles("longer than four bytes", line_limit);
    REQUIRE(std::holds_alternative<OperationError>(too_long));
    CHECK(error_of(too_long).code == OperationErrorCode::invalid_input);

    SubtitleSyncOptions invalid_anchors;
    invalid_anchors.transform = SubtitleSyncTransform::anchor_points;
    invalid_anchors.anchor_points = {{0, 0}, {1'000, 1'000}, {500, 2'000}};
    const auto invalid = synchronize_subtitles("1\n00:00:01,000 --> 00:00:02,000\nText\n", invalid_anchors);
    REQUIRE(std::holds_alternative<OperationError>(invalid));
    CHECK(error_of(invalid).code == OperationErrorCode::invalid_input);

    std::stop_source cancelled;
    cancelled.request_stop();
    const auto stopped = synchronize_subtitles("1\n00:00:01,000 --> 00:00:02,000\nText\n", {},
                                               cancelled.get_token());
    REQUIRE(std::holds_alternative<OperationError>(stopped));
    CHECK(error_of(stopped).code == OperationErrorCode::cancelled);
}

TEST_CASE("Subtitle synchronizer omits an oversized preview instead of returning partial text") {
    SubtitleSyncOptions options;
    options.maximum_output_bytes = 8U;
    const auto result = synchronize_subtitles("1\n00:00:01,000 --> 00:00:02,000\nText\n", options);
    const auto& report = report_of(result);

    CHECK_FALSE(report.preview_available);
    CHECK(report.preview_utf8.empty());
    CHECK(report.output_bytes == 0U);
}

TEST_CASE("Subtitle synchronizer retains WebVTT cue order while transforming timestamps") {
    const std::string input =
        "WEBVTT\n\nlate-id\n00:00:04.000 --> 00:00:05.000 align:end\nLater cue\n\n"
        "early-id\n00:00:01.000 --> 00:00:02.000 align:start\nEarlier cue\n";
    SubtitleSyncOptions options;
    options.format = SubtitleSyncFormat::webvtt;
    options.transform = SubtitleSyncTransform::constant_offset;
    options.offset_ms = 250;

    const auto result = synchronize_subtitles(input, options);
    const auto& report = report_of(result);

    REQUIRE(report.preview_available);
    CHECK(report.cue_count == 2U);
    // The preview re-emits lines with canonical CRLF separators (as the frame-rate WebVTT test
    // asserts); identifiers and settings are otherwise retained verbatim.
    CHECK(report.preview_utf8.find("late-id\r\n00:00:04.250 --> 00:00:05.250 align:end") !=
          std::string::npos);
    CHECK(report.preview_utf8.find("early-id\r\n00:00:01.250 --> 00:00:02.250 align:start") !=
          std::string::npos);
    CHECK(report.preview_utf8.find("Later cue") < report.preview_utf8.find("Earlier cue"));
    CHECK(report.preview_utf8.find("late-id") < report.preview_utf8.find("early-id"));
    REQUIRE(report.cue_timings.size() == 2U);
    CHECK(report.cue_timings[0].cue_index == 1U);
    CHECK(report.cue_timings[1].cue_index == 2U);
}

TEST_CASE("Caller-supplied media timings produce suggestions without applying them") {
    const std::string input = "1\n00:00:01,000 --> 00:00:02,000\nKeep this cue\n";
    SubtitleSyncOptions options;
    SubtitleSyncMediaTiming media;
    media.audio_duration_ms = 12'000;
    media.video_duration_ms = 11'900;
    media.alignment_samples = {
        SubtitleSyncTimingSample{1'000, 1'250, 1'100},
        SubtitleSyncTimingSample{5'000, 5'500, 5'200},
    };
    options.media_timing = media;

    const auto result = synchronize_subtitles(input, options);
    const auto& report = report_of(result);

    REQUIRE(report.preview_available);
    CHECK(report.transform == SubtitleSyncTransform::none);
    CHECK(report.preview_utf8.find("00:00:01,000 --> 00:00:02,000") != std::string::npos);
    CHECK(report.preview_utf8.find("00:00:01,250 --> 00:00:02,250") == std::string::npos);
    REQUIRE(report.cue_timings.size() == 1U);
    CHECK_FALSE(report.cue_timings.front().correction_applied);
    CHECK(report.cue_timings.front().adjusted_start_ms == 1'000);
    REQUIRE(report.timing_suggestions.size() == 2U);
    CHECK(report.timing_suggestions[0].suggested_offset_ms == 375);
    CHECK(report.timing_suggestions[1].suggested_offset_ms == 150);
}

TEST_CASE("Subtitle synchronizer strips a UTF-8 BOM and rejects UTF-16 BOMs") {
    // Adjacent literals keep "\xBF" from swallowing the following "1" as a hex escape.
    const std::string utf8_bom = "\xEF\xBB\xBF" "1\n00:00:01,000 --> 00:00:02,000\nText\n";
    const auto accepted = synchronize_subtitles(utf8_bom);
    REQUIRE(std::holds_alternative<SubtitleSyncReport>(accepted));
    CHECK(std::get<SubtitleSyncReport>(accepted).cue_count == 1U);

    const std::string utf16_bom = std::string("\xFF\xFE", 2U) + "1\n00:00:01,000 --> 00:00:02,000\nText\n";
    const auto rejected = synchronize_subtitles(utf16_bom);
    REQUIRE(std::holds_alternative<OperationError>(rejected));
    CHECK(std::get<OperationError>(rejected).code == OperationErrorCode::unsupported);
}

TEST_CASE("Subtitle synchronizer rejects input exceeding the caller-selected bound") {
    SubtitleSyncOptions options;
    options.maximum_input_bytes = 8U;
    const auto result = synchronize_subtitles("123456789", options);

    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(error_of(result).code == OperationErrorCode::invalid_input);
}
