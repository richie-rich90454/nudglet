// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/audio_gap_inspector.h"
#include "nudglet/diagnostics/loudness_media_decoder.h"

#include <openssl/evp.h>
#include <openssl/crypto.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::uint16_t kWavePcm = 0x0001U;
constexpr std::uint16_t kWaveIeeeFloat = 0x0003U;
constexpr std::uint16_t kWaveExtensible = 0xFFFEU;
constexpr std::size_t kMaximumWaveChunks = 1'024U;
constexpr std::uint32_t kMinimumSampleRate = 8'000U;
constexpr std::uint32_t kMaximumSampleRate = 384'000U;
constexpr std::uint16_t kMaximumChannels = 32U;
constexpr std::uint32_t kMaximumAnalysisWindowMs = 1'000U;
constexpr std::uint32_t kMaximumRepeatedSegmentMs = 60'000U;
constexpr std::uint64_t kMaximumDurationOptionMs = 24ULL * 60ULL * 60ULL * 1'000ULL;
constexpr std::uint64_t kMaximumRepeatComparisons = 65'536U;
constexpr std::uint64_t kMaximumRepeatComparisonBytes = 64ULL << 20U;
constexpr std::uint64_t kCancellationFrameStride = 4'096U;
constexpr std::uint64_t kCancellationByteStride = 64ULL << 10U;
constexpr double kDbFloor = -120.0;
constexpr double kLn10 = 2.30258509299404568402;

struct WaveLayout {
    AudioSampleEncoding encoding{AudioSampleEncoding::pcm_signed};
    std::uint16_t bits_per_sample{};
    std::uint16_t valid_bits_per_sample{};
    std::uint16_t channels{};
    std::uint16_t block_align{};
    std::uint32_t sample_rate{};
    std::string_view sample_data;
    std::vector<std::string_view> sample_segments;
    bool big_endian{};
    bool trim_output_supported{true};
    std::string container_format{"RIFF/WAVE"};
    std::string source_codec;
};

struct ScaledSquares {
    double scale{};
    double sum{};
    std::uint64_t count{};

    void add(double sample) noexcept {
        const double magnitude = std::abs(sample);
        if (magnitude > scale) {
            const double ratio = scale == 0.0 ? 0.0 : scale / magnitude;
            sum = sum * ratio * ratio + 1.0;
            scale = magnitude;
        } else if (scale == 0.0) {
            // A zero still contributes to the sample count.
        } else {
            const double ratio = magnitude / scale;
            sum += ratio * ratio;
        }
        ++count;
    }

    void merge(const ScaledSquares& other) noexcept {
        if (other.count == 0U) {
            return;
        }
        if (other.scale > scale) {
            const double ratio = scale == 0.0 ? 0.0 : scale / other.scale;
            sum = sum * ratio * ratio + other.sum;
            scale = other.scale;
        } else if (scale == 0.0) {
            sum = other.sum;
            scale = other.scale;
        } else if (other.scale != 0.0) {
            const double ratio = other.scale / scale;
            sum += other.sum * ratio * ratio;
        }
        count += other.count;
    }

    [[nodiscard]] double rms() const noexcept {
        if (count == 0U || scale == 0.0) {
            return 0.0;
        }
        return scale * std::sqrt(sum / static_cast<double>(count));
    }
};

struct WindowMetrics {
    ScaledSquares squares;
    double peak{};
};

enum class RunKind { none, silence, low_volume };

struct ActiveRun {
    RunKind kind{RunKind::none};
    std::uint64_t start_frame{};
    std::uint64_t end_frame{};
    ScaledSquares squares;
    double peak{};
};

struct InternalRepeatGroup {
    std::uint64_t hash{};
    std::vector<std::size_t> candidate_indices;
};

struct RepeatCandidate {
    std::size_t byte_offset{};
    std::uint64_t start_frame{};
};

[[nodiscard]] std::uint8_t byte_at(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint8_t>(static_cast<unsigned char>(bytes[offset]));
}

[[nodiscard]] std::uint16_t read_u16_le(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>(byte_at(bytes, offset)) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(byte_at(bytes, offset + 1U)) << 8U);
}

[[nodiscard]] std::uint32_t read_u32_le(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(byte_at(bytes, offset)) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 1U)) << 8U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 2U)) << 16U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 3U)) << 24U);
}

[[nodiscard]] std::uint64_t read_u64_le(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint64_t>(read_u32_le(bytes, offset)) |
           (static_cast<std::uint64_t>(read_u32_le(bytes, offset + 4U)) << 32U);
}

[[nodiscard]] std::uint16_t read_u16_ordered(std::string_view bytes, std::size_t offset,
                                             bool big_endian) noexcept {
    const auto first = byte_at(bytes, offset);
    const auto second = byte_at(bytes, offset + 1U);
    return big_endian
        ? static_cast<std::uint16_t>((static_cast<std::uint16_t>(first) << 8U) | second)
        : static_cast<std::uint16_t>(first | (static_cast<std::uint16_t>(second) << 8U));
}

[[nodiscard]] std::uint32_t read_u32_ordered(std::string_view bytes, std::size_t offset,
                                             bool big_endian) noexcept {
    if (!big_endian) return read_u32_le(bytes, offset);
    return (static_cast<std::uint32_t>(byte_at(bytes, offset)) << 24U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 1U)) << 16U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 2U)) << 8U) |
           static_cast<std::uint32_t>(byte_at(bytes, offset + 3U));
}

