// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/audio_video_sync_event_matcher.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::uint32_t kMinimumSampleRateHz = 8'000U;
constexpr std::uint32_t kMaximumSampleRateHz = 192'000U;
constexpr std::uint8_t kMaximumChannels = 8U;
constexpr std::int64_t kMaximumAudioDurationMs = 600'000;
constexpr std::uint32_t kMaximumFrameDimension = 8'192U;
constexpr std::size_t kMaximumPixelsPerFrame = 4'000'000U;
constexpr std::int64_t kMaximumFrameIntervalMs = 60'000;
constexpr std::size_t kHardMaximumOffsetCandidates = 128U;
constexpr double kMaximumMatchToleranceMs = 10'000.0;

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] bool finite_in_range(double value, double minimum, double maximum) noexcept {
    return std::isfinite(value) && value >= minimum && value <= maximum;
}

[[nodiscard]] bool valid_timestamp(std::int64_t value) noexcept {
    return value >= -kAudioVideoSyncHardMaximumTimestampMs &&
           value <= kAudioVideoSyncHardMaximumTimestampMs;
}

[[nodiscard]] double clamp_unit(double value) noexcept {
    return std::clamp(value, 0.0, 1.0);
}

[[nodiscard]] double median(std::vector<double> values) {
    if (values.empty()) return 0.0;
    const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2U);
    std::nth_element(values.begin(), middle, values.end());
    const double upper = *middle;
    if (values.size() % 2U != 0U) return upper;
    return (*std::max_element(values.begin(), middle) + upper) / 2.0;
}

[[nodiscard]] bool valid_options(const AudioVideoSyncEventMatcherOptions& options) noexcept {
    return options.audio_window_ms >= 5U && options.audio_window_ms <= 200U &&
           finite_in_range(options.minimum_audio_rms, 0.000001, 1.0) &&
           finite_in_range(options.minimum_audio_peak, 0.000001, 1.0) &&
           finite_in_range(options.minimum_audio_rise_ratio, 1.01, 100.0) &&
           options.audio_refractory_ms <= 10'000U &&
           finite_in_range(options.minimum_video_motion_score, 0.000001, 1.0) &&
           options.video_refractory_ms <= 10'000U &&
           options.maximum_pixels_per_frame_pair >= 64U &&
           options.maximum_pixels_per_frame_pair <= 65'536U &&
           options.maximum_audio_events > 0U &&
           options.maximum_audio_events <= kAudioVideoSyncEventHardMaximumEventsPerTrack &&
           options.maximum_video_events > 0U &&
           options.maximum_video_events <= kAudioVideoSyncEventHardMaximumEventsPerTrack &&
           finite_in_range(options.match_tolerance_ms, 1.0, kMaximumMatchToleranceMs) &&
           options.maximum_offset_candidates > 0U &&
           options.maximum_offset_candidates <= kHardMaximumOffsetCandidates &&
           options.minimum_matched_events > 0U &&
           options.minimum_matched_events <= kAudioVideoSyncEventHardMaximumEventsPerTrack &&
           finite_in_range(options.ambiguity_match_ratio, 0.5, 1.0);
}

