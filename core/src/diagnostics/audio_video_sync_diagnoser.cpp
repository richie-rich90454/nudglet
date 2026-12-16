// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/audio_video_sync_diagnoser.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr double kMaximumUncertaintyMs = 60'000.0;
constexpr double kMaximumExpectedIntervalMs = 8'000'000'000'000.0;

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] bool valid_timestamp(std::int64_t value) noexcept {
    return value >= -kAudioVideoSyncHardMaximumTimestampMs &&
           value <= kAudioVideoSyncHardMaximumTimestampMs;
}

[[nodiscard]] bool valid_frame_rate(const AudioVideoSyncFrameRate& rate) noexcept {
    return rate.numerator > 0U && rate.denominator > 0U &&
           rate.numerator <= kAudioVideoSyncHardMaximumFrameRateComponent &&
           rate.denominator <= kAudioVideoSyncHardMaximumFrameRateComponent;
}

[[nodiscard]] double frames_per_second(const AudioVideoSyncFrameRate& rate) noexcept {
    return static_cast<double>(rate.numerator) / static_cast<double>(rate.denominator);
}

[[nodiscard]] double median(std::vector<double> values) {
    if (values.empty()) return 0.0;
    const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2U);
    std::nth_element(values.begin(), middle, values.end());
    const double upper = *middle;
    if (values.size() % 2U != 0U) return upper;
    const auto lower = std::max_element(values.begin(), middle);
    return *lower + (upper - *lower) / 2.0;
}

[[nodiscard]] bool valid_maximum(double value, double maximum) noexcept {
    return std::isfinite(value) && value >= 0.0 && value <= maximum;
}

void add_finding(AudioVideoSyncReport& report, const AudioVideoSyncOptions& options,
                 AudioVideoSyncFindingKind kind, AudioVideoSyncFindingSeverity severity,
                 std::string explanation, std::optional<AudioVideoSyncStream> stream = std::nullopt,
                 std::optional<std::size_t> timestamp_index = std::nullopt,
                 std::optional<double> measured_value = std::nullopt,
                 std::optional<double> reference_value = std::nullopt) {
    if (report.findings.size() >= options.maximum_findings) {
        ++report.findings_omitted;
        return;
    }
    report.findings.push_back(AudioVideoSyncFinding{kind, severity, stream, timestamp_index,
                                                    measured_value, reference_value,
                                                    std::move(explanation)});
}

