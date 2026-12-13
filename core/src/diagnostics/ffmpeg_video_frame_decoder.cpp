// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/ffmpeg_video_frame_decoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kMaximumPacketsPerRequest = 1'000'000U;
constexpr std::size_t kMaximumDecodedFramesPerRequest = 1'000'000U;
constexpr std::size_t kMaximumTotalPacketsPerSession = 10'000'000U;
constexpr std::size_t kMaximumTotalDecodedFramesPerSession = 10'000'000U;
constexpr std::uint64_t kMaximumInputBytes = 64ULL << 30U;
constexpr std::uint64_t kMaximumProbeBytes = 32ULL << 20U;
constexpr std::int64_t kMaximumAnalyzeDurationUs = 10LL * AV_TIME_BASE;
constexpr AVRational kMillisecondsTimeBase{1, 1'000};

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] std::string av_error_message(int error_code) {
    std::array<char, AV_ERROR_MAX_STRING_SIZE> buffer{};
    if (av_strerror(error_code, buffer.data(), buffer.size()) < 0) {
        return "unknown FFmpeg error";
    }
    return buffer.data();
}

[[nodiscard]] OperationError ffmpeg_failure(int error_code, std::string_view operation) {
    if (error_code == AVERROR_EXIT) {
        return failure(OperationErrorCode::cancelled, std::string(operation) + " was cancelled.");
    }
    const auto code = (error_code == AVERROR_DECODER_NOT_FOUND || error_code == AVERROR_STREAM_NOT_FOUND)
        ? OperationErrorCode::unsupported : OperationErrorCode::io_error;
    return failure(code, std::string(operation) + " failed: " + av_error_message(error_code));
}

[[nodiscard]] std::string filesystem_path_utf8(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto path_bytes = path.u8string();
    return std::string(reinterpret_cast<const char*>(path_bytes.data()), path_bytes.size());
#else
    return path.string();
#endif
}

[[nodiscard]] bool looks_like_network_location(const std::filesystem::path& path) {
    // UNC paths (including Windows extended UNC paths) and implementation-defined
    // POSIX double-slash roots can address remote files despite using file:// IO.
#if defined(_WIN32)
    const auto& native_path = path.native();
    return native_path.size() >= 2U &&
           (native_path[0] == L'\\' || native_path[0] == L'/') &&
           (native_path[1] == L'\\' || native_path[1] == L'/');
#else
    return path.native().starts_with("//");
#endif
}

[[nodiscard]] int interrupt_on_stop(void* opaque) noexcept {
    const auto* token = static_cast<const std::stop_token*>(opaque);
    return token != nullptr && token->stop_requested() ? 1 : 0;
}

class InterruptScope final {
  public:
    InterruptScope(AVFormatContext* format, const std::stop_token& cancellation) noexcept
        : format_(format), previous_(format->interrupt_callback) {
        format_->interrupt_callback.callback = interrupt_on_stop;
        format_->interrupt_callback.opaque = const_cast<std::stop_token*>(&cancellation);
    }

    ~InterruptScope() {
        format_->interrupt_callback = previous_;
    }

    InterruptScope(const InterruptScope&) = delete;
    InterruptScope& operator=(const InterruptScope&) = delete;

  private:
    AVFormatContext* format_;
    AVIOInterruptCB previous_;
};

struct FrameDeleter {
    void operator()(AVFrame* frame) const noexcept {
        av_frame_free(&frame);
    }
};

struct SwsDeleter {
    void operator()(SwsContext* context) const noexcept {
        sws_freeContext(context);
    }
};

[[nodiscard]] bool same_input_path(const std::filesystem::path& left,
                                   const std::filesystem::path& right) {
    std::error_code error;
    const auto absolute_left = std::filesystem::absolute(left, error).lexically_normal();
    if (error) {
        return left.lexically_normal() == right.lexically_normal();
    }
    const auto absolute_right = std::filesystem::absolute(right, error).lexically_normal();
    if (error) {
        return left.lexically_normal() == right.lexically_normal();
    }
    return absolute_left == absolute_right;
}

