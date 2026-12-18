// SPDX-License-Identifier: GPL-3.0-only
#include "audio_video_sync_event_match_cli_command.h"

#include "nudglet/diagnostics/audio_video_sync_diagnoser.h"
#include "nudglet/diagnostics/audio_video_sync_event_matcher.h"
#include "nudglet/diagnostics/ffmpeg_video_frame_decoder.h"
#include "nudglet/diagnostics/loudness_media_decoder.h"
#include "nudglet/diagnostics/video_frame_extractor.h"

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

namespace sync = nudglet::diagnostics;
using Json = nlohmann::json;

constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumAudioBytes = 64U << 20U;
constexpr std::uint64_t kMaximumVideoBytes = 8ULL << 30U;
constexpr std::uint64_t kMaximumDurationMs = 10ULL * 60ULL * 1'000ULL;
constexpr std::uint32_t kDefaultSampleIntervalMs = 250U;
constexpr std::uint32_t kMinimumSampleIntervalMs = 120U;
constexpr std::uint32_t kMaximumSampleIntervalMs = 2'000U;
constexpr std::uint32_t kMaximumFrameDimension = 16'384U;
constexpr std::size_t kDecodedPcmLimitBytes =
    sync::kAudioVideoSyncEventHardMaximumPcmSamples * sizeof(float);
constexpr std::uint32_t kReducedWidth = 32U;
constexpr std::uint32_t kReducedHeight = 32U;

volatile std::sig_atomic_t g_signal_requested = 0;

void request_media_sync_stop(int) noexcept { g_signal_requested = 1; }

class SignalCancellation final {
public:
    SignalCancellation() = default;
    SignalCancellation(const SignalCancellation&) = delete;
    SignalCancellation& operator=(const SignalCancellation&) = delete;
    ~SignalCancellation() { restore(); }

    [[nodiscard]] bool start() noexcept {
        g_signal_requested = 0;
        old_interrupt_ = std::signal(SIGINT, request_media_sync_stop);
        if (old_interrupt_ == SIG_ERR) return false;
        interrupt_installed_ = true;
        old_terminate_ = std::signal(SIGTERM, request_media_sync_stop);
        if (old_terminate_ == SIG_ERR) {
            restore();
            return false;
        }
        terminate_installed_ = true;
        try {
            watcher_ = std::jthread([this](std::stop_token stop) {
                while (!stop.stop_requested()) {
                    if (g_signal_requested != 0) {
                        cancellation_.request_stop();
                        return;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
            });
        } catch (...) {
            restore();
            return false;
        }
        return true;
    }

    [[nodiscard]] std::stop_token token() const noexcept { return cancellation_.get_token(); }

private:
    void restore() noexcept {
        if (watcher_.joinable()) {
            watcher_.request_stop();
            watcher_.join();
        }
        if (terminate_installed_) {
            (void)std::signal(SIGTERM, old_terminate_);
            terminate_installed_ = false;
        }
        if (interrupt_installed_) {
            (void)std::signal(SIGINT, old_interrupt_);
            interrupt_installed_ = false;
        }
        g_signal_requested = 0;
    }

    std::stop_source cancellation_;
    std::jthread watcher_;
    using Handler = void (*)(int);
    Handler old_interrupt_{SIG_DFL};
    Handler old_terminate_{SIG_DFL};
    bool interrupt_installed_{};
    bool terminate_installed_{};
};

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    std::u8string native;
    native.reserve(value.size());
    for (const auto character : value) {
        native.push_back(static_cast<char8_t>(static_cast<unsigned char>(character)));
    }
    return std::filesystem::path(native);
}

[[nodiscard]] std::optional<std::filesystem::path> checked_path(std::string_view value) {
    if (value.empty() || value.size() > kMaximumPathBytes) return std::nullopt;
    try {
        auto path = path_from_utf8(value);
        if (path.empty() || path.filename().empty()) return std::nullopt;
        return path;
    } catch (...) {
        return std::nullopt;
    }
}

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto& native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] nudglet::OperationError error(nudglet::OperationErrorCode code,
                                             std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] std::variant<std::vector<std::byte>, nudglet::OperationError>