[[nodiscard]] OperationResult<bool>
analyze_timestamp_track(const AudioVideoSyncTimestampTrack& track, AudioVideoSyncStream stream,
                        std::optional<double> inferred_expected_interval_ms,
                        const AudioVideoSyncOptions& options, AudioVideoSyncReport& report,
                        std::stop_token cancellation) {
    if (track.presentation_times_ms.size() > options.maximum_timestamps_per_track) {
        return error(OperationErrorCode::invalid_input,
                     "A timestamp track exceeds the configured timestamp limit.");
    }
    if (track.expected_interval_ms.has_value() &&
        (!std::isfinite(*track.expected_interval_ms) || *track.expected_interval_ms <= 0.0 ||
         *track.expected_interval_ms > kMaximumExpectedIntervalMs)) {
        return error(OperationErrorCode::invalid_input,
                     "A timestamp track expected interval is outside the supported range.");
    }
    for (const auto timestamp : track.presentation_times_ms) {
        if (!valid_timestamp(timestamp)) {
            return error(OperationErrorCode::invalid_input,
                         "A presentation timestamp is outside the supported range.");
        }
    }

    const std::optional<double> expected_interval = track.expected_interval_ms.has_value()
                                                        ? track.expected_interval_ms
                                                        : inferred_expected_interval_ms;
    std::vector<double> positive_intervals;
    if (track.presentation_times_ms.size() > 1U) {
        positive_intervals.reserve(track.presentation_times_ms.size() - 1U);
    }
    bool strictly_increasing = track.presentation_times_ms.size() > 1U;
    for (std::size_t index = 1U; index < track.presentation_times_ms.size(); ++index) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "Audio/video synchronization diagnosis was cancelled.");
        }
        const auto previous = track.presentation_times_ms[index - 1U];
        const auto current = track.presentation_times_ms[index];
        const auto delta_integer = current - previous;
        const double delta = static_cast<double>(delta_integer);
        if (delta_integer == 0) {
            strictly_increasing = false;
            report.timestamp_coverage_complete = false;
            add_finding(report, options, AudioVideoSyncFindingKind::duplicate_timestamp,
                        AudioVideoSyncFindingSeverity::warning,
                        "Adjacent presentation timestamps are equal.", stream, index + 1U, delta, 0.0);
            continue;
        }
        if (delta_integer < 0) {
            strictly_increasing = false;
            report.timestamp_coverage_complete = false;
            add_finding(report, options, AudioVideoSyncFindingKind::non_monotonic_timestamp,
                        AudioVideoSyncFindingSeverity::warning,
                        "A presentation timestamp moves backward in source order.", stream, index + 1U,
                        delta, expected_interval);
            continue;
        }
        positive_intervals.push_back(delta);
        if (expected_interval.has_value() && delta > *expected_interval * options.timestamp_gap_factor) {
            report.timestamp_coverage_complete = false;
            add_finding(report, options, AudioVideoSyncFindingKind::timestamp_gap,
                        AudioVideoSyncFindingSeverity::warning,
                        "A timestamp interval is substantially longer than the caller-supplied or metadata-derived cadence.",
                        stream, index + 1U, delta, expected_interval);
        }
    }

    if (stream == AudioVideoSyncStream::video && strictly_increasing &&
        track.presentation_times_ms.size() >= 2U) {
        const long double elapsed = static_cast<long double>(track.presentation_times_ms.back()) -
                                    static_cast<long double>(track.presentation_times_ms.front());
        const long double frame_intervals =
            static_cast<long double>(track.presentation_times_ms.size() - 1U);
        if (elapsed > 0.0L) {
            const double observed = static_cast<double>(frame_intervals * 1'000.0L / elapsed);
            if (std::isfinite(observed) && observed > 0.0) {
                report.observed_average_video_frames_per_second = observed;
            }
        }
    }

    // Coefficient of variation describes cadence irregularity. It is not proof of a VFR encoding:
    // dropped frames, packet loss, and damaged timestamps can produce the same pattern.
    if (stream == AudioVideoSyncStream::video && positive_intervals.size() >= 3U) {
        long double sum = 0.0L;
        for (const double interval : positive_intervals) sum += static_cast<long double>(interval);
        const long double mean = sum / static_cast<long double>(positive_intervals.size());
        long double squared_deviation = 0.0L;
        for (const double interval : positive_intervals) {
            const long double deviation = static_cast<long double>(interval) - mean;
            squared_deviation += deviation * deviation;
        }
        const long double variance = squared_deviation / static_cast<long double>(positive_intervals.size());
        const double coefficient = mean > 0.0L
                                       ? static_cast<double>(std::sqrt(variance) / mean)
                                       : 0.0;
        report.video_frame_interval_coefficient_of_variation = coefficient;
        if (coefficient >= options.variable_cadence_cv_threshold) {
            report.variable_frame_rate_complication_detected = true;
            add_finding(report, options, AudioVideoSyncFindingKind::variable_frame_rate,
                        AudioVideoSyncFindingSeverity::warning,
                        "Video frame intervals vary materially; this can reflect variable frame rate, dropped frames, or damaged timestamps.",
                        stream, std::nullopt, coefficient, options.variable_cadence_cv_threshold);
        }
    }
    return true;
}

} // namespace