[[nodiscard]] std::uint64_t read_u64_ordered(std::string_view bytes, std::size_t offset,
                                             bool big_endian) noexcept {
    if (!big_endian) return read_u64_le(bytes, offset);
    return (static_cast<std::uint64_t>(read_u32_ordered(bytes, offset, true)) << 32U) |
           read_u32_ordered(bytes, offset + 4U, true);
}

[[nodiscard]] bool has_fourcc(std::string_view bytes, std::size_t offset, std::string_view value) noexcept {
    return value.size() == 4U && offset <= bytes.size() && bytes.size() - offset >= value.size() &&
           bytes.substr(offset, value.size()) == value;
}

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError unsupported(std::string message) {
    return {OperationErrorCode::unsupported, std::move(message)};
}

[[nodiscard]] OperationError cancelled_error() {
    return {OperationErrorCode::cancelled, "Audio gap inspection was cancelled."};
}

[[nodiscard]] OperationResult<bool> validate_options(const AudioGapInspectorOptions& options,
                                                     std::size_t input_bytes) {
    if (options.maximum_input_bytes == 0U ||
        options.maximum_input_bytes > kAudioGapInspectorMaximumInputBytes) {
        return invalid("Maximum input size must be between 1 byte and 32 MiB.");
    }
    if (input_bytes > options.maximum_input_bytes) {
        return invalid("Audio input exceeds the configured size limit.");
    }
    if (options.analysis_window_ms == 0U || options.analysis_window_ms > kMaximumAnalysisWindowMs) {
        return invalid("Analysis window must be between 1 and 1000 milliseconds.");
    }
    if (!std::isfinite(options.silence_threshold_dbfs) ||
        options.silence_threshold_dbfs < kDbFloor || options.silence_threshold_dbfs > 0.0 ||
        !std::isfinite(options.low_volume_threshold_dbfs) ||
        options.low_volume_threshold_dbfs <= options.silence_threshold_dbfs ||
        options.low_volume_threshold_dbfs > 0.0) {
        return invalid("Audio thresholds must satisfy -120 dBFS <= silence < low volume <= 0 dBFS.");
    }
    if (!std::isfinite(options.abrupt_transition_db) || options.abrupt_transition_db <= 0.0 ||
        options.abrupt_transition_db > 120.0) {
        return invalid("Abrupt transition threshold must be greater than 0 and at most 120 dB.");
    }
    if (options.minimum_silence_ms > kMaximumDurationOptionMs ||
        options.minimum_gap_ms > kMaximumDurationOptionMs ||
        options.minimum_low_volume_ms > kMaximumDurationOptionMs) {
        return invalid("Minimum region durations cannot exceed 24 hours.");
    }
    if (options.repeated_segment_ms == 0U ||
        options.repeated_segment_ms > kMaximumRepeatedSegmentMs ||
        options.repeated_segment_hop_ms < options.repeated_segment_ms ||
        options.repeated_segment_hop_ms > kMaximumRepeatedSegmentMs) {
        return invalid("Repeat segments must be 1 to 60000 ms and the hop must be at least the segment length.");
    }
    if (options.maximum_findings == 0U || options.maximum_findings > kAudioGapInspectorMaximumFindings) {
        return invalid("Maximum findings must be between 1 and 10000.");
    }
    if (options.maximum_repeat_candidates == 0U ||
        options.maximum_repeat_candidates > kAudioGapInspectorMaximumRepeatCandidates) {
        return invalid("Maximum repeat candidates must be between 1 and 4096.");
    }
    if (options.maximum_repeat_groups == 0U ||
        options.maximum_repeat_groups > kAudioGapInspectorMaximumRepeatGroups) {
        return invalid("Maximum repeat groups must be between 1 and 4096.");
    }
    return true;
}