read_audio_file(const std::filesystem::path& path, std::size_t maximum_bytes,
                std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return error(nudglet::OperationErrorCode::cancelled,
                     "Audio/video synchronization was cancelled while reading audio.");
    }
    if (is_remote_path(path)) {
        return error(nudglet::OperationErrorCode::unsupported,
                     "The selected audio input must be on a local drive.");
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return error(nudglet::OperationErrorCode::not_found,
                     "The selected audio input is unavailable as a regular local file.");
    }
    BY_HANDLE_FILE_INFORMATION before{};
    LARGE_INTEGER size{};
    const bool valid = GetFileType(file) == FILE_TYPE_DISK &&
        GetFileInformationByHandle(file, &before) != 0 &&
        (before.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
        GetFileSizeEx(file, &size) != 0 && size.QuadPart > 0 &&
        static_cast<std::uint64_t>(size.QuadPart) <= maximum_bytes;
    if (!valid) {
        CloseHandle(file);
        return error(nudglet::OperationErrorCode::invalid_input,
                     "The selected audio input is empty, linked, non-regular, or over its byte limit.");
    }
    std::vector<std::byte> bytes;
    try {
        bytes.resize(static_cast<std::size_t>(size.QuadPart));
    } catch (...) {
        CloseHandle(file);
        return error(nudglet::OperationErrorCode::internal_error,
                     "Memory could not be reserved for the bounded audio input.");
    }
    std::size_t position = 0U;
    while (position < bytes.size()) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            return error(nudglet::OperationErrorCode::cancelled,
                         "Audio/video synchronization was cancelled while reading audio.");
        }
        const auto count = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - position, 64U << 10U));
        DWORD received = 0U;
        if (ReadFile(file, bytes.data() + position, count, &received, nullptr) == 0 || received == 0U) {
            CloseHandle(file);
            return error(nudglet::OperationErrorCode::io_error,
                         "The bounded audio input could not be read completely.");
        }
        position += static_cast<std::size_t>(received);
    }
    std::byte trailing{};
    DWORD trailing_count = 0U;
    BY_HANDLE_FILE_INFORMATION after{};
    const bool unchanged = ReadFile(file, &trailing, 1U, &trailing_count, nullptr) != 0 &&
        trailing_count == 0U && GetFileInformationByHandle(file, &after) != 0 &&
        after.nFileSizeHigh == before.nFileSizeHigh && after.nFileSizeLow == before.nFileSizeLow &&
        after.nFileIndexHigh == before.nFileIndexHigh && after.nFileIndexLow == before.nFileIndexLow;
    CloseHandle(file);
    if (!unchanged) {
        return error(nudglet::OperationErrorCode::io_error,
                     "The audio input changed while it was being read.");
    }
    return bytes;
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        return error(nudglet::OperationErrorCode::not_found,
                     "The selected audio input is unavailable as a regular local file.");
    }
    struct stat before {};
    if (::fstat(descriptor, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size <= 0 ||
        static_cast<std::uint64_t>(before.st_size) > maximum_bytes) {
        ::close(descriptor);
        return error(nudglet::OperationErrorCode::invalid_input,
                     "The selected audio input is empty, linked, non-regular, or over its byte limit.");
    }
    std::vector<std::byte> bytes;
    try {
        bytes.resize(static_cast<std::size_t>(before.st_size));
    } catch (...) {
        ::close(descriptor);
        return error(nudglet::OperationErrorCode::internal_error,
                     "Memory could not be reserved for the bounded audio input.");
    }
    std::size_t position = 0U;
    while (position < bytes.size()) {
        if (cancellation.stop_requested()) {
            ::close(descriptor);
            return error(nudglet::OperationErrorCode::cancelled,
                         "Audio/video synchronization was cancelled while reading audio.");
        }
        const auto count = std::min<std::size_t>(bytes.size() - position, 64U << 10U);
        const auto received = ::read(descriptor, bytes.data() + position, count);
        if (received < 0 && errno == EINTR) continue;
        if (received <= 0) {
            ::close(descriptor);
            return error(nudglet::OperationErrorCode::io_error,
                         "The bounded audio input could not be read completely.");
        }
        position += static_cast<std::size_t>(received);
    }
    std::byte trailing{};
    ssize_t trailing_count = 0;
    do {
        trailing_count = ::read(descriptor, &trailing, 1U);
    } while (trailing_count < 0 && errno == EINTR);
    struct stat after {};
    const bool unchanged = trailing_count == 0 && ::fstat(descriptor, &after) == 0 &&
        before.st_size == after.st_size && before.st_ino == after.st_ino && before.st_dev == after.st_dev;
    ::close(descriptor);
    if (!unchanged) {
        return error(nudglet::OperationErrorCode::io_error,
                     "The audio input changed while it was being read.");
    }
    return bytes;
#endif
}

