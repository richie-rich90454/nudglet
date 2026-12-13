// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/audio_speaker_diarizer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <numeric>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kFrameSamples = 400U;
// Zero padding to 1024 keeps the autocorrelation useful through the 60 Hz pitch lag
// while the analyzed Hamming frame itself remains 25 ms (400 samples).
constexpr std::size_t kFftSamples = 1'024U;
constexpr std::size_t kMelBands = 26U;
constexpr std::size_t kCepstralCoefficients = 12U;
constexpr std::size_t kFeatureCount = (kCepstralCoefficients * 2U) + 2U;
constexpr std::size_t kFramesPerSegment = 4U;
constexpr std::size_t kMinimumVoicedFrames = 2U;
constexpr std::uint64_t kMinimumSegmentDurationMs = 600U;
constexpr std::uint64_t kMaximumTimestampMs =
    (static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()) / kAudioSpeakerDiarizerSampleRate) * 1'000U;
constexpr double kMinimumEnergy = 1.0e-7;
constexpr double kMinimumPitchCorrelation = 0.34;
constexpr double kMinimumAssignedSimilarity = 0.72;
constexpr double kMaximumNewSpeakerSimilarity = 0.54;

using Spectrum = std::array<std::complex<double>, kFftSamples>;
using FeatureVector = std::array<double, kFeatureCount>;

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] bool finite_sample(float sample) noexcept {
    return std::isfinite(static_cast<double>(sample));
}

void fft(Spectrum& values, bool inverse) noexcept {
    for (std::size_t index = 1U, reversed = 0U; index < values.size(); ++index) {
        std::size_t bit = values.size() >> 1U;
        for (; (reversed & bit) != 0U; bit >>= 1U) reversed ^= bit;
        reversed ^= bit;
        if (index < reversed) std::swap(values[index], values[reversed]);
    }
    for (std::size_t width = 2U; width <= values.size(); width <<= 1U) {
        const double angle = (inverse ? 2.0 : -2.0) * std::numbers::pi / static_cast<double>(width);
        const std::complex<double> root{std::cos(angle), std::sin(angle)};
        for (std::size_t offset = 0U; offset < values.size(); offset += width) {
            std::complex<double> factor{1.0, 0.0};
            const std::size_t half = width >> 1U;
            for (std::size_t index = 0U; index < half; ++index) {
                const auto even = values[offset + index];
                const auto odd = values[offset + index + half] * factor;
                values[offset + index] = even + odd;
                values[offset + index + half] = even - odd;
                factor *= root;
            }
        }
    }
    if (inverse) {
        const double scale = 1.0 / static_cast<double>(values.size());
        for (auto& value : values) value *= scale;
    }
}

[[nodiscard]] double hz_to_mel(double hz) noexcept {
    return 2'595.0 * std::log10(1.0 + hz / 700.0);
}