[[nodiscard]] OperationResult<std::vector<AudioVideoSyncEventCandidate>>
extract_audio_events(const AudioVideoSyncPcmInput& audio,
                     const AudioVideoSyncEventMatcherOptions& options,
                     std::stop_token cancellation) {
    const auto sample_count = audio.interleaved_samples.size();
    if (sample_count == 0U || sample_count > kAudioVideoSyncEventHardMaximumPcmSamples ||
        audio.sample_rate_hz < kMinimumSampleRateHz || audio.sample_rate_hz > kMaximumSampleRateHz ||
        audio.channels == 0U || audio.channels > kMaximumChannels ||
        sample_count % static_cast<std::size_t>(audio.channels) != 0U ||
        !valid_timestamp(audio.timeline_start_ms)) {
        return failure(OperationErrorCode::invalid_input,
                       "Normalized PCM dimensions, format, or timeline are outside supported limits.");
    }

    const std::size_t frame_count = sample_count / static_cast<std::size_t>(audio.channels);
    const long double duration_ms = static_cast<long double>(frame_count) * 1'000.0L /
                                    static_cast<long double>(audio.sample_rate_hz);
    if (duration_ms <= 0.0L || duration_ms > static_cast<long double>(kMaximumAudioDurationMs) ||
        static_cast<long double>(audio.timeline_start_ms) + duration_ms >
            static_cast<long double>(kAudioVideoSyncHardMaximumTimestampMs)) {
        return failure(OperationErrorCode::invalid_input,
                       "PCM duration or end timestamp exceeds supported limits.");
    }

    const std::size_t window_frames = std::max<std::size_t>(
        1U, (static_cast<std::size_t>(audio.sample_rate_hz) * options.audio_window_ms) / 1'000U);
    std::vector<AudioVideoSyncEventCandidate> events;
    events.reserve(std::min(options.maximum_audio_events, frame_count / window_frames + 1U));
    std::deque<double> recent_rms;
    constexpr std::size_t kBaselineWindowCount = 20U;
    const double timestamp_uncertainty =
        std::max(1.0, static_cast<double>(options.audio_window_ms) / 2.0);
    std::optional<std::int64_t> last_event_time;

    for (std::size_t begin = 0U; begin < frame_count;) {
        if ((begin / window_frames) % 128U == 0U && cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled,
                           "Audio/video event extraction was cancelled.");
        }
        const std::size_t end = std::min(frame_count, begin + window_frames);
        long double squared_sum = 0.0L;
        double peak = 0.0;
        std::size_t measured_samples = 0U;
        for (std::size_t frame = begin; frame < end; ++frame) {
            if (((frame - begin) & 0x3FFFU) == 0U && cancellation.stop_requested()) {
                return failure(OperationErrorCode::cancelled,
                               "Audio/video event extraction was cancelled.");
            }
            const std::size_t base = frame * static_cast<std::size_t>(audio.channels);
            for (std::size_t channel = 0U; channel < audio.channels; ++channel) {
                const float sample = audio.interleaved_samples[base + channel];
                if (!std::isfinite(sample) || sample < -1.0F || sample > 1.0F) {
                    return failure(OperationErrorCode::invalid_input,
                                   "PCM samples must be finite normalized values in [-1, 1].");
                }
                const double value = static_cast<double>(sample);
                squared_sum += static_cast<long double>(value) * value;
                peak = std::max(peak, std::abs(value));
                ++measured_samples;
            }
        }
        const double rms = measured_samples == 0U
                               ? 0.0
                               : std::sqrt(static_cast<double>(squared_sum /
                                                              static_cast<long double>(measured_samples)));
        double baseline = options.minimum_audio_rms;
        if (!recent_rms.empty()) {
            long double sum = 0.0L;
            for (const double previous : recent_rms) sum += previous;
            baseline = std::max(options.minimum_audio_rms,
                                static_cast<double>(sum / static_cast<long double>(recent_rms.size())));
        }
        const double rise_ratio = rms / baseline;
        if (rms >= options.minimum_audio_rms && peak >= options.minimum_audio_peak &&
            rise_ratio >= options.minimum_audio_rise_ratio) {
            const long double window_center = static_cast<long double>(begin) +
                                             static_cast<long double>(end - begin) / 2.0L;
            const long double event_time = static_cast<long double>(audio.timeline_start_ms) +
                                           window_center * 1'000.0L /
                                               static_cast<long double>(audio.sample_rate_hz);
            if (event_time < static_cast<long double>(std::numeric_limits<std::int64_t>::min()) ||
                event_time > static_cast<long double>(std::numeric_limits<std::int64_t>::max())) {
                return failure(OperationErrorCode::invalid_input,
                               "A derived audio event timestamp is outside the supported range.");
            }
            const auto time_ms = static_cast<std::int64_t>(std::llround(event_time));
            if (!last_event_time.has_value() ||
                time_ms - *last_event_time >= static_cast<std::int64_t>(options.audio_refractory_ms)) {
                const double rise_quality = clamp_unit(
                    (rise_ratio - options.minimum_audio_rise_ratio) /
                    (2.0 * options.minimum_audio_rise_ratio));
                const double level_quality = clamp_unit(rms / (options.minimum_audio_rms * 8.0));
                const double peak_quality = clamp_unit(peak / (options.minimum_audio_peak * 4.0));
                const double confidence = 0.5 * rise_quality + 0.25 * level_quality +
                                          0.25 * peak_quality;
                if (events.size() >= options.maximum_audio_events) {
                    return failure(OperationErrorCode::invalid_input,
                                   "Detected audio event count exceeds the configured limit.");
                }
                events.push_back(AudioVideoSyncEventCandidate{time_ms, rms, confidence,
                                                             timestamp_uncertainty});
                last_event_time = time_ms;
            } else if (!events.empty()) {
                // Collapse a sustained transient into its strongest window within the refractory
                // interval rather than reporting repeated events for one impact.
                const auto previous = events.back().time_ms;
                const double rise_quality = clamp_unit(
                    (rise_ratio - options.minimum_audio_rise_ratio) /
                    (2.0 * options.minimum_audio_rise_ratio));
                const double level_quality = clamp_unit(rms / (options.minimum_audio_rms * 8.0));
                const double peak_quality = clamp_unit(peak / (options.minimum_audio_peak * 4.0));
                const double confidence = 0.5 * rise_quality + 0.25 * level_quality +
                                          0.25 * peak_quality;
                if (confidence > events.back().confidence) {
                    events.back() = AudioVideoSyncEventCandidate{time_ms, rms, confidence,
                                                                  timestamp_uncertainty};
                    last_event_time = time_ms;
                } else {
                    last_event_time = previous;
                }
            }
        }
        recent_rms.push_back(rms);
        if (recent_rms.size() > kBaselineWindowCount) recent_rms.pop_front();
        begin = end;
    }
    return events;
}