[[nodiscard]] std::optional<std::size_t> channel_count(sync::LoudnessChannelLayout layout) {
    switch (layout) {
    case sync::LoudnessChannelLayout::mono: return 1U;
    case sync::LoudnessChannelLayout::stereo: return 2U;
    case sync::LoudnessChannelLayout::surround_3_0: return 3U;
    case sync::LoudnessChannelLayout::surround_3_1:
    case sync::LoudnessChannelLayout::quad: return 4U;
    case sync::LoudnessChannelLayout::surround_5_0: return 5U;
    case sync::LoudnessChannelLayout::surround_5_1: return 6U;
    }
    return std::nullopt;
}

struct DecodedAudio {
    std::vector<float> samples;
    std::uint32_t sample_rate_hz{};
    std::uint8_t channels{};
};

[[nodiscard]] std::variant<DecodedAudio, nudglet::OperationError>
convert_audio(const sync::DecodedLoudnessMedia& decoded, std::stop_token cancellation) {
    const auto channels = channel_count(decoded.channel_layout);
    if (!decoded.complete_decode || decoded.frame_count == 0U || !channels ||
        decoded.sample_rate_hz < 8'000U || decoded.sample_rate_hz > 192'000U ||
        decoded.frame_count > std::numeric_limits<std::size_t>::max() / *channels) {
        return error(nudglet::OperationErrorCode::invalid_input,
                     "Audio decoding did not produce a complete supported PCM stream.");
    }
    const auto sample_count = static_cast<std::size_t>(decoded.frame_count) * *channels;
    if (sample_count > sync::kAudioVideoSyncEventHardMaximumPcmSamples ||
        decoded.samples.size() != sample_count * sizeof(float) ||
        decoded.samples.size() > kDecodedPcmLimitBytes) {
        return error(nudglet::OperationErrorCode::invalid_input,
                     "Decoded audio exceeds the PCM sample or byte limit.");
    }
    DecodedAudio output;
    output.samples.resize(sample_count);
    output.sample_rate_hz = decoded.sample_rate_hz;
    output.channels = static_cast<std::uint8_t>(*channels);
    double peak = 0.0;
    for (std::size_t index = 0U; index < sample_count; ++index) {
        if ((index & 0x3FFFU) == 0U && cancellation.stop_requested()) {
            return error(nudglet::OperationErrorCode::cancelled,
                         "Audio/video synchronization was cancelled while preparing audio.");
        }
        const std::size_t offset = index * sizeof(float);
        const auto byte = [&](std::size_t part) {
            return std::to_integer<std::uint32_t>(decoded.samples[offset + part]);
        };
        const auto bits = byte(0U) | (byte(1U) << 8U) | (byte(2U) << 16U) | (byte(3U) << 24U);
        const float sample = std::bit_cast<float>(bits);
        if (!std::isfinite(sample)) {
            return error(nudglet::OperationErrorCode::invalid_input,
                         "Audio decoding returned a non-finite sample.");
        }
        output.samples[index] = sample;
        peak = std::max(peak, std::abs(static_cast<double>(sample)));
    }
    if (peak > 1.0) {
        const auto scale = static_cast<float>(1.0 / peak);
        for (std::size_t index = 0U; index < output.samples.size(); ++index) {
            if ((index & 0x3FFFU) == 0U && cancellation.stop_requested()) {
                return error(nudglet::OperationErrorCode::cancelled,
                             "Audio/video synchronization was cancelled while normalizing audio.");
            }
            output.samples[index] *= scale;
        }
    }
    return output;
}

struct DecodedVideo {
    std::vector<std::vector<std::uint8_t>> storage;
    std::vector<sync::AudioVideoSyncRgbFrame> frames;
    std::vector<std::int64_t> timestamps_ms;
};