[[nodiscard]] std::array<std::array<double, kFftSamples / 2U + 1U>, kMelBands> make_mel_filters() noexcept {
    std::array<std::array<double, kFftSamples / 2U + 1U>, kMelBands> filters{};
    const double low_mel = hz_to_mel(60.0);
    const double high_mel = hz_to_mel(7'600.0);
    std::array<std::size_t, kMelBands + 2U> edges{};
    for (std::size_t edge = 0U; edge < edges.size(); ++edge) {
        const double fraction = static_cast<double>(edge) / static_cast<double>(edges.size() - 1U);
        const double mel = low_mel + fraction * (high_mel - low_mel);
        const double hz = 700.0 * (std::pow(10.0, mel / 2'595.0) - 1.0);
        const double bin = hz * static_cast<double>(kFftSamples) /
                           static_cast<double>(kAudioSpeakerDiarizerSampleRate);
        edges[edge] = std::min(static_cast<std::size_t>(std::floor(bin)), kFftSamples / 2U);
    }
    for (std::size_t band = 0U; band < kMelBands; ++band) {
        const auto left = edges[band];
        const auto center = std::max(edges[band + 1U], left + 1U);
        const auto right = std::max(edges[band + 2U], center + 1U);
        for (std::size_t bin = left; bin <= center && bin < filters[band].size(); ++bin) {
            filters[band][bin] = static_cast<double>(bin - left) / static_cast<double>(center - left);
        }
        for (std::size_t bin = center; bin <= right && bin < filters[band].size(); ++bin) {
            filters[band][bin] = static_cast<double>(right - bin) / static_cast<double>(right - center);
        }
    }
    return filters;
}

[[nodiscard]] std::optional<double> estimate_pitch(const Spectrum& power_spectrum) noexcept {
    Spectrum autocorrelation = power_spectrum;
    fft(autocorrelation, true);
    const double zero_lag = autocorrelation[0U].real();
    if (!std::isfinite(zero_lag) || zero_lag <= 1.0e-10) return std::nullopt;
    constexpr std::size_t minimum_lag = kAudioSpeakerDiarizerSampleRate / 400U;
    constexpr std::size_t maximum_lag = kAudioSpeakerDiarizerSampleRate / 60U;
    std::size_t best_lag = minimum_lag;
    double best_correlation = 0.0;
    for (std::size_t lag = minimum_lag; lag <= maximum_lag; ++lag) {
        const double correlation = autocorrelation[lag].real() / zero_lag;
        if (correlation > best_correlation) {
            best_correlation = correlation;
            best_lag = lag;
        }
    }
    if (best_correlation < kMinimumPitchCorrelation) return std::nullopt;
    return static_cast<double>(kAudioSpeakerDiarizerSampleRate) / static_cast<double>(best_lag);
}

struct FrameFeatures {
    std::array<double, kCepstralCoefficients> cepstrum{};
    std::optional<double> pitch_hz;
};

[[nodiscard]] std::optional<FrameFeatures>
extract_frame_features(std::span<const float> samples, std::size_t frame_start,
                       const std::array<std::array<double, kFftSamples / 2U + 1U>, kMelBands>& mel_filters) {
    Spectrum spectrum{};
    double frame_energy = 0.0;
    for (std::size_t sample_index = 0U; sample_index < kFrameSamples; ++sample_index) {
        const double sample = static_cast<double>(samples[frame_start + sample_index]);
        const double window = 0.54 - 0.46 * std::cos(2.0 * std::numbers::pi *
            static_cast<double>(sample_index) / static_cast<double>(kFrameSamples - 1U));
        spectrum[sample_index] = {sample * window, 0.0};
        frame_energy += sample * sample;
    }
    frame_energy /= static_cast<double>(kFrameSamples);
    if (!std::isfinite(frame_energy) || frame_energy < kMinimumEnergy) return std::nullopt;
    fft(spectrum, false);

    Spectrum power_spectrum{};
    for (std::size_t bin = 0U; bin < spectrum.size(); ++bin) {
        const double power = std::norm(spectrum[bin]);
        if (!std::isfinite(power)) return std::nullopt;
        power_spectrum[bin] = {power, 0.0};
    }

    std::array<double, kMelBands> log_energies{};
    for (std::size_t band = 0U; band < kMelBands; ++band) {
        double energy = 0.0;
        for (std::size_t bin = 0U; bin < mel_filters[band].size(); ++bin) {
            energy += power_spectrum[bin].real() * mel_filters[band][bin];
        }
        log_energies[band] = std::log(std::max(energy, 1.0e-12));
    }

    FrameFeatures result;
    for (std::size_t coefficient = 1U; coefficient <= kCepstralCoefficients; ++coefficient) {
        double value = 0.0;
        for (std::size_t band = 0U; band < kMelBands; ++band) {
            value += log_energies[band] * std::cos(std::numbers::pi *
                static_cast<double>(coefficient) * (static_cast<double>(band) + 0.5) /
                static_cast<double>(kMelBands));
        }
        result.cepstrum[coefficient - 1U] = value;
    }
    result.pitch_hz = estimate_pitch(power_spectrum);
    return result;
}

struct SegmentFeatures {
    FeatureVector values{};
    bool available{};
};

[[nodiscard]] SegmentFeatures extract_segment_features(
    std::span<const float> samples, const AudioTranscriptionSegment& segment,
    const std::array<std::array<double, kFftSamples / 2U + 1U>, kMelBands>& mel_filters,
    std::stop_token cancellation) {
    SegmentFeatures result;
    if (segment.start_ms >= segment.end_ms || segment.end_ms > kMaximumTimestampMs ||
        segment.end_ms - segment.start_ms < kMinimumSegmentDurationMs) return result;
    const auto maximum_ms = (static_cast<std::uint64_t>(samples.size()) * 1'000U) /
                            kAudioSpeakerDiarizerSampleRate;
    if (segment.end_ms > maximum_ms) return result;
    const std::size_t begin = static_cast<std::size_t>(segment.start_ms * kAudioSpeakerDiarizerSampleRate / 1'000U);
    const std::size_t end = static_cast<std::size_t>(segment.end_ms * kAudioSpeakerDiarizerSampleRate / 1'000U);
    if (end <= begin || end - begin < kFrameSamples) return result;

    const std::size_t possible_frames = 1U + (end - begin - kFrameSamples) / 320U;
    const std::size_t frame_count = std::min(possible_frames, kFramesPerSegment);
    std::array<double, kCepstralCoefficients> means{};
    std::array<double, kCepstralCoefficients> squares{};
    std::array<double, kFramesPerSegment> log_pitches{};
    std::size_t valid_frames = 0U;
    std::size_t voiced_frames = 0U;
    for (std::size_t frame = 0U; frame < frame_count; ++frame) {
        if (cancellation.stop_requested()) return result;
        const std::size_t frame_index = frame_count == 1U ? 0U :
            (frame * (possible_frames - 1U)) / (frame_count - 1U);
        const std::size_t frame_start = begin + frame_index * 320U;
        const auto features = extract_frame_features(samples, frame_start, mel_filters);
        if (!features.has_value()) continue;
        ++valid_frames;
        for (std::size_t coefficient = 0U; coefficient < kCepstralCoefficients; ++coefficient) {
            const double value = features->cepstrum[coefficient];
            means[coefficient] += value;
            squares[coefficient] += value * value;
        }
        if (features->pitch_hz.has_value()) {
            log_pitches[voiced_frames++] = std::log(*features->pitch_hz);
        }
    }
    if (valid_frames < kMinimumVoicedFrames || voiced_frames < kMinimumVoicedFrames) return result;

    const double valid_count = static_cast<double>(valid_frames);
    for (std::size_t coefficient = 0U; coefficient < kCepstralCoefficients; ++coefficient) {
        const double mean = means[coefficient] / valid_count;
        const double variance = std::max(0.0, squares[coefficient] / valid_count - mean * mean);
        result.values[coefficient] = mean;
        result.values[kCepstralCoefficients + coefficient] = std::sqrt(variance);
    }
    const auto pitch_end = log_pitches.begin() + static_cast<std::ptrdiff_t>(voiced_frames);
    std::sort(log_pitches.begin(), pitch_end);
    result.values[kCepstralCoefficients * 2U] = voiced_frames % 2U == 0U
        ? (log_pitches[voiced_frames / 2U - 1U] + log_pitches[voiced_frames / 2U]) * 0.5
        : log_pitches[voiced_frames / 2U];
    result.values[kCepstralCoefficients * 2U + 1U] =
        static_cast<double>(voiced_frames) / static_cast<double>(valid_frames);
    result.available = std::all_of(result.values.begin(), result.values.end(), [](double value) {
        return std::isfinite(value);
    });
    return result;
}

[[nodiscard]] double cosine_similarity(const FeatureVector& left, const FeatureVector& right) noexcept {
    double dot = 0.0;
    double left_norm = 0.0;
    double right_norm = 0.0;
    for (std::size_t index = 0U; index < kFeatureCount; ++index) {
        dot += left[index] * right[index];
        left_norm += left[index] * left[index];
        right_norm += right[index] * right[index];
    }
    if (left_norm <= 1.0e-12 || right_norm <= 1.0e-12) return 0.0;
    return dot / std::sqrt(left_norm * right_norm);
}

[[nodiscard]] bool normalize(FeatureVector& value) noexcept {
    double square_sum = 0.0;
    for (const double component : value) square_sum += component * component;
    if (!std::isfinite(square_sum) || square_sum <= 1.0e-12) return false;
    const double inverse_norm = 1.0 / std::sqrt(square_sum);
    for (auto& component : value) component *= inverse_norm;
    return true;
}

struct SpeakerCluster {
    FeatureVector centroid{};
    std::size_t count{};
};

[[nodiscard]] OperationResult<AudioSpeakerDiarizationResult>
diarize_audio_segments_impl(std::span<const float> mono_samples, std::uint32_t sample_rate,
                            const std::vector<AudioTranscriptionSegment>& segments,
                            std::size_t maximum_speakers, std::stop_token cancellation) {
    if (sample_rate != kAudioSpeakerDiarizerSampleRate || mono_samples.empty() ||
        mono_samples.size() > (kAudioTranscriberHardMaximumInputBytes / sizeof(float)) ||
        segments.size() > kAudioSpeakerDiarizerHardMaximumSegments || maximum_speakers == 0U ||
        maximum_speakers > kAudioSpeakerDiarizerHardMaximumSpeakers) {
        return failure(OperationErrorCode::invalid_input,
                       "Audio and speaker grouping limits must match the supported local PCM bounds.");
    }
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled, "Speaker grouping was cancelled before analysis.");
    }
    const auto decoded_duration_ms = (static_cast<std::uint64_t>(mono_samples.size()) * 1'000U) /
                                     kAudioSpeakerDiarizerSampleRate;
    if (!std::all_of(segments.begin(), segments.end(), [decoded_duration_ms](const auto& segment) {
            return segment.start_ms < segment.end_ms && segment.end_ms <= decoded_duration_ms;
        })) {
        return failure(OperationErrorCode::invalid_input,
                       "Transcript segment timestamps must fit inside the decoded audio.");
    }
    if (!std::all_of(mono_samples.begin(), mono_samples.end(), finite_sample)) {
        return failure(OperationErrorCode::invalid_input, "Decoded audio contains non-finite samples.");
    }

    AudioSpeakerDiarizationResult result;
    result.speaker_ids.resize(segments.size());
    if (segments.empty()) return result;

    static const auto mel_filters = make_mel_filters();
    std::vector<SegmentFeatures> features;
    features.reserve(segments.size());
    std::size_t available_count = 0U;
    for (const auto& segment : segments) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Speaker grouping was cancelled during acoustic analysis.");
        }
        auto extracted = extract_segment_features(mono_samples, segment, mel_filters, cancellation);
        available_count += extracted.available ? 1U : 0U;
        features.push_back(std::move(extracted));
    }
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled, "Speaker grouping was cancelled during acoustic analysis.");
    }
    if (available_count == 0U) return result;

    FeatureVector means{};
    FeatureVector squares{};
    for (const auto& feature : features) {
        if (!feature.available) continue;
        for (std::size_t index = 0U; index < kFeatureCount; ++index) {
            means[index] += feature.values[index];
            squares[index] += feature.values[index] * feature.values[index];
        }
    }
    const double count = static_cast<double>(available_count);
    FeatureVector scales{};
    for (std::size_t index = 0U; index < kFeatureCount; ++index) {
        means[index] /= count;
        const double variance = std::max(0.0, squares[index] / count - means[index] * means[index]);
        scales[index] = std::max(std::sqrt(variance), index >= kCepstralCoefficients * 2U ? 0.12 : 0.35);
    }

    std::vector<SpeakerCluster> clusters;
    clusters.reserve(std::min(maximum_speakers, available_count));
    std::vector<std::optional<std::size_t>> assignments(segments.size());
    for (std::size_t index = 0U; index < features.size(); ++index) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Speaker grouping was cancelled during clustering.");
        }
        if (!features[index].available) continue;
        FeatureVector standardized{};
        for (std::size_t dimension = 0U; dimension < kFeatureCount; ++dimension) {
            standardized[dimension] = (features[index].values[dimension] - means[dimension]) / scales[dimension];
        }
        if (!normalize(standardized)) continue;
        if (clusters.empty()) {
            clusters.push_back({standardized, 1U});
            assignments[index] = 0U;
            continue;
        }

        std::size_t best_cluster = 0U;
        double best_similarity = -1.0;
        for (std::size_t cluster = 0U; cluster < clusters.size(); ++cluster) {
            const double similarity = cosine_similarity(standardized, clusters[cluster].centroid);
            if (similarity > best_similarity) {
                best_similarity = similarity;
                best_cluster = cluster;
            }
        }
        if (best_similarity >= kMinimumAssignedSimilarity) {
            auto& target = clusters[best_cluster];
            const double prior_weight = static_cast<double>(target.count);
            const double next_weight = prior_weight + 1.0;
            for (std::size_t dimension = 0U; dimension < kFeatureCount; ++dimension) {
                target.centroid[dimension] =
                    (target.centroid[dimension] * prior_weight + standardized[dimension]) / next_weight;
            }
            ++target.count;
            (void)normalize(target.centroid);
            assignments[index] = best_cluster;
        } else if (best_similarity <= kMaximumNewSpeakerSimilarity && clusters.size() < maximum_speakers) {
            assignments[index] = clusters.size();
            clusters.push_back({standardized, 1U});
        }
    }

    result.speaker_count = clusters.size();
    for (std::size_t index = 0U; index < assignments.size(); ++index) {
        if (!assignments[index].has_value()) continue;
        result.speaker_ids[index] = "speaker-" + std::to_string(*assignments[index] + 1U);
        ++result.assigned_segment_count;
    }
    return result;
}

} // namespace

OperationResult<AudioSpeakerDiarizationResult>
diarize_audio_segments(std::span<const float> mono_samples, std::uint32_t sample_rate,
                       const std::vector<AudioTranscriptionSegment>& segments,
                       std::size_t maximum_speakers, std::stop_token cancellation) {
    try {
        return diarize_audio_segments_impl(mono_samples, sample_rate, segments, maximum_speakers, cancellation);
    } catch (...) {
        return failure(OperationErrorCode::internal_error,
                       "Local speaker grouping could not complete within the available resources.");
    }
}

} // namespace nudglet::diagnostics
