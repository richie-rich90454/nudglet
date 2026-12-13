// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/audio_transcriber.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::uint32_t kAudioSpeakerDiarizerSampleRate = 16'000U;
inline constexpr std::size_t kAudioSpeakerDiarizerHardMaximumSpeakers = 16U;
inline constexpr std::size_t kAudioSpeakerDiarizerHardMaximumSegments = 20'000U;

struct AudioSpeakerDiarizationResult {
    // Positionally aligned with the input transcript segments. A missing ID means the acoustic
    // evidence for that segment was too short or too weak to assign conservatively.
    std::vector<std::optional<std::string>> speaker_ids;
    std::size_t assigned_segment_count{};
    std::size_t speaker_count{};
};

// Groups transcript segments by acoustic voice characteristics from caller-provided mono PCM.
// This is local, model-free MFCC/pitch clustering, not a person-identification system or a
// pretrained speaker-embedding model. It assigns coarse labels to whole transcript segments.
[[nodiscard]] OperationResult<AudioSpeakerDiarizationResult>
diarize_audio_segments(std::span<const float> mono_samples, std::uint32_t sample_rate,
                       const std::vector<AudioTranscriptionSegment>& segments,
                       std::size_t maximum_speakers, std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
