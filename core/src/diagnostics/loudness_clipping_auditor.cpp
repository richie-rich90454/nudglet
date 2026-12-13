// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/loudness_clipping_auditor.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::uint32_t kMinimumSampleRateHz = 8'000U;
constexpr std::uint32_t kMaximumSampleRateHz = 192'000U;
constexpr std::uint64_t kCancellationFrameStride = 4'096U;
constexpr std::size_t kMaximumChannels = 6U;
constexpr double kDbFloor = -120.0;
constexpr double kLoudnessOffset = -0.691;
constexpr double kAbsoluteLoudnessGateLufs = -70.0;
constexpr double kIntegratedRelativeGateLufs = -10.0;
constexpr double kLraRelativeGateLu = -20.0;

struct ChannelDefinition {
    std::string_view name;
    double loudness_weight;
    bool is_lfe;
};

struct LayoutDetails {
    std::array<ChannelDefinition, kMaximumChannels> channels{};
    std::size_t channel_count{};
};

[[nodiscard]] LayoutDetails layout_details(LoudnessChannelLayout layout) noexcept {
    constexpr ChannelDefinition left{"L", 1.0, false};
    constexpr ChannelDefinition right{"R", 1.0, false};
    constexpr ChannelDefinition center{"C", 1.0, false};
    constexpr ChannelDefinition lfe{"LFE", 0.0, true};
    constexpr ChannelDefinition left_surround{"Ls", 1.41, false};
    constexpr ChannelDefinition right_surround{"Rs", 1.41, false};

    LayoutDetails details;
    switch (layout) {
    case LoudnessChannelLayout::mono:
        details.channels = {center};
        details.channel_count = 1U;
        break;
    case LoudnessChannelLayout::stereo:
        details.channels = {left, right};
        details.channel_count = 2U;
        break;
    case LoudnessChannelLayout::surround_3_0:
        details.channels = {left, right, center};
        details.channel_count = 3U;
        break;
    case LoudnessChannelLayout::surround_3_1:
        details.channels = {left, right, center, lfe};
        details.channel_count = 4U;
        break;
    case LoudnessChannelLayout::quad:
        details.channels = {left, right, left_surround, right_surround};
        details.channel_count = 4U;
        break;
    case LoudnessChannelLayout::surround_5_0:
        details.channels = {left, right, center, left_surround, right_surround};
        details.channel_count = 5U;
        break;
    case LoudnessChannelLayout::surround_5_1:
        details.channels = {left, right, center, lfe, left_surround, right_surround};
        details.channel_count = 6U;
        break;
    }
    return details;
}

[[nodiscard]] std::size_t sample_width(LoudnessSampleFormat format) noexcept {
    switch (format) {
    case LoudnessSampleFormat::pcm_u8:
        return 1U;
    case LoudnessSampleFormat::pcm_s16_le:
        return 2U;
    case LoudnessSampleFormat::pcm_s24_le:
        return 3U;
    case LoudnessSampleFormat::pcm_s32_le:
    case LoudnessSampleFormat::float32_le:
        return 4U;
    case LoudnessSampleFormat::float64_le:
        return 8U;
    }
    return 0U;
}

[[nodiscard]] std::uint8_t read_u8(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    return std::to_integer<std::uint8_t>(bytes[offset]);
}

[[nodiscard]] std::uint32_t read_u32_le(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(read_u8(bytes, offset)) |
           (static_cast<std::uint32_t>(read_u8(bytes, offset + 1U)) << 8U) |
           (static_cast<std::uint32_t>(read_u8(bytes, offset + 2U)) << 16U) |
           (static_cast<std::uint32_t>(read_u8(bytes, offset + 3U)) << 24U);
}

[[nodiscard]] std::uint64_t read_u64_le(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    std::uint64_t value{};
    for (unsigned int shift = 0U; shift < 64U; shift += 8U) {
        value |= static_cast<std::uint64_t>(read_u8(bytes, offset + shift / 8U)) << shift;
    }
    return value;
}