[[nodiscard]] OperationResult<std::vector<AudioVideoSyncEventCandidate>>
extract_video_events(std::span<const AudioVideoSyncRgbFrame> frames,
                     const AudioVideoSyncEventMatcherOptions& options,
                     std::stop_token cancellation) {
    if (frames.empty() || frames.size() > kAudioVideoSyncEventHardMaximumVideoFrames) {
        return failure(OperationErrorCode::invalid_input,
                       "The video frame count is empty or exceeds the supported limit.");
    }
    std::size_t total_pixels = 0U;
    std::uint32_t width = 0U;
    std::uint32_t height = 0U;
    std::int64_t previous_time = 0;
    for (std::size_t index = 0U; index < frames.size(); ++index) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled,
                           "Audio/video event extraction was cancelled.");
        }
        const auto& frame = frames[index];
        if (frame.width == 0U || frame.height == 0U ||
            frame.width > kMaximumFrameDimension || frame.height > kMaximumFrameDimension ||
            !valid_timestamp(frame.presentation_time_ms)) {
            return failure(OperationErrorCode::invalid_input,
                           "An RGB frame has invalid dimensions or timestamp.");
        }
        if (index == 0U) {
            width = frame.width;
            height = frame.height;
        } else {
            if (frame.width != width || frame.height != height ||
                frame.presentation_time_ms <= previous_time) {
                return failure(OperationErrorCode::invalid_input,
                               "RGB frames must have consistent dimensions and strictly increasing timestamps.");
            }
            const auto interval = frame.presentation_time_ms - previous_time;
            if (interval > kMaximumFrameIntervalMs) {
                return failure(OperationErrorCode::unsupported,
                               "A video frame interval exceeds the supported event timing resolution.");
            }
        }
        previous_time = frame.presentation_time_ms;
        const std::size_t pixels = static_cast<std::size_t>(frame.width) * frame.height;
        if (pixels > kMaximumPixelsPerFrame ||
            total_pixels > kAudioVideoSyncEventHardMaximumTotalPixels - pixels) {
            return failure(OperationErrorCode::invalid_input,
                           "RGB frame pixel work exceeds the supported limit.");
        }
        total_pixels += pixels;
        if (pixels > std::numeric_limits<std::size_t>::max() / 3U ||
            frame.rgb24.size() != pixels * 3U) {
            return failure(OperationErrorCode::invalid_input,
                           "An RGB24 frame buffer does not match its declared dimensions.");
        }
    }

    std::vector<AudioVideoSyncEventCandidate> events;
    events.reserve(std::min(options.maximum_video_events, frames.size()));
    std::optional<std::int64_t> last_event_time;
    for (std::size_t index = 1U; index < frames.size(); ++index) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled,
                           "Audio/video event extraction was cancelled.");
        }
        const auto& before = frames[index - 1U];
        const auto& after = frames[index];
        const std::size_t pixel_count = static_cast<std::size_t>(width) * height;
        const std::size_t sampled_count = std::min(pixel_count, options.maximum_pixels_per_frame_pair);
        long double difference_sum = 0.0L;
        for (std::size_t sample_index = 0U; sample_index < sampled_count; ++sample_index) {
            if ((sample_index & 0x3FFU) == 0U && cancellation.stop_requested()) {
                return failure(OperationErrorCode::cancelled,
                               "Audio/video event extraction was cancelled.");
            }
            const std::size_t pixel_index = sampled_count <= 1U
                                                ? 0U
                                                : sample_index * (pixel_count - 1U) /
                                                      (sampled_count - 1U);
            const std::size_t component = pixel_index * 3U;
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                const int left = static_cast<int>(before.rgb24[component + channel]);
                const int right = static_cast<int>(after.rgb24[component + channel]);
                difference_sum += static_cast<long double>(std::abs(left - right));
            }
        }
        const double motion_score = sampled_count == 0U
                                        ? 0.0
                                        : static_cast<double>(difference_sum /
                                                              (static_cast<long double>(sampled_count) * 3.0L * 255.0L));
        const auto interval = after.presentation_time_ms - before.presentation_time_ms;
        if (motion_score >= options.minimum_video_motion_score) {
            const double normalized_score = clamp_unit(
                motion_score / (options.minimum_video_motion_score * 4.0));
            const double uncertainty = std::max(1.0, static_cast<double>(interval) / 2.0);
            if (!last_event_time.has_value() ||
                after.presentation_time_ms - *last_event_time >=
                    static_cast<std::int64_t>(options.video_refractory_ms)) {
                if (events.size() >= options.maximum_video_events) {
                    return failure(OperationErrorCode::invalid_input,
                                   "Detected video event count exceeds the configured limit.");
                }
                events.push_back(AudioVideoSyncEventCandidate{after.presentation_time_ms,
                                                             motion_score, normalized_score,
                                                             uncertainty});
                last_event_time = after.presentation_time_ms;
            } else if (!events.empty()) {
                if (normalized_score > events.back().confidence) {
                    events.back() = AudioVideoSyncEventCandidate{after.presentation_time_ms,
                                                                 motion_score, normalized_score,
                                                                 uncertainty};
                    last_event_time = after.presentation_time_ms;
                }
            }
        }
    }
    return events;
}

