// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kAudioGapInspectorMaximumInputBytes = 32U << 20U;
inline constexpr std::size_t kAudioGapInspectorMaximumFindings = 10'000U;
inline constexpr std::size_t kAudioGapInspectorMaximumRepeatCandidates = 4'096U;
inline constexpr std::size_t kAudioGapInspectorMaximumRepeatGroups = 4'096U;

enum class AudioRegionKind { silence, low_volume, abrupt_transition };

enum class AudioSampleEncoding { pcm_unsigned_8, pcm_signed, ieee_float };

struct AudioGapInspectorOptions {
    std::size_t maximum_input_bytes{kAudioGapInspectorMaximumInputBytes};
    std::uint32_t analysis_window_ms{20U};
    double silence_threshold_dbfs{-55.0};
    double low_volume_threshold_dbfs{-35.0};
    double abrupt_transition_db{18.0};
    std::uint64_t minimum_silence_ms{250U};
    std::uint64_t minimum_gap_ms{500U};
    std::uint64_t minimum_low_volume_ms{500U};
    std::uint32_t repeated_segment_ms{1'000U};
    std::uint32_t repeated_segment_hop_ms{1'000U};
    std::size_t maximum_findings{1'000U};
    std::size_t maximum_repeat_candidates{kAudioGapInspectorMaximumRepeatCandidates};
    std::size_t maximum_repeat_groups{1'000U};
    bool include_trim_preview{true};
};

struct AudioRegionFinding {
    AudioRegionKind kind{AudioRegionKind::silence};
    // Frame ranges are half-open: end_frame is the first frame after the finding.
    std::uint64_t start_frame{};
    std::uint64_t end_frame{};
    std::uint64_t start_ms{};
    std::uint64_t end_ms{};
    double rms_dbfs{-120.0};
    double peak_dbfs{-120.0};
    // Silence regions can carry both classifications without duplicating their frame range.
    bool long_silence{};
    bool unexpected_gap{};
    // Set only for abrupt_transition findings. This is the absolute RMS-level change between
    // adjacent analysis windows, in dB.
    double level_change_db{};
};

struct AudioRepeatedSegmentPosition {
    std::uint64_t start_frame{};
    std::uint64_t start_ms{};
};

struct AudioRepeatedSegmentGroup {
    std::uint64_t frame_count{};
    std::uint64_t duration_ms{};
    // Occurrences are byte-identical in the analyzed sample buffer. For compressed media this
    // means the bounded decoded PCM samples, not the original encoded packets. It is a finding
    // only and does not recommend removing any occurrence.
    std::vector<AudioRepeatedSegmentPosition> occurrences;
};

struct AudioTrimPreview {
    std::uint64_t retained_start_frame{};
    std::uint64_t retained_end_frame{};
    std::uint64_t retained_start_ms{};
    std::uint64_t retained_end_ms{};
    std::uint64_t leading_frames_suggested_for_trim{};
    std::uint64_t trailing_frames_suggested_for_trim{};
};

struct AudioGapInspectorReport {
    std::size_t input_bytes{};
    // Opaque binding used by the trim writer to reject a report paired with different source bytes.
    // It is intentionally omitted from user-facing reports.
    std::array<std::uint8_t, 32U> source_sha256{};
    std::size_t sample_data_bytes{};
    std::string container_format{"RIFF/WAVE"};
    // Set when FFmpeg decoded a compressed or otherwise unsupported WAVE input to PCM for analysis.
    std::string source_codec;
    bool decoded_from_media{};
    // Trim previews can be calculated for decoded media, but a new WAVE export is only safe when
    // the source bytes use a supported native RIFF, RIFX, or RF64 PCM/float layout accepted by
    // the trim writer.
    bool trim_output_supported{true};
    AudioSampleEncoding sample_encoding{AudioSampleEncoding::pcm_signed};
    std::uint16_t bits_per_sample{};
    std::uint16_t channels{};
    std::uint32_t sample_rate_hz{};
    std::uint64_t frame_count{};
    std::uint64_t duration_ms{};
    double overall_rms_dbfs{-120.0};
    double overall_peak_dbfs{-120.0};
    std::vector<AudioRegionFinding> findings;
    std::vector<AudioRepeatedSegmentGroup> repeated_segments;
    std::optional<AudioTrimPreview> trim_preview;
    bool findings_truncated{};
    bool repeated_scan_truncated{};
};

// Analyzes caller-supplied audio bytes. RIFF/WAVE supports PCM (unsigned 8-bit or signed
// 16/24/32-bit), IEEE float (32/64-bit), WAVE_FORMAT_EXTENSIBLE PCM/float, big-endian RIFX PCM/float,
// and bounded RF64 PCM/float. Other supported local media is decoded through the existing
// memory-backed FFmpeg audio decoder. Decoder availability depends on the linked FFmpeg build;
// decoded media is limited to 32 MiB input, 192 MiB PCM output, 8 million frames, 10 minutes, and
// the decoder's packet limit. Findings and trim previews never modify, rewrite, or encode the input.
// A trim copy can preserve supported RIFF, RIFX, and RF64 chunks without re-encoding: repeated
// format chunks must match byte-for-byte, and frame-aligned RIFF/RIFX data chunks are treated as
// one stream. RF64 trim output supports its single ds64-described data chunk; unsupported or
// ambiguous layouts do not receive an export preview.
[[nodiscard]] OperationResult<AudioGapInspectorReport>
inspect_audio_gaps(std::string_view bytes, const AudioGapInspectorOptions& options = {},
                   std::stop_token cancellation = {});

// Returns true only when bytes exactly match the source used to produce the report.
[[nodiscard]] bool audio_gap_inspector_report_matches_source(
    std::string_view bytes, const AudioGapInspectorReport& report) noexcept;

[[nodiscard]] std::string_view to_string(AudioRegionKind kind) noexcept;
[[nodiscard]] std::string_view to_string(AudioSampleEncoding encoding) noexcept;

} // namespace nudglet::diagnostics
