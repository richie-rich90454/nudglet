// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "audio_video_sync_diagnoser_workspace.h"

#include "nudglet/diagnostics/audio_video_sync_diagnoser.h"
#include "nudglet/diagnostics/audio_video_sync_event_matcher.h"
#include "nudglet/diagnostics/ffmpeg_video_frame_decoder.h"
#include "nudglet/diagnostics/loudness_media_decoder.h"
#include "nudglet/diagnostics/video_frame_extractor.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace sync = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kPageSize = 32U;
constexpr std::size_t kMaximumAlignmentTextBytes = 1U << 20U;
constexpr std::size_t kMaximumTimestampTextBytes = 2U << 20U;
constexpr std::size_t kMaximumNumericFieldBytes = 64U;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumAudioSourceBytes = 64U << 20U;
constexpr std::uint64_t kMaximumVideoSourceBytes = 8ULL << 30U;
constexpr std::uint64_t kMaximumMediaDurationMs = 10U * 60U * 1'000U;
constexpr std::uint64_t kVideoSamplingIntervalMs = 250U;
constexpr std::uint32_t kReducedFrameWidth = 32U;
constexpr std::uint32_t kReducedFrameHeight = 32U;
constexpr std::size_t kMaximumPcmOutputBytes =
    sync::kAudioVideoSyncEventHardMaximumPcmSamples * sizeof(float);

enum class Action {
    analyze,
    choose_audio_file,
    choose_video_file,
    analyze_media,
    cancel,
    previous_page,
    next_page
};
struct ActionContext { void* owner{}; Action action{}; };

struct EvidenceText {
    std::string alignment_rows;
    std::string audio_timestamps;
    std::string video_timestamps;
    std::string audio_expected_interval;
    std::string video_expected_interval;
    std::string declared_video_rate;
    std::string expected_video_rate;
    std::string offset_tolerance;
    std::string drift_threshold;
    std::string minimum_drift_span;
    std::string maximum_alignment_mad;
    std::string variable_cadence_threshold;
    std::string timestamp_gap_factor;
    std::string frame_rate_mismatch_tolerance;
    bool correct_audio{};
};

struct MediaSourceText {
    std::string audio_path;
    std::string video_path;
    bool correct_audio{};
};

struct Completion {
    std::optional<sync::AudioVideoSyncReport> report;
    std::optional<sync::AudioVideoSyncEventMatchReport> event_report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return nudglet::OperationError{code, std::move(message)};
}

[[nodiscard]] std::optional<std::filesystem::path> path_from_utf8(std::string_view value) {
    if (value.empty() || value.size() > kMaximumPathBytes) return std::nullopt;
    try {
        auto path = std::filesystem::u8path(value.begin(), value.end());
        if (path.empty() || path.filename().empty()) return std::nullopt;
        return path;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::variant<std::vector<std::byte>, nudglet::OperationError>
read_bounded_audio_file(const std::filesystem::path& path, std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled,
                          "Audio/video synchronization was cancelled while reading the audio file.");
    }
    if (is_remote_path(path)) {
        return make_error(nudglet::OperationErrorCode::unsupported,
                          "Network locations are not opened by this workspace.");
    }
    std::error_code file_error;
    const auto status = std::filesystem::symlink_status(path, file_error);
    if (file_error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Choose a regular local audio file, not a link, device, or directory.");
    }
    const auto file_size = std::filesystem::file_size(path, file_error);
    if (file_error) {
        return make_error(file_error == std::errc::permission_denied
                              ? nudglet::OperationErrorCode::permission_denied
                              : nudglet::OperationErrorCode::io_error,
                          "The selected audio file size could not be read.");
    }
    if (file_size == 0U || file_size > kMaximumAudioSourceBytes ||
        file_size > static_cast<std::uintmax_t>(std::numeric_limits<std::size_t>::max())) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The selected audio file must be nonempty and no larger than 64 MiB.");
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "The selected audio file could not be opened for reading.");
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(file_size));
    std::size_t position = 0U;
    constexpr std::size_t kReadChunkBytes = 64U << 10U;
    while (position < bytes.size()) {
        if (cancellation.stop_requested()) {
            return make_error(nudglet::OperationErrorCode::cancelled,
                              "Audio/video synchronization was cancelled while reading the audio file.");
        }
        const auto amount = std::min(kReadChunkBytes, bytes.size() - position);
        input.read(reinterpret_cast<char*>(bytes.data() + position), static_cast<std::streamsize>(amount));
        const auto read_count = input.gcount();
        if (read_count <= 0) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "The selected audio file changed or could not be read completely.");
        }
        position += static_cast<std::size_t>(read_count);
        if (input.bad() || (input.fail() && !input.eof())) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "The selected audio file could not be read completely.");
        }
    }
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled,
                          "Audio/video synchronization was cancelled while reading the audio file.");
    }
    if (input.peek() != std::char_traits<char>::eof()) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The audio file grew beyond its checked byte limit while it was being read.");
    }
    return bytes;
}

[[nodiscard]] std::size_t decoded_channel_count(sync::LoudnessChannelLayout layout) noexcept {
    switch (layout) {
    case sync::LoudnessChannelLayout::mono: return 1U;
    case sync::LoudnessChannelLayout::stereo: return 2U;
    case sync::LoudnessChannelLayout::surround_3_0: return 3U;
    case sync::LoudnessChannelLayout::surround_3_1:
    case sync::LoudnessChannelLayout::quad: return 4U;
    case sync::LoudnessChannelLayout::surround_5_0: return 5U;
    case sync::LoudnessChannelLayout::surround_5_1: return 6U;
    }
    return 0U;
}

struct DecodedEventAudio {
    std::vector<float> samples;
    std::uint32_t sample_rate_hz{};
    std::uint8_t channels{};
};

[[nodiscard]] std::variant<DecodedEventAudio, nudglet::OperationError>
convert_decoded_audio(const sync::DecodedLoudnessMedia& decoded, std::stop_token cancellation) {
    const auto channels = decoded_channel_count(decoded.channel_layout);
    if (!decoded.complete_decode || decoded.frame_count == 0U || channels == 0U ||
        decoded.sample_rate_hz < 8'000U || decoded.sample_rate_hz > 192'000U ||
        decoded.frame_count > std::numeric_limits<std::size_t>::max() / channels) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The audio decoder did not return a complete supported PCM stream.");
    }
    const auto sample_count = static_cast<std::size_t>(decoded.frame_count) * channels;
    if (sample_count > sync::kAudioVideoSyncEventHardMaximumPcmSamples ||
        sample_count > std::numeric_limits<std::size_t>::max() / sizeof(float) ||
        decoded.samples.size() != sample_count * sizeof(float) ||
        decoded.samples.size() > kMaximumPcmOutputBytes) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Decoded audio exceeds the bounded PCM sample or byte limit.");
    }

    DecodedEventAudio result;
    result.samples.resize(sample_count);
    result.sample_rate_hz = decoded.sample_rate_hz;
    result.channels = static_cast<std::uint8_t>(channels);
    double maximum_peak = 0.0;
    for (std::size_t index = 0U; index < sample_count; ++index) {
        if ((index & 0x3FFFU) == 0U && cancellation.stop_requested()) {
            return make_error(nudglet::OperationErrorCode::cancelled,
                              "Audio/video synchronization was cancelled while preparing decoded audio.");
        }
        const auto offset = index * sizeof(float);
        const auto byte = [&](std::size_t i) {
            return std::to_integer<std::uint32_t>(decoded.samples[offset + i]);
        };
        const std::uint32_t bits = byte(0U) | (byte(1U) << 8U) |
                                   (byte(2U) << 16U) | (byte(3U) << 24U);
        const float sample = std::bit_cast<float>(bits);
        if (!std::isfinite(sample)) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "The audio decoder returned a non-finite PCM sample.");
        }
        result.samples[index] = sample;
        maximum_peak = std::max(maximum_peak, std::abs(static_cast<double>(sample)));
    }
    if (maximum_peak > 1.0) {
        const float scale = static_cast<float>(1.0 / maximum_peak);
        for (std::size_t index = 0U; index < result.samples.size(); ++index) {
            if ((index & 0x3FFFU) == 0U && cancellation.stop_requested()) {
                return make_error(nudglet::OperationErrorCode::cancelled,
                                  "Audio/video synchronization was cancelled while normalizing decoded audio.");
            }
            result.samples[index] *= scale;
        }
    }
    return result;
}