struct PairIndex {
    std::size_t audio{};
    std::size_t video{};
};

struct OffsetCandidateResult {
    double offset_ms{};
    double median_residual_ms{};
    double quality_sum{};
    std::vector<PairIndex> pairs;
};

[[nodiscard]] OffsetCandidateResult
evaluate_offset(double offset_ms, const std::vector<AudioVideoSyncEventCandidate>& audio,
                const std::vector<AudioVideoSyncEventCandidate>& video, double tolerance_ms) {
    OffsetCandidateResult result;
    result.offset_ms = offset_ms;
    std::vector<double> differences;
    std::size_t audio_index = 0U;
    std::size_t video_index = 0U;
    while (audio_index < audio.size() && video_index < video.size()) {
        const double difference = static_cast<double>(video[video_index].time_ms) -
                                  static_cast<double>(audio[audio_index].time_ms);
        const double residual = difference - offset_ms;
        if (residual < -tolerance_ms) {
            ++video_index;
        } else if (residual > tolerance_ms) {
            ++audio_index;
        } else {
            result.pairs.push_back(PairIndex{audio_index, video_index});
            differences.push_back(difference);
            result.quality_sum += std::sqrt(audio[audio_index].confidence *
                                            video[video_index].confidence);
            ++audio_index;
            ++video_index;
        }
    }
    if (differences.empty()) return result;

    result.offset_ms = median(differences);
    result.pairs.erase(std::remove_if(result.pairs.begin(), result.pairs.end(),
                                      [&](const PairIndex& pair) {
                                          const double difference =
                                              static_cast<double>(video[pair.video].time_ms) -
                                              static_cast<double>(audio[pair.audio].time_ms);
                                          return std::abs(difference - result.offset_ms) > tolerance_ms;
                                      }),
                       result.pairs.end());
    differences.clear();
    result.quality_sum = 0.0;
    for (const auto& pair : result.pairs) {
        const double difference = static_cast<double>(video[pair.video].time_ms) -
                                  static_cast<double>(audio[pair.audio].time_ms);
        differences.push_back(difference);
        result.quality_sum += std::sqrt(audio[pair.audio].confidence *
                                        video[pair.video].confidence);
    }
    if (!differences.empty()) {
        std::vector<double> residuals;
        residuals.reserve(differences.size());
        for (const double difference : differences) {
            residuals.push_back(std::abs(difference - result.offset_ms));
        }
        result.median_residual_ms = median(std::move(residuals));
    }
    return result;
}

