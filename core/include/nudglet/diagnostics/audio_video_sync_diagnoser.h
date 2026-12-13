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

inline constexpr std::size_t kAudioVideoSyncHardMaximumAlignmentSamples = 10'000U;
inline constexpr std::size_t kAudioVideoSyncHardMaximumTimestampsPerTrack = 100'000U;
inline constexpr std::size_t kAudioVideoSyncHardMaximumFindings = 10'000U;
inline constexpr std::int64_t kAudioVideoSyncHardMaximumTimestampMs = 8'000'000'000'000LL;
inline constexpr std::uint32_t kAudioVideoSyncHardMaximumFrameRateComponent = 1'000'000U;

enum class AudioVideoSyncStream { audio, video };
enum class AudioVideoSyncFindingKind {
    no_measurements,
    insufficient_alignment_samples,
    constant_offset,
    progressive_drift,
    alignment_variation,
    variable_frame_rate,
    duplicate_timestamp,
    non_monotonic_timestamp,
    timestamp_gap,
    frame_rate_mismatch
};
enum class AudioVideoSyncFindingSeverity { information, warning, error };

struct AudioVideoSyncFrameRate {
    std::uint32_t numerator{};
    std::uint32_t denominator{1U};
};

// A matched event manually measured or identified by a separate analysis system. Times must
// already be normalized to milliseconds on a comparable media timeline. uncertainty_ms is the
// caller's absolute bound on the difference measurement, not a value inferred by this core.
struct AudioVideoSyncAlignmentSample {
    std::int64_t audio_time_ms{};
    std::int64_t video_time_ms{};
    double uncertainty_ms{};
};

// Presentation timestamps in source order, normalized to milliseconds. An expected interval can
// be supplied when the caller knows the packet/frame cadence. Without it, the core can identify
// duplicate and backward timestamps but will not label a large interval a gap.
struct AudioVideoSyncTimestampTrack {
    std::vector<std::int64_t> presentation_times_ms;
    std::optional<double> expected_interval_ms;
};

struct AudioVideoSyncInput {
    std::vector<AudioVideoSyncAlignmentSample> alignment_samples;
    std::optional<AudioVideoSyncTimestampTrack> audio_timestamps;
    std::optional<AudioVideoSyncTimestampTrack> video_timestamps;
    // These values are declared or intended metadata supplied by the caller. The analyzer does
    // not inspect a container to discover them.
    std::optional<AudioVideoSyncFrameRate> declared_video_frame_rate;
    std::optional<AudioVideoSyncFrameRate> expected_video_frame_rate;
};

struct AudioVideoSyncOptions {
    // The report gives one actionable offset/drift correction, targeting this stream. Corrections
    // are suggestions only; no media, timestamps, or files are modified.
    AudioVideoSyncStream correction_target{AudioVideoSyncStream::video};
    double offset_tolerance_ms{1.0};
    double minimum_progressive_drift_ppm{100.0};
    std::int64_t minimum_drift_span_ms{10'000};
    double maximum_alignment_mad_ms{50.0};
    double variable_cadence_cv_threshold{0.05};
    double timestamp_gap_factor{1.5};
    double frame_rate_mismatch_tolerance{0.01};
    std::size_t maximum_alignment_samples{kAudioVideoSyncHardMaximumAlignmentSamples};
    std::size_t maximum_timestamps_per_track{kAudioVideoSyncHardMaximumTimestampsPerTrack};
    std::size_t maximum_findings{kAudioVideoSyncHardMaximumFindings};
};

struct AudioVideoSyncCorrection {
    AudioVideoSyncStream target{AudioVideoSyncStream::video};
    // Apply: corrected_time_ms = source_time_ms + offset_ms
    //   + (source_time_ms - reference_time_ms) * drift_ppm / 1,000,000.
    double reference_time_ms{};
    double offset_ms{};
    double drift_ppm{};
    // Present only for a video frame-rate mismatch. Apply this multiplicative time-base scale
    // independently of the offset/drift correction when the supplied frame-rate interpretation
    // is appropriate: corrected_time = source_time * timestamp_scale.
    std::optional<double> timestamp_scale;
};

struct AudioVideoSyncFinding {
    AudioVideoSyncFindingKind kind{AudioVideoSyncFindingKind::no_measurements};
    AudioVideoSyncFindingSeverity severity{AudioVideoSyncFindingSeverity::information};
    std::optional<AudioVideoSyncStream> stream;
    // One-based index of the later timestamp in a problematic adjacent pair.
    std::optional<std::size_t> timestamp_index;
    std::optional<double> measured_value;
    std::optional<double> reference_value;
    // Fixed diagnostic text; no source payload, labels, paths, or private media content.
    std::string explanation;
};

struct AudioVideoSyncReport {
    std::uint32_t schema_version{1U};
    std::size_t alignment_sample_count{};
    std::size_t audio_timestamp_count{};
    std::size_t video_timestamp_count{};
    // Positive means corresponding video events occur later than audio events.
    std::optional<double> median_video_minus_audio_offset_ms;
    // Linear fit of (video_time - audio_time) against the paired-event midpoint time. The model
    // is offset_at_reference + (time-reference)*drift_ppm/1,000,000.
    std::optional<double> fitted_video_minus_audio_offset_ms;
    std::optional<double> fitted_drift_ppm;
    std::optional<double> reference_time_ms;
    std::optional<double> residual_median_absolute_deviation_ms;
    std::optional<double> residual_root_mean_square_ms;
    std::optional<double> maximum_caller_uncertainty_ms;
    std::optional<double> observed_average_video_frames_per_second;
    std::optional<double> video_frame_interval_coefficient_of_variation;
    std::optional<double> frame_rate_timestamp_scale;
    std::optional<AudioVideoSyncCorrection> correction;
    std::size_t findings_omitted{};
    // False if duplicate, backward, or unexpectedly gapped timestamps make the supplied timeline
    // non-contiguous. The tool still examines every supplied timestamp pair.
    bool timestamp_coverage_complete{true};
    bool drift_estimate_available{};
    bool progressive_drift_detected{};
    bool variable_frame_rate_complication_detected{};
    bool frame_rate_mismatch_detected{};
    std::vector<AudioVideoSyncFinding> findings;
};

// Diagnoses only caller-supplied measurements and normalized timestamp series. It does not decode
// audio/video, detect matching events, read container metadata, change playback speed, or write
// corrected media. A positive measured offset means video is late; the suggested video correction
// therefore uses the opposite sign. Irregular video cadence can also represent dropped frames or
// timestamp damage and cannot be conclusively distinguished as true variable-frame-rate media.
[[nodiscard]] OperationResult<AudioVideoSyncReport>
diagnose_audio_video_sync(const AudioVideoSyncInput& input, const AudioVideoSyncOptions& options = {},
                          std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(AudioVideoSyncStream stream) noexcept;
[[nodiscard]] std::string_view to_string(AudioVideoSyncFindingKind kind) noexcept;
[[nodiscard]] std::string_view to_string(AudioVideoSyncFindingSeverity severity) noexcept;

} // namespace nudglet::diagnostics