struct DecodedEventVideo {
    std::vector<std::vector<std::uint8_t>> pixel_storage;
    std::vector<sync::AudioVideoSyncRgbFrame> frames;
    std::vector<std::int64_t> sampled_timestamps_ms;
};

[[nodiscard]] std::variant<DecodedEventVideo, nudglet::OperationError>
decode_video_event_frames(const std::filesystem::path& path, std::stop_token cancellation) {
    if (is_remote_path(path)) {
        return make_error(nudglet::OperationErrorCode::unsupported,
                          "Network locations are not opened by this workspace.");
    }
    auto decoder = sync::make_ffmpeg_video_frame_decoder();
    auto metadata_result = decoder.probe(path, kMaximumVideoSourceBytes, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&metadata_result)) return *error;
    const auto metadata = std::get<sync::VideoFrameMetadata>(metadata_result);
    if (metadata.duration_ms == 0U || metadata.duration_ms > kMaximumMediaDurationMs) {
        return make_error(nudglet::OperationErrorCode::unsupported,
                          "Video duration must be known and no longer than ten minutes for bounded event sampling.");
    }
    const auto requested_count = static_cast<std::size_t>(
        (metadata.duration_ms + kVideoSamplingIntervalMs - 1U) / kVideoSamplingIntervalMs);
    if (requested_count == 0U || requested_count > sync::kAudioVideoSyncEventHardMaximumVideoFrames) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The video frame sampling plan exceeds the configured frame limit.");
    }

    DecodedEventVideo result;
    result.pixel_storage.reserve(requested_count);
    result.frames.reserve(requested_count);
    result.sampled_timestamps_ms.reserve(requested_count);
    sync::VideoFrameDecodeLimits limits;
    limits.maximum_frame_bytes = 64U << 20U;
    limits.maximum_width = 16'384U;
    limits.maximum_height = 16'384U;
    std::optional<std::uint64_t> previous_timestamp;
    constexpr std::size_t reduced_bytes =
        static_cast<std::size_t>(kReducedFrameWidth) * kReducedFrameHeight * 3U;
    for (std::uint64_t timestamp = 0U; timestamp < metadata.duration_ms;
         timestamp += kVideoSamplingIntervalMs) {
        if (cancellation.stop_requested()) {
            return make_error(nudglet::OperationErrorCode::cancelled,
                              "Audio/video synchronization was cancelled while sampling video frames.");
        }
        auto frame_result = decoder.decode_rgb24(path, timestamp, limits, cancellation);
        if (const auto* error = std::get_if<nudglet::OperationError>(&frame_result)) return *error;
        auto frame = std::get<sync::VideoFrame>(std::move(frame_result));
        if (frame.timestamp_ms >= metadata.duration_ms ||
            frame.timestamp_ms > static_cast<std::uint64_t>(sync::kAudioVideoSyncHardMaximumTimestampMs)) {
            continue;
        }
        result.sampled_timestamps_ms.push_back(static_cast<std::int64_t>(frame.timestamp_ms));
        if (previous_timestamp && frame.timestamp_ms <= *previous_timestamp) continue;
        const auto source_pixels = static_cast<std::uint64_t>(frame.width) * frame.height;
        if (frame.width == 0U || frame.height == 0U ||
            source_pixels > std::numeric_limits<std::size_t>::max() / 3U ||
            frame.rgb24.size() != static_cast<std::size_t>(source_pixels * 3U)) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "The video decoder returned malformed RGB24 frame data.");
        }
        std::vector<std::uint8_t> reduced(reduced_bytes);
        for (std::uint32_t y = 0U; y < kReducedFrameHeight; ++y) {
            if (cancellation.stop_requested()) {
                return make_error(nudglet::OperationErrorCode::cancelled,
                                  "Audio/video synchronization was cancelled while reducing video frames.");
            }
            const auto source_y = static_cast<std::size_t>(y) * frame.height / kReducedFrameHeight;
            for (std::uint32_t x = 0U; x < kReducedFrameWidth; ++x) {
                const auto source_x = static_cast<std::size_t>(x) * frame.width / kReducedFrameWidth;
                const auto source_offset = (source_y * frame.width + source_x) * 3U;
                const auto target_offset = (static_cast<std::size_t>(y) * kReducedFrameWidth + x) * 3U;
                std::copy_n(frame.rgb24.begin() + static_cast<std::ptrdiff_t>(source_offset), 3U,
                            reduced.begin() + static_cast<std::ptrdiff_t>(target_offset));
            }
        }
        result.pixel_storage.push_back(std::move(reduced));
        result.frames.push_back(sync::AudioVideoSyncRgbFrame{
            static_cast<std::int64_t>(frame.timestamp_ms), kReducedFrameWidth,
            kReducedFrameHeight, std::span<const std::uint8_t>(result.pixel_storage.back())});
        previous_timestamp = frame.timestamp_ms;
    }
    if (result.frames.size() < 2U) {
        return make_error(nudglet::OperationErrorCode::unsupported,
                          "The selected video did not produce at least two distinct sampled frames.");
    }
    return result;
}

