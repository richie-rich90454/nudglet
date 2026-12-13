// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/video_frame_extractor.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::VideoFrame;
using nudglet::diagnostics::VideoFrameDecoder;
using nudglet::diagnostics::VideoFrameExtractionOptions;
using nudglet::diagnostics::VideoFrameMetadata;
using nudglet::diagnostics::plan_video_frame_timestamps;
using nudglet::diagnostics::render_video_contact_sheet_ppm;
using nudglet::diagnostics::suggest_video_scene_changes;
using nudglet::diagnostics::extract_video_frames;

struct TemporaryDirectory {
    std::filesystem::path path;
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

TemporaryDirectory make_temporary_directory() {
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    auto path = std::filesystem::temp_directory_path() /
                ("nudglet-video-frame-test-" + std::to_string(nonce));
    std::filesystem::create_directory(path);
    return {std::move(path)};
}

VideoFrame solid_frame(std::uint64_t timestamp, std::uint8_t value) {
    return {timestamp, 32U, 32U, std::vector<std::uint8_t>(32U * 32U * 3U, value)};
}

const OperationError& error_of(const nudglet::OperationResult<std::vector<std::uint64_t>>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

} // namespace

TEST_CASE("Video frame timestamp planner merges explicit and interval selections") {
    const std::vector<std::uint64_t> requested{4'999U, 2'250U, 2'250U, 0U};
    const auto result = plan_video_frame_timestamps(5'000U, requested, 2'000U, 10U);
    const std::vector<std::uint64_t> expected{0U, 2'000U, 2'250U, 4'000U, 4'999U};

    REQUIRE(std::holds_alternative<std::vector<std::uint64_t>>(result));
    CHECK(std::get<std::vector<std::uint64_t>>(result) == expected);

    const auto invalid_interval = plan_video_frame_timestamps(5'000U, {}, 0U, 10U);
    CHECK(error_of(invalid_interval).code == OperationErrorCode::invalid_input);
    const auto outside_duration = plan_video_frame_timestamps(5'000U, std::vector<std::uint64_t>{5'000U}, {}, 10U);
    CHECK(error_of(outside_duration).code == OperationErrorCode::invalid_input);
    const auto over_limit = plan_video_frame_timestamps(10'000U, {}, 1U, 100U);
    CHECK(error_of(over_limit).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Video scene suggestions score sampled cuts and enforce timestamp order") {
    const std::vector<VideoFrame> samples{solid_frame(0U, 0U), solid_frame(1'000U, 255U),
                                          solid_frame(2'000U, 255U), solid_frame(3'000U, 0U)};
    const auto result = suggest_video_scene_changes(samples, 100.0, 1'500U, 10U);

    REQUIRE(std::holds_alternative<std::vector<nudglet::diagnostics::VideoSceneChangeSuggestion>>(result));
    const auto& suggestions = std::get<std::vector<nudglet::diagnostics::VideoSceneChangeSuggestion>>(result);
    REQUIRE(suggestions.size() == 2U);
    CHECK(suggestions[0].timestamp_ms == 1'000U);
    CHECK(suggestions[0].difference_score > 254.9);
    CHECK(suggestions[1].timestamp_ms == 3'000U);

    const std::vector<VideoFrame> unordered{solid_frame(1'000U, 0U), solid_frame(1'000U, 255U)};
    const auto invalid = suggest_video_scene_changes(unordered, 100.0, 0U, 10U);
    REQUIRE(std::holds_alternative<OperationError>(invalid));
    CHECK(std::get<OperationError>(invalid).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Video contact sheet is bounded binary PPM with tile timestamps") {
    const std::vector<VideoFrame> frames{solid_frame(3'723'004U, 80U), solid_frame(9'000U, 160U)};
    const auto result = render_video_contact_sheet_ppm(frames, 2U, 32U, 32U, 64U << 10U);

    REQUIRE(std::holds_alternative<std::string>(result));
    const auto& ppm = std::get<std::string>(result);
    CHECK(ppm.starts_with("P6\n64 48\n255\n"));
    CHECK(ppm.size() == std::string("P6\n64 48\n255\n").size() + 64U * 48U * 3U);

    const auto too_small = render_video_contact_sheet_ppm(frames, 2U, 32U, 32U, 100U);
    REQUIRE(std::holds_alternative<OperationError>(too_small));
    CHECK(std::get<OperationError>(too_small).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Video extraction uses an injected decoder and writes new timestamped PPM outputs") {
    auto temporary = make_temporary_directory();
    const auto output_directory = temporary.path / "output";
    std::filesystem::create_directory(output_directory);
    const auto input = temporary.path / "input.testvideo";
    {
        std::ofstream file(input, std::ios::binary);
        file << "fake video backend fixture";
    }

    VideoFrameDecoder decoder;
    decoder.backend_name = "test RGB24 decoder";
    decoder.probe = [](const std::filesystem::path&, std::uint64_t maximum_bytes, std::stop_token) ->
        nudglet::OperationResult<VideoFrameMetadata> {
        if (maximum_bytes < 16U) {
            return OperationError{OperationErrorCode::invalid_input, "input limit too low"};
        }
        return VideoFrameMetadata{3'000U, 32U, 32U, "test-container", "test-codec"};
    };
    decoder.decode_rgb24 = [](const std::filesystem::path&, std::uint64_t timestamp,
                              const nudglet::diagnostics::VideoFrameDecodeLimits& limits,
                              std::stop_token) -> nudglet::OperationResult<VideoFrame> {
        if (limits.maximum_frame_bytes < 32U * 32U * 3U) {
            return OperationError{OperationErrorCode::invalid_input, "frame limit too low"};
        }
        return solid_frame(timestamp, timestamp >= 2'000U ? 255U : 0U);
    };

    VideoFrameExtractionOptions options;
    options.input_file = input;
    options.output_directory = output_directory;
    options.interval_ms = 1'000U;
    options.suggest_scene_changes = true;
    options.scene_sample_interval_ms = 1'000U;
    options.scene_change_threshold = 100.0;
    options.contact_sheet_columns = 2U;
    options.contact_sheet_tile_width = 32U;
    options.contact_sheet_tile_height = 32U;

    const auto result = extract_video_frames(options, &decoder);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::VideoFrameExtractionReport>(result));
    const auto& report = std::get<nudglet::diagnostics::VideoFrameExtractionReport>(result);
    CHECK(report.decoder_backend == "test RGB24 decoder");
    CHECK(report.metadata.container_format == "test-container");
    REQUIRE(report.extracted_frames.size() == 3U);
    CHECK(report.extracted_frames[0].filename == "frame-0ms.ppm");
    CHECK(report.extracted_frames[0].requested_timestamp_ms == 0U);
    CHECK(report.extracted_frames[0].decoded_timestamp_ms == 0U);
    CHECK(report.extracted_frames[1].filename == "frame-1000ms.ppm");
    CHECK(report.extracted_frames[2].filename == "frame-2000ms.ppm");
    REQUIRE(report.scene_change_suggestions.size() == 1U);
    CHECK(report.scene_change_suggestions[0].timestamp_ms == 2'000U);
    CHECK(std::filesystem::exists(output_directory / "contact-sheet.ppm"));
    CHECK(std::filesystem::exists(output_directory / "frame-1000ms.ppm"));
    CHECK(report.contact_sheet_width == 64U);
    CHECK(report.contact_sheet_height == 96U);

    const auto second_run = extract_video_frames(options, &decoder);
    REQUIRE(std::holds_alternative<OperationError>(second_run));
    CHECK(std::get<OperationError>(second_run).code == OperationErrorCode::io_error);
}

TEST_CASE("Video extraction reports unavailable decoding without a codec backend") {
    VideoFrameExtractionOptions options;
    const auto result = extract_video_frames(options, nullptr);
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(std::get<OperationError>(result).code == OperationErrorCode::unsupported);
    CHECK(std::get<OperationError>(result).message.find("codec backend") != std::string::npos);
}
