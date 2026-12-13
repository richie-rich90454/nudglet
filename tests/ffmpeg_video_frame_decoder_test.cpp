// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/ffmpeg_video_frame_decoder.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::VideoFrameDecodeLimits;
using nudglet::diagnostics::make_ffmpeg_video_frame_decoder;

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
                ("nudglet-ffmpeg-adapter-test-" + std::to_string(nonce));
    std::filesystem::create_directory(path);
    return {std::move(path)};
}

} // namespace

TEST_CASE("FFmpeg video adapter exposes a reusable probe and RGB24 decode backend") {
    const auto decoder = make_ffmpeg_video_frame_decoder();

    CHECK(!decoder.backend_name.empty());
    REQUIRE(static_cast<bool>(decoder.probe));
    REQUIRE(static_cast<bool>(decoder.decode_rgb24));
}

TEST_CASE("FFmpeg video adapter rejects missing and oversized local inputs before demuxing") {
    auto temporary = make_temporary_directory();
    const auto decoder = make_ffmpeg_video_frame_decoder();
    const auto missing_result = decoder.probe(temporary.path / "missing.mp4", 1U << 20U, {});
    REQUIRE(std::holds_alternative<OperationError>(missing_result));
    CHECK(std::get<OperationError>(missing_result).code == OperationErrorCode::not_found);

    const auto input = temporary.path / "small.bin";
    {
        std::ofstream file(input, std::ios::binary);
        file << "12345678";
    }
    const auto oversized_result = decoder.probe(input, 4U, {});
    REQUIRE(std::holds_alternative<OperationError>(oversized_result));
    CHECK(std::get<OperationError>(oversized_result).code == OperationErrorCode::invalid_input);
}

TEST_CASE("FFmpeg video adapter refuses a playlist that references another local media file") {
    auto temporary = make_temporary_directory();
    const auto playlist = temporary.path / "linked.m3u8";
    {
        std::ofstream file(playlist, std::ios::binary);
        file << "#EXTM3U\n"
                "#EXT-X-VERSION:3\n"
                "#EXT-X-TARGETDURATION:1\n"
                "#EXTINF:1.0,\n"
                "linked-segment.ts\n"
                "#EXT-X-ENDLIST\n";
    }
    {
        std::ofstream file(temporary.path / "linked-segment.ts", std::ios::binary);
        file << "This referenced file must never be opened by the video adapter.";
    }

    const auto decoder = make_ffmpeg_video_frame_decoder();
    const auto result = decoder.probe(playlist, 1U << 20U, {});

    REQUIRE(std::holds_alternative<OperationError>(result));
    const auto& error = std::get<OperationError>(result);
    CHECK(error.code == OperationErrorCode::unsupported);
    CHECK(error.message.find("External video references are disabled") != std::string::npos);
}

TEST_CASE("FFmpeg video adapter refuses network media referenced by a local playlist") {
    auto temporary = make_temporary_directory();
    const auto playlist = temporary.path / "network.m3u8";
    {
        std::ofstream file(playlist, std::ios::binary);
        file << "#EXTM3U\n"
                "#EXT-X-VERSION:3\n"
                "#EXT-X-TARGETDURATION:1\n"
                "#EXTINF:1.0,\n"
                "http://127.0.0.1:9/never-fetch-this.ts\n"
                "#EXT-X-ENDLIST\n";
    }

    const auto decoder = make_ffmpeg_video_frame_decoder();
    const auto result = decoder.probe(playlist, 1U << 20U, {});

    REQUIRE(std::holds_alternative<OperationError>(result));
    const auto& error = std::get<OperationError>(result);
    CHECK(error.code == OperationErrorCode::unsupported);
    CHECK(error.message.find("External video references are disabled") != std::string::npos);
}

TEST_CASE("FFmpeg video adapter requires a successful probe before frame extraction") {
    const auto decoder = make_ffmpeg_video_frame_decoder();
    const auto result = decoder.decode_rgb24("unprobed.mp4", 0U, VideoFrameDecodeLimits{}, {});

    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(std::get<OperationError>(result).code == OperationErrorCode::invalid_input);
    CHECK(std::get<OperationError>(result).message.find("Probe this decoder") != std::string::npos);
}