class FfmpegVideoSession final {
  public:
    FfmpegVideoSession() = default;
    ~FfmpegVideoSession() {
        close_locked();
    }

    [[nodiscard]] OperationResult<VideoFrameMetadata> probe(const std::filesystem::path& path,
                                                             std::uint64_t maximum_input_bytes,
                                                             std::stop_token cancellation) {
        std::lock_guard lock(mutex_);
        close_locked();
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Video probing was cancelled.");
        }
        if (looks_like_network_location(path)) {
            return failure(OperationErrorCode::invalid_input,
                           "The FFmpeg backend accepts only an ordinary local filesystem path; network locations are not supported.");
        }
        std::error_code absolute_error;
        const auto absolute_path = std::filesystem::absolute(path, absolute_error).lexically_normal();
        if (absolute_error || !absolute_path.is_absolute() || looks_like_network_location(absolute_path)) {
            return failure(OperationErrorCode::invalid_input,
                           "The FFmpeg backend accepts only an ordinary local filesystem path; network locations are not supported.");
        }
        const auto file_check = check_local_input(absolute_path, maximum_input_bytes);
        if (std::holds_alternative<OperationError>(file_check)) {
            return std::get<OperationError>(file_check);
        }

        const auto path_utf8 = filesystem_path_utf8(absolute_path);
        if (path_utf8.empty() || path_utf8.find('\0') != std::string::npos) {
            return failure(OperationErrorCode::invalid_input, "The video path is not a valid local filesystem path.");
        }
        input_path_ = absolute_path;
        input_url_ = path_utf8;
        format_ = avformat_alloc_context();
        if (format_ == nullptr) {
            return failure(OperationErrorCode::internal_error, "FFmpeg could not allocate a demuxer context.");
        }
        format_->probesize = static_cast<std::int64_t>(std::min(maximum_input_bytes, kMaximumProbeBytes));
        format_->max_analyze_duration = kMaximumAnalyzeDurationUs;
        format_->opaque = this;
        format_->io_open = open_local_io;
        format_->interrupt_callback.callback = interrupt_on_stop;
        format_->interrupt_callback.opaque = &cancellation;
        AVDictionary* open_options = nullptr;
        int result = av_dict_set(&open_options, "protocol_whitelist", "file", 0);
        if (result < 0) {
            av_dict_free(&open_options);
            close_locked();
            return failure(OperationErrorCode::internal_error, "FFmpeg could not restrict video input protocols.");
        }
        result = avformat_open_input(&format_, input_url_.c_str(), nullptr, &open_options);
        av_dict_free(&open_options);
        if (format_ != nullptr) {
            format_->interrupt_callback = {};
        }
        if (external_reference_blocked_) {
            auto error = external_reference_failure();
            close_locked();
            return error;
        }
        if (result < 0) {
            auto error = operation_failure(result, "Opening the video container");
            close_locked();
            return error;
        }
        if (format_ == nullptr) {
            return failure(OperationErrorCode::internal_error, "FFmpeg did not retain its demuxer context.");
        }
        {
            InterruptScope interrupt_scope(format_, cancellation);
            result = avformat_find_stream_info(format_, nullptr);
        }
        if (external_reference_blocked_) {
            auto error = external_reference_failure();
            close_locked();
            return error;
        }
        if (result < 0) {
            auto error = operation_failure(result, "Reading video stream information");
            close_locked();
            return error;
        }
        if (cancellation.stop_requested()) {
            close_locked();
            return failure(OperationErrorCode::cancelled, "Video probing was cancelled.");
        }