struct DecodedSample {
    double value{};
    bool full_scale{};
    bool over_full_scale{};
};

[[nodiscard]] bool decode_sample(std::span<const std::byte> bytes, std::size_t offset,
                                 LoudnessSampleFormat format, DecodedSample& decoded) noexcept {
    switch (format) {
    case LoudnessSampleFormat::pcm_u8: {
        const auto raw = read_u8(bytes, offset);
        decoded.value = (static_cast<double>(raw) - 128.0) / 128.0;
        decoded.full_scale = raw == 0U || raw == 255U;
        decoded.over_full_scale = false;
        return true;
    }
    case LoudnessSampleFormat::pcm_s16_le: {
        const std::uint16_t raw = static_cast<std::uint16_t>(read_u8(bytes, offset)) |
                                  static_cast<std::uint16_t>(static_cast<std::uint16_t>(read_u8(bytes, offset + 1U)) << 8U);
        const auto value = std::bit_cast<std::int16_t>(raw);
        decoded.value = static_cast<double>(value) / 32'768.0;
        decoded.full_scale = value == std::numeric_limits<std::int16_t>::min() ||
                             value == std::numeric_limits<std::int16_t>::max();
        decoded.over_full_scale = false;
        return true;
    }
    case LoudnessSampleFormat::pcm_s24_le: {
        std::uint32_t raw = static_cast<std::uint32_t>(read_u8(bytes, offset)) |
                            (static_cast<std::uint32_t>(read_u8(bytes, offset + 1U)) << 8U) |
                            (static_cast<std::uint32_t>(read_u8(bytes, offset + 2U)) << 16U);
        if ((raw & 0x0080'0000U) != 0U) {
            raw |= 0xFF00'0000U;
        }
        const auto value = std::bit_cast<std::int32_t>(raw);
        decoded.value = static_cast<double>(value) / 8'388'608.0;
        decoded.full_scale = value == -8'388'608 || value == 8'388'607;
        decoded.over_full_scale = false;
        return true;
    }
    case LoudnessSampleFormat::pcm_s32_le: {
        const auto value = std::bit_cast<std::int32_t>(read_u32_le(bytes, offset));
        decoded.value = static_cast<double>(value) / 2'147'483'648.0;
        decoded.full_scale = value == std::numeric_limits<std::int32_t>::min() ||
                             value == std::numeric_limits<std::int32_t>::max();
        decoded.over_full_scale = false;
        return true;
    }
    case LoudnessSampleFormat::float32_le: {
        const float value = std::bit_cast<float>(read_u32_le(bytes, offset));
        if (!std::isfinite(value) || std::abs(value) > 16.0F) {
            return false;
        }
        decoded.value = static_cast<double>(value);
        decoded.full_scale = std::abs(value) == 1.0F;
        decoded.over_full_scale = std::abs(value) > 1.0F;
        return true;
    }
    case LoudnessSampleFormat::float64_le: {
        const double value = std::bit_cast<double>(read_u64_le(bytes, offset));
        if (!std::isfinite(value) || std::abs(value) > 16.0) {
            return false;
        }
        decoded.value = value;
        decoded.full_scale = std::abs(value) == 1.0;
        decoded.over_full_scale = std::abs(value) > 1.0;
        return true;
    }
    }
    return false;
}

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
        } else if (scale != 0.0) {
            const double ratio = magnitude / scale;
            sum += ratio * ratio;
        }
        ++count;
    }

    [[nodiscard]] double rms() const noexcept {
        if (count == 0U || scale == 0.0) {
            return 0.0;
        }
        return scale * std::sqrt(sum / static_cast<double>(count));
    }
};

struct Biquad {
    double b0{};
    double b1{};
    double b2{};
    double a1{};
    double a2{};
    double z1{};
    double z2{};

    [[nodiscard]] double process(double input) noexcept {
        const double output = b0 * input + z1;
        z1 = b1 * input - a1 * output + z2;
        z2 = b2 * input - a2 * output;
        return output;
    }
};