[[nodiscard]] Completion analyze_media_sources(const std::filesystem::path& audio_path,
                                              const std::filesystem::path& video_path,
                                              bool correct_audio,
                                              std::stop_token cancellation) {
    Completion completion;
    auto audio_read = read_bounded_audio_file(audio_path, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&audio_read)) {
        completion.error = *error;
        return completion;
    }
        auto audio_bytes = std::get<std::vector<std::byte>>(std::move(audio_read));
    sync::LoudnessMediaDecodeOptions audio_options;
    audio_options.maximum_input_bytes = kMaximumAudioSourceBytes;
    audio_options.maximum_output_bytes = kMaximumPcmOutputBytes;
    audio_options.maximum_duration_ms = kMaximumMediaDurationMs;
    auto decoded_result = sync::decode_loudness_media_bytes(audio_bytes, audio_options, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&decoded_result)) {
        completion.error = *error;
        return completion;
    }
    auto& decoded = std::get<sync::DecodedLoudnessMedia>(decoded_result);
    auto audio_result = convert_decoded_audio(decoded, cancellation);
    std::vector<std::byte>().swap(decoded.samples);
    std::vector<std::byte>().swap(audio_bytes);
    if (const auto* error = std::get_if<nudglet::OperationError>(&audio_result)) {
        completion.error = *error;
        return completion;
    }
    auto audio = std::get<DecodedEventAudio>(std::move(audio_result));

    auto video_result = decode_video_event_frames(video_path, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&video_result)) {
        completion.error = *error;
        return completion;
    }
    auto video = std::get<DecodedEventVideo>(std::move(video_result));

    if (cancellation.stop_requested()) {
        completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                      "Audio/video synchronization was cancelled before event matching.");
        return completion;
    }
    sync::AudioVideoSyncEventMatcherOptions matcher_options;
    matcher_options.match_tolerance_ms = static_cast<double>(kVideoSamplingIntervalMs);
    const sync::AudioVideoSyncPcmInput pcm{audio.samples, audio.sample_rate_hz,
                                           audio.channels, 0};
    auto event_result = sync::extract_and_match_audio_video_sync_events(
        pcm, video.frames, matcher_options, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&event_result)) {
        completion.error = *error;
        return completion;
    }
    auto event_report = std::get<sync::AudioVideoSyncEventMatchReport>(std::move(event_result));

    sync::AudioVideoSyncInput diagnosis_input;
    diagnosis_input.alignment_samples.reserve(event_report.matched_events.size());
    for (const auto& matched : event_report.matched_events) {
        diagnosis_input.alignment_samples.push_back(matched.alignment);
    }
    diagnosis_input.video_timestamps = sync::AudioVideoSyncTimestampTrack{
        video.sampled_timestamps_ms, static_cast<double>(kVideoSamplingIntervalMs)};
    sync::AudioVideoSyncOptions diagnosis_options;
    diagnosis_options.correction_target = correct_audio ? sync::AudioVideoSyncStream::audio
                                                         : sync::AudioVideoSyncStream::video;
    auto diagnosis_result = sync::diagnose_audio_video_sync(diagnosis_input,
                                                             diagnosis_options, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&diagnosis_result)) {
        completion.error = *error;
        return completion;
    }
    completion.event_report = std::move(event_report);
    completion.report = std::get<sync::AudioVideoSyncReport>(std::move(diagnosis_result));
    return completion;
}

[[nodiscard]] std::string_view trim_ascii(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' ||
                              value.front() == '\r' || value.front() == '\n')) value.remove_prefix(1U);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' ||
                              value.back() == '\r' || value.back() == '\n')) value.remove_suffix(1U);
    return value;
}

[[nodiscard]] bool parse_integer(std::string_view text, std::int64_t& value) {
    text = trim_ascii(text);
    if (text.empty()) return false;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    return error == std::errc{} && end == text.data() + text.size();
}

[[nodiscard]] bool parse_finite_double(std::string_view text, double& value) {
    text = trim_ascii(text);
    if (text.empty()) return false;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value,
                                              std::chars_format::general);
    return error == std::errc{} && end == text.data() + text.size() && std::isfinite(value);
}

[[nodiscard]] bool parse_optional_double(std::string_view text, std::optional<double>& value) {
    text = trim_ascii(text);
    if (text.empty()) {
        value.reset();
        return true;
    }
    double parsed{};
    if (!parse_finite_double(text, parsed)) return false;
    value = parsed;
    return true;
}

[[nodiscard]] bool parse_rate(std::string_view text, sync::AudioVideoSyncFrameRate& rate) {
    text = trim_ascii(text);
    const auto slash = text.find('/');
    if (slash == std::string_view::npos || slash == 0U || slash + 1U >= text.size() ||
        text.find('/', slash + 1U) != std::string_view::npos) return false;
    std::uint32_t numerator{};
    std::uint32_t denominator{};
    const auto first = text.substr(0U, slash);
    const auto second = text.substr(slash + 1U);
    const auto [num_end, num_error] = std::from_chars(first.data(), first.data() + first.size(), numerator);
    const auto [den_end, den_error] = std::from_chars(second.data(), second.data() + second.size(), denominator);
    if (num_error != std::errc{} || num_end != first.data() + first.size() ||
        den_error != std::errc{} || den_end != second.data() + second.size() ||
        numerator == 0U || denominator == 0U) return false;
    rate = sync::AudioVideoSyncFrameRate{numerator, denominator};
    return true;
}