        stream_index_ = av_find_best_stream(format_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (stream_index_ < 0) {
            auto error = ffmpeg_failure(stream_index_, "Finding a decodable video stream");
            close_locked();
            return error;
        }
        stream_ = format_->streams[stream_index_];
        if (stream_->codecpar == nullptr || stream_->time_base.num <= 0 || stream_->time_base.den <= 0) {
            close_locked();
            return failure(OperationErrorCode::unsupported, "The selected video stream has invalid codec parameters or timestamps.");
        }
        const AVCodec* codec = avcodec_find_decoder(stream_->codecpar->codec_id);
        if (codec == nullptr) {
            close_locked();
            return failure(OperationErrorCode::unsupported, "The FFmpeg build has no decoder for this video codec.");
        }
        codec_ = avcodec_alloc_context3(codec);
        if (codec_ == nullptr) {
            close_locked();
            return failure(OperationErrorCode::internal_error, "FFmpeg could not allocate a video decoder context.");
        }
        result = avcodec_parameters_to_context(codec_, stream_->codecpar);
        if (result < 0) {
            auto error = ffmpeg_failure(result, "Loading video codec parameters");
            close_locked();
            return error;
        }
        codec_->max_pixels = static_cast<std::int64_t>(kVideoFrameHardMaximumFrameBytes / 3U);
        codec_->thread_count = 4;
        result = avcodec_open2(codec_, codec, nullptr);
        if (result < 0) {
            auto error = ffmpeg_failure(result, "Opening the video codec");
            close_locked();
            return error;
        }
        packet_ = av_packet_alloc();
        frame_ = av_frame_alloc();
        if (packet_ == nullptr || frame_ == nullptr) {
            close_locked();
            return failure(OperationErrorCode::internal_error, "FFmpeg could not allocate frame decode buffers.");
        }

        auto duration = format_->duration;
        if (duration == AV_NOPTS_VALUE && stream_->duration != AV_NOPTS_VALUE) {
            duration = av_rescale_q(stream_->duration, stream_->time_base, AV_TIME_BASE_Q);
        }
        if (duration <= 0 || duration == AV_NOPTS_VALUE) {
            close_locked();
            return failure(OperationErrorCode::unsupported, "The video has no usable duration or timestamp time base.");
        }
        const auto duration_ms = av_rescale_q(duration, AV_TIME_BASE_Q, kMillisecondsTimeBase);
        if (duration_ms <= 0 || static_cast<std::uint64_t>(duration_ms) > kVideoFrameHardMaximumDurationMs) {
            close_locked();
            return failure(OperationErrorCode::invalid_input, "The video duration exceeds the supported seven-day limit.");
        }
        const auto width = codec_->width > 0 ? codec_->width : stream_->codecpar->width;
        const auto height = codec_->height > 0 ? codec_->height : stream_->codecpar->height;
        if (width <= 0 || height <= 0 || width > 65'536 || height > 65'536) {
            close_locked();
            return failure(OperationErrorCode::unsupported, "The video stream does not provide bounded frame dimensions.");
        }

        metadata_.duration_ms = static_cast<std::uint64_t>(duration_ms);
        metadata_.width = static_cast<std::uint32_t>(width);
        metadata_.height = static_cast<std::uint32_t>(height);
        metadata_.container_format = format_->iformat != nullptr && format_->iformat->name != nullptr
            ? format_->iformat->name : "unknown";
        const char* codec_name = avcodec_get_name(stream_->codecpar->codec_id);
        metadata_.video_codec = codec_name != nullptr ? codec_name : "unknown";
        has_metadata_ = true;
        return metadata_;
    }

