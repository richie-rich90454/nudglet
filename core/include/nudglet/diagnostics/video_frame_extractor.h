// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kVideoFrameHardMaximumFrameBytes = 128U << 20U;
inline constexpr std::size_t kVideoFrameHardMaximumFrames = 2'000U;
inline constexpr std::size_t kVideoFrameHardMaximumSceneSamples = 10'000U;
inline constexpr std::size_t kVideoFrameHardMaximumContactSheetBytes = 256U << 20U;
inline constexpr std::uint64_t kVideoFrameHardMaximumDurationMs = 7ULL * 24ULL * 60ULL * 60ULL * 1'000ULL;

struct VideoFrameMetadata {
    std::uint64_t duration_ms{};
    std::uint32_t width{};
    std::uint32_t height{};
    // Descriptive labels supplied by the decoder backend. The core does not infer codecs.
    std::string container_format;
    std::string video_codec;
};

struct VideoFrame {
    std::uint64_t timestamp_ms{};
    std::uint32_t width{};
    std::uint32_t height{};
    // Packed, row-major RGB24 pixels; exactly width * height * 3 bytes.
    std::vector<std::uint8_t> rgb24;
};

struct VideoFrameDecodeLimits {
    std::size_t maximum_frame_bytes{kVideoFrameHardMaximumFrameBytes};
    std::uint32_t maximum_width{16'384U};
    std::uint32_t maximum_height{16'384U};
};

// A codec backend supplies actual demux/decode operations. A null or incomplete backend is
// explicitly unsupported; the core never launches external programs or guesses codec support.
struct VideoFrameDecoder {
    std::string backend_name;
    std::function<OperationResult<VideoFrameMetadata>(const std::filesystem::path&, std::uint64_t,
                                                      std::stop_token)> probe;
    std::function<OperationResult<VideoFrame>(const std::filesystem::path&, std::uint64_t,
                                              const VideoFrameDecodeLimits&, std::stop_token)> decode_rgb24;
};

struct VideoSceneChangeSuggestion {
    std::uint64_t timestamp_ms{};
    double difference_score{}; // Mean absolute luminance difference, in [0, 255].
};

struct VideoFrameExtractionOptions {
    std::filesystem::path input_file;
    // Must already exist as an ordinary, non-symlink directory. Outputs are exclusive new files.
    std::filesystem::path output_directory;
    std::vector<std::uint64_t> timestamps_ms;
    // When set, requests frames at 0, interval, 2*interval, ... while less than duration.
    std::optional<std::uint64_t> interval_ms;
    bool suggest_scene_changes{};
    std::uint64_t scene_sample_interval_ms{1'000U};
    double scene_change_threshold{32.0};
    std::uint64_t minimum_scene_change_gap_ms{1'000U};
    std::size_t contact_sheet_columns{4U};
    std::uint32_t contact_sheet_tile_width{320U};
    std::uint32_t contact_sheet_tile_height{180U};
    std::uint64_t maximum_input_file_bytes{8ULL << 30U};
    std::size_t maximum_frame_bytes{64U << 20U};
    std::size_t maximum_total_decoded_bytes{512U << 20U};
    std::size_t maximum_frames{kVideoFrameHardMaximumFrames};
    std::size_t maximum_scene_samples{kVideoFrameHardMaximumSceneSamples};
    std::size_t maximum_contact_sheet_bytes{kVideoFrameHardMaximumContactSheetBytes};
};

struct VideoFrameRecord {
    std::uint64_t requested_timestamp_ms{};
    std::uint64_t decoded_timestamp_ms{}; // Timestamp reported by the backend's decoded frame.
    std::string filename;
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t byte_size{};
};

struct VideoFrameExtractionReport {
    VideoFrameMetadata metadata;
    std::string decoder_backend;
    std::vector<VideoFrameRecord> extracted_frames;
    std::vector<VideoSceneChangeSuggestion> scene_change_suggestions;
    std::string contact_sheet_filename;
    std::uint32_t contact_sheet_width{};
    std::uint32_t contact_sheet_height{};
    std::size_t contact_sheet_byte_size{};
};

// Produces a deduplicated, ascending timestamp plan. Timestamp requests must lie in [0, duration),
// intervals always include zero, and the result is bounded by maximum_frames.
[[nodiscard]] OperationResult<std::vector<std::uint64_t>>
plan_video_frame_timestamps(std::uint64_t duration_ms, std::span<const std::uint64_t> timestamps_ms,
                            std::optional<std::uint64_t> interval_ms, std::size_t maximum_frames);

// Suggests candidate cuts by comparing a 32x32 resampled luminance grid in adjacent decoded frames.
// Input frames must be strictly timestamp ordered. This is a heuristic suggestion, not a semantic cut detector.
[[nodiscard]] OperationResult<std::vector<VideoSceneChangeSuggestion>>
suggest_video_scene_changes(std::span<const VideoFrame> sampled_frames, double threshold,
                            std::uint64_t minimum_gap_ms, std::size_t maximum_suggestions);

// Encodes a deterministic RGB24 contact sheet as binary PPM (P6) with a timestamp label per tile.
[[nodiscard]] OperationResult<std::string>
render_video_contact_sheet_ppm(std::span<const VideoFrame> frames, std::size_t columns = 4U,
                               std::uint32_t tile_width = 320U, std::uint32_t tile_height = 180U,
                               std::size_t maximum_bytes = kVideoFrameHardMaximumContactSheetBytes);

// Extracts requested frames through the supplied decoder, writes each as PPM plus a timestamped
// contact sheet, and never replaces existing files. The output directory must already exist.
[[nodiscard]] OperationResult<VideoFrameExtractionReport>
extract_video_frames(const VideoFrameExtractionOptions& options, const VideoFrameDecoder* decoder,
                    std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