[[nodiscard]] std::variant<DecodedVideo, nudglet::OperationError>
decode_video(const std::filesystem::path& path, std::uint64_t maximum_bytes,
             std::uint32_t sample_interval_ms, std::uint64_t maximum_duration_ms,
             std::stop_token cancellation) {
    if (is_remote_path(path)) {
        return error(nudglet::OperationErrorCode::unsupported,
                     "The selected video input must be on a local drive.");
    }
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        return error(nudglet::OperationErrorCode::invalid_input,
                     "The selected video input must be a regular local file, not a link or device.");
    }
    const auto size = std::filesystem::file_size(path, filesystem_error);
    if (filesystem_error || size == 0U || size > maximum_bytes) {
        return error(nudglet::OperationErrorCode::invalid_input,
                     "The selected video input is empty or exceeds its byte limit.");
    }
    if (cancellation.stop_requested()) {
        return error(nudglet::OperationErrorCode::cancelled,
                     "Audio/video synchronization was cancelled before video probing.");
    }
    auto decoder = sync::make_ffmpeg_video_frame_decoder();
    auto probe = decoder.probe(path, maximum_bytes, cancellation);
    if (const auto* failure = std::get_if<nudglet::OperationError>(&probe)) {
        return error(failure->code, failure->code == nudglet::OperationErrorCode::cancelled
            ? "Audio/video synchronization was cancelled during video probing."
            : "The selected video could not be probed by the local FFmpeg decoder.");
    }
    const auto metadata = std::get<sync::VideoFrameMetadata>(probe);
    if (metadata.duration_ms == 0U || metadata.duration_ms > maximum_duration_ms ||
        metadata.duration_ms > kMaximumDurationMs) {
        return error(nudglet::OperationErrorCode::unsupported,
                     "Video duration must be known and within the configured ten-minute limit.");
    }
    const auto requested_count = (metadata.duration_ms + sample_interval_ms - 1U) / sample_interval_ms;
    if (requested_count < 2U || requested_count > sync::kAudioVideoSyncEventHardMaximumVideoFrames) {
        return error(nudglet::OperationErrorCode::invalid_input,
                     "The selected video exceeds the bounded frame-sampling plan.");
    }

    DecodedVideo output;
    output.storage.reserve(static_cast<std::size_t>(requested_count));
    output.frames.reserve(static_cast<std::size_t>(requested_count));
    output.timestamps_ms.reserve(static_cast<std::size_t>(requested_count));
    sync::VideoFrameDecodeLimits limits;
    limits.maximum_frame_bytes = 64U << 20U;
    limits.maximum_width = kMaximumFrameDimension;
    limits.maximum_height = kMaximumFrameDimension;
    std::optional<std::uint64_t> previous_frame_timestamp;
    constexpr std::size_t reduced_bytes = static_cast<std::size_t>(kReducedWidth) * kReducedHeight * 3U;
    for (std::uint64_t requested = 0U; requested < metadata.duration_ms;
         requested += sample_interval_ms) {
        if (cancellation.stop_requested()) {
            return error(nudglet::OperationErrorCode::cancelled,
                         "Audio/video synchronization was cancelled while sampling video.");
        }
        auto decoded = decoder.decode_rgb24(path, requested, limits, cancellation);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&decoded)) {
            return error(failure->code, failure->code == nudglet::OperationErrorCode::cancelled
                ? "Audio/video synchronization was cancelled while decoding video frames."
                : "The selected video frame could not be decoded by FFmpeg.");
        }
        auto frame = std::get<sync::VideoFrame>(std::move(decoded));
        if (frame.timestamp_ms >= metadata.duration_ms ||
            frame.timestamp_ms > static_cast<std::uint64_t>(sync::kAudioVideoSyncHardMaximumTimestampMs)) {
            continue;
        }
        output.timestamps_ms.push_back(static_cast<std::int64_t>(frame.timestamp_ms));
        if (previous_frame_timestamp && frame.timestamp_ms <= *previous_frame_timestamp) continue;
        const auto pixel_count = static_cast<std::uint64_t>(frame.width) * frame.height;
        if (frame.width == 0U || frame.height == 0U || frame.width > kMaximumFrameDimension ||
            frame.height > kMaximumFrameDimension || pixel_count > std::numeric_limits<std::size_t>::max() / 3U ||
            frame.rgb24.size() != static_cast<std::size_t>(pixel_count * 3U)) {
            return error(nudglet::OperationErrorCode::invalid_input,
                         "The video decoder returned malformed or oversized RGB frame data.");
        }
        std::vector<std::uint8_t> reduced(reduced_bytes);
        for (std::uint32_t y = 0U; y < kReducedHeight; ++y) {
            if (cancellation.stop_requested()) {
                return error(nudglet::OperationErrorCode::cancelled,
                             "Audio/video synchronization was cancelled while reducing video frames.");
            }
            const auto source_y = static_cast<std::size_t>(y) * frame.height / kReducedHeight;
            for (std::uint32_t x = 0U; x < kReducedWidth; ++x) {
                const auto source_x = static_cast<std::size_t>(x) * frame.width / kReducedWidth;
                const auto source_offset = (source_y * frame.width + source_x) * 3U;
                const auto target_offset = (static_cast<std::size_t>(y) * kReducedWidth + x) * 3U;
                std::copy_n(frame.rgb24.begin() + static_cast<std::ptrdiff_t>(source_offset), 3U,
                            reduced.begin() + static_cast<std::ptrdiff_t>(target_offset));
            }
        }
        output.storage.push_back(std::move(reduced));
        output.frames.push_back({static_cast<std::int64_t>(frame.timestamp_ms), kReducedWidth,
                                 kReducedHeight, output.storage.back()});
        previous_frame_timestamp = frame.timestamp_ms;
    }
    if (output.frames.size() < 2U) {
        return error(nudglet::OperationErrorCode::unsupported,
                     "The selected video yielded fewer than two distinct decodable frames.");
    }
    return output;
}

