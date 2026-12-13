// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kLoudnessClippingAuditorMaximumInputBytes = 64U << 20U;
inline constexpr std::size_t kLoudnessClippingAuditorMaximumDecodedInputBytes = 192U << 20U;
inline constexpr std::uint64_t kLoudnessClippingAuditorMaximumFrames = 8'000'000U;

enum class LoudnessSampleFormat { pcm_u8, pcm_s16_le, pcm_s24_le, pcm_s32_le, float32_le, float64_le };

// The interleaved channel order is fixed by the selected layout:
// mono: C; stereo: L,R; 3.0: L,R,C; 3.1: L,R,C,LFE; quad: L,R,Ls,Rs;
// 5.0: L,R,C,Ls,Rs; 5.1: L,R,C,LFE,Ls,Rs.
enum class LoudnessChannelLayout { mono, stereo, surround_3_0, surround_3_1, quad, surround_5_0, surround_5_1 };

struct LoudnessPcmView {
    // Interleaved decoded PCM samples only. No file, container, or codec parsing is performed.
    std::span<const std::byte> samples;
    LoudnessSampleFormat sample_format{LoudnessSampleFormat::pcm_s16_le};
    LoudnessChannelLayout channel_layout{LoudnessChannelLayout::stereo};
    std::uint32_t sample_rate_hz{};
    std::uint64_t frame_count{};
};

struct LoudnessClippingAuditorOptions {
    // May lower the hard byte limit, but cannot raise it.
    std::size_t maximum_input_bytes{kLoudnessClippingAuditorMaximumInputBytes};
    // Explicit allowance for samples returned by the bounded local FFmpeg media decoder. This
    // limit is independently capped at 192 MiB; it does not change the raw PCM default.
    std::size_t maximum_decoded_input_bytes{};
};

struct LoudnessChannelMeasurement {
    std::string_view channel_name;
    double rms_dbfs{-120.0};
    double sample_peak_dbfs{-120.0};
    double true_peak_dbtp{-120.0};
    std::uint64_t full_scale_sample_count{};
    std::uint64_t over_full_scale_sample_count{};
    // Number of runs of at least three consecutive identical full-scale samples.
    std::uint64_t full_scale_plateau_count{};
};

struct LoudnessClippingAuditorReport {
    LoudnessSampleFormat sample_format{LoudnessSampleFormat::pcm_s16_le};
    LoudnessChannelLayout channel_layout{LoudnessChannelLayout::stereo};
    std::uint32_t sample_rate_hz{};
    std::uint32_t true_peak_oversampled_rate_hz{};
    std::uint64_t frame_count{};
    std::uint64_t duration_ms{};
    std::size_t sample_bytes{};
    std::vector<LoudnessChannelMeasurement> channels;

    double sample_peak_dbfs{-120.0};
    double true_peak_dbtp{-120.0};
    std::optional<double> integrated_loudness_lufs;
    std::optional<double> loudness_range_lu;
    // Maximum minus minimum RMS of non-LFE channels, using -120 dBFS for a silent channel.
    // Unavailable for mono or all-silent input.
    std::optional<double> channel_rms_spread_db;

    std::uint64_t full_scale_sample_count{};
    std::uint64_t over_full_scale_sample_count{};
    std::uint64_t full_scale_plateau_count{};
    // These are signal-level indicators, not proof that the original analog or encoded signal clipped.
    bool clipping_likely{};
    bool true_peak_192khz_grid_met{};

    std::uint64_t integrated_loudness_block_count{};
    std::uint64_t integrated_loudness_covered_frames{};
    std::uint64_t integrated_loudness_trailing_uncovered_frames{};
    bool integrated_loudness_coverage_complete{};
    std::uint64_t loudness_range_block_count{};
    std::uint64_t loudness_range_covered_frames{};
    std::uint64_t loudness_range_trailing_uncovered_frames{};
    bool loudness_range_coverage_complete{};
};

// Measures caller-supplied, decoded, interleaved PCM only. Accepted rates are 8,000–192,000 Hz;
// accepted layouts contain one to six channels. The implementation applies the ITU-R BS.1770-5
// K-weighting and gated loudness method, and the BS.1770 Annex 2 four-phase true-peak FIR. At rates
// below 48 kHz the 4x true-peak grid is below 192 kHz; the report states whether that reference
// grid was met. Loudness range follows EBU Tech 3342: three-second windows every 100 ms, -70 LUFS
// absolute gate, -20 LU relative gate, and the 10th-to-95th percentile range. LFE contributes to
// peaks and clipping counts but is excluded from BS.1770 loudness and channel RMS spread.
//
// Partial trailing loudness windows are not padded or included. Coverage counts expose the exact
// measured prefix. Error messages never include sample values or caller-supplied text.
[[nodiscard]] OperationResult<LoudnessClippingAuditorReport>
audit_loudness_and_clipping(const LoudnessPcmView& input,
                            const LoudnessClippingAuditorOptions& options = {},
                            std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(LoudnessSampleFormat format) noexcept;
[[nodiscard]] std::string_view to_string(LoudnessChannelLayout layout) noexcept;

} // namespace nudglet::diagnostics