OperationResult<AudioVideoSyncReport>
diagnose_audio_video_sync(const AudioVideoSyncInput& input, const AudioVideoSyncOptions& options,
                          std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return error(OperationErrorCode::cancelled, "Audio/video synchronization diagnosis was cancelled.");
    }
    if (options.maximum_alignment_samples > kAudioVideoSyncHardMaximumAlignmentSamples ||
        options.maximum_timestamps_per_track > kAudioVideoSyncHardMaximumTimestampsPerTrack ||
        options.maximum_findings > kAudioVideoSyncHardMaximumFindings ||
        options.minimum_drift_span_ms < 0 ||
        options.minimum_drift_span_ms > kAudioVideoSyncHardMaximumTimestampMs ||
        !valid_maximum(options.offset_tolerance_ms, kMaximumUncertaintyMs) ||
        !std::isfinite(options.minimum_progressive_drift_ppm) ||
        options.minimum_progressive_drift_ppm < 0.0 || options.minimum_progressive_drift_ppm > 1'000'000.0 ||
        !valid_maximum(options.maximum_alignment_mad_ms, kMaximumUncertaintyMs) ||
        !std::isfinite(options.variable_cadence_cv_threshold) ||
        options.variable_cadence_cv_threshold < 0.0 || options.variable_cadence_cv_threshold > 10.0 ||
        !std::isfinite(options.timestamp_gap_factor) || options.timestamp_gap_factor < 1.0 ||
        options.timestamp_gap_factor > 100.0 ||
        !std::isfinite(options.frame_rate_mismatch_tolerance) ||
        options.frame_rate_mismatch_tolerance < 0.0 || options.frame_rate_mismatch_tolerance > 10.0 ||
        (options.correction_target != AudioVideoSyncStream::audio &&
         options.correction_target != AudioVideoSyncStream::video)) {
        return error(OperationErrorCode::invalid_input, "Audio/video synchronization options are outside supported limits.");
    }
    if (input.alignment_samples.size() > options.maximum_alignment_samples) {
        return error(OperationErrorCode::invalid_input, "Alignment sample count exceeds the configured limit.");
    }
    if (input.declared_video_frame_rate.has_value() && !valid_frame_rate(*input.declared_video_frame_rate)) {
        return error(OperationErrorCode::invalid_input, "Declared video frame rate is invalid or outside supported limits.");
    }
    if (input.expected_video_frame_rate.has_value() && !valid_frame_rate(*input.expected_video_frame_rate)) {
        return error(OperationErrorCode::invalid_input, "Expected video frame rate is invalid or outside supported limits.");
    }
    for (const auto& sample : input.alignment_samples) {
        if (!valid_timestamp(sample.audio_time_ms) || !valid_timestamp(sample.video_time_ms) ||
            !std::isfinite(sample.uncertainty_ms) || sample.uncertainty_ms < 0.0 ||
            sample.uncertainty_ms > kMaximumUncertaintyMs) {
            return error(OperationErrorCode::invalid_input,
                         "An alignment sample contains an invalid timestamp or uncertainty bound.");
        }
    }
    if (input.audio_timestamps.has_value() &&
        input.audio_timestamps->presentation_times_ms.size() > options.maximum_timestamps_per_track) {
        return error(OperationErrorCode::invalid_input, "Audio timestamp count exceeds the configured limit.");
    }
    if (input.video_timestamps.has_value() &&
        input.video_timestamps->presentation_times_ms.size() > options.maximum_timestamps_per_track) {
        return error(OperationErrorCode::invalid_input, "Video timestamp count exceeds the configured limit.");
    }

    AudioVideoSyncReport report;
    report.alignment_sample_count = input.alignment_samples.size();
    if (input.audio_timestamps.has_value()) {
        report.audio_timestamp_count = input.audio_timestamps->presentation_times_ms.size();
    }
    if (input.video_timestamps.has_value()) {
        report.video_timestamp_count = input.video_timestamps->presentation_times_ms.size();
    }

    std::optional<double> frame_rate_scale;
    std::optional<double> expected_video_interval;
    if (input.expected_video_frame_rate.has_value()) {
        expected_video_interval = 1'000.0 / frames_per_second(*input.expected_video_frame_rate);
    } else if (input.declared_video_frame_rate.has_value()) {
        expected_video_interval = 1'000.0 / frames_per_second(*input.declared_video_frame_rate);
    }
    if (input.declared_video_frame_rate.has_value() && input.expected_video_frame_rate.has_value()) {
        const double declared_fps = frames_per_second(*input.declared_video_frame_rate);
        const double expected_fps = frames_per_second(*input.expected_video_frame_rate);
        const double relative_mismatch = std::abs(declared_fps - expected_fps) / expected_fps;
        if (relative_mismatch > options.frame_rate_mismatch_tolerance) {
            report.frame_rate_mismatch_detected = true;
            // A stream declared at Fd but intended to run at Fe has presentation timestamps scaled
            // by Fd/Fe to map the current frame count to the intended duration.
            frame_rate_scale = declared_fps / expected_fps;
            report.frame_rate_timestamp_scale = frame_rate_scale;
            add_finding(report, options, AudioVideoSyncFindingKind::frame_rate_mismatch,
                        AudioVideoSyncFindingSeverity::warning,
                        "Declared and expected video frame rates differ; suggested timestamp scaling is declared_fps / expected_fps.",
                        AudioVideoSyncStream::video, std::nullopt, declared_fps, expected_fps);
        }
    }

    if (!input.alignment_samples.empty()) {
        std::vector<double> offsets;
        std::vector<long double> event_midpoints;
        offsets.reserve(input.alignment_samples.size());
        event_midpoints.reserve(input.alignment_samples.size());
        double maximum_uncertainty = 0.0;
        long double mean_time = 0.0L;
        long double mean_audio_time = 0.0L;
        long double mean_offset = 0.0L;
        for (const auto& sample : input.alignment_samples) {
            if (cancellation.stop_requested()) {
                return error(OperationErrorCode::cancelled,
                             "Audio/video synchronization diagnosis was cancelled.");
            }
            const auto offset = sample.video_time_ms - sample.audio_time_ms;
            const long double midpoint =
                (static_cast<long double>(sample.video_time_ms) +
                 static_cast<long double>(sample.audio_time_ms)) / 2.0L;
            offsets.push_back(static_cast<double>(offset));
            event_midpoints.push_back(midpoint);
            mean_time += midpoint;
            mean_audio_time += static_cast<long double>(sample.audio_time_ms);
            mean_offset += static_cast<long double>(offset);
            maximum_uncertainty = std::max(maximum_uncertainty, sample.uncertainty_ms);
        }
        report.maximum_caller_uncertainty_ms = maximum_uncertainty;
        report.median_video_minus_audio_offset_ms = median(offsets);
        const auto [minimum_time, maximum_time] = std::minmax_element(event_midpoints.begin(), event_midpoints.end());
        const long double span = *maximum_time - *minimum_time;
        const long double sample_count = static_cast<long double>(event_midpoints.size());
        mean_time /= sample_count;
        mean_audio_time /= sample_count;
        mean_offset /= sample_count;
        report.reference_time_ms = static_cast<double>(mean_time);

        std::optional<long double> slope_per_ms;
        if (input.alignment_samples.size() >= 3U && span >= static_cast<long double>(options.minimum_drift_span_ms)) {
            long double covariance = 0.0L;
            long double variance = 0.0L;
            for (std::size_t index = 0U; index < event_midpoints.size(); ++index) {
                const long double x =
                    static_cast<long double>(input.alignment_samples[index].audio_time_ms) - mean_audio_time;
                const long double y = static_cast<long double>(offsets[index]) - mean_offset;
                covariance += x * y;
                variance += x * x;
            }
            if (variance > 0.0L) {
                const long double slope = covariance / variance;
                const long double drift_ppm = slope * 1'000'000.0L;
                if (std::isfinite(static_cast<double>(drift_ppm))) {
                    slope_per_ms = slope;
                    report.drift_estimate_available = true;
                    report.fitted_video_minus_audio_offset_ms = static_cast<double>(mean_offset);
                    report.fitted_drift_ppm = static_cast<double>(drift_ppm);
                    report.progressive_drift_detected =
                        std::abs(static_cast<double>(drift_ppm)) >= options.minimum_progressive_drift_ppm;
                }
            }
        }
        if (!report.drift_estimate_available) {
            report.fitted_video_minus_audio_offset_ms = report.median_video_minus_audio_offset_ms;
            report.fitted_drift_ppm = 0.0;
            if (input.alignment_samples.size() < 3U || span < static_cast<long double>(options.minimum_drift_span_ms)) {
                add_finding(report, options, AudioVideoSyncFindingKind::insufficient_alignment_samples,
                            AudioVideoSyncFindingSeverity::information,
                            "Alignment data does not cover enough samples and elapsed time to estimate progressive drift.",
                            std::nullopt, std::nullopt, static_cast<double>(input.alignment_samples.size()),
                            static_cast<double>(options.minimum_drift_span_ms));
            }
        }

        std::vector<double> residuals;
        residuals.reserve(offsets.size());
        long double squared_error_sum = 0.0L;
        for (std::size_t index = 0U; index < offsets.size(); ++index) {
            long double predicted = static_cast<long double>(*report.median_video_minus_audio_offset_ms);
            if (slope_per_ms.has_value()) {
                predicted = mean_offset + *slope_per_ms *
                    (static_cast<long double>(input.alignment_samples[index].audio_time_ms) - mean_audio_time);
            }
            const double residual = static_cast<double>(static_cast<long double>(offsets[index]) - predicted);
            residuals.push_back(residual);
            squared_error_sum += static_cast<long double>(residual) * static_cast<long double>(residual);
        }
        const double residual_median = median(residuals);
        std::vector<double> absolute_deviations;
        absolute_deviations.reserve(residuals.size());
        for (const double residual : residuals) absolute_deviations.push_back(std::abs(residual - residual_median));
        report.residual_median_absolute_deviation_ms = median(std::move(absolute_deviations));
        report.residual_root_mean_square_ms =
            std::sqrt(static_cast<double>(squared_error_sum / static_cast<long double>(residuals.size())));

        if (*report.residual_median_absolute_deviation_ms > options.maximum_alignment_mad_ms) {
            add_finding(report, options, AudioVideoSyncFindingKind::alignment_variation,
                        AudioVideoSyncFindingSeverity::warning,
                        "Matched-event offsets vary beyond the configured robust spread threshold; review the event matches and their measurement uncertainty.",
                        std::nullopt, std::nullopt, *report.residual_median_absolute_deviation_ms,
                        options.maximum_alignment_mad_ms);
        }
        if (std::abs(*report.median_video_minus_audio_offset_ms) > options.offset_tolerance_ms) {
            add_finding(report, options, AudioVideoSyncFindingKind::constant_offset,
                        AudioVideoSyncFindingSeverity::information,
                        "Matched audio/video events show a measurable median constant offset; positive values mean video is later.",
                        std::nullopt, std::nullopt, *report.median_video_minus_audio_offset_ms,
                        options.offset_tolerance_ms);
        }
        if (report.progressive_drift_detected) {
            add_finding(report, options, AudioVideoSyncFindingKind::progressive_drift,
                        AudioVideoSyncFindingSeverity::warning,
                        "Matched-event offset changes over time; the fitted drift is expressed in parts per million.",
                        std::nullopt, std::nullopt, *report.fitted_drift_ppm,
                        options.minimum_progressive_drift_ppm);
        }

        double correction_offset = *report.median_video_minus_audio_offset_ms;
        double correction_drift = 0.0;
        if (report.progressive_drift_detected && report.drift_estimate_available) {
            correction_offset = *report.fitted_video_minus_audio_offset_ms;
            correction_drift = *report.fitted_drift_ppm;
        }
        const double target_sign = options.correction_target == AudioVideoSyncStream::video ? -1.0 : 1.0;
        report.correction = AudioVideoSyncCorrection{
            options.correction_target,
            *report.reference_time_ms,
            target_sign * correction_offset,
            target_sign * correction_drift,
            options.correction_target == AudioVideoSyncStream::video ? frame_rate_scale : std::nullopt};
    } else if (input.declared_video_frame_rate.has_value() || input.expected_video_frame_rate.has_value() ||
               input.audio_timestamps.has_value() || input.video_timestamps.has_value()) {
        if (frame_rate_scale.has_value()) {
            report.correction = AudioVideoSyncCorrection{AudioVideoSyncStream::video, 0.0, 0.0, 0.0,
                                                         frame_rate_scale};
        }
    }

    if (input.audio_timestamps.has_value()) {
        auto analyzed = analyze_timestamp_track(*input.audio_timestamps, AudioVideoSyncStream::audio,
                                                std::nullopt, options, report, cancellation);
        if (std::holds_alternative<OperationError>(analyzed)) return std::get<OperationError>(std::move(analyzed));
    }
    if (input.video_timestamps.has_value()) {
        auto analyzed = analyze_timestamp_track(*input.video_timestamps, AudioVideoSyncStream::video,
                                                expected_video_interval, options, report, cancellation);
        if (std::holds_alternative<OperationError>(analyzed)) return std::get<OperationError>(std::move(analyzed));
    }

    const bool any_measurements = !input.alignment_samples.empty() || input.audio_timestamps.has_value() ||
                                  input.video_timestamps.has_value() || input.declared_video_frame_rate.has_value() ||
                                  input.expected_video_frame_rate.has_value();
    if (!any_measurements) {
        add_finding(report, options, AudioVideoSyncFindingKind::no_measurements,
                    AudioVideoSyncFindingSeverity::warning,
                    "No alignment samples, timestamp tracks, or frame-rate metadata were supplied.");
    }
    if (cancellation.stop_requested()) {
        return error(OperationErrorCode::cancelled, "Audio/video synchronization diagnosis was cancelled.");
    }
    return report;
}