[[nodiscard]] std::string_view finding_stream(const std::optional<sync::AudioVideoSyncStream>& stream) {
    return stream ? sync::to_string(*stream) : std::string_view{};
}

[[nodiscard]] Json candidate_json(const sync::AudioVideoSyncEventCandidate& candidate) {
    return Json{{"time_ms", candidate.time_ms}, {"strength", candidate.strength},
                {"confidence", candidate.confidence},
                {"timestamp_uncertainty_ms", candidate.timestamp_uncertainty_ms}};
}

[[nodiscard]] Json event_report_json(const sync::AudioVideoSyncEventMatchReport& report) {
    Json audio = Json::array();
    Json video = Json::array();
    Json matches = Json::array();
    for (const auto& item : report.audio_events) audio.push_back(candidate_json(item));
    for (const auto& item : report.video_events) video.push_back(candidate_json(item));
    for (const auto& item : report.matched_events) {
        matches.push_back({{"audio_time_ms", item.alignment.audio_time_ms},
                           {"video_time_ms", item.alignment.video_time_ms},
                           {"absolute_offset_residual_ms", item.absolute_offset_residual_ms},
                           {"uncertainty_ms", item.alignment.uncertainty_ms},
                           {"confidence", item.confidence}});
    }
    return Json{{"schema_version", report.schema_version},
                {"audio_candidates", std::move(audio)}, {"video_candidates", std::move(video)},
                {"matches", std::move(matches)},
                {"median_video_minus_audio_offset_ms", report.median_video_minus_audio_offset_ms
                    ? Json(*report.median_video_minus_audio_offset_ms) : Json(nullptr)},
                {"audio_candidate_coverage", report.audio_candidate_coverage},
                {"video_candidate_coverage", report.video_candidate_coverage},
                {"confidence", report.confidence}, {"ambiguity_score", report.ambiguity_score},
                {"ambiguous", report.ambiguous}, {"sufficient_evidence", report.sufficient_evidence}};
}

[[nodiscard]] Json diagnosis_json(const sync::AudioVideoSyncReport& report) {
    Json findings = Json::array();
    for (const auto& finding : report.findings) {
        findings.push_back({{"kind", sync::to_string(finding.kind)},
                            {"severity", sync::to_string(finding.severity)},
                            {"stream", finding_stream(finding.stream)},
                            {"timestamp_index", finding.timestamp_index
                                ? Json(*finding.timestamp_index) : Json(nullptr)},
                            {"measured_value", finding.measured_value
                                ? Json(*finding.measured_value) : Json(nullptr)},
                            {"reference_value", finding.reference_value
                                ? Json(*finding.reference_value) : Json(nullptr)},
                            {"explanation", finding.explanation}});
    }
    Json correction = nullptr;
    if (report.correction) {
        correction = Json{{"target", sync::to_string(report.correction->target)},
                          {"reference_time_ms", report.correction->reference_time_ms},
                          {"offset_ms", report.correction->offset_ms},
                          {"drift_ppm", report.correction->drift_ppm},
                          {"timestamp_scale", report.correction->timestamp_scale
                              ? Json(*report.correction->timestamp_scale) : Json(nullptr)}};
    }
    return Json{{"alignment_sample_count", report.alignment_sample_count},
                {"video_timestamp_count", report.video_timestamp_count},
                {"median_video_minus_audio_offset_ms", report.median_video_minus_audio_offset_ms
                    ? Json(*report.median_video_minus_audio_offset_ms) : Json(nullptr)},
                {"fitted_video_minus_audio_offset_ms", report.fitted_video_minus_audio_offset_ms
                    ? Json(*report.fitted_video_minus_audio_offset_ms) : Json(nullptr)},
                {"fitted_drift_ppm", report.fitted_drift_ppm ? Json(*report.fitted_drift_ppm) : Json(nullptr)},
                {"residual_median_absolute_deviation_ms", report.residual_median_absolute_deviation_ms
                    ? Json(*report.residual_median_absolute_deviation_ms) : Json(nullptr)},
                {"residual_root_mean_square_ms", report.residual_root_mean_square_ms
                    ? Json(*report.residual_root_mean_square_ms) : Json(nullptr)},
                {"timestamp_coverage_complete", report.timestamp_coverage_complete},
                {"drift_estimate_available", report.drift_estimate_available},
                {"progressive_drift_detected", report.progressive_drift_detected},
                {"variable_frame_rate_complication_detected", report.variable_frame_rate_complication_detected},
                {"frame_rate_mismatch_detected", report.frame_rate_mismatch_detected},
                {"correction", std::move(correction)}, {"findings", std::move(findings)}};
}

