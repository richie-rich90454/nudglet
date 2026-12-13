// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/loudness_clipping_auditor.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kLoudnessMediaDecoderMaximumOutputBytes = 192U << 20U;
inline constexpr std::uint64_t kLoudnessMediaDecoderMaximumDurationMs = 10U * 60U * 1'000U;
inline constexpr std::size_t kLoudnessMediaDecoderMaximumPackets = 1'000'000U;

struct LoudnessMediaDecodeOptions {
    std::size_t maximum_input_bytes{kLoudnessClippingAuditorMaximumInputBytes};
    std::size_t maximum_output_bytes{kLoudnessMediaDecoderMaximumOutputBytes};
    std::uint64_t maximum_duration_ms{kLoudnessMediaDecoderMaximumDurationMs};
    std::size_t maximum_packets{kLoudnessMediaDecoderMaximumPackets};
};

struct DecodedLoudnessMedia {
    // Packed interleaved IEEE-754 float32 samples in little-endian byte order.
    std::vector<std::byte> samples;
    LoudnessChannelLayout channel_layout{LoudnessChannelLayout::stereo};
    std::uint32_t sample_rate_hz{};
    std::uint64_t frame_count{};
    std::size_t packet_count{};
    std::string container_name;
    std::string codec_name;
    // True only when the selected audio stream reached clean decoder EOF and all delayed samples
    // were drained. Any malformed/truncated decode returns an error and no partial sample buffer.
    bool complete_decode{};
};

// Decodes the audio stream in one already-selected local file byte span using the linked FFmpeg
// software stack. Custom memory-backed AVIO prevents opening another source; secondary FFmpeg
// I/O is rejected. Only exact mono, stereo, 3.0, 3.1, quad, 5.0, and 5.1 channel-id sequences are
// accepted. Samples are not downmixed or reordered. Inputs, packet count, duration, decoded frames,
// and output storage are bounded. A corrupt/truncated stream never returns a partial buffer.
[[nodiscard]] OperationResult<DecodedLoudnessMedia>
decode_loudness_media_bytes(std::span<const std::byte> bytes,
                            const LoudnessMediaDecodeOptions& options = {},
                            std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