[[nodiscard]] OperationResult<WaveLayout> parse_wave(std::string_view bytes,
                                                     std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    if (bytes.size() < 12U) {
        return invalid("Input is too short to contain a RIFF/WAVE header.");
    }
    const bool big_endian = has_fourcc(bytes, 0U, "RIFX");
    const bool rf64 = has_fourcc(bytes, 0U, "RF64");
    if (!has_fourcc(bytes, 0U, "RIFF") && !big_endian && !rf64) {
        return unsupported("Only RIFF/WAVE audio containers are supported.");
    }
    if (!has_fourcc(bytes, 8U, "WAVE")) {
        return unsupported("The RIFF-family container is not WAVE audio.");
    }
    std::uint64_t riff_end_u64{};
    std::uint64_t rf64_data_size{};
    std::uint64_t rf64_sample_count{};
    if (rf64) {
        if (read_u32_le(bytes, 4U) != std::numeric_limits<std::uint32_t>::max() ||
            bytes.size() - 12U < 8U || !has_fourcc(bytes, 12U, "ds64")) {
            return invalid("RF64 must use the size sentinel and begin with a ds64 chunk.");
        }
        const std::uint32_t ds64_size = read_u32_le(bytes, 16U);
        const std::uint64_t ds64_payload = 20U;
        const std::uint64_t ds64_end = ds64_payload + ds64_size;
        if (ds64_size < 28U || ds64_end > bytes.size()) {
            return invalid("RF64 ds64 chunk is truncated or shorter than its required fields.");
        }
        const auto payload = static_cast<std::size_t>(ds64_payload);
        const std::uint64_t riff_size = read_u64_le(bytes, payload);
        rf64_data_size = read_u64_le(bytes, payload + 8U);
        rf64_sample_count = read_u64_le(bytes, payload + 16U);
        const std::uint32_t table_length = read_u32_le(bytes, payload + 24U);
        if (static_cast<std::uint64_t>(table_length) >
            (static_cast<std::uint64_t>(ds64_size) - 28ULL) / 12ULL) {
            return invalid("RF64 ds64 size table is truncated.");
        }
        if (riff_size > std::numeric_limits<std::uint64_t>::max() - 8ULL) {
            return invalid("RF64 container size overflows its supported representation.");
        }
        riff_end_u64 = riff_size + 8ULL;
    } else {
        riff_end_u64 = static_cast<std::uint64_t>(read_u32_ordered(bytes, 4U, big_endian)) + 8ULL;
    }
    if (riff_end_u64 < 12ULL || riff_end_u64 > bytes.size()) {
        return invalid("RIFF-family size is truncated or inconsistent with the supplied input.");
    }
    const auto riff_end = static_cast<std::size_t>(riff_end_u64);

    bool have_format = false;
    bool have_data = false;
    std::uint16_t format_tag{};
    std::uint16_t channels{};
    std::uint16_t bits_per_sample{};
    std::uint16_t block_align{};
    std::uint32_t sample_rate{};
    std::uint32_t byte_rate{};
    std::uint16_t valid_bits_per_sample{};
    std::string_view first_format_data;
    std::vector<std::string_view> sample_segments;
    std::uint64_t sample_data_size{};
    std::size_t cursor = 12U;
    std::size_t chunk_count{};

    while (cursor < riff_end) {
        if (cancellation.stop_requested()) {
            return cancelled_error();
        }
        if (riff_end - cursor < 8U) {
            return invalid("RIFF/WAVE contains a truncated chunk header.");
        }
        if (++chunk_count > kMaximumWaveChunks) {
            return unsupported("RIFF/WAVE contains more than 1024 chunks.");
        }
        const std::uint32_t chunk_size_field = read_u32_ordered(bytes, cursor + 4U, big_endian);
        std::uint64_t chunk_size_u64 = chunk_size_field;
        if (rf64 && chunk_size_field == std::numeric_limits<std::uint32_t>::max()) {
            if (has_fourcc(bytes, cursor, "data")) {
                chunk_size_u64 = rf64_data_size;
            } else {
                return unsupported("RF64 size-table overrides for non-data chunks are not supported.");
            }
        } else if (rf64 && has_fourcc(bytes, cursor, "data")) {
            return invalid("RF64 data chunks must use the 32-bit size sentinel from the RF64 specification.");
        }
        const std::uint64_t payload_start_u64 = static_cast<std::uint64_t>(cursor) + 8ULL;
        if (chunk_size_u64 > std::numeric_limits<std::uint64_t>::max() - payload_start_u64) {
            return invalid("RIFF/WAVE chunk size overflows its supported representation.");
        }
        const std::uint64_t payload_end_u64 = payload_start_u64 + chunk_size_u64;
        const std::uint64_t next_chunk_u64 = payload_end_u64 + (chunk_size_u64 & 1ULL);
        if (payload_end_u64 > riff_end || next_chunk_u64 > riff_end) {
            return invalid("RIFF/WAVE chunk size or padding extends past the declared container.");
        }
        const auto payload_start = static_cast<std::size_t>(payload_start_u64);
        const auto chunk_size = static_cast<std::size_t>(chunk_size_u64);

        if (has_fourcc(bytes, cursor, "fmt ")) {
            if (have_format) {
                if (bytes.substr(payload_start, chunk_size) != first_format_data) {
                    return unsupported("Repeated WAVE format chunks have conflicting descriptions.");
                }
            } else {
                if (chunk_size < 16U) {
                    return invalid("WAVE format chunk is shorter than the required 16 bytes.");
                }
                first_format_data = bytes.substr(payload_start, chunk_size);
                format_tag = read_u16_ordered(bytes, payload_start, big_endian);
                channels = read_u16_ordered(bytes, payload_start + 2U, big_endian);
                sample_rate = read_u32_ordered(bytes, payload_start + 4U, big_endian);
                byte_rate = read_u32_ordered(bytes, payload_start + 8U, big_endian);
                block_align = read_u16_ordered(bytes, payload_start + 12U, big_endian);
                bits_per_sample = read_u16_ordered(bytes, payload_start + 14U, big_endian);
                valid_bits_per_sample = bits_per_sample;
                if (format_tag == kWaveExtensible) {
                    if (big_endian) {
                        return unsupported("WAVE_FORMAT_EXTENSIBLE in RIFX is not supported.");
                    }
                    if (chunk_size < 40U) {
                        return invalid("WAVE_FORMAT_EXTENSIBLE format data is shorter than 40 bytes.");
                    }
                    const std::uint16_t extension_size = read_u16_le(bytes, payload_start + 16U);
                    if (extension_size < 22U || extension_size > chunk_size - 18U) {
                        return invalid("WAVE_FORMAT_EXTENSIBLE extension size is inconsistent with its chunk.");
                    }
                    valid_bits_per_sample = read_u16_le(bytes, payload_start + 18U);
                    const std::uint32_t channel_mask = read_u32_le(bytes, payload_start + 20U);
                    if (channel_mask != 0U && std::popcount(channel_mask) != channels) {
                        return invalid("WAVE_FORMAT_EXTENSIBLE channel mask does not match the channel count.");
                    }
                    static constexpr std::array<std::uint8_t, 12U> kGuidTail{{
                        0x00U, 0x00U, 0x10U, 0x00U, 0x80U, 0x00U,
                        0x00U, 0xAAU, 0x00U, 0x38U, 0x9BU, 0x71U}};
                    const std::uint32_t subformat = read_u32_le(bytes, payload_start + 24U);
                    for (std::size_t index = 0U; index < kGuidTail.size(); ++index) {
                        if (byte_at(bytes, payload_start + 28U + index) != kGuidTail[index]) {
                            return unsupported("WAVE_FORMAT_EXTENSIBLE subformat GUID is not PCM or IEEE float.");
                        }
                    }
                    if (subformat != kWavePcm && subformat != kWaveIeeeFloat) {
                        return unsupported("WAVE_FORMAT_EXTENSIBLE subformat is not PCM or IEEE float.");
                    }
                    format_tag = static_cast<std::uint16_t>(subformat);
                }
                have_format = true;
            }
        } else if (has_fourcc(bytes, cursor, "data")) {
            if (rf64 && have_data) {
                return unsupported("Multiple RF64 data chunks are not supported by its single data-size field.");
            }
            if (chunk_size_u64 > std::numeric_limits<std::uint64_t>::max() - sample_data_size) {
                return invalid("Combined WAVE data size overflows its supported representation.");
            }
            sample_data_size += chunk_size_u64;
            sample_segments.push_back(bytes.substr(payload_start, chunk_size));
            have_data = true;
        }
        cursor = static_cast<std::size_t>(next_chunk_u64);
    }

    if (!have_format || !have_data) {
        return invalid("RIFF/WAVE must contain a format chunk and at least one data chunk.");
    }
    AudioSampleEncoding encoding{};
    if (format_tag == kWavePcm) {
        if (bits_per_sample == 8U) {
            encoding = AudioSampleEncoding::pcm_unsigned_8;
        } else if (bits_per_sample == 16U || bits_per_sample == 24U || bits_per_sample == 32U) {
            encoding = AudioSampleEncoding::pcm_signed;
        } else {
            return unsupported("PCM WAVE supports 8-bit, 16-bit, 24-bit, or 32-bit samples only.");
        }
    } else if (format_tag == kWaveIeeeFloat) {
        if (bits_per_sample != 32U && bits_per_sample != 64U) {
            return unsupported("IEEE float WAVE supports 32-bit or 64-bit samples only.");
        }
        encoding = AudioSampleEncoding::ieee_float;
    } else {
        return unsupported("Compressed and non-PCM WAVE sample encodings require FFmpeg decoding.");
    }

    if (valid_bits_per_sample == 0U || valid_bits_per_sample > bits_per_sample ||
        (encoding == AudioSampleEncoding::ieee_float && valid_bits_per_sample != bits_per_sample) ||
        (encoding == AudioSampleEncoding::pcm_unsigned_8 && valid_bits_per_sample != 8U)) {
        return unsupported("The WAVE valid-bit depth is outside the supported sample representation.");
    }

    if (channels == 0U || channels > kMaximumChannels) {
        return unsupported("WAVE channel count must be between 1 and 32.");
    }
    if (sample_rate < kMinimumSampleRate || sample_rate > kMaximumSampleRate) {
        return unsupported("WAVE sample rate must be between 8000 Hz and 384000 Hz.");
    }
    const auto bytes_per_sample = static_cast<std::uint16_t>(bits_per_sample / 8U);
    const auto expected_align = static_cast<std::uint32_t>(channels) * bytes_per_sample;
    const auto expected_rate = static_cast<std::uint64_t>(sample_rate) * expected_align;
    if (block_align == 0U || expected_align != block_align || expected_rate != byte_rate) {
        return invalid("WAVE block alignment or byte rate does not match its channel and sample format.");
    }
    for (const auto segment : sample_segments) {
        if (segment.size() % block_align != 0U) {
            return invalid("A WAVE data chunk ends in a partial interleaved frame.");
        }
    }

    WaveLayout layout;
    layout.encoding = encoding;
    layout.bits_per_sample = bits_per_sample;
    layout.valid_bits_per_sample = valid_bits_per_sample;
    layout.channels = channels;
    layout.block_align = block_align;
    layout.sample_rate = sample_rate;
    layout.sample_segments = std::move(sample_segments);
    if (layout.sample_segments.size() == 1U) {
        layout.sample_data = layout.sample_segments.front();
    }
    layout.big_endian = big_endian;
    // The trim writer understands all three native WAVE byte layouts. Keep
    // previews disabled for inputs with bytes outside the declared container,
    // since the writer only republishes a complete, self-contained WAVE file.
    layout.trim_output_supported = riff_end == bytes.size();
    layout.container_format = rf64 ? "RF64/WAVE" : (big_endian ? "RIFX/WAVE" : "RIFF/WAVE");
    if (rf64 && rf64_sample_count != 0U && rf64_sample_count != sample_data_size / block_align) {
        return invalid("RF64 ds64 sample count does not match the decoded data chunk.");
    }
    return layout;
}