void print_failure(const nudglet::OperationError& failure, bool as_json, int& exit_code) {
    if (as_json) {
        std::cout << Json{{"tool", "media.sync-auto"},
                          {"privacy", {{"source_paths_included", false},
                                       {"source_file_names_included", false}}},
                          {"error", nudglet::to_string(failure.code)},
                          {"message", failure.message}}.dump(2) << '\n';
    } else {
        std::cerr << failure.message << '\n';
    }
    exit_code = failure.code == nudglet::OperationErrorCode::cancelled ? 130 : 2;
}

void print_text_report(const sync::AudioVideoSyncEventMatchReport& events,
                       const sync::AudioVideoSyncReport& diagnosis,
                       std::uint32_t sample_interval_ms) {
    std::cout << "Audio/video synchronization candidate analysis\n"
              << "Sampling interval: " << sample_interval_ms << " ms\n"
              << "Audio candidates: " << events.audio_events.size()
              << "; video candidates: " << events.video_events.size()
              << "; matched: " << events.matched_events.size() << '\n'
              << "Candidate coverage (audio/video): " << events.audio_candidate_coverage << "/"
              << events.video_candidate_coverage << "\n"
              << "Confidence: " << events.confidence << "; ambiguity score: "
              << events.ambiguity_score << "; ambiguous: " << (events.ambiguous ? "yes" : "no") << '\n';
    if (events.median_video_minus_audio_offset_ms) {
        std::cout << "Median video-minus-audio offset: "
                  << *events.median_video_minus_audio_offset_ms << " ms\n";
    } else {
        std::cout << "Median video-minus-audio offset: unavailable\n";
    }
    std::cout << "Per-match absolute offset residuals (ms):";
    if (events.matched_events.empty()) std::cout << " none";
    for (const auto& matched : events.matched_events) {
        std::cout << ' ' << matched.absolute_offset_residual_ms;
    }
    std::cout << "\nDiagnoser findings: " << diagnosis.findings.size() << '\n';
    for (const auto& finding : diagnosis.findings) {
        std::cout << '[' << sync::to_string(finding.severity) << "] " << finding.explanation << '\n';
    }
    if (diagnosis.correction) {
        std::cout << "Correction preview for " << sync::to_string(diagnosis.correction->target)
                  << ": offset " << diagnosis.correction->offset_ms << " ms; drift "
                  << diagnosis.correction->drift_ppm << " ppm at reference time "
                  << diagnosis.correction->reference_time_ms << " ms. No media was changed.\n";
    }
    std::cout << "Limitations: event detection is heuristic; periodic sounds or motion may create false or ambiguous matches. "
                 "Video sampling can miss brief events, and independently selected files may not share a timestamp origin. "
                 "Review coverage, residuals, ambiguity, and findings before using a correction.\n";
}

struct AudioVideoSyncEventMatchCliState {
    std::string audio_path_text;
    std::string video_path_text;
    std::string correction_target{"video"};
    std::size_t maximum_audio_bytes{kMaximumAudioBytes};
    std::uint64_t maximum_video_bytes{kMaximumVideoBytes};
    std::uint32_t maximum_duration_seconds{600U};
    std::uint32_t sample_interval_ms{kDefaultSampleIntervalMs};
    std::uint32_t match_tolerance_ms{250U};
    std::size_t maximum_candidates{sync::kAudioVideoSyncEventHardMaximumEventsPerTrack};
    bool as_json{};
};

} // namespace