struct KWeightingFilter {
    Biquad shelf;
    Biquad high_pass;

    [[nodiscard]] double process(double input) noexcept { return high_pass.process(shelf.process(input)); }
};

[[nodiscard]] KWeightingFilter make_k_weighting_filter(std::uint32_t sample_rate_hz) noexcept {
    // Bilinear transforms of the BS.1770 K-weighting analog prototypes. These constants preserve
    // the prescribed response while allowing common sample rates beyond the tabulated 48 kHz.
    constexpr double shelf_frequency_hz = 1'681.974450955533;
    constexpr double shelf_gain_db = 3.999843853973347;
    constexpr double shelf_q = 0.7071752369554196;
    constexpr double shelf_vb_exponent = 0.4996667741545416;
    constexpr double high_pass_frequency_hz = 38.13547087602444;
    constexpr double high_pass_q = 0.5003270373238773;

    const double rate = static_cast<double>(sample_rate_hz);
    const double shelf_k = std::tan(3.14159265358979323846 * shelf_frequency_hz / rate);
    const double shelf_k2 = shelf_k * shelf_k;
    const double vh = std::pow(10.0, shelf_gain_db / 20.0);
    const double vb = std::pow(vh, shelf_vb_exponent);
    const double shelf_a0 = 1.0 + shelf_k / shelf_q + shelf_k2;
    Biquad shelf;
    shelf.b0 = (vh + vb * shelf_k / shelf_q + shelf_k2) / shelf_a0;
    shelf.b1 = 2.0 * (shelf_k2 - vh) / shelf_a0;
    shelf.b2 = (vh - vb * shelf_k / shelf_q + shelf_k2) / shelf_a0;
    shelf.a1 = 2.0 * (shelf_k2 - 1.0) / shelf_a0;
    shelf.a2 = (1.0 - shelf_k / shelf_q + shelf_k2) / shelf_a0;

    const double high_pass_k = std::tan(3.14159265358979323846 * high_pass_frequency_hz / rate);
    const double high_pass_k2 = high_pass_k * high_pass_k;
    const double high_pass_a0 = 1.0 + high_pass_k / high_pass_q + high_pass_k2;
    Biquad high_pass;
    high_pass.b0 = 1.0 / high_pass_a0;
    high_pass.b1 = -2.0 / high_pass_a0;
    high_pass.b2 = 1.0 / high_pass_a0;
    high_pass.a1 = 2.0 * (high_pass_k2 - 1.0) / high_pass_a0;
    high_pass.a2 = (1.0 - high_pass_k / high_pass_q + high_pass_k2) / high_pass_a0;
    return {shelf, high_pass};
}

constexpr std::array<std::array<double, 12U>, 4U> kTruePeakCoefficients{{
    {{0.001708984375, 0.010986328125, -0.0196533203125, 0.033203125, -0.0594482421875,
      0.1373291015625, 0.97216796875, -0.102294921875, 0.047607421875, -0.026611328125,
      0.014892578125, -0.00830078125}},
    {{-0.0291748046875, 0.029296875, -0.0517578125, 0.089111328125, -0.16650390625,
      0.465087890625, 0.77978515625, -0.2003173828125, 0.1015625, -0.0582275390625,
      0.0330810546875, -0.0189208984375}},
    {{-0.0189208984375, 0.0330810546875, -0.0582275390625, 0.1015625, -0.2003173828125,
      0.77978515625, 0.465087890625, -0.16650390625, 0.089111328125, -0.0517578125,
      0.029296875, -0.0291748046875}},
    {{-0.00830078125, 0.014892578125, -0.026611328125, 0.047607421875, -0.102294921875,
      0.97216796875, 0.1373291015625, -0.0594482421875, 0.033203125, -0.0196533203125,
      0.010986328125, 0.001708984375}},
}};

[[nodiscard]] double decibels_from_amplitude(double amplitude) noexcept {
    if (!(amplitude > 0.0)) {
        return kDbFloor;
    }
    return std::max(kDbFloor, 20.0 * std::log10(amplitude));
}