[[nodiscard]] bool decode_sample(std::string_view data, std::size_t offset, const WaveLayout& layout,
                                 double& sample) noexcept {
    switch (layout.encoding) {
    case AudioSampleEncoding::pcm_unsigned_8:
        sample = (static_cast<double>(byte_at(data, offset)) - 128.0) / 128.0;
        return true;
    case AudioSampleEncoding::pcm_signed:
        if (layout.bits_per_sample == 16U) {
            const auto raw = read_u16_ordered(data, offset, layout.big_endian);
            auto value = static_cast<std::int64_t>(std::bit_cast<std::int16_t>(raw));
            const auto padding = layout.bits_per_sample - layout.valid_bits_per_sample;
            if (padding > 0U) value /= static_cast<std::int64_t>(1ULL << padding);
            sample = static_cast<double>(value) / std::ldexp(1.0, layout.valid_bits_per_sample - 1U);
            return true;
        }
        if (layout.bits_per_sample == 24U) {
            std::uint32_t raw{};
            if (layout.big_endian) {
                raw = (static_cast<std::uint32_t>(byte_at(data, offset)) << 16U) |
                      (static_cast<std::uint32_t>(byte_at(data, offset + 1U)) << 8U) |
                      static_cast<std::uint32_t>(byte_at(data, offset + 2U));
            } else {
                raw = static_cast<std::uint32_t>(byte_at(data, offset)) |
                      (static_cast<std::uint32_t>(byte_at(data, offset + 1U)) << 8U) |
                      (static_cast<std::uint32_t>(byte_at(data, offset + 2U)) << 16U);
            }
            if ((raw & 0x0080'0000U) != 0U) {
                raw |= 0xFF00'0000U;
            }
            auto value = static_cast<std::int64_t>(std::bit_cast<std::int32_t>(raw));
            const auto padding = layout.bits_per_sample - layout.valid_bits_per_sample;
            if (padding > 0U) value /= static_cast<std::int64_t>(1ULL << padding);
            sample = static_cast<double>(value) / std::ldexp(1.0, layout.valid_bits_per_sample - 1U);
            return true;
        }
        if (layout.bits_per_sample == 32U) {
            auto value = static_cast<std::int64_t>(std::bit_cast<std::int32_t>(
                read_u32_ordered(data, offset, layout.big_endian)));
            const auto padding = layout.bits_per_sample - layout.valid_bits_per_sample;
            if (padding > 0U) value /= static_cast<std::int64_t>(1ULL << padding);
            sample = static_cast<double>(value) / std::ldexp(1.0, layout.valid_bits_per_sample - 1U);
            return true;
        }
        return false;
    case AudioSampleEncoding::ieee_float:
        if (layout.bits_per_sample == 32U) {
            sample = static_cast<double>(std::bit_cast<float>(
                read_u32_ordered(data, offset, layout.big_endian)));
        } else if (layout.bits_per_sample == 64U) {
            sample = std::bit_cast<double>(read_u64_ordered(data, offset, layout.big_endian));
        } else {
            return false;
        }
        return std::isfinite(sample);
    }
    return false;
}

[[nodiscard]] double dbfs(double amplitude) noexcept {
    if (!(amplitude > 0.0)) {
        return kDbFloor;
    }
    return std::max(kDbFloor, (20.0 / kLn10) * std::log(amplitude));
}

[[nodiscard]] std::uint64_t frames_to_ms(std::uint64_t frames, std::uint32_t sample_rate) noexcept {
    return (frames * 1'000ULL) / sample_rate;
}

[[nodiscard]] bool is_cancelled(std::stop_token cancellation) noexcept {
    return cancellation.stop_requested();
}

[[nodiscard]] bool calculate_source_sha256(std::string_view bytes,
                                           std::array<std::uint8_t, 32U>& digest) noexcept {
    unsigned int digest_size{};
    return EVP_Digest(bytes.data(), bytes.size(), reinterpret_cast<unsigned char*>(digest.data()),
                      &digest_size, EVP_sha256(), nullptr) == 1 && digest_size == digest.size();
}

void append_finding(AudioGapInspectorReport& report, const AudioGapInspectorOptions& options,
                    AudioRegionFinding finding) {
    if (report.findings.size() < options.maximum_findings) {
        report.findings.push_back(std::move(finding));
    } else {
        report.findings_truncated = true;
    }
}

void close_run(ActiveRun& run, std::uint64_t total_frames, const WaveLayout& layout,
               const AudioGapInspectorOptions& options, AudioGapInspectorReport& report,
               std::optional<std::uint64_t>& leading_trim_end,
               std::optional<std::uint64_t>& trailing_trim_start) {
    if (run.kind == RunKind::none || run.end_frame <= run.start_frame) {
        run = {};
        return;
    }
    const auto duration_ms = frames_to_ms(run.end_frame - run.start_frame, layout.sample_rate);
    const double region_rms = dbfs(run.squares.rms());
    const double region_peak = dbfs(run.peak);
    if (run.kind == RunKind::silence) {
        const bool is_long = duration_ms >= options.minimum_silence_ms;
        const bool is_internal = run.start_frame > 0U && run.end_frame < total_frames;
        const bool is_gap = is_internal && duration_ms >= options.minimum_gap_ms;
        if (is_long || is_gap) {
            append_finding(report, options,
                           {AudioRegionKind::silence,
                            run.start_frame,
                            run.end_frame,
                            frames_to_ms(run.start_frame, layout.sample_rate),
                            frames_to_ms(run.end_frame, layout.sample_rate),
                            region_rms,
                            region_peak,
                            is_long,
                            is_gap,
                            0.0});
        }
        if (run.start_frame == 0U && is_long) {
            leading_trim_end = run.end_frame;
        }
        if (run.end_frame == total_frames && is_long) {
            trailing_trim_start = run.start_frame;
        }
    } else if (run.kind == RunKind::low_volume && duration_ms >= options.minimum_low_volume_ms) {
        append_finding(report, options,
                       {AudioRegionKind::low_volume,
                        run.start_frame,
                        run.end_frame,
                        frames_to_ms(run.start_frame, layout.sample_rate),
                        frames_to_ms(run.end_frame, layout.sample_rate),
                        region_rms,
                        region_peak,
                        false,
                        false,
                        0.0});
    }
    run = {};
}

[[nodiscard]] std::uint64_t fnv1a(std::string_view segment) noexcept {
    std::uint64_t hash = 14'695'981'039'346'656'037ULL;
    for (const char value : segment) {
        hash ^= static_cast<std::uint8_t>(static_cast<unsigned char>(value));
        hash *= 1'099'511'628'211ULL;
    }
    return hash;
}

[[nodiscard]] bool encoded_silence(std::string_view segment, const WaveLayout& layout) noexcept {
    const auto silence_byte = layout.encoding == AudioSampleEncoding::pcm_unsigned_8 ? 0x80U : 0x00U;
    return std::all_of(segment.begin(), segment.end(), [silence_byte](char value) {
        return static_cast<std::uint8_t>(static_cast<unsigned char>(value)) == silence_byte;
    });
}

void find_repeated_segments(const WaveLayout& layout, const AudioGapInspectorOptions& options,
                            std::uint64_t total_frames, AudioGapInspectorReport& report,
                            std::stop_token cancellation) {
    const std::uint64_t segment_frames =
        (static_cast<std::uint64_t>(layout.sample_rate) * options.repeated_segment_ms) / 1'000ULL;
    const std::uint64_t hop_frames =
        (static_cast<std::uint64_t>(layout.sample_rate) * options.repeated_segment_hop_ms) / 1'000ULL;
    if (segment_frames == 0U || hop_frames < segment_frames || segment_frames > total_frames) {
        return;
    }
    const std::uint64_t segment_bytes_u64 = segment_frames * layout.block_align;
    if (segment_bytes_u64 == 0U || segment_bytes_u64 > layout.sample_data.size()) {
        return;
    }
    const auto segment_bytes = static_cast<std::size_t>(segment_bytes_u64);

    std::vector<RepeatCandidate> candidates;
    candidates.reserve(options.maximum_repeat_candidates);
    std::vector<InternalRepeatGroup> groups;
    groups.reserve(options.maximum_repeat_candidates);
    std::unordered_map<std::uint64_t, std::vector<std::size_t>> hash_groups;
    hash_groups.reserve(options.maximum_repeat_candidates);

    const std::uint64_t last_start = total_frames - segment_frames;
    std::uint64_t start_frame{};
    std::uint64_t scanned_bytes{};
    std::uint64_t compared_bytes{};
    std::uint64_t comparisons{};
    std::size_t candidate_count{};
    bool stop_scan = false;
    while (start_frame <= last_start) {
        if (is_cancelled(cancellation)) {
            return;
        }
        if (candidate_count >= options.maximum_repeat_candidates) {
            report.repeated_scan_truncated = true;
            break;
        }
        ++candidate_count;
        const std::uint64_t byte_offset_u64 = start_frame * layout.block_align;
        const auto byte_offset = static_cast<std::size_t>(byte_offset_u64);
        const std::string_view segment = layout.sample_data.substr(byte_offset, segment_bytes);
        if (scanned_bytes > kAudioGapInspectorMaximumInputBytes ||
            segment_bytes > kAudioGapInspectorMaximumInputBytes - scanned_bytes) {
            report.repeated_scan_truncated = true;
            break;
        }
        scanned_bytes += segment_bytes;

        if (!encoded_silence(segment, layout)) {
            const auto hash = fnv1a(segment);
            const auto bucket = hash_groups.find(hash);
            bool matched = false;
            if (bucket != hash_groups.end()) {
                for (const std::size_t group_index : bucket->second) {
                    const std::size_t first_candidate_index = groups[group_index].candidate_indices.front();
                    const std::size_t first_offset = candidates[first_candidate_index].byte_offset;
                    if (comparisons >= kMaximumRepeatComparisons ||
                        compared_bytes > kMaximumRepeatComparisonBytes ||
                        segment_bytes > kMaximumRepeatComparisonBytes - compared_bytes) {
                        report.repeated_scan_truncated = true;
                        stop_scan = true;
                        break;
                    }
                    ++comparisons;
                    compared_bytes += segment_bytes;
                    const std::string_view first_segment = layout.sample_data.substr(first_offset, segment_bytes);
                    if (first_segment == segment) {
                        groups[group_index].candidate_indices.push_back(candidates.size());
                        matched = true;
                        break;
                    }
                }
            }
            if (stop_scan) {
                break;
            }
            const auto candidate_index = candidates.size();
            candidates.push_back({byte_offset, start_frame});
            if (!matched) {
                const auto group_index = groups.size();
                groups.push_back({hash, {candidate_index}});
                hash_groups[hash].push_back(group_index);
            }
        }

        if (last_start - start_frame < hop_frames) {
            break;
        }
        start_frame += hop_frames;
    }

    for (const auto& group : groups) {
        if (group.candidate_indices.size() < 2U) {
            continue;
        }
        if (report.repeated_segments.size() >= options.maximum_repeat_groups) {
            report.repeated_scan_truncated = true;
            break;
        }
        AudioRepeatedSegmentGroup repeated;
        repeated.frame_count = segment_frames;
        repeated.duration_ms = frames_to_ms(segment_frames, layout.sample_rate);
        repeated.occurrences.reserve(group.candidate_indices.size());
        for (const std::size_t candidate_index : group.candidate_indices) {
            const auto frame = candidates[candidate_index].start_frame;
            repeated.occurrences.push_back({frame, frames_to_ms(frame, layout.sample_rate)});
        }
        report.repeated_segments.push_back(std::move(repeated));
    }
}

} // namespace

OperationResult<AudioGapInspectorReport> inspect_audio_gaps(std::string_view bytes,
                                                            const AudioGapInspectorOptions& options,
                                                            std::stop_token cancellation) {
    const auto options_result = validate_options(options, bytes.size());
    if (std::holds_alternative<OperationError>(options_result)) {
        return std::get<OperationError>(options_result);
    }
    if (is_cancelled(cancellation)) {
        return cancelled_error();
    }
    const bool wave_container = bytes.size() >= 12U && has_fourcc(bytes, 8U, "WAVE") &&
        (has_fourcc(bytes, 0U, "RIFF") || has_fourcc(bytes, 0U, "RIFX") || has_fourcc(bytes, 0U, "RF64"));
    std::string decoded_sample_storage;
    WaveLayout layout;
    bool decoded_from_media = false;
    bool wave_requires_media_decoder = false;
    if (wave_container) {
        const auto parsed = parse_wave(bytes, cancellation);
        if (const auto* failure = std::get_if<OperationError>(&parsed)) {
            if (failure->code != OperationErrorCode::unsupported) return *failure;
            wave_requires_media_decoder = true;
        } else {
            layout = std::get<WaveLayout>(parsed);
            if (layout.sample_segments.size() > 1U) {
                std::size_t combined_size{};
                for (const auto segment : layout.sample_segments) {
                    if (segment.size() > std::numeric_limits<std::size_t>::max() - combined_size) {
                        return invalid("Combined WAVE data chunks exceed the addressable analysis size.");
                    }
                    combined_size += segment.size();
                }
                decoded_sample_storage.reserve(combined_size);
                constexpr std::size_t kJoinStride = 64U << 10U;
                for (const auto segment : layout.sample_segments) {
                    for (std::size_t offset = 0U; offset < segment.size();) {
                        if (is_cancelled(cancellation)) return cancelled_error();
                        const std::size_t count = std::min(kJoinStride, segment.size() - offset);
                        decoded_sample_storage.append(segment.data() + offset, count);
                        offset += count;
                    }
                }
                layout.sample_data = decoded_sample_storage;
            }
        }
    }
    if (!wave_container || wave_requires_media_decoder) {
        if (is_cancelled(cancellation)) return cancelled_error();
        const auto source_span = std::span<const char>{bytes.data(), bytes.size()};
        const auto media_bytes = std::as_bytes(source_span);
        LoudnessMediaDecodeOptions decode_options;
        decode_options.maximum_input_bytes = options.maximum_input_bytes;
        const auto decoded_result = decode_loudness_media_bytes(media_bytes, decode_options, cancellation);
        if (const auto* failure = std::get_if<OperationError>(&decoded_result)) {
            return *failure;
        }
        const auto& decoded = std::get<DecodedLoudnessMedia>(decoded_result);
        std::uint16_t channels{};
        switch (decoded.channel_layout) {
        case LoudnessChannelLayout::mono: channels = 1U; break;
        case LoudnessChannelLayout::stereo: channels = 2U; break;
        case LoudnessChannelLayout::surround_3_0: channels = 3U; break;
        case LoudnessChannelLayout::surround_3_1:
        case LoudnessChannelLayout::quad: channels = 4U; break;
        case LoudnessChannelLayout::surround_5_0: channels = 5U; break;
        case LoudnessChannelLayout::surround_5_1: channels = 6U; break;
        }
        if (channels == 0U || decoded.sample_rate_hz == 0U || decoded.frame_count == 0U ||
            decoded.frame_count > std::numeric_limits<std::uint64_t>::max() / (channels * sizeof(float)) ||
            decoded.samples.size() != decoded.frame_count * channels * sizeof(float)) {
            return OperationError{OperationErrorCode::internal_error,
                                  "FFmpeg returned an inconsistent bounded audio sample buffer."};
        }
        decoded_sample_storage.assign(reinterpret_cast<const char*>(decoded.samples.data()),
                                      decoded.samples.size());
        layout.encoding = AudioSampleEncoding::ieee_float;
        layout.bits_per_sample = 32U;
        layout.valid_bits_per_sample = 32U;
        layout.channels = channels;
        layout.block_align = static_cast<std::uint16_t>(channels * sizeof(float));
        layout.sample_rate = decoded.sample_rate_hz;
        layout.sample_data = decoded_sample_storage;
        layout.big_endian = false;
        layout.trim_output_supported = false;
        layout.container_format = decoded.container_name.empty() ? "FFmpeg media" : decoded.container_name;
        layout.source_codec = decoded.codec_name;
        decoded_from_media = true;
    }
    const std::uint64_t total_frames = layout.sample_data.size() / layout.block_align;

    AudioGapInspectorReport report;
    report.input_bytes = bytes.size();
    if (!calculate_source_sha256(bytes, report.source_sha256)) {
        return OperationError{OperationErrorCode::internal_error,
                              "Could not bind the audio analysis report to its source bytes."};
    }
    report.sample_data_bytes = layout.sample_data.size();
    report.container_format = layout.container_format;
    report.source_codec = layout.source_codec;
    report.decoded_from_media = decoded_from_media;
    report.trim_output_supported = layout.trim_output_supported;
    report.sample_encoding = layout.encoding;
    report.bits_per_sample = layout.bits_per_sample;
    report.channels = layout.channels;
    report.sample_rate_hz = layout.sample_rate;
    report.frame_count = total_frames;
    report.duration_ms = frames_to_ms(total_frames, layout.sample_rate);
    report.findings.reserve(std::min<std::size_t>(options.maximum_findings, 256U));

    const std::uint64_t window_frames = std::max<std::uint64_t>(
        1ULL, (static_cast<std::uint64_t>(layout.sample_rate) * options.analysis_window_ms) / 1'000ULL);
    ScaledSquares overall_squares;
    double overall_peak{};
    ActiveRun active_run;
    std::optional<std::uint64_t> leading_trim_end;
    std::optional<std::uint64_t> trailing_trim_start;
    bool have_previous_window = false;
    double previous_window_dbfs = kDbFloor;

    for (std::uint64_t window_start = 0U; window_start < total_frames;) {
        if (is_cancelled(cancellation)) {
            return cancelled_error();
        }
        const std::uint64_t window_end = std::min(total_frames, window_start + window_frames);
        WindowMetrics window;
        for (std::uint64_t frame = window_start; frame < window_end; ++frame) {
            if ((frame & (kCancellationFrameStride - 1U)) == 0U && is_cancelled(cancellation)) {
                return cancelled_error();
            }
            const std::size_t frame_offset = static_cast<std::size_t>(frame * layout.block_align);
            for (std::uint16_t channel = 0U; channel < layout.channels; ++channel) {
                const std::size_t sample_offset =
                    frame_offset + static_cast<std::size_t>(channel) * (layout.bits_per_sample / 8U);
                double sample{};
                if (!decode_sample(layout.sample_data, sample_offset, layout, sample)) {
                    return invalid("Audio sample data contains a non-finite or unsupported sample value.");
                }
                window.squares.add(sample);
                overall_squares.add(sample);
                const double magnitude = std::abs(sample);
                window.peak = std::max(window.peak, magnitude);
                overall_peak = std::max(overall_peak, magnitude);
            }
        }
        const double window_rms_dbfs = dbfs(window.squares.rms());
        if (have_previous_window) {
            const double change = std::abs(window_rms_dbfs - previous_window_dbfs);
            if (change >= options.abrupt_transition_db) {
                append_finding(report, options,
                               {AudioRegionKind::abrupt_transition,
                                window_start,
                                window_end,
                                frames_to_ms(window_start, layout.sample_rate),
                                frames_to_ms(window_end, layout.sample_rate),
                                window_rms_dbfs,
                                dbfs(window.peak),
                                false,
                                false,
                                change});
            }
        }
        previous_window_dbfs = window_rms_dbfs;
        have_previous_window = true;

        RunKind current_kind = RunKind::none;
        if (window_rms_dbfs <= options.silence_threshold_dbfs) {
            current_kind = RunKind::silence;
        } else if (window_rms_dbfs <= options.low_volume_threshold_dbfs) {
            current_kind = RunKind::low_volume;
        }
        if (active_run.kind != current_kind) {
            close_run(active_run, total_frames, layout, options, report, leading_trim_end,
                      trailing_trim_start);
            if (current_kind != RunKind::none) {
                active_run.kind = current_kind;
                active_run.start_frame = window_start;
            }
        }
        if (current_kind != RunKind::none) {
            active_run.end_frame = window_end;
            active_run.squares.merge(window.squares);
            active_run.peak = std::max(active_run.peak, window.peak);
        }
        window_start = window_end;
    }
    close_run(active_run, total_frames, layout, options, report, leading_trim_end,
              trailing_trim_start);

    report.overall_rms_dbfs = dbfs(overall_squares.rms());
    report.overall_peak_dbfs = dbfs(overall_peak);
    if (options.include_trim_preview && layout.trim_output_supported &&
        (leading_trim_end || trailing_trim_start)) {
        const std::uint64_t retained_start = leading_trim_end.value_or(0U);
        const std::uint64_t retained_end = trailing_trim_start.value_or(total_frames);
        if (retained_start < retained_end) {
            report.trim_preview = AudioTrimPreview{
                retained_start,
                retained_end,
                frames_to_ms(retained_start, layout.sample_rate),
                frames_to_ms(retained_end, layout.sample_rate),
                retained_start,
                total_frames - retained_end};
        }
    }

    find_repeated_segments(layout, options, total_frames, report, cancellation);
    if (is_cancelled(cancellation)) {
        return cancelled_error();
    }
    std::stable_sort(report.findings.begin(), report.findings.end(), [](const auto& left, const auto& right) {
        if (left.start_frame != right.start_frame) {
            return left.start_frame < right.start_frame;
        }
        return static_cast<int>(left.kind) < static_cast<int>(right.kind);
    });
    return report;
}

bool audio_gap_inspector_report_matches_source(
    std::string_view bytes, const AudioGapInspectorReport& report) noexcept {
    if (bytes.size() != report.input_bytes) return false;
    std::array<std::uint8_t, 32U> digest{};
    return calculate_source_sha256(bytes, digest) &&
           CRYPTO_memcmp(digest.data(), report.source_sha256.data(), digest.size()) == 0;
}

std::string_view to_string(AudioRegionKind kind) noexcept {
    switch (kind) {
    case AudioRegionKind::silence:
        return "silence";
    case AudioRegionKind::low_volume:
        return "low_volume";
    case AudioRegionKind::abrupt_transition:
        return "abrupt_transition";
    }
    return "unknown";
}

std::string_view to_string(AudioSampleEncoding encoding) noexcept {
    switch (encoding) {
    case AudioSampleEncoding::pcm_unsigned_8:
        return "pcm_unsigned_8";
    case AudioSampleEncoding::pcm_signed:
        return "pcm_signed";
    case AudioSampleEncoding::ieee_float:
        return "ieee_float";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