[[nodiscard]] bool better_candidate(const OffsetCandidateResult& left,
                                    const OffsetCandidateResult& right) noexcept {
    if (left.pairs.size() != right.pairs.size()) return left.pairs.size() > right.pairs.size();
    if (left.quality_sum != right.quality_sum) return left.quality_sum > right.quality_sum;
    return left.median_residual_ms < right.median_residual_ms;
}

[[nodiscard]] AudioVideoSyncEventMatchReport
match_events(std::vector<AudioVideoSyncEventCandidate> audio,
             std::vector<AudioVideoSyncEventCandidate> video,
             const AudioVideoSyncEventMatcherOptions& options,
             std::stop_token cancellation) {
    AudioVideoSyncEventMatchReport report;
    report.audio_events = std::move(audio);
    report.video_events = std::move(video);
    if (report.audio_events.empty() || report.video_events.empty()) return report;

    std::map<std::int64_t, std::size_t> offset_votes;
    const auto bin_width = static_cast<std::int64_t>(std::max(1.0, std::floor(options.match_tolerance_ms)));
    for (std::size_t audio_index = 0U; audio_index < report.audio_events.size(); ++audio_index) {
        if (cancellation.stop_requested()) return report;
        for (const auto& video_event : report.video_events) {
            const auto difference = video_event.time_ms - report.audio_events[audio_index].time_ms;
            const auto bin = static_cast<std::int64_t>(std::floor(
                static_cast<long double>(difference) / static_cast<long double>(bin_width)));
            ++offset_votes[bin];
        }
    }
    std::vector<std::pair<std::int64_t, std::size_t>> ranked_bins(offset_votes.begin(), offset_votes.end());
    std::sort(ranked_bins.begin(), ranked_bins.end(), [](const auto& left, const auto& right) {
        if (left.second != right.second) return left.second > right.second;
        return left.first < right.first;
    });
    if (ranked_bins.size() > options.maximum_offset_candidates) {
        ranked_bins.resize(options.maximum_offset_candidates);
    }

    std::vector<OffsetCandidateResult> candidates;
    candidates.reserve(ranked_bins.size());
    for (const auto& [bin, votes] : ranked_bins) {
        (void)votes;
        if (cancellation.stop_requested()) return report;
        const double initial_offset = (static_cast<double>(bin) + 0.5) *
                                      static_cast<double>(bin_width);
        auto candidate = evaluate_offset(initial_offset, report.audio_events,
                                         report.video_events, options.match_tolerance_ms);
        if (!candidate.pairs.empty()) {
            // Re-evaluate around the observed median offset to remove bin quantization bias.
            candidate = evaluate_offset(candidate.offset_ms, report.audio_events,
                                        report.video_events, options.match_tolerance_ms);
            candidates.push_back(std::move(candidate));
        }
    }
    if (candidates.empty()) return report;
    std::sort(candidates.begin(), candidates.end(), better_candidate);
    const auto& best = candidates.front();
    report.median_video_minus_audio_offset_ms = best.offset_ms;
    report.audio_candidate_coverage = static_cast<double>(best.pairs.size()) /
                                      static_cast<double>(report.audio_events.size());
    report.video_candidate_coverage = static_cast<double>(best.pairs.size()) /
                                      static_cast<double>(report.video_events.size());
    report.sufficient_evidence = best.pairs.size() >= options.minimum_matched_events;

    std::optional<std::size_t> alternate_count;
    for (std::size_t index = 1U; index < candidates.size(); ++index) {
        const auto& alternative = candidates[index];
        if (std::abs(alternative.offset_ms - best.offset_ms) > 2.0 * options.match_tolerance_ms) {
            alternate_count = alternative.pairs.size();
            break;
        }
    }
    if (alternate_count.has_value() && !best.pairs.empty()) {
        report.ambiguity_score = static_cast<double>(*alternate_count) /
                                 static_cast<double>(best.pairs.size());
        report.ambiguous = report.sufficient_evidence &&
                           report.ambiguity_score >= options.ambiguity_match_ratio;
    }

    long double precision_sum = 0.0L;
    long double event_quality_sum = 0.0L;
    report.matched_events.reserve(best.pairs.size());
    for (const auto& pair : best.pairs) {
        const auto& audio_event = report.audio_events[pair.audio];
        const auto& video_event = report.video_events[pair.video];
        const double signed_residual =
            static_cast<double>(video_event.time_ms) - static_cast<double>(audio_event.time_ms) -
            best.offset_ms;
        const double absolute_residual = std::abs(signed_residual);
        const double event_confidence = std::sqrt(audio_event.confidence * video_event.confidence);
        const double uncertainty = options.match_tolerance_ms +
                                   audio_event.timestamp_uncertainty_ms +
                                   video_event.timestamp_uncertainty_ms;
        report.matched_events.push_back(AudioVideoSyncMatchedEvent{
            AudioVideoSyncAlignmentSample{audio_event.time_ms, video_event.time_ms, uncertainty},
            absolute_residual, event_confidence});
        precision_sum += 1.0L - std::min(1.0, absolute_residual / options.match_tolerance_ms);
        event_quality_sum += event_confidence;
    }
    const double minimum_coverage = std::min(report.audio_candidate_coverage,
                                             report.video_candidate_coverage);
    const double mean_precision = static_cast<double>(precision_sum /
                                                       static_cast<long double>(best.pairs.size()));
    const double mean_event_quality = static_cast<double>(event_quality_sum /
                                                           static_cast<long double>(best.pairs.size()));
    const double sample_factor = std::min(1.0, static_cast<double>(best.pairs.size()) / 3.0);
    report.confidence = clamp_unit(minimum_coverage * mean_event_quality *
                                   (0.5 + 0.5 * mean_precision) * sample_factor);
    return report;
}

} // namespace