[[nodiscard]] std::optional<nudglet::OperationError>
parse_alignment_rows(std::string_view text, sync::AudioVideoSyncInput& input,
                     std::stop_token cancellation) {
    std::size_t position{};
    while (position < text.size()) {
        if (cancellation.stop_requested()) {
            return make_error(nudglet::OperationErrorCode::cancelled,
                              "Synchronization analysis was cancelled while reading the supplied evidence.");
        }
        const auto newline = text.find('\n', position);
        const auto end = newline == std::string_view::npos ? text.size() : newline;
        const auto row = trim_ascii(text.substr(position, end - position));
        position = newline == std::string_view::npos ? text.size() : newline + 1U;
        if (row.empty()) continue;

        const auto first = row.find(',');
        const auto second = first == std::string_view::npos
            ? std::string_view::npos : row.find(',', first + 1U);
        if (first == std::string_view::npos ||
            row.find(',', second == std::string_view::npos ? first + 1U : second + 1U) !=
                std::string_view::npos) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "Each alignment row must be audio_ms,video_ms[,uncertainty_ms].");
        }
        const auto audio = trim_ascii(row.substr(0U, first));
        const auto video = trim_ascii(row.substr(first + 1U,
            (second == std::string_view::npos ? row.size() : second) - first - 1U));
        std::int64_t audio_time{};
        std::int64_t video_time{};
        double uncertainty{};
        if (!parse_integer(audio, audio_time) || !parse_integer(video, video_time) ||
            (second != std::string_view::npos &&
             !parse_finite_double(row.substr(second + 1U), uncertainty))) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "Alignment rows must contain signed integer milliseconds and an optional finite uncertainty in milliseconds.");
        }
        input.alignment_samples.push_back(
            sync::AudioVideoSyncAlignmentSample{audio_time, video_time, uncertainty});
        if (input.alignment_samples.size() > sync::kAudioVideoSyncHardMaximumAlignmentSamples) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "Alignment evidence exceeds the 10,000 sample limit.");
        }
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<nudglet::OperationError>
parse_timestamp_series(std::string_view text, sync::AudioVideoSyncTimestampTrack& track,
                       std::stop_token cancellation) {
    std::size_t position{};
    bool need_value_after_comma = false;
    while (position < text.size()) {
        if (cancellation.stop_requested()) {
            return make_error(nudglet::OperationErrorCode::cancelled,
                              "Synchronization analysis was cancelled while reading the supplied evidence.");
        }
        while (position < text.size() && (text[position] == ' ' || text[position] == '\t' ||
                                           text[position] == '\r' || text[position] == '\n')) ++position;
        if (position == text.size()) break;
        if (text[position] == ',') {
            if (track.presentation_times_ms.empty() || need_value_after_comma) {
                return make_error(nudglet::OperationErrorCode::invalid_input,
                                  "Timestamp series contain an empty value between commas.");
            }
            need_value_after_comma = true;
            ++position;
            continue;
        }
        const auto start = position;
        while (position < text.size() && text[position] != ',' && text[position] != ' ' &&
               text[position] != '\t' && text[position] != '\r' && text[position] != '\n') ++position;
        std::int64_t timestamp{};
        if (!parse_integer(text.substr(start, position - start), timestamp)) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "Timestamp series must contain signed integer milliseconds separated by commas or whitespace.");
        }
        track.presentation_times_ms.push_back(timestamp);
        need_value_after_comma = false;
        if (track.presentation_times_ms.size() > sync::kAudioVideoSyncHardMaximumTimestampsPerTrack) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "A timestamp series exceeds the 100,000 value limit.");
        }
    }
    if (need_value_after_comma) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Timestamp series cannot end with a comma.");
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<nudglet::OperationError>
parse_evidence(const EvidenceText& text, sync::AudioVideoSyncInput& input,
               sync::AudioVideoSyncOptions& options, std::stop_token cancellation) {
    if (text.alignment_rows.size() >= kMaximumAlignmentTextBytes ||
        text.audio_timestamps.size() >= kMaximumTimestampTextBytes ||
        text.video_timestamps.size() >= kMaximumTimestampTextBytes) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "One or more evidence fields reached their text size limit. Shorten the supplied values.");
    }
    if (auto error = parse_alignment_rows(text.alignment_rows, input, cancellation)) return error;

    const auto audio_series = trim_ascii(text.audio_timestamps);
    const auto video_series = trim_ascii(text.video_timestamps);
    if (!audio_series.empty()) {
        sync::AudioVideoSyncTimestampTrack track;
        if (auto error = parse_timestamp_series(audio_series, track, cancellation)) return error;
        input.audio_timestamps = std::move(track);
    }
    if (!video_series.empty()) {
        sync::AudioVideoSyncTimestampTrack track;
        if (auto error = parse_timestamp_series(video_series, track, cancellation)) return error;
        input.video_timestamps = std::move(track);
    }

    std::optional<double> expected_audio_interval;
    std::optional<double> expected_video_interval;
    if (!parse_optional_double(text.audio_expected_interval, expected_audio_interval) ||
        !parse_optional_double(text.video_expected_interval, expected_video_interval)) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Expected timestamp intervals must be finite positive milliseconds.");
    }
    if (expected_audio_interval) {
        if (!input.audio_timestamps) input.audio_timestamps = sync::AudioVideoSyncTimestampTrack{};
        input.audio_timestamps->expected_interval_ms = *expected_audio_interval;
    }
    if (expected_video_interval) {
        if (!input.video_timestamps) input.video_timestamps = sync::AudioVideoSyncTimestampTrack{};
        input.video_timestamps->expected_interval_ms = *expected_video_interval;
    }

    sync::AudioVideoSyncFrameRate rate;
    const auto declared_text = trim_ascii(text.declared_video_rate);
    const auto expected_text = trim_ascii(text.expected_video_rate);
    if (!declared_text.empty()) {
        if (!parse_rate(declared_text, rate)) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "Declared video frame rate must be a positive numerator/denominator, such as 30000/1001.");
        }
        input.declared_video_frame_rate = rate;
    }
    if (!expected_text.empty()) {
        if (!parse_rate(expected_text, rate)) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "Expected video frame rate must be a positive numerator/denominator, such as 25/1.");
        }
        input.expected_video_frame_rate = rate;
    }

    if (input.alignment_samples.empty() &&
        (!input.audio_timestamps || input.audio_timestamps->presentation_times_ms.empty()) &&
        (!input.video_timestamps || input.video_timestamps->presentation_times_ms.empty()) &&
        !input.declared_video_frame_rate && !input.expected_video_frame_rate) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Supply matched-event rows, timestamp values, or declared/expected video frame rates.");
    }
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled,
                          "Synchronization analysis was cancelled while reading the supplied evidence.");
    }

    auto parse_setting = [&](std::string_view value, double& output, std::string_view name) ->
        std::optional<nudglet::OperationError> {
        if (!parse_finite_double(value, output)) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              std::string(name) + " must be a finite number.");
        }
        return std::nullopt;
    };
    if (auto error = parse_setting(text.offset_tolerance, options.offset_tolerance_ms, "Offset tolerance")) return error;
    if (auto error = parse_setting(text.drift_threshold, options.minimum_progressive_drift_ppm,
                                   "Drift threshold")) return error;
    if (auto error = parse_setting(text.maximum_alignment_mad, options.maximum_alignment_mad_ms,
                                   "Alignment spread threshold")) return error;
    if (auto error = parse_setting(text.variable_cadence_threshold, options.variable_cadence_cv_threshold,
                                   "Cadence variation threshold")) return error;
    if (auto error = parse_setting(text.timestamp_gap_factor, options.timestamp_gap_factor,
                                   "Timestamp gap factor")) return error;
    if (auto error = parse_setting(text.frame_rate_mismatch_tolerance, options.frame_rate_mismatch_tolerance,
                                   "Frame-rate mismatch tolerance")) return error;
    std::int64_t drift_span{};
    if (!parse_integer(text.minimum_drift_span, drift_span) || drift_span < 0 ||
        drift_span > sync::kAudioVideoSyncHardMaximumTimestampMs) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Minimum drift span must be a nonnegative integer number of milliseconds within the core limit.");
    }
    options.minimum_drift_span_ms = drift_span;
    options.correction_target = text.correct_audio ? sync::AudioVideoSyncStream::audio
                                                   : sync::AudioVideoSyncStream::video;
    return std::nullopt;
}

[[nodiscard]] std::string format_number(std::optional<double> value, int precision = 6) {
    if (!value) return "not available";
    char buffer[96]{};
    const auto [end, error] = std::to_chars(buffer, buffer + sizeof(buffer), *value,
                                            std::chars_format::general, precision);
    if (error == std::errc{}) return std::string(buffer, end);
    return "not available";
}

[[nodiscard]] EvidenceText capture_inputs(
    const Fl_Multiline_Input& alignment,
    const Fl_Multiline_Input& audio_timestamps,
    const Fl_Multiline_Input& video_timestamps,
    const std::array<Fl_Input*, 11U>& numeric,
    const Fl_Choice& target) {
    const auto copy_multiline = [](const Fl_Multiline_Input& input) {
        const char* value = input.value();
        return value == nullptr ? std::string{} : std::string(value);
    };
    const auto copy_input = [](const Fl_Input& input) {
        const char* value = input.value();
        return value == nullptr ? std::string{} : std::string(value);
    };
    EvidenceText text;
    text.alignment_rows = copy_multiline(alignment);
    text.audio_timestamps = copy_multiline(audio_timestamps);
    text.video_timestamps = copy_multiline(video_timestamps);
    text.audio_expected_interval = copy_input(*numeric[0]);
    text.video_expected_interval = copy_input(*numeric[1]);
    text.declared_video_rate = copy_input(*numeric[2]);
    text.expected_video_rate = copy_input(*numeric[3]);
    text.offset_tolerance = copy_input(*numeric[4]);
    text.drift_threshold = copy_input(*numeric[5]);
    text.minimum_drift_span = copy_input(*numeric[6]);
    text.maximum_alignment_mad = copy_input(*numeric[7]);
    text.variable_cadence_threshold = copy_input(*numeric[8]);
    text.timestamp_gap_factor = copy_input(*numeric[9]);
    text.frame_rate_mismatch_tolerance = copy_input(*numeric[10]);
    text.correct_audio = target.value() == 1;
    return text;
}