void register_audio_video_sync_event_match_cli_command(CLI::App* media_app,
                                                        int& operation_exit_code) {
    auto* command = media_app->add_subcommand(
        "sync-auto", "Decode explicitly selected local audio/video and match heuristic sync events.");
    // CLI11 stores references to these targets, so the state must outlive this registration function.
    auto state = std::make_shared<AudioVideoSyncEventMatchCliState>();

    command->add_option("--audio", state->audio_path_text, "Explicit local audio input file.")->required();
    command->add_option("--video", state->video_path_text, "Explicit local video input file.")->required();
    command->add_option("--correct", state->correction_target,
                        "Correction preview target: audio or video.")
        ->check(CLI::IsMember({"audio", "video"}))->default_val("video");
    command->add_option("--maximum-audio-bytes", state->maximum_audio_bytes,
                        "Maximum audio source size in bytes.")
        ->check(CLI::Range(std::size_t{1U}, kMaximumAudioBytes))->default_val(kMaximumAudioBytes);
    command->add_option("--maximum-video-bytes", state->maximum_video_bytes,
                        "Maximum video source size in bytes.")
        ->check(CLI::Range(std::uint64_t{1U}, kMaximumVideoBytes))->default_val(kMaximumVideoBytes);
    command->add_option("--maximum-duration-seconds", state->maximum_duration_seconds,
                        "Maximum duration inspected from each source.")
        ->check(CLI::Range(std::uint32_t{1U}, static_cast<std::uint32_t>(kMaximumDurationMs / 1'000U)))
        ->default_val(static_cast<std::uint32_t>(kMaximumDurationMs / 1'000U));
    command->add_option("--sample-interval-ms", state->sample_interval_ms,
                        "Video sampling cadence; the hard cap is 5,000 sampled frames.")
        ->check(CLI::Range(kMinimumSampleIntervalMs, kMaximumSampleIntervalMs))
        ->default_val(kDefaultSampleIntervalMs);
    command->add_option("--match-tolerance-ms", state->match_tolerance_ms,
                        "Maximum event-pair offset tolerance.")
        ->check(CLI::Range(std::uint32_t{1U}, std::uint32_t{1'000U}))->default_val(250U);
    command->add_option("--maximum-candidates", state->maximum_candidates,
                        "Maximum detected candidates retained per media stream.")
        ->check(CLI::Range(std::size_t{1U}, sync::kAudioVideoSyncEventHardMaximumEventsPerTrack))
        ->default_val(sync::kAudioVideoSyncEventHardMaximumEventsPerTrack);
    command->add_flag("--json", state->as_json, "Write a structured report without source paths or file names.");

    command->callback([state, &operation_exit_code]() {
        auto& audio_path_text = state->audio_path_text;
        auto& video_path_text = state->video_path_text;
        auto& correction_target = state->correction_target;
        auto& maximum_audio_bytes = state->maximum_audio_bytes;
        auto& maximum_video_bytes = state->maximum_video_bytes;
        auto& maximum_duration_seconds = state->maximum_duration_seconds;
        auto& sample_interval_ms = state->sample_interval_ms;
        auto& match_tolerance_ms = state->match_tolerance_ms;
        auto& maximum_candidates = state->maximum_candidates;
        auto& as_json = state->as_json;
        SignalCancellation signal_cancellation;
        if (!signal_cancellation.start()) {
            print_failure(error(nudglet::OperationErrorCode::internal_error,
                                "Cancellation support could not be initialized."), as_json,
                          operation_exit_code);
            return;
        }
        const auto cancellation = signal_cancellation.token();
        const auto audio_path = checked_path(audio_path_text);
        const auto video_path = checked_path(video_path_text);
        if (!audio_path || !video_path) {
            print_failure(error(nudglet::OperationErrorCode::invalid_input,
                                "Both media inputs must be explicit valid local paths of at most 16 KiB."),
                          as_json, operation_exit_code);
            return;
        }

        auto audio_bytes_result = read_audio_file(*audio_path, maximum_audio_bytes, cancellation);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&audio_bytes_result)) {
            print_failure(*failure, as_json, operation_exit_code);
            return;
        }
        auto audio_bytes = std::get<std::vector<std::byte>>(std::move(audio_bytes_result));
        sync::LoudnessMediaDecodeOptions decode_options;
        decode_options.maximum_input_bytes = maximum_audio_bytes;
        decode_options.maximum_output_bytes = kDecodedPcmLimitBytes;
        decode_options.maximum_duration_ms = std::min<std::uint64_t>(
            kMaximumDurationMs, static_cast<std::uint64_t>(maximum_duration_seconds) * 1'000U);
        auto decoded_audio_result = sync::decode_loudness_media_bytes(audio_bytes, decode_options, cancellation);
        std::vector<std::byte>().swap(audio_bytes);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&decoded_audio_result)) {
            print_failure(error(failure->code, failure->code == nudglet::OperationErrorCode::cancelled
                ? "Audio/video synchronization was cancelled while decoding audio."
                : "The selected audio could not be decoded within the configured local limits."),
                as_json, operation_exit_code);
            return;
        }
        auto decoded_audio = std::get<sync::DecodedLoudnessMedia>(std::move(decoded_audio_result));
        auto audio_result = convert_audio(decoded_audio, cancellation);
        std::vector<std::byte>().swap(decoded_audio.samples);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&audio_result)) {
            print_failure(*failure, as_json, operation_exit_code);
            return;
        }
        auto audio = std::get<DecodedAudio>(std::move(audio_result));

        auto video_result = decode_video(*video_path, maximum_video_bytes, sample_interval_ms,
            static_cast<std::uint64_t>(maximum_duration_seconds) * 1'000U, cancellation);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&video_result)) {
            print_failure(*failure, as_json, operation_exit_code);
            return;
        }
        auto video = std::get<DecodedVideo>(std::move(video_result));
        if (cancellation.stop_requested()) {
            print_failure(error(nudglet::OperationErrorCode::cancelled,
                                "Audio/video synchronization was cancelled before matching."),
                          as_json, operation_exit_code);
            return;
        }

        sync::AudioVideoSyncEventMatcherOptions matcher_options;
        matcher_options.match_tolerance_ms = static_cast<double>(match_tolerance_ms);
        matcher_options.maximum_audio_events = maximum_candidates;
        matcher_options.maximum_video_events = maximum_candidates;
        const sync::AudioVideoSyncPcmInput pcm{audio.samples, audio.sample_rate_hz,
                                                audio.channels, 0};
        auto event_result = sync::extract_and_match_audio_video_sync_events(
            pcm, video.frames, matcher_options, cancellation);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&event_result)) {
            print_failure(error(failure->code, failure->code == nudglet::OperationErrorCode::cancelled
                ? "Audio/video synchronization was cancelled during event matching."
                : "The decoded sources did not meet the event matcher input limits."),
                as_json, operation_exit_code);
            return;
        }
        auto events = std::get<sync::AudioVideoSyncEventMatchReport>(std::move(event_result));

        sync::AudioVideoSyncInput diagnosis_input;
        diagnosis_input.alignment_samples.reserve(events.matched_events.size());
        for (const auto& item : events.matched_events) diagnosis_input.alignment_samples.push_back(item.alignment);
        diagnosis_input.video_timestamps = sync::AudioVideoSyncTimestampTrack{
            video.timestamps_ms, static_cast<double>(sample_interval_ms)};
        sync::AudioVideoSyncOptions diagnosis_options;
        diagnosis_options.correction_target = correction_target == "audio"
            ? sync::AudioVideoSyncStream::audio : sync::AudioVideoSyncStream::video;
        auto diagnosis_result = sync::diagnose_audio_video_sync(diagnosis_input, diagnosis_options, cancellation);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&diagnosis_result)) {
            print_failure(error(failure->code, failure->code == nudglet::OperationErrorCode::cancelled
                ? "Audio/video synchronization was cancelled during diagnosis."
                : "The detected event evidence could not be diagnosed."), as_json, operation_exit_code);
            return;
        }
        const auto& diagnosis = std::get<sync::AudioVideoSyncReport>(diagnosis_result);
        if (as_json) {
            Json report{{"schema_version", 1}, {"tool", "media.sync-auto"},
                        {"privacy", {{"source_paths_included", false}, {"source_file_names_included", false}}},
                        {"sampling", {{"interval_ms", sample_interval_ms},
                                      {"video_frame_count", video.frames.size()},
                                      {"maximum_video_frames", sync::kAudioVideoSyncEventHardMaximumVideoFrames},
                                      {"maximum_audio_samples", sync::kAudioVideoSyncEventHardMaximumPcmSamples}}},
                        {"event_match", event_report_json(events)},
                        {"diagnosis", diagnosis_json(diagnosis)},
                        {"limitations", Json::array({
                            "Detected sound and motion events are heuristic candidates, not semantic recognition.",
                            "Periodic audio or motion can produce false, repeated, or ambiguous matches.",
                            "Video sampling can miss short events; independently selected source timelines may not share a clock origin.",
                            "The report is a correction preview only; source media is read-only and never modified."})}};
            std::cout << report.dump(2) << '\n';
        } else {
            print_text_report(events, diagnosis, sample_interval_ms);
        }
        if (!events.sufficient_evidence || events.ambiguous) operation_exit_code = std::max(operation_exit_code, 1);
    });
}