OperationResult<AudioVideoSyncEventMatchReport>
extract_and_match_audio_video_sync_events(
    const AudioVideoSyncPcmInput& audio,
    std::span<const AudioVideoSyncRgbFrame> video_frames,
    const AudioVideoSyncEventMatcherOptions& options,
    std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled,
                       "Audio/video event extraction was cancelled.");
    }
    if (!valid_options(options)) {
        return failure(OperationErrorCode::invalid_input,
                       "Audio/video event matcher options are outside supported limits.");
    }
    auto audio_result = extract_audio_events(audio, options, cancellation);
    if (std::holds_alternative<OperationError>(audio_result)) {
        return std::get<OperationError>(std::move(audio_result));
    }
    auto video_result = extract_video_events(video_frames, options, cancellation);
    if (std::holds_alternative<OperationError>(video_result)) {
        return std::get<OperationError>(std::move(video_result));
    }
    auto report = match_events(std::get<std::vector<AudioVideoSyncEventCandidate>>(
                                   std::move(audio_result)),
                               std::get<std::vector<AudioVideoSyncEventCandidate>>(
                                   std::move(video_result)),
                               options, cancellation);
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled,
                       "Audio/video event matching was cancelled.");
    }
    return report;
}

} // namespace nudglet::diagnostics