    [[nodiscard]] OperationResult<VideoFrame> decode(const std::filesystem::path& path,
                                                      std::uint64_t timestamp_ms,
                                                      const VideoFrameDecodeLimits& limits,
                                                      std::stop_token cancellation) {
        std::lock_guard lock(mutex_);
        if (!has_metadata_ || format_ == nullptr || codec_ == nullptr || stream_ == nullptr ||
            !same_input_path(path, input_path_)) {
            return failure(OperationErrorCode::invalid_input, "Probe this decoder with the same video file before requesting frames.");
        }
        if (external_reference_blocked_) {
            return external_reference_failure();
        }
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Video frame decoding was cancelled.");
        }
        if (timestamp_ms >= metadata_.duration_ms || limits.maximum_frame_bytes == 0U ||
            limits.maximum_frame_bytes > kVideoFrameHardMaximumFrameBytes ||
            limits.maximum_width == 0U || limits.maximum_height == 0U) {
            return failure(OperationErrorCode::invalid_input, "The requested frame time or decode limits are invalid.");
        }
        const auto maximum_pixels_by_dimensions = static_cast<std::uint64_t>(limits.maximum_width) * limits.maximum_height;
        const auto maximum_pixels = std::min<std::uint64_t>(limits.maximum_frame_bytes / 3U,
                                                            maximum_pixels_by_dimensions);
        if (maximum_pixels == 0U) {
            return failure(OperationErrorCode::invalid_input, "The configured RGB24 frame limit is too small for one pixel.");
        }
        codec_->max_pixels = static_cast<std::int64_t>(std::min<std::uint64_t>(
            maximum_pixels, static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())));

        const auto target_offset = av_rescale_q(static_cast<std::int64_t>(timestamp_ms),
                                                kMillisecondsTimeBase, stream_->time_base);
        auto target_timestamp = target_offset;
        if (stream_->start_time != AV_NOPTS_VALUE) {
            if ((stream_->start_time > 0 && target_timestamp > std::numeric_limits<std::int64_t>::max() - stream_->start_time) ||
                (stream_->start_time < 0 && target_timestamp < std::numeric_limits<std::int64_t>::min() - stream_->start_time)) {
                return failure(OperationErrorCode::invalid_input, "The requested timestamp overflows the stream time base.");
            }
            target_timestamp += stream_->start_time;
        }
        int result = 0;
        {
            InterruptScope interrupt_scope(format_, cancellation);
            result = av_seek_frame(format_, stream_index_, target_timestamp, AVSEEK_FLAG_BACKWARD);
        }
        if (external_reference_blocked_) {
            return external_reference_failure();
        }
        if (result < 0) {
            return operation_failure(result, "Seeking to the requested video time");
        }
        avcodec_flush_buffers(codec_);
        av_packet_unref(packet_);
        av_frame_unref(frame_);
        std::unique_ptr<AVFrame, FrameDeleter> previous(av_frame_alloc());
        if (previous == nullptr) {
            return failure(OperationErrorCode::internal_error, "FFmpeg could not allocate a seek reference frame.");
        }
        std::optional<std::uint64_t> previous_timestamp;
        bool demux_eof = false;
        bool flush_sent = false;
        bool packet_pending = false;
        std::size_t packets_read = 0U;
        std::size_t frames_decoded = 0U;

        for (;;) {
            if (cancellation.stop_requested()) {
                return failure(OperationErrorCode::cancelled, "Video frame decoding was cancelled.");
            }
            result = avcodec_receive_frame(codec_, frame_);
            if (result == 0) {
                if (++frames_decoded > kMaximumDecodedFramesPerRequest) {
                    return failure(OperationErrorCode::invalid_input, "Frame decoding exceeded its per-request work limit.");
                }
                if (++total_decoded_frames_ > kMaximumTotalDecodedFramesPerSession) {
                    return failure(OperationErrorCode::invalid_input, "Frame decoding exceeded its session-wide work limit.");
                }
                const auto decoded_timestamp = frame_timestamp_ms(frame_);
                if (!decoded_timestamp) {
                    av_frame_unref(frame_);
                    continue;
                }
                if (*decoded_timestamp > metadata_.duration_ms) {
                    av_frame_unref(frame_);
                    continue;
                }
                if (*decoded_timestamp >= timestamp_ms) {
                    const AVFrame* selected = frame_;
                    auto selected_timestamp = *decoded_timestamp;
                    if (previous_timestamp) {
                        const auto before_gap = timestamp_ms - *previous_timestamp;
                        const auto after_gap = *decoded_timestamp - timestamp_ms;
                        if (before_gap <= after_gap) {
                            selected = previous.get();
                            selected_timestamp = *previous_timestamp;
                        }
                    }
                    return convert_to_rgb24(selected, selected_timestamp, limits);
                }
                av_frame_unref(previous.get());
                result = av_frame_ref(previous.get(), frame_);
                av_frame_unref(frame_);
                if (result < 0) {
                    return ffmpeg_failure(result, "Retaining the preceding video frame");
                }
                previous_timestamp = *decoded_timestamp;
                continue;
            }
            if (result == AVERROR_EOF) {
                if (previous_timestamp) {
                    return convert_to_rgb24(previous.get(), *previous_timestamp, limits);
                }
                return failure(OperationErrorCode::unsupported, "The video stream yielded no frame at or after the requested time.");
            }
            if (result != AVERROR(EAGAIN)) {
                return ffmpeg_failure(result, "Decoding a video frame");
            }

            if (packet_pending) {
                result = avcodec_send_packet(codec_, packet_);
                if (result == AVERROR(EAGAIN)) {
                    continue;
                }
                av_packet_unref(packet_);
                packet_pending = false;
                if (result < 0) {
                    return ffmpeg_failure(result, "Submitting a video packet to the decoder");
                }
                continue;
            }
            if (demux_eof) {
                if (flush_sent) {
                    return failure(OperationErrorCode::io_error, "The decoder stopped before returning a frame or reaching end of stream.");
                }
                result = avcodec_send_packet(codec_, nullptr);
                if (result == AVERROR(EAGAIN)) {
                    continue;
                }
                if (result < 0 && result != AVERROR_EOF) {
                    return ffmpeg_failure(result, "Flushing the video decoder");
                }
                flush_sent = true;
                continue;
            }

            {
                InterruptScope interrupt_scope(format_, cancellation);
                result = av_read_frame(format_, packet_);
            }
            if (external_reference_blocked_) {
                return external_reference_failure();
            }
            if (result == AVERROR_EOF) {
                demux_eof = true;
                continue;
            }
            if (result < 0) {
                return operation_failure(result, "Reading a video packet");
            }
            if (++packets_read > kMaximumPacketsPerRequest || ++total_packets_read_ > kMaximumTotalPacketsPerSession) {
                av_packet_unref(packet_);
                return failure(OperationErrorCode::invalid_input, "Frame decoding exceeded its per-request packet limit.");
            }
            if (packet_->stream_index != stream_index_) {
                av_packet_unref(packet_);
                continue;
            }
            packet_pending = true;
        }
    }

  private:
    [[nodiscard]] static int open_local_io(AVFormatContext* format,
                                           AVIOContext** io_context,
                                           const char* url,
                                           int flags,
                                           AVDictionary** options) noexcept {
        if (format == nullptr || io_context == nullptr || url == nullptr || format->opaque == nullptr) {
            return AVERROR(EINVAL);
        }
        auto* session = static_cast<FfmpegVideoSession*>(format->opaque);
        if (session->input_url_ != url || (flags & AVIO_FLAG_READ) == 0 || (flags & AVIO_FLAG_WRITE) != 0) {
            session->external_reference_blocked_ = true;
            return AVERROR(EACCES);
        }

        AVDictionary* local_options = nullptr;
        AVDictionary** effective_options = options;
        if (effective_options == nullptr) {
            effective_options = &local_options;
        }
        int result = av_dict_set(effective_options, "protocol_whitelist", "file", 0);
        if (result >= 0) {
            result = avio_open2(io_context, url, flags, &format->interrupt_callback, effective_options);
        }
        av_dict_free(&local_options);
        return result;
    }

    [[nodiscard]] static OperationError external_reference_failure() {
        return failure(OperationErrorCode::unsupported,
                       "External video references are disabled. This operation reads only the selected local video file; linked and network media are not supported.");
    }

    [[nodiscard]] OperationError operation_failure(int error_code, std::string_view operation) const {
        if (external_reference_blocked_) {
            return external_reference_failure();
        }
        return ffmpeg_failure(error_code, operation);
    }

    [[nodiscard]] static OperationResult<bool> check_local_input(const std::filesystem::path& path,
                                                                  std::uint64_t maximum_bytes) {
        if (maximum_bytes == 0U || maximum_bytes > kMaximumInputBytes) {
            return failure(OperationErrorCode::invalid_input, "The configured video input byte limit is outside supported bounds.");
        }
        std::error_code error;
        const auto status = std::filesystem::symlink_status(path, error);
        if (error) {
            const auto code = error == std::errc::no_such_file_or_directory
                ? OperationErrorCode::not_found : OperationErrorCode::io_error;
            return failure(code, "Could not inspect the local video input path.");
        }
        if (std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
            return failure(OperationErrorCode::invalid_input, "The FFmpeg backend accepts only ordinary local files, not symlinks or devices.");
        }
        const auto size = std::filesystem::file_size(path, error);
        if (error) {
            return failure(OperationErrorCode::io_error, "Could not read the local video input size.");
        }
        if (size > maximum_bytes) {
            return failure(OperationErrorCode::invalid_input, "The local video input exceeds its configured byte limit.");
        }
        return true;
    }

    [[nodiscard]] std::optional<std::uint64_t> frame_timestamp_ms(const AVFrame* frame) const noexcept {
        auto timestamp = frame->best_effort_timestamp;
        if (timestamp == AV_NOPTS_VALUE) {
            timestamp = frame->pts;
        }
        if (timestamp == AV_NOPTS_VALUE) {
            return std::nullopt;
        }
        if (stream_->start_time != AV_NOPTS_VALUE) {
            if ((stream_->start_time > 0 && timestamp < std::numeric_limits<std::int64_t>::min() + stream_->start_time) ||
                (stream_->start_time < 0 && timestamp > std::numeric_limits<std::int64_t>::max() + stream_->start_time)) {
                return std::nullopt;
            }
            timestamp -= stream_->start_time;
        }
        const auto milliseconds = av_rescale_q(timestamp, stream_->time_base, kMillisecondsTimeBase);
        if (milliseconds <= 0) {
            return 0U;
        }
        return static_cast<std::uint64_t>(milliseconds);
    }

    [[nodiscard]] OperationResult<VideoFrame> convert_to_rgb24(const AVFrame* source,
                                                                std::uint64_t timestamp_ms,
                                                                const VideoFrameDecodeLimits& limits) const {
        if (source->width <= 0 || source->height <= 0 ||
            static_cast<std::uint32_t>(source->width) > limits.maximum_width ||
            static_cast<std::uint32_t>(source->height) > limits.maximum_height) {
            return failure(OperationErrorCode::invalid_input, "The decoded frame dimensions exceed configured limits.");
        }
        const auto width = static_cast<std::uint32_t>(source->width);
        const auto height = static_cast<std::uint32_t>(source->height);
        const auto byte_count = static_cast<std::uint64_t>(width) * height * 3U;
        if (byte_count == 0U || byte_count > limits.maximum_frame_bytes ||
            byte_count > std::numeric_limits<std::size_t>::max() || width > static_cast<std::uint32_t>(std::numeric_limits<int>::max() / 3)) {
            return failure(OperationErrorCode::invalid_input, "The decoded RGB24 frame exceeds configured byte limits.");
        }
        const auto pixel_format = static_cast<AVPixelFormat>(source->format);
        const auto* pixel_descriptor = av_pix_fmt_desc_get(pixel_format);
        if (pixel_descriptor == nullptr || (pixel_descriptor->flags & AV_PIX_FMT_FLAG_HWACCEL) != 0) {
            return failure(OperationErrorCode::unsupported, "This FFmpeg frame uses an unsupported hardware or unknown pixel format.");
        }
        std::unique_ptr<SwsContext, SwsDeleter> scaler(
            sws_getContext(source->width, source->height, pixel_format, source->width, source->height,
                           AV_PIX_FMT_RGB24, SWS_BILINEAR | SWS_ACCURATE_RND, nullptr, nullptr, nullptr));
        if (!scaler) {
            return failure(OperationErrorCode::unsupported, "FFmpeg cannot convert this decoded pixel format to RGB24.");
        }
        VideoFrame output;
        output.timestamp_ms = timestamp_ms;
        output.width = width;
        output.height = height;
        output.rgb24.resize(static_cast<std::size_t>(byte_count));
        std::array<const std::uint8_t*, AV_NUM_DATA_POINTERS> source_planes{};
        for (std::size_t plane = 0U; plane < source_planes.size(); ++plane) {
            source_planes[plane] = source->data[plane];
        }
        std::array<std::uint8_t*, 4U> destination_planes{};
        std::array<int, 4U> destination_linesizes{};
        destination_planes[0] = output.rgb24.data();
        destination_linesizes[0] = source->width * 3;
        const int converted_rows = sws_scale(scaler.get(), source_planes.data(), source->linesize, 0,
                                             source->height, destination_planes.data(), destination_linesizes.data());
        if (converted_rows != source->height) {
            return failure(OperationErrorCode::unsupported, "FFmpeg could not convert every row of the decoded frame.");
        }
        return output;
    }

    void close_locked() noexcept {
        av_packet_free(&packet_);
        av_frame_free(&frame_);
        avcodec_free_context(&codec_);
        avformat_close_input(&format_);
        stream_ = nullptr;
        stream_index_ = -1;
        has_metadata_ = false;
        total_packets_read_ = 0U;
        total_decoded_frames_ = 0U;
        external_reference_blocked_ = false;
        input_path_.clear();
        input_url_.clear();
        metadata_ = {};
    }

    std::mutex mutex_;
    AVFormatContext* format_{};
    AVCodecContext* codec_{};
    AVPacket* packet_{};
    AVFrame* frame_{};
    AVStream* stream_{};
    int stream_index_{-1};
    std::filesystem::path input_path_;
    std::string input_url_;
    VideoFrameMetadata metadata_;
    bool has_metadata_{};
    bool external_reference_blocked_{};
    std::size_t total_packets_read_{};
    std::size_t total_decoded_frames_{};
};

} // namespace