[[nodiscard]] MediaSourceText capture_media_inputs(const Fl_Input& audio_path,
                                                    const Fl_Input& video_path,
                                                    const Fl_Choice& target) {
    const char* audio_value = audio_path.value();
    const char* video_value = video_path.value();
    return MediaSourceText{audio_value == nullptr ? std::string{} : std::string(audio_value),
                           video_value == nullptr ? std::string{} : std::string(video_value),
                           target.value() == 1};
}

void make_caption(int x, int y, int width, const char* text) {
    auto* label = new Fl_Box(x, y, width, 20, text);
    label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    label->labelfont(FL_HELVETICA_BOLD);
    label->labelsize(11);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 32, text);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] Fl_Input* make_numeric(int x, int y, int width, const char* label, const char* value) {
    make_caption(x, y, width, label);
    auto* input = new Fl_Input(x, y + 21, width, 26);
    input->value(value);
    input->maximum_size(static_cast<int>(kMaximumNumericFieldBytes));
    return input;
}

[[nodiscard]] Fl_Multiline_Input* make_text_input(int x, int y, int width, int height,
                                                  std::size_t maximum_bytes) {
    auto* input = new Fl_Multiline_Input(x, y, width, height);
    input->textsize(11);
    input->maximum_size(static_cast<int>(maximum_bytes));
    input->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
    return input;
}

} // namespace

class AudioVideoSyncDiagnoserWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) {
        build_page();
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        parent_tabs_->remove(page_);
        delete page_;
    }

