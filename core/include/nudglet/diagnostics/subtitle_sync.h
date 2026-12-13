// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kSubtitleSyncHardMaximumInputBytes = 16U << 20U;
inline constexpr std::size_t kSubtitleSyncHardMaximumOutputBytes = 32U << 20U;
inline constexpr std::size_t kSubtitleSyncHardMaximumCues = 100'000U;
inline constexpr std::size_t kSubtitleSyncHardMaximumLines = 500'000U;
inline constexpr std::size_t kSubtitleSyncHardMaximumLineBytes = 1U << 20U;
inline constexpr std::size_t kSubtitleSyncHardMaximumFindings = 10'000U;
inline constexpr std::size_t kSubtitleSyncHardMaximumAnchorPoints = 10'000U;
inline constexpr std::size_t kSubtitleSyncHardMaximumTimingSamples = 10'000U;
inline constexpr std::int64_t kSubtitleSyncHardMaximumTimestampMs = 8'000'000'000'000LL;
inline constexpr std::int64_t kSubtitleSyncHardMaximumDriftPpm = 500'000LL;
inline constexpr std::uint32_t kSubtitleSyncHardMaximumFrameRateComponent = 1'000'000U;

enum class SubtitleSyncFormat { automatic, srt, webvtt };
enum class SubtitleSyncTransform { none, constant_offset, progressive_drift, anchor_points, frame_rate_conversion };
enum class SubtitleSyncFindingKind {
    malformed_block,
    invalid_time_range,
    missing_webvtt_header,
    cue_out_of_order,
    cue_overlap,
    negative_corrected_time,
    corrected_time_out_of_range,
    media_duration_mismatch,
    non_monotonic_media_samples
};
enum class SubtitleSyncFindingSeverity { information, warning, error };
enum class SubtitleTimingStream { audio, video };

struct SubtitleSyncAnchorPoint {
    std::int64_t source_time_ms{};
    std::int64_t target_time_ms{};
};

struct SubtitleSyncFrameRate {
    std::uint32_t numerator{};
    std::uint32_t denominator{1U};
};

// A caller may provide manually measured or separately decoded reference timings. The core does
// not decode or inspect audio/video streams. Missing stream times are ignored for that stream.
struct SubtitleSyncTimingSample {
    std::int64_t subtitle_time_ms{};
    std::optional<std::int64_t> audio_event_time_ms;
    std::optional<std::int64_t> video_event_time_ms;
};

struct SubtitleSyncMediaTiming {
    std::optional<std::int64_t> audio_duration_ms;
    std::optional<std::int64_t> video_duration_ms;
    std::vector<SubtitleSyncTimingSample> alignment_samples;
};

struct SubtitleSyncOptions {
    SubtitleSyncFormat format{SubtitleSyncFormat::automatic};
    SubtitleSyncTransform transform{SubtitleSyncTransform::none};
    // Used by constant-offset mode, and added after frame-rate conversion in that mode.
    std::int64_t offset_ms{};
    // Progressive-drift mode maps t to t + offset + round(t * drift_ppm / 1,000,000).
    std::int64_t drift_ppm{};
    // Anchor mode uses piecewise-linear interpolation and nearest-segment extrapolation.
    std::vector<SubtitleSyncAnchorPoint> anchor_points;
    // Frame-rate mode maps milliseconds by source_fps / target_fps, then adds offset_ms.
    SubtitleSyncFrameRate source_frame_rate{25U, 1U};
    SubtitleSyncFrameRate target_frame_rate{24'000U, 1'001U};
    std::optional<SubtitleSyncMediaTiming> media_timing;
    std::size_t maximum_input_bytes{8U << 20U};
    std::size_t maximum_output_bytes{16U << 20U};
    std::size_t maximum_cues{50'000U};
    std::size_t maximum_lines{250'000U};
    std::size_t maximum_line_bytes{256U << 10U};
    std::size_t maximum_findings{5'000U};
    std::size_t maximum_anchor_points{1'000U};
    std::size_t maximum_timing_samples{1'000U};
};

struct SubtitleSyncFinding {
    SubtitleSyncFindingKind kind{SubtitleSyncFindingKind::malformed_block};
    SubtitleSyncFindingSeverity severity{SubtitleSyncFindingSeverity::warning};
    std::size_t cue_index{}; // one-based; zero denotes file-level information
    // Explanations contain no cue text or source-line contents.
    std::string explanation;
};

struct SubtitleSyncCueTiming {
    std::size_t cue_index{}; // one-based source order; cues are never reordered
    std::int64_t original_start_ms{};
    std::int64_t original_end_ms{};
    std::int64_t adjusted_start_ms{};
    std::int64_t adjusted_end_ms{};
    bool correction_applied{};
    bool timestamp_changed{};
};

struct SubtitleSyncStreamSuggestion {
    SubtitleTimingStream stream{SubtitleTimingStream::audio};
    std::int64_t suggested_offset_ms{};
    std::optional<std::int64_t> suggested_drift_ppm;
    std::size_t sample_count{};
};

struct SubtitleSyncReport {
    std::uint32_t schema_version{1U};
    SubtitleSyncFormat format{SubtitleSyncFormat::srt};
    SubtitleSyncTransform transform{SubtitleSyncTransform::none};
    std::size_t input_bytes{};
    std::size_t output_bytes{};
    std::size_t cue_count{};
    std::size_t cues_modified{};
    std::size_t findings_omitted{};
    std::vector<SubtitleSyncCueTiming> cue_timings;
    std::vector<SubtitleSyncFinding> findings;
    std::vector<SubtitleSyncStreamSuggestion> timing_suggestions;
    std::optional<std::int64_t> audio_video_duration_difference_ms;
    std::optional<std::int64_t> median_audio_video_offset_difference_ms;
    // Review-only output. Text, identifiers, and other cue payloads are retained verbatim as UTF-8.
    std::string preview_utf8;
    bool preview_available{true};
    bool correction_complete{true};
};

// Applies a selected bounded timestamp transform to SRT or WebVTT timestamps and returns a
// review-only UTF-8 preview. Cue order, identifiers, settings, and text payload lines are retained;
// only timestamp tokens and canonical line separators may change. Nothing is written or applied.
// Optional audio/video suggestions use only caller-supplied durations and alignment samples.
[[nodiscard]] OperationResult<SubtitleSyncReport>
synchronize_subtitles(std::string_view input_bytes, const SubtitleSyncOptions& options = {},
                      std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(SubtitleSyncFormat format) noexcept;
[[nodiscard]] std::string_view to_string(SubtitleSyncTransform transform) noexcept;
[[nodiscard]] std::string_view to_string(SubtitleSyncFindingKind kind) noexcept;
[[nodiscard]] std::string_view to_string(SubtitleSyncFindingSeverity severity) noexcept;
[[nodiscard]] std::string_view to_string(SubtitleTimingStream stream) noexcept;

} // namespace nudglet::diagnostics