VideoFrameDecoder make_ffmpeg_video_frame_decoder() {
    auto session = std::make_shared<FfmpegVideoSession>();
    VideoFrameDecoder decoder;
    decoder.backend_name = "FFmpeg libavformat " + std::to_string(LIBAVFORMAT_VERSION_MAJOR) +
                           " / libavcodec " + std::to_string(LIBAVCODEC_VERSION_MAJOR);
    decoder.probe = [session](const std::filesystem::path& path, std::uint64_t maximum_input_bytes,
                              std::stop_token cancellation) -> OperationResult<VideoFrameMetadata> {
        try {
            return session->probe(path, maximum_input_bytes, cancellation);
        } catch (const std::exception&) {
            return failure(OperationErrorCode::internal_error, "Unexpected failure while probing the FFmpeg video input.");
        } catch (...) {
            return failure(OperationErrorCode::internal_error, "Unexpected failure while probing the FFmpeg video input.");
        }
    };
    decoder.decode_rgb24 = [session](const std::filesystem::path& path, std::uint64_t timestamp_ms,
                                     const VideoFrameDecodeLimits& limits, std::stop_token cancellation) -> OperationResult<VideoFrame> {
        try {
            return session->decode(path, timestamp_ms, limits, cancellation);
        } catch (const std::exception&) {
            return failure(OperationErrorCode::internal_error, "Unexpected failure while decoding an FFmpeg video frame.");
        } catch (...) {
            return failure(OperationErrorCode::internal_error, "Unexpected failure while decoding an FFmpeg video frame.");
        }
    };
    return decoder;
}

} // namespace nudglet::diagnostics