private:
    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_completion();
        Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->handle_action(context->action);
        }
    }

    static void finding_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_finding();
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 18;
        const int full = std::max(120, width - 36);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "A/V Sync Diagnoser");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 21, full, 51,
            "Diagnose synchronization from manually entered evidence or locally selected audio/video files. Media analysis decodes bounded samples, estimates event matches, and previews timing corrections; it never changes source files.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        analyze_button_ = make_button(left, y + 76, 150, "Analyze supplied evidence", true);
        cancel_button_ = make_button(left + 160, y + 76, 90, "Cancel");
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 264, y + 76, std::max(100, full - 264), 34,
                             "Enter matched event times, timestamp series, or frame-rate metadata.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        const int views_y = y + 116;
        const int views_height = std::max(350, height - 130);
        views_ = new Fl_Tabs(left, views_y, full, views_height);
        views_->begin();

        evidence_page_ = new Fl_Group(left, views_y + 24, full, views_height - 24, "Manual Evidence");
        evidence_page_->begin();
        auto* input_guide = new Fl_Box(left + 12, views_y + 30, full - 24, 34,
            "Matched rows: audio_ms,video_ms[,uncertainty_ms] (one event pair per line; uncertainty is your absolute error bound). Timestamp values: signed integer milliseconds, comma or whitespace separated. Frame rates: numerator/denominator.");
        input_guide->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        input_guide->labelsize(11);

        const int gap = 12;
        const int alignment_width = std::max(230, (full - 2 * gap - 24) / 2);
        const int series_width = std::max(120, (full - alignment_width - 3 * gap - 24) / 2);
        const int data_x = left + 12;
        const int data_y = views_y + 68;
        const int data_height = std::max(100, std::min(190, (views_height - 300) / 2));
        make_caption(data_x, data_y, alignment_width, "Matched event measurements (max 10,000)");
        alignment_input_ = make_text_input(data_x, data_y + 21, alignment_width, data_height,
                                           kMaximumAlignmentTextBytes);
        const int audio_x = data_x + alignment_width + gap;
        make_caption(audio_x, data_y, series_width, "Audio presentation times (max 100,000)");
        audio_timestamps_input_ = make_text_input(audio_x, data_y + 21, series_width, data_height,
                                                  kMaximumTimestampTextBytes);
        const int video_x = audio_x + series_width + gap;
        make_caption(video_x, data_y, series_width, "Video presentation times (max 100,000)");
        video_timestamps_input_ = make_text_input(video_x, data_y + 21, series_width, data_height,
                                                  kMaximumTimestampTextBytes);

        const int criteria_y = data_y + data_height + 30;
        const int numeric_gap = 10;
        const int numeric_width = std::max(90, (full - 24 - 3 * numeric_gap) / 4);
        constexpr std::array<const char*, 11U> numeric_labels{{
            "Audio expected interval ms", "Video expected interval ms",
            "Declared video fps", "Expected video fps",
            "Offset tolerance ms", "Drift threshold ppm",
            "Minimum drift span ms", "Maximum alignment MAD ms",
            "Cadence CV threshold", "Timestamp gap factor", "FPS mismatch tolerance"
        }};
        constexpr std::array<const char*, 11U> numeric_defaults{{
            "", "", "", "", "1", "100", "10000", "50", "0.05", "1.5", "0.01"
        }};
        for (std::size_t index = 0U; index < numeric_.size(); ++index) {
            const int row = static_cast<int>(index / 4U);
            const int column = static_cast<int>(index % 4U);
            const int field_x = data_x + column * (numeric_width + numeric_gap);
            const int field_y = criteria_y + row * 55;
            numeric_[index] = make_numeric(field_x, field_y, numeric_width, numeric_labels[index],
                                           numeric_defaults[index]);
        }
        make_caption(data_x, criteria_y + 165, 190, "Correction suggestion target");
        correction_target_ = new Fl_Choice(data_x, criteria_y + 186, 190, 26);
        correction_target_->add("Video timestamps");
        correction_target_->add("Audio timestamps");
        correction_target_->value(0);
        auto* options_note = new Fl_Box(data_x + 205, criteria_y + 166, full - 230, 54,
            "Hard limits: 10,000 matched samples, 100,000 timestamps per track, 10,000 findings. Tolerance settings affect diagnosis only; no output timeline is generated.");
        options_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        options_note->labelsize(11);
        evidence_page_->end();

        media_page_ = new Fl_Group(left, views_y + 24, full, views_height - 24, "Media Files");
        media_page_->begin();
        auto* media_guide = new Fl_Box(left + 12, views_y + 30, full - 24, 53,
            "Choose one local audio file and one local video file. FFmpeg decodes audio and samples video every 250 ms for at most ten minutes; matching uses a 250 ms tolerance. Network paths and symbolic links are rejected.");
        media_guide->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        media_guide->labelsize(11);
        const int media_data_x = left + 12;
        const int media_path_width = std::max(120, full - 174);
        make_caption(media_data_x, views_y + 95, media_path_width, "Local audio/media source (max 64 MiB)");
        audio_path_input_ = new Fl_Input(media_data_x, views_y + 117, media_path_width, 28);
        audio_path_input_->maximum_size(static_cast<int>(kMaximumPathBytes));
        choose_audio_button_ = make_button(media_data_x + media_path_width + 8,
                                           views_y + 116, 142, "Choose audio file");
        make_caption(media_data_x, views_y + 158, media_path_width, "Local video source (max 8 GiB)");
        video_path_input_ = new Fl_Input(media_data_x, views_y + 180, media_path_width, 28);
        video_path_input_->maximum_size(static_cast<int>(kMaximumPathBytes));
        choose_video_button_ = make_button(media_data_x + media_path_width + 8,
                                           views_y + 179, 142, "Choose video file");
        analyze_media_button_ = make_button(media_data_x, views_y + 221, 176,
                                            "Extract events and diagnose", true);
        auto* media_limits = new Fl_Box(media_data_x, views_y + 263, full - 24, 91,
            "Limits and interpretation: decoded PCM is capped at 20 million float samples and ten minutes; RGB frames are reduced to 32 × 32 before matching, with at most 2,400 samples and 1,000 detected candidates per track. Short transients between video samples, stream start offsets, cuts, exposure changes, music beats, camera motion, and extra or missing events can shift or falsely support a match. Candidate coverage, confidence, and repeated-pattern ambiguity appear on Event Matches; inspect those results before using the diagnoser's suggestions.");
        media_limits->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        media_limits->labelsize(11);
        media_page_->end();

        report_page_ = new Fl_Group(left, views_y + 24, full, views_height - 24, "Diagnosis");
        report_page_->begin();
        summary_ = new Fl_Box(left + 12, views_y + 30, full - 24, 120,
            "No report yet. Run an analysis of caller-supplied evidence.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(12);
        findings_ = new Fl_Hold_Browser(left + 12, views_y + 156, full - 24,
                                        std::max(90, views_height - 258));
        findings_->textsize(12);
        findings_->callback(finding_callback, this);
        previous_button_ = make_button(left + 12, views_y + views_height - 91, 120, "Previous page");
        next_button_ = make_button(left + 142, views_y + views_height - 91, 120, "Next page");
        previous_button_->deactivate();
        next_button_->deactivate();
        page_status_ = new Fl_Box(left + 274, views_y + views_height - 91,
                                  std::max(100, full - 300), 31, "No findings to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_status_->labelsize(11);
        detail_ = new Fl_Box(left + 12, views_y + views_height - 54, full - 24, 42,
            "No finding selected. All numeric input values are caller-supplied evidence.");
        detail_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        detail_->labelsize(11);
        report_page_->end();

        event_page_ = new Fl_Group(left, views_y + 24, full, views_height - 24, "Event Matches");
        event_page_->begin();
        event_summary_ = new Fl_Box(left + 12, views_y + 30, full - 24, 128,
            "No automatic media event extraction has been run. This tab reports matched pairs, Candidate coverage, confidence, alternate-offset score, residuals, and timing uncertainty. Music, cuts, flashes, exposure changes, and camera movement can produce false matches.");
        event_summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        event_summary_->labelsize(12);
        event_matches_ = new Fl_Hold_Browser(left + 12, views_y + 166, full - 24,
                                             std::max(90, views_height - 268));
        event_matches_->textsize(11);
        event_page_->end();
        views_->end();
        page_->end();
        parent_tabs_->end();

        bind(analyze_button_, Action::analyze, 0U);
        bind(choose_audio_button_, Action::choose_audio_file, 1U);
        bind(choose_video_button_, Action::choose_video_file, 2U);
        bind(analyze_media_button_, Action::analyze_media, 3U);
        bind(cancel_button_, Action::cancel, 4U);
        bind(previous_button_, Action::previous_page, 5U);
        bind(next_button_, Action::next_page, 6U);
    }

    void set_status(std::string_view message) {
        const auto safe = message.substr(0U, 1024U);
        status_->copy_label(std::string(safe).c_str());
    }

    void choose_media_file(bool choose_audio) {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title(choose_audio ? "Choose a local audio source" : "Choose a local video source");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.options(0);
        chooser.filter(choose_audio
            ? "Audio/media files\t*.{wav,wave,mp3,m4a,aac,flac,ogg,opus,mp4,mkv,mov,webm}\nAll files\t*"
            : "Video/media files\t*.{mp4,m4v,mov,mkv,webm,avi,ts}\nAll files\t*");
        if (chooser.show() != 0) {
            if (chooser.error() != 0) set_status("The local media file picker could not open.");
            return;
        }
        const char* selected_path = chooser.filename();
        if (selected_path == nullptr || selected_path[0] == '\0') return;
        const std::string selected(selected_path);
        if (!path_from_utf8(selected)) {
            set_status("The selected media path is invalid or exceeds the path limit.");
            return;
        }
        (choose_audio ? audio_path_input_ : video_path_input_)->value(selected.c_str());
        set_status(choose_audio ? "Audio source selected. Choose a local video source to continue."
                                : "Video source selected. Choose a local audio source to continue.");
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy) {
            analyze_button_->deactivate();
            choose_audio_button_->deactivate();
            choose_video_button_->deactivate();
            analyze_media_button_->deactivate();
            cancel_button_->activate();
            alignment_input_->deactivate();
            audio_timestamps_input_->deactivate();
            video_timestamps_input_->deactivate();
            audio_path_input_->deactivate();
            video_path_input_->deactivate();
            correction_target_->deactivate();
            for (auto* input : numeric_) input->deactivate();
            findings_->deactivate();
            event_matches_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
        } else {
            analyze_button_->activate();
            choose_audio_button_->activate();
            choose_video_button_->activate();
            analyze_media_button_->activate();
            cancel_button_->deactivate();
            alignment_input_->activate();
            audio_timestamps_input_->activate();
            video_timestamps_input_->activate();
            audio_path_input_->activate();
            video_path_input_->activate();
            correction_target_->activate();
            for (auto* input : numeric_) input->activate();
            findings_->activate();
            event_matches_->activate();
            update_page_controls();
        }
    }

    void analyze() {
        if (busy_) return;
        const auto evidence = capture_inputs(*alignment_input_, *audio_timestamps_input_,
                                             *video_timestamps_input_, numeric_, *correction_target_);
        if (evidence.alignment_rows.size() > kMaximumAlignmentTextBytes ||
            evidence.audio_timestamps.size() > kMaximumTimestampTextBytes ||
            evidence.video_timestamps.size() > kMaximumTimestampTextBytes) {
            set_status("One or more evidence fields exceed the displayed text size limit.");
            return;
        }
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        report_.reset();
        event_report_.reset();
        page_index_ = 0U;
        findings_->clear();
        event_matches_->clear();
        event_summary_->copy_label("No automatic media event extraction was used. This diagnosis uses only the manually entered evidence.");
        summary_->copy_label("Parsing the supplied evidence and running bounded diagnostics. No media is opened or changed.");
        detail_->copy_label("Analysis uses only the values entered in the Evidence tab.");
        views_->value(report_page_);
        set_status("Analyzing the manually entered timing evidence only.");
        set_busy(true);
        try {
            worker_ = std::jthread([this, evidence, token](std::stop_token thread_stop) {
                Completion completion;
                try {
                    sync::AudioVideoSyncInput input;
                    sync::AudioVideoSyncOptions options;
                    if (auto error = parse_evidence(evidence, input, options, token)) {
                        completion.error = std::move(*error);
                    } else {
                        auto result = sync::diagnose_audio_video_sync(input, options, token);
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&result)) {
                            completion.error = *failure;
                        } else {
                            completion.report = std::get<sync::AudioVideoSyncReport>(std::move(result));
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Synchronization diagnosis stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Synchronization diagnosis stopped after an internal processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                        "Synchronization diagnosis was cancelled. No partial report is shown.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local analysis worker could not be started.");
        }
    }

    void analyze_media() {
        if (busy_) return;
        const auto sources = capture_media_inputs(*audio_path_input_, *video_path_input_,
                                                  *correction_target_);
        const auto audio_path = path_from_utf8(sources.audio_path);
        const auto video_path = path_from_utf8(sources.video_path);
        if (!audio_path || !video_path) {
            set_status("Choose both a valid local audio path and a valid local video path.");
            return;
        }
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        report_.reset();
        event_report_.reset();
        page_index_ = 0U;
        findings_->clear();
        event_matches_->clear();
        event_summary_->copy_label("Reading and decoding selected local media. No source files are modified.");
        summary_->copy_label("The workspace is decoding bounded audio/video evidence and matching candidate events.");
        detail_->copy_label("Candidate events are heuristics. Inspect Event Matches for coverage, confidence, ambiguity, and timing limits.");
        views_->value(event_page_);
        set_status("Decoding audio and sampling video locally at 250 ms intervals. This can take time; cancellation is available.");
        set_busy(true);
        try {
            worker_ = std::jthread([this, audio_path = *audio_path, video_path = *video_path,
                                   correct_audio = sources.correct_audio, token](std::stop_token thread_stop) {
                Completion completion;
                try {
                    completion = analyze_media_sources(audio_path, video_path, correct_audio, token);
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Audio/video media analysis stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Audio/video media analysis stopped after an internal processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.event_report.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                        "Audio/video media analysis was cancelled. No partial report is shown.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local media analysis worker could not be started.");
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::analyze:
            analyze();
            break;
        case Action::choose_audio_file:
            choose_media_file(true);
            break;
        case Action::choose_video_file:
            choose_media_file(false);
            break;
        case Action::analyze_media:
            analyze_media();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The analysis is stopping.");
            }
            break;
        case Action::previous_page:
            if (!busy_ && page_index_ > 0U) { --page_index_; render_page(); }
            break;
        case Action::next_page:
            if (!busy_ && page_index_ + 1U < page_count()) { ++page_index_; render_page(); }
            break;
        }
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        if (!report_ || report_->findings.empty()) return 0U;
        return (report_->findings.size() + kPageSize - 1U) / kPageSize;
    }

    void update_page_controls() {
        const auto pages = page_count();
        if (busy_ || pages == 0U) {
            previous_button_->deactivate();
            next_button_->deactivate();
            page_status_->copy_label("No findings to review.");
            return;
        }
        if (page_index_ == 0U) previous_button_->deactivate(); else previous_button_->activate();
        if (page_index_ + 1U >= pages) next_button_->deactivate(); else next_button_->activate();
        const auto first = page_index_ * kPageSize + 1U;
        const auto last = std::min(report_->findings.size(), first + kPageSize - 1U);
        const auto label = "Showing findings " + std::to_string(first) + "–" +
            std::to_string(last) + " of " + std::to_string(report_->findings.size());
        page_status_->copy_label(label.c_str());
    }

    [[nodiscard]] std::string finding_label(std::size_t index) const {
        if (!report_ || index >= report_->findings.size()) return {};
        const auto& finding = report_->findings[index];
        std::string label = "#" + std::to_string(index + 1U) + "  [";
        label.append(sync::to_string(finding.severity)).append("]  ");
        label.append(sync::to_string(finding.kind));
        if (finding.stream) label.append("  ").append(sync::to_string(*finding.stream));
        if (finding.timestamp_index) label.append("  item ").append(std::to_string(*finding.timestamp_index));
        return label;
    }

    void render_page() {
        findings_->clear();
        if (!report_) {
            detail_->copy_label("No report is available.");
            update_page_controls();
            return;
        }
        const auto first = page_index_ * kPageSize;
        const auto last = std::min(report_->findings.size(), first + kPageSize);
        for (std::size_t index = first; index < last; ++index) {
            const auto label = finding_label(index);
            findings_->add(label.c_str());
        }
        findings_->value(0);
        if (report_->findings.empty()) {
            detail_->copy_label("No findings were emitted. Review the summary and evidence completeness before drawing conclusions.");
        } else {
            detail_->copy_label("Select a finding for its measured value, reference threshold, and interpretation.");
        }
        update_page_controls();
    }

    void render_event_report() {
        event_matches_->clear();
        if (!event_report_) {
            event_summary_->copy_label(
                "No automatic media event extraction was used. The Diagnosis tab summarizes manually entered measurements.");
            return;
        }
        const auto& events = *event_report_;
        std::string summary = "Detected candidates: audio " + std::to_string(events.audio_events.size()) +
            ", video " + std::to_string(events.video_events.size()) + "; one-to-one pairs " +
            std::to_string(events.matched_events.size()) + ".\n";
        summary.append("Candidate coverage: audio ")
            .append(format_number(events.audio_candidate_coverage * 100.0, 4)).append("%, video ")
            .append(format_number(events.video_candidate_coverage * 100.0, 4)).append("%; combined confidence ")
            .append(format_number(events.confidence, 4)).append("; distinct alternate-offset score ")
            .append(format_number(events.ambiguity_score, 4)).append(" (1.0 is a tie).\n");
        summary.append("Ambiguous: ").append(events.ambiguous ? "yes" : "no")
            .append("; minimum event evidence met: ").append(events.sufficient_evidence ? "yes" : "no")
            .append("; median video − audio offset: ")
            .append(format_number(events.median_video_minus_audio_offset_ms)).append(" ms.\n");
        summary.append("Coverage counts only retained heuristic candidates. Sampling can miss brief motion; music, cuts, flashes, exposure changes, and camera movement can produce false matches.");
        event_summary_->copy_label(summary.c_str());

        for (std::size_t index = 0U; index < events.matched_events.size(); ++index) {
            const auto& matched = events.matched_events[index];
            std::string row = "#" + std::to_string(index + 1U) + "  audio " +
                std::to_string(matched.alignment.audio_time_ms) + " ms ↔ video " +
                std::to_string(matched.alignment.video_time_ms) + " ms | residual " +
                format_number(matched.absolute_offset_residual_ms, 3) + " ms | confidence " +
                format_number(matched.confidence, 3) + " | uncertainty ±" +
                format_number(matched.alignment.uncertainty_ms, 2) + " ms";
            event_matches_->add(row.c_str());
        }
        if (events.matched_events.empty()) {
            event_matches_->add("No event pairs met the configured matching tolerance.");
        }
    }

    void show_selected_finding() {
        if (!report_ || busy_) return;
        const int selected = findings_->value();
        if (selected <= 0) return;
        const auto index = page_index_ * kPageSize + static_cast<std::size_t>(selected - 1);
        if (index >= report_->findings.size()) return;
        const auto& finding = report_->findings[index];
        std::string detail = "Finding #" + std::to_string(index + 1U) + "\nKind: ";
        detail.append(sync::to_string(finding.kind));
        detail.append("\nSeverity: ").append(sync::to_string(finding.severity));
        detail.append("\nStream: ").append(finding.stream ? sync::to_string(*finding.stream) : "both / not applicable");
        if (finding.timestamp_index) detail.append("\nLater timestamp index: ").append(std::to_string(*finding.timestamp_index));
        if (finding.measured_value) detail.append("\nMeasured value: ").append(format_number(finding.measured_value));
        if (finding.reference_value) detail.append("\nReference threshold/cadence: ").append(format_number(finding.reference_value));
        detail.append("\n").append(finding.explanation);
        detail_->copy_label(detail.c_str());
    }

    [[nodiscard]] std::string summary_text(const sync::AudioVideoSyncReport& report) const {
        std::string text = "Evidence counts: " + std::to_string(report.alignment_sample_count) +
            " matched event(s), " + std::to_string(report.audio_timestamp_count) +
            " audio timestamp(s), " + std::to_string(report.video_timestamp_count) + " video timestamp(s).\n";
        text.append("Median video − audio offset: ").append(format_number(report.median_video_minus_audio_offset_ms))
            .append(" ms; fitted offset: ").append(format_number(report.fitted_video_minus_audio_offset_ms))
            .append(" ms; fitted drift: ").append(format_number(report.fitted_drift_ppm)).append(" ppm.\n");
        text.append("Reference time: ").append(format_number(report.reference_time_ms)).append(" ms; maximum caller uncertainty: ")
            .append(format_number(report.maximum_caller_uncertainty_ms)).append(" ms; residual MAD/RMS: ")
            .append(format_number(report.residual_median_absolute_deviation_ms)).append(" / ")
            .append(format_number(report.residual_root_mean_square_ms)).append(" ms.\n");
        text.append("Positive video − audio offset means the matched video event is later. Observed average rate is derived only from supplied video timestamps.\n");
        text.append("Observed average video rate: ").append(format_number(report.observed_average_video_frames_per_second))
            .append(" fps; cadence CV: ").append(format_number(report.video_frame_interval_coefficient_of_variation))
            .append("; frame-rate timestamp scale: ").append(format_number(report.frame_rate_timestamp_scale)).append(".\n");
        text.append("Drift estimate available: ").append(report.drift_estimate_available ? "yes" : "no");
        text.append("; variable-cadence complication: ").append(report.variable_frame_rate_complication_detected ? "yes" : "no");
        text.append("; frame-rate mismatch: ").append(report.frame_rate_mismatch_detected ? "yes" : "no");
        text.append("; timeline has duplicate/backward/gap findings: ")
            .append(report.timestamp_coverage_complete ? "no" : "yes");
        text.append("; findings omitted by core limit: ").append(std::to_string(report.findings_omitted));
        if (report.correction) {
            const auto& correction = *report.correction;
            text.append("\n\nCorrection suggestion for ").append(sync::to_string(correction.target))
                .append(": offset ").append(format_number(correction.offset_ms)).append(" ms and drift ")
                .append(format_number(correction.drift_ppm)).append(" ppm around ")
                .append(format_number(correction.reference_time_ms)).append(" ms.");
            if (correction.timestamp_scale) {
                text.append(" Apply timestamp scale ").append(format_number(correction.timestamp_scale))
                    .append(" independently.");
            }
            text.append("\nSuggested model: corrected_time = source_time + offset + (source_time − reference_time) × drift_ppm / 1,000,000.");
        } else {
            text.append("\nNo correction suggestion was produced from the supplied evidence.");
        }
        text.append("\n\nOffset, drift, cadence, and frame-rate results depend on time normalization and evidence quality. Automatically matched events are heuristic and can be false or ambiguous; irregular cadence alone does not prove true VFR.");
        return text;
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(result_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completed->error) {
            report_.reset();
            event_report_.reset();
            findings_->clear();
            event_matches_->clear();
            summary_->copy_label("No complete report is available.");
            event_summary_->copy_label("No complete media event report is available.");
            detail_->copy_label(completed->error->message.c_str());
            set_status("Analysis did not produce a complete report. No files were changed.");
            update_page_controls();
            return;
        }
        if (!completed->report) {
            report_.reset();
            event_report_.reset();
            findings_->clear();
            event_matches_->clear();
            summary_->copy_label("No complete report is available.");
            event_summary_->copy_label("No complete media event report is available.");
            detail_->copy_label("No report was produced. No files were changed.");
            set_status("Analysis produced no report.");
            update_page_controls();
            return;
        }
        report_ = std::move(completed->report);
        event_report_ = std::move(completed->event_report);
        page_index_ = 0U;
        summary_->copy_label(summary_text(*report_).c_str());
        render_event_report();
        if (report_->findings_omitted != 0U) {
            set_status("Diagnosis completed, but " + std::to_string(report_->findings_omitted) +
                       " finding(s) were omitted by the core report limit.");
        } else if (!report_->timestamp_coverage_complete) {
            set_status("Diagnosis complete. Supplied timestamps include duplicate, backward, or unexpectedly gapped intervals.");
        } else if (event_report_ && event_report_->ambiguous) {
            set_status("Diagnosis completed with a repeated-pattern ambiguity. Review candidate matches before using any correction suggestion.");
        } else if (event_report_ && !event_report_->sufficient_evidence) {
            set_status("Diagnosis completed, but the automatic match has too few paired events for confident offset/drift review.");
        } else {
            set_status(event_report_ ? "Automatic event matching and diagnosis completed. Review candidate coverage and limits before using suggestions."
                                     : "Diagnosis complete from manually entered evidence only. No media was read or changed.");
        }
        render_page();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Tabs* views_{};
    Fl_Group* evidence_page_{};
    Fl_Group* media_page_{};
    Fl_Group* report_page_{};
    Fl_Group* event_page_{};
    Fl_Button* analyze_button_{};
    Fl_Button* choose_audio_button_{};
    Fl_Button* choose_video_button_{};
    Fl_Button* analyze_media_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Multiline_Input* alignment_input_{};
    Fl_Multiline_Input* audio_timestamps_input_{};
    Fl_Multiline_Input* video_timestamps_input_{};
    Fl_Input* audio_path_input_{};
    Fl_Input* video_path_input_{};
    std::array<Fl_Input*, 11U> numeric_{};
    Fl_Choice* correction_target_{};
    Fl_Hold_Browser* findings_{};
    Fl_Hold_Browser* event_matches_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Box* event_summary_{};
    Fl_Box* page_status_{};
    Fl_Box* detail_{};
    std::array<ActionContext, 7U> contexts_{};
    std::optional<sync::AudioVideoSyncReport> report_;
    std::optional<sync::AudioVideoSyncEventMatchReport> event_report_;
    std::size_t page_index_{};
    bool busy_{};
    std::stop_source cancellation_;
    std::jthread worker_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
};

AudioVideoSyncDiagnoserWorkspace::AudioVideoSyncDiagnoserWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

AudioVideoSyncDiagnoserWorkspace::~AudioVideoSyncDiagnoserWorkspace() = default;

} // namespace nudglet::desktop