std::string_view to_string(AudioVideoSyncStream stream) noexcept {
    switch (stream) {
    case AudioVideoSyncStream::audio: return "audio";
    case AudioVideoSyncStream::video: return "video";
    }
    return "unknown";
}

std::string_view to_string(AudioVideoSyncFindingKind kind) noexcept {
    switch (kind) {
    case AudioVideoSyncFindingKind::no_measurements: return "no_measurements";
    case AudioVideoSyncFindingKind::insufficient_alignment_samples: return "insufficient_alignment_samples";
    case AudioVideoSyncFindingKind::constant_offset: return "constant_offset";
    case AudioVideoSyncFindingKind::progressive_drift: return "progressive_drift";
    case AudioVideoSyncFindingKind::alignment_variation: return "alignment_variation";
    case AudioVideoSyncFindingKind::variable_frame_rate: return "variable_frame_rate";
    case AudioVideoSyncFindingKind::duplicate_timestamp: return "duplicate_timestamp";
    case AudioVideoSyncFindingKind::non_monotonic_timestamp: return "non_monotonic_timestamp";
    case AudioVideoSyncFindingKind::timestamp_gap: return "timestamp_gap";
    case AudioVideoSyncFindingKind::frame_rate_mismatch: return "frame_rate_mismatch";
    }
    return "unknown";
}

std::string_view to_string(AudioVideoSyncFindingSeverity severity) noexcept {
    switch (severity) {
    case AudioVideoSyncFindingSeverity::information: return "information";
    case AudioVideoSyncFindingSeverity::warning: return "warning";
    case AudioVideoSyncFindingSeverity::error: return "error";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