[[nodiscard]] double loudness_from_power(double power) noexcept {
    if (!(power > 0.0)) {
        return -std::numeric_limits<double>::infinity();
    }
    return kLoudnessOffset + 10.0 * std::log10(power);
}

[[nodiscard]] double sum_power(const std::vector<double>& powers) noexcept {
    double sum{};
    for (const double power : powers) {
        sum += power;
    }
    return sum;
}

[[nodiscard]] double percentile_nearest_rank(std::vector<double>& values, double percentile) {
    std::sort(values.begin(), values.end());
    const auto index = static_cast<std::size_t>(std::llround(
        static_cast<double>(values.size() - 1U) * percentile / 100.0));
    return values[index];
}

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

} // namespace

OperationResult<LoudnessClippingAuditorReport>
audit_loudness_and_clipping(const LoudnessPcmView& input,
                            const LoudnessClippingAuditorOptions& options,
                            std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Loudness analysis was cancelled."};
    }
    const auto layout = layout_details(input.channel_layout);
    if (layout.channel_count == 0U) {
        return invalid_input("The selected PCM channel layout is unsupported.");
    }
    const auto width = sample_width(input.sample_format);
    if (width == 0U) {
        return OperationError{OperationErrorCode::unsupported, "The selected PCM sample format is unsupported."};
    }
    if (input.sample_rate_hz < kMinimumSampleRateHz || input.sample_rate_hz > kMaximumSampleRateHz) {
        return invalid_input("The PCM sample rate is outside the supported range.");
    }
    if (input.frame_count == 0U || input.frame_count > kLoudnessClippingAuditorMaximumFrames) {
        return invalid_input("The PCM frame count is empty or exceeds the supported limit.");
    }
    const auto channels = static_cast<std::uint64_t>(layout.channel_count);
    const auto sample_width_u64 = static_cast<std::uint64_t>(width);
    if (input.frame_count > std::numeric_limits<std::uint64_t>::max() / channels / sample_width_u64) {
        return invalid_input("The PCM frame dimensions overflow the supported size.");
    }
    const auto expected_bytes = input.frame_count * channels * sample_width_u64;
    if (expected_bytes != input.samples.size()) {
        return invalid_input("The PCM byte count does not match the declared format and frame count.");
    }
    const auto byte_limit = options.maximum_decoded_input_bytes == 0U
        ? std::min(options.maximum_input_bytes, kLoudnessClippingAuditorMaximumInputBytes)
        : std::min(options.maximum_decoded_input_bytes, kLoudnessClippingAuditorMaximumDecodedInputBytes);
    if (byte_limit == 0U || input.samples.size() > byte_limit) {
        return invalid_input("The PCM data exceeds the configured analysis limit.");
    }

    const auto sample_rate = static_cast<std::uint64_t>(input.sample_rate_hz);
    const auto window_frames = std::max<std::uint64_t>(1U, (sample_rate * 400U + 500U) / 1'000U);
    const auto hop_frames = std::max<std::uint64_t>(1U, (sample_rate * 100U + 500U) / 1'000U);
    const auto short_window_frames = std::max<std::uint64_t>(1U, (sample_rate * 3'000U + 500U) / 1'000U);

    LoudnessClippingAuditorReport report;
    report.sample_format = input.sample_format;
    report.channel_layout = input.channel_layout;
    report.sample_rate_hz = input.sample_rate_hz;
    report.true_peak_oversampled_rate_hz = input.sample_rate_hz * 4U;
    report.frame_count = input.frame_count;
    report.duration_ms = input.frame_count * 1'000U / sample_rate;
    report.sample_bytes = input.samples.size();
    report.true_peak_192khz_grid_met = report.true_peak_oversampled_rate_hz >= 192'000U;
    report.channels.reserve(layout.channel_count);

    std::array<KWeightingFilter, kMaximumChannels> weighting_filters{};
    std::array<ScaledSquares, kMaximumChannels> channel_squares{};
    std::array<double, kMaximumChannels> channel_sample_peaks{};
    std::array<double, kMaximumChannels> channel_true_peaks{};
    std::array<std::uint64_t, kMaximumChannels> full_scale_counts{};
    std::array<std::uint64_t, kMaximumChannels> over_scale_counts{};
    std::array<std::uint64_t, kMaximumChannels> plateau_counts{};
    std::array<std::uint64_t, kMaximumChannels> full_scale_runs{};
    std::array<double, kMaximumChannels> previous_samples{};
    std::array<std::array<double, 12U>, kMaximumChannels> true_peak_history{};
    for (std::size_t channel = 0U; channel < layout.channel_count; ++channel) {
        weighting_filters[channel] = make_k_weighting_filter(input.sample_rate_hz);
        report.channels.push_back({layout.channels[channel].name});
    }

    std::vector<double> integrated_ring(static_cast<std::size_t>(window_frames));
    std::vector<double> short_ring(static_cast<std::size_t>(short_window_frames));
    std::vector<double> integrated_block_powers;
    std::vector<double> short_loudness_levels;
    integrated_block_powers.reserve(static_cast<std::size_t>(input.frame_count / hop_frames + 1U));
    short_loudness_levels.reserve(static_cast<std::size_t>(input.frame_count / hop_frames + 1U));

    double integrated_power_sum{};
    double short_power_sum{};
    std::uint64_t integrated_covered_frames{};
    std::uint64_t short_covered_frames{};
    double maximum_sample_peak{};
    double maximum_true_peak{};
    const auto sample_bytes_per_frame = layout.channel_count * width;

    for (std::uint64_t frame = 0U; frame < input.frame_count; ++frame) {
        if (frame % kCancellationFrameStride == 0U && cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Loudness analysis was cancelled."};
        }

        double frame_weighted_energy{};
        for (std::size_t channel = 0U; channel < layout.channel_count; ++channel) {
            const auto sample_index = static_cast<std::size_t>(frame) * sample_bytes_per_frame + channel * width;
            DecodedSample decoded;
            if (!decode_sample(input.samples, sample_index, input.sample_format, decoded)) {
                return invalid_input("The PCM data contains a non-finite or out-of-range sample.");
            }

            const double magnitude = std::abs(decoded.value);
            channel_squares[channel].add(decoded.value);
            channel_sample_peaks[channel] = std::max(channel_sample_peaks[channel], magnitude);
            maximum_sample_peak = std::max(maximum_sample_peak, magnitude);
            if (decoded.full_scale) {
                ++full_scale_counts[channel];
                if (full_scale_runs[channel] == 0U || previous_samples[channel] != decoded.value) {
                    full_scale_runs[channel] = 1U;
                } else {
                    ++full_scale_runs[channel];
                }
                if (full_scale_runs[channel] == 3U) {
                    ++plateau_counts[channel];
                }
            } else {
                full_scale_runs[channel] = 0U;
            }
            if (decoded.over_full_scale) {
                ++over_scale_counts[channel];
            }
            previous_samples[channel] = decoded.value;

            auto& history = true_peak_history[channel];
            history[static_cast<std::size_t>(frame % history.size())] = decoded.value;
            // Coefficients are the four phase rows of the normative 48-tap BS.1770 FIR, arranged
            // as 12 samples per phase. The ordinary sample peak remains a separate exact metric.
            for (std::size_t phase = 0U; phase < kTruePeakCoefficients.size(); ++phase) {
                double interpolated{};
                for (std::size_t tap = 0U; tap < kTruePeakCoefficients[phase].size(); ++tap) {
                    const auto history_index = static_cast<std::size_t>(
                        (frame + history.size() - tap) % history.size());
                    interpolated += kTruePeakCoefficients[phase][tap] * history[history_index];
                }
                channel_true_peaks[channel] = std::max(channel_true_peaks[channel], std::abs(interpolated));
            }

            if (!layout.channels[channel].is_lfe) {
                const double weighted = weighting_filters[channel].process(decoded.value);
                frame_weighted_energy += layout.channels[channel].loudness_weight * weighted * weighted;
            }
        }

        const auto integrated_slot = static_cast<std::size_t>(frame % window_frames);
        if (frame >= window_frames) {
            integrated_power_sum -= integrated_ring[integrated_slot];
        }
        integrated_ring[integrated_slot] = frame_weighted_energy;
        integrated_power_sum += frame_weighted_energy;
        if (frame + 1U >= window_frames && (frame + 1U - window_frames) % hop_frames == 0U) {
            integrated_block_powers.push_back(integrated_power_sum / static_cast<double>(window_frames));
            integrated_covered_frames = frame + 1U;
        }

        const auto short_slot = static_cast<std::size_t>(frame % short_window_frames);
        if (frame >= short_window_frames) {
            short_power_sum -= short_ring[short_slot];
        }
        short_ring[short_slot] = frame_weighted_energy;
        short_power_sum += frame_weighted_energy;
        if (frame + 1U >= short_window_frames && (frame + 1U - short_window_frames) % hop_frames == 0U) {
            short_loudness_levels.push_back(
                loudness_from_power(short_power_sum / static_cast<double>(short_window_frames)));
            short_covered_frames = frame + 1U;
        }
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Loudness analysis was cancelled."};
    }

    std::vector<double> absolute_gated_integrated_powers;
    absolute_gated_integrated_powers.reserve(integrated_block_powers.size());
    for (const double power : integrated_block_powers) {
        if (loudness_from_power(power) >= kAbsoluteLoudnessGateLufs) {
            absolute_gated_integrated_powers.push_back(power);
        }
    }
    if (!absolute_gated_integrated_powers.empty()) {
        const double absolute_gated_mean = sum_power(absolute_gated_integrated_powers) /
                                           static_cast<double>(absolute_gated_integrated_powers.size());
        const double relative_gate = loudness_from_power(absolute_gated_mean) + kIntegratedRelativeGateLufs;
        std::vector<double> relative_gated_integrated_powers;
        relative_gated_integrated_powers.reserve(absolute_gated_integrated_powers.size());
        for (const double power : absolute_gated_integrated_powers) {
            if (loudness_from_power(power) >= relative_gate) {
                relative_gated_integrated_powers.push_back(power);
            }
        }
        if (!relative_gated_integrated_powers.empty()) {
            report.integrated_loudness_lufs = loudness_from_power(
                sum_power(relative_gated_integrated_powers) /
                static_cast<double>(relative_gated_integrated_powers.size()));
        }
    }

    std::vector<double> absolute_gated_short_levels;
    absolute_gated_short_levels.reserve(short_loudness_levels.size());
    for (const double level : short_loudness_levels) {
        if (level >= kAbsoluteLoudnessGateLufs) {
            absolute_gated_short_levels.push_back(level);
        }
    }
    if (!absolute_gated_short_levels.empty()) {
        double relative_mean_power{};
        for (const double level : absolute_gated_short_levels) {
            relative_mean_power += std::pow(10.0, (level - kLoudnessOffset) / 10.0);
        }
        relative_mean_power /= static_cast<double>(absolute_gated_short_levels.size());
        const double relative_gate = loudness_from_power(relative_mean_power) + kLraRelativeGateLu;
        std::vector<double> relative_gated_short_levels;
        relative_gated_short_levels.reserve(absolute_gated_short_levels.size());
        for (const double level : absolute_gated_short_levels) {
            if (level >= relative_gate) {
                relative_gated_short_levels.push_back(level);
            }
        }
        if (!relative_gated_short_levels.empty()) {
            const double low = percentile_nearest_rank(relative_gated_short_levels, 10.0);
            const double high = percentile_nearest_rank(relative_gated_short_levels, 95.0);
            report.loudness_range_lu = std::max(0.0, high - low);
        }
    }

    double minimum_channel_rms_db = std::numeric_limits<double>::infinity();
    double maximum_channel_rms_db = -std::numeric_limits<double>::infinity();
    std::size_t non_lfe_channels{};
    for (std::size_t channel = 0U; channel < layout.channel_count; ++channel) {
        auto& measurement = report.channels[channel];
        measurement.rms_dbfs = decibels_from_amplitude(channel_squares[channel].rms());
        measurement.sample_peak_dbfs = decibels_from_amplitude(channel_sample_peaks[channel]);
        channel_true_peaks[channel] = std::max(channel_true_peaks[channel], channel_sample_peaks[channel]);
        measurement.true_peak_dbtp = decibels_from_amplitude(channel_true_peaks[channel]);
        measurement.full_scale_sample_count = full_scale_counts[channel];
        measurement.over_full_scale_sample_count = over_scale_counts[channel];
        measurement.full_scale_plateau_count = plateau_counts[channel];

        report.full_scale_sample_count += full_scale_counts[channel];
        report.over_full_scale_sample_count += over_scale_counts[channel];
        report.full_scale_plateau_count += plateau_counts[channel];
        if (over_scale_counts[channel] > 0U || plateau_counts[channel] > 0U) {
            report.clipping_likely = true;
        }
        if (!layout.channels[channel].is_lfe) {
            minimum_channel_rms_db = std::min(minimum_channel_rms_db, measurement.rms_dbfs);
            maximum_channel_rms_db = std::max(maximum_channel_rms_db, measurement.rms_dbfs);
            ++non_lfe_channels;
        }
        report.sample_peak_dbfs = std::max(report.sample_peak_dbfs, measurement.sample_peak_dbfs);
        report.true_peak_dbtp = std::max(report.true_peak_dbtp, measurement.true_peak_dbtp);
    }
    if (non_lfe_channels > 1U && std::isfinite(minimum_channel_rms_db) &&
        maximum_channel_rms_db > kDbFloor) {
        report.channel_rms_spread_db = maximum_channel_rms_db - minimum_channel_rms_db;
    }

    report.integrated_loudness_block_count = integrated_block_powers.size();
    report.integrated_loudness_covered_frames = integrated_covered_frames;
    report.integrated_loudness_trailing_uncovered_frames = input.frame_count - integrated_covered_frames;
    report.integrated_loudness_coverage_complete = !integrated_block_powers.empty() &&
                                                   integrated_covered_frames == input.frame_count;
    report.loudness_range_block_count = short_loudness_levels.size();
    report.loudness_range_covered_frames = short_covered_frames;
    report.loudness_range_trailing_uncovered_frames = input.frame_count - short_covered_frames;
    report.loudness_range_coverage_complete = !short_loudness_levels.empty() &&
                                               short_covered_frames == input.frame_count;
    return report;
}

std::string_view to_string(LoudnessSampleFormat format) noexcept {
    switch (format) {
    case LoudnessSampleFormat::pcm_u8:
        return "pcm_u8";
    case LoudnessSampleFormat::pcm_s16_le:
        return "pcm_s16_le";
    case LoudnessSampleFormat::pcm_s24_le:
        return "pcm_s24_le";
    case LoudnessSampleFormat::pcm_s32_le:
        return "pcm_s32_le";
    case LoudnessSampleFormat::float32_le:
        return "float32_le";
    case LoudnessSampleFormat::float64_le:
        return "float64_le";
    }
    return "unknown";
}

std::string_view to_string(LoudnessChannelLayout layout) noexcept {
    switch (layout) {
    case LoudnessChannelLayout::mono:
        return "mono";
    case LoudnessChannelLayout::stereo:
        return "stereo";
    case LoudnessChannelLayout::surround_3_0:
        return "surround_3_0";
    case LoudnessChannelLayout::surround_3_1:
        return "surround_3_1";
    case LoudnessChannelLayout::quad:
        return "quad";
    case LoudnessChannelLayout::surround_5_0:
        return "surround_5_0";
    case LoudnessChannelLayout::surround_5_1:
        return "surround_5_1";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
