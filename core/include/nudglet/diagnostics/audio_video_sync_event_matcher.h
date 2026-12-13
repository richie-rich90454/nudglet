// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/audio_video_sync_diagnoser.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kAudioVideoSyncEventHardMaximumPcmSamples = 20'000'000U;
inline constexpr std::size_t kAudioVideoSyncEventHardMaximumVideoFrames = 5'000U;
inline constexpr std::size_t kAudioVideoSyncEventHardMaximumTotalPixels = 32'000'000U;
inline constexpr std::size_t kAudioVideoSyncEventHardMaximumEventsPerTrack = 1'000U;

// Borrowed, interleaved float PCM. Samples must be normalized to [-1, 1] and all channels must
// share the supplied sample rate. The extractor never opens or decodes a media file.
struct AudioVideoSyncPcmInput {
    std::span<const float> interleaved_samples;
    std::uint32_t sample_rate_hz{};
    std::uint8_t channels{1U};
    std::int64_t timeline_start_ms{};
};

// Borrowed packed RGB24 image data with a presentation timestamp already normalized to the same
// millisecond timeline convention as the PCM start time.
struct AudioVideoSyncRgbFrame {
    std::int64_t presentation_time_ms{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::span<const std::uint8_t> rgb24;
};

struct AudioVideoSyncEventCandidate {
    std::int64_t time_ms{};
    // Audio strength is window RMS; video strength is sampled mean RGB change in [0, 1].
    double strength{};
    double confidence{};
    double timestamp_uncertainty_ms{};
};

struct AudioVideoSyncEventMatcherOptions {
    std::uint32_t audio_window_ms{10U};
    double minimum_audio_rms{0.015};
    double minimum_audio_peak{0.05};
    double minimum_audio_rise_ratio{2.5};
    std::uint32_t audio_refractory_ms{100U};
    double minimum_video_motion_score{0.08};
    std::uint32_t video_refractory_ms{100U};
    std::size_t maximum_pixels_per_frame_pair{4'096U};
    std::size_t maximum_audio_events{kAudioVideoSyncEventHardMaximumEventsPerTrack};
    std::size_t maximum_video_events{kAudioVideoSyncEventHardMaximumEventsPerTrack};
    double match_tolerance_ms{80.0};
    std::size_t maximum_offset_candidates{64U};
    std::size_t minimum_matched_events{2U};
    double ambiguity_match_ratio{0.8};
};

struct AudioVideoSyncMatchedEvent {
    AudioVideoSyncAlignmentSample alignment;
    double absolute_offset_residual_ms{};
    double confidence{};
};

struct AudioVideoSyncEventMatchReport {
    std::uint32_t schema_version{1U};
    std::vector<AudioVideoSyncEventCandidate> audio_events;
    std::vector<AudioVideoSyncEventCandidate> video_events;
    std::vector<AudioVideoSyncMatchedEvent> matched_events;
    // Positive means corresponding video events occur later than audio events.
    std::optional<double> median_video_minus_audio_offset_ms;
    // Fractions of retained detected candidates paired one-to-one. They do not estimate the
    // fraction of all real sync events present in the source media.
    double audio_candidate_coverage{};
    double video_candidate_coverage{};
    // Combines candidate coverage, per-event confidence, and match residual precision in [0, 1].
    double confidence{};
    // Best distinct alternate offset's matched count divided by the winning count; 1 means a tie.
    double ambiguity_score{};
    bool ambiguous{};
    bool sufficient_evidence{};
};

// The extractor is deliberately format-agnostic: it accepts decoded normalized PCM and sampled
// RGB frames only. Inputs, event counts, pixel work, and offset candidates have hard bounds; a
// cancellation request returns OperationErrorCode::cancelled without retaining partial output.
[[nodiscard]] OperationResult<AudioVideoSyncEventMatchReport>
extract_and_match_audio_video_sync_events(
    const AudioVideoSyncPcmInput& audio,
    std::span<const AudioVideoSyncRgbFrame> video_frames,
    const AudioVideoSyncEventMatcherOptions& options = {},
    std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
