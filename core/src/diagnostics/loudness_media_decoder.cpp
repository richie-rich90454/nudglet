// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/loudness_media_decoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libswresample/swresample.h>
}

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kAvioBufferBytes = 32U * 1024U;
constexpr std::size_t kMaximumProbeBytes = 8U << 20U;
constexpr std::int64_t kMaximumAnalyzeDurationUs = 5LL * AV_TIME_BASE;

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
    const auto code = error_code == AVERROR_DECODER_NOT_FOUND || error_code == AVERROR_STREAM_NOT_FOUND
                          ? OperationErrorCode::unsupported
                          : OperationErrorCode::io_error;
    return failure(code, std::string(operation) + " failed: " + av_error_message(error_code));
}

struct MemoryInput {
    std::span<const std::byte> bytes;
    std::size_t offset{};
    const std::stop_token* cancellation{};
};

[[nodiscard]] int read_memory(void* opaque, std::uint8_t* destination, int destination_size) noexcept {
    auto* input = static_cast<MemoryInput*>(opaque);
    if (input == nullptr || destination == nullptr || destination_size <= 0) {
        return AVERROR(EINVAL);
    }
    if (input->cancellation != nullptr && input->cancellation->stop_requested()) {
        return AVERROR_EXIT;
    }
    if (input->offset >= input->bytes.size()) {
        return AVERROR_EOF;
    }
    const auto count = std::min(static_cast<std::size_t>(destination_size),
                                input->bytes.size() - input->offset);
    std::memcpy(destination, input->bytes.data() + input->offset, count);
    input->offset += count;
    return static_cast<int>(count);
}

[[nodiscard]] std::int64_t seek_memory(void* opaque, std::int64_t offset, int whence) noexcept {
    auto* input = static_cast<MemoryInput*>(opaque);
    if (input == nullptr || input->bytes.size() > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max())) {
        return AVERROR(EINVAL);
    }
    if (input->cancellation != nullptr && input->cancellation->stop_requested()) {
        return AVERROR_EXIT;
    }
    if ((whence & AVSEEK_SIZE) != 0) {
        return static_cast<std::int64_t>(input->bytes.size());
    }
    whence &= ~AVSEEK_FORCE;
    std::int64_t base{};
    if (whence == SEEK_SET) {
        base = 0;
    } else if (whence == SEEK_CUR) {
        base = static_cast<std::int64_t>(input->offset);
    } else if (whence == SEEK_END) {
        base = static_cast<std::int64_t>(input->bytes.size());
    } else {
        return AVERROR(EINVAL);
    }
    const auto size = static_cast<std::int64_t>(input->bytes.size());
    if (offset >= 0) {
        if (offset > size - base) return AVERROR(EINVAL);
    } else {
        const auto magnitude = static_cast<std::uint64_t>(-(offset + 1)) + 1U;
        if (magnitude > static_cast<std::uint64_t>(base)) return AVERROR(EINVAL);
    }
    const auto target = base + offset;
    input->offset = static_cast<std::size_t>(target);
    return target;
}

[[nodiscard]] int reject_secondary_io(AVFormatContext*, AVIOContext**, const char*, int,
                                       AVDictionary**) noexcept {
    return AVERROR(EACCES);
}

struct FormatDeleter {
    void operator()(AVFormatContext* context) const noexcept {
        if (context != nullptr) avformat_close_input(&context);
    }
};

struct CodecDeleter {
    void operator()(AVCodecContext* context) const noexcept { avcodec_free_context(&context); }
};

struct PacketDeleter {
    void operator()(AVPacket* packet) const noexcept { av_packet_free(&packet); }
};

struct FrameDeleter {
    void operator()(AVFrame* frame) const noexcept { av_frame_free(&frame); }
};

struct ResamplerDeleter {
    void operator()(SwrContext* context) const noexcept { swr_free(&context); }
};

struct AvioDeleter {
    void operator()(AVIOContext* context) const noexcept {
        if (context != nullptr) avio_context_free(&context);
    }
};

[[nodiscard]] bool valid_options(const LoudnessMediaDecodeOptions& options) noexcept {
    return options.maximum_input_bytes > 0U &&
           options.maximum_input_bytes <= kLoudnessClippingAuditorMaximumInputBytes &&
           options.maximum_output_bytes >= sizeof(float) &&
           options.maximum_output_bytes <= kLoudnessMediaDecoderMaximumOutputBytes &&
           options.maximum_duration_ms > 0U &&
           options.maximum_duration_ms <= kLoudnessMediaDecoderMaximumDurationMs &&
           options.maximum_packets > 0U &&
           options.maximum_packets <= kLoudnessMediaDecoderMaximumPackets;
}

[[nodiscard]] std::optional<LoudnessChannelLayout> supported_layout(const AVChannelLayout& layout) noexcept {
    if (!av_channel_layout_check(&layout) || layout.nb_channels < 1 || layout.nb_channels > 6) {
        return std::nullopt;
    }
    std::array<AVChannel, 6U> channels{};
    for (int index = 0; index < layout.nb_channels; ++index) {
        channels[static_cast<std::size_t>(index)] = av_channel_layout_channel_from_index(&layout,
                                                                                         static_cast<unsigned int>(index));
        if (channels[static_cast<std::size_t>(index)] == AV_CHAN_NONE) return std::nullopt;
    }
    const auto is = [&](std::initializer_list<AVChannel> expected) {
        if (expected.size() != static_cast<std::size_t>(layout.nb_channels)) return false;
        return std::equal(expected.begin(), expected.end(), channels.begin());
    };
    const bool surround_pair = layout.nb_channels >= 4 &&
        ((channels[static_cast<std::size_t>(layout.nb_channels - 2)] == AV_CHAN_BACK_LEFT &&
          channels[static_cast<std::size_t>(layout.nb_channels - 1)] == AV_CHAN_BACK_RIGHT) ||
         (channels[static_cast<std::size_t>(layout.nb_channels - 2)] == AV_CHAN_SIDE_LEFT &&
          channels[static_cast<std::size_t>(layout.nb_channels - 1)] == AV_CHAN_SIDE_RIGHT));
    if (is({AV_CHAN_FRONT_CENTER})) return LoudnessChannelLayout::mono;
    if (is({AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT})) return LoudnessChannelLayout::stereo;
    if (is({AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT, AV_CHAN_FRONT_CENTER}))
        return LoudnessChannelLayout::surround_3_0;
    if (is({AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT, AV_CHAN_FRONT_CENTER, AV_CHAN_LOW_FREQUENCY}))
        return LoudnessChannelLayout::surround_3_1;
    if ((is({AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT, AV_CHAN_BACK_LEFT, AV_CHAN_BACK_RIGHT}) ||
         is({AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT, AV_CHAN_SIDE_LEFT, AV_CHAN_SIDE_RIGHT})))
        return LoudnessChannelLayout::quad;
    if (layout.nb_channels == 5 && surround_pair &&
        channels[0] == AV_CHAN_FRONT_LEFT && channels[1] == AV_CHAN_FRONT_RIGHT &&
        channels[2] == AV_CHAN_FRONT_CENTER)
        return LoudnessChannelLayout::surround_5_0;
    if (layout.nb_channels == 6 && surround_pair &&
        channels[0] == AV_CHAN_FRONT_LEFT && channels[1] == AV_CHAN_FRONT_RIGHT &&
        channels[2] == AV_CHAN_FRONT_CENTER && channels[3] == AV_CHAN_LOW_FREQUENCY)
        return LoudnessChannelLayout::surround_5_1;
    return std::nullopt;
}

[[nodiscard]] bool same_layout(const AVChannelLayout& left, const AVChannelLayout& right) noexcept {
    return av_channel_layout_compare(&left, &right) == 0;
}

[[nodiscard]] OperationResult<DecodedLoudnessMedia> decode_impl(
    std::span<const std::byte> bytes, const LoudnessMediaDecodeOptions& options,
    std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled, "Loudness media decoding was cancelled.");
    }
    if (!valid_options(options) || bytes.empty() || bytes.size() > options.maximum_input_bytes ||
        bytes.size() > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max())) {
        return failure(OperationErrorCode::invalid_input,
                       "The selected media bytes or configured decode limits are outside supported bounds.");
    }

    MemoryInput memory{bytes, 0U, &cancellation};
    auto* io_buffer = static_cast<std::uint8_t*>(av_malloc(kAvioBufferBytes));
    if (io_buffer == nullptr) {
        return failure(OperationErrorCode::internal_error, "FFmpeg could not allocate the bounded media input buffer.");
    }
    AVIOContext* raw_io = avio_alloc_context(io_buffer, static_cast<int>(kAvioBufferBytes), 0,
                                             &memory, read_memory, nullptr, seek_memory);
    if (raw_io == nullptr) {
        av_free(io_buffer);
        return failure(OperationErrorCode::internal_error, "FFmpeg could not create an in-memory media reader.");
    }
    std::unique_ptr<AVIOContext, AvioDeleter> io(raw_io);

    AVFormatContext* raw_format = avformat_alloc_context();
    if (raw_format == nullptr) {
        return failure(OperationErrorCode::internal_error, "FFmpeg could not allocate a media container context.");
    }
    raw_format->pb = io.get();
    raw_format->flags |= AVFMT_FLAG_CUSTOM_IO;
    raw_format->probesize = static_cast<std::int64_t>(std::min(bytes.size(), kMaximumProbeBytes));
    raw_format->max_analyze_duration = kMaximumAnalyzeDurationUs;
    raw_format->io_open = reject_secondary_io;
    AVFormatContext* opened_format = raw_format;
    const int open_result = avformat_open_input(&opened_format, nullptr, nullptr, nullptr);
    if (open_result < 0 || opened_format == nullptr) {
        if (opened_format != nullptr) avformat_close_input(&opened_format);
        return ffmpeg_failure(open_result, "Opening the selected in-memory media file");
    }
    std::unique_ptr<AVFormatContext, FormatDeleter> format(opened_format);
    const int stream_info_result = avformat_find_stream_info(format.get(), nullptr);
    if (stream_info_result < 0) {
        return ffmpeg_failure(stream_info_result, "Reading the selected media stream metadata");
    }
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled, "Loudness media decoding was cancelled.");
    }

    const int stream_index = av_find_best_stream(format.get(), AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (stream_index < 0) {
        return ffmpeg_failure(stream_index, "Finding an audio stream in the selected media file");
    }
    AVStream* stream = format->streams[stream_index];
    if (stream == nullptr || stream->codecpar == nullptr) {
        return failure(OperationErrorCode::unsupported, "The selected media audio stream has no usable codec parameters.");
    }
    const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    if (decoder == nullptr) {
        return failure(OperationErrorCode::unsupported, "This FFmpeg build has no decoder for the selected audio codec.");
    }
    std::unique_ptr<AVCodecContext, CodecDeleter> codec(avcodec_alloc_context3(decoder));
    if (codec == nullptr || avcodec_parameters_to_context(codec.get(), stream->codecpar) < 0) {
        return failure(OperationErrorCode::internal_error, "FFmpeg could not initialize the selected audio decoder.");
    }
    codec->thread_count = 2;
    codec->err_recognition = AV_EF_CAREFUL | AV_EF_EXPLODE;
    int result = avcodec_open2(codec.get(), decoder, nullptr);
    if (result < 0) return ffmpeg_failure(result, "Opening the selected audio decoder");
    if (codec->sample_rate < 8'000 || codec->sample_rate > 192'000 ||
        codec->sample_fmt == AV_SAMPLE_FMT_NONE || !av_channel_layout_check(&codec->ch_layout)) {
        return failure(OperationErrorCode::unsupported,
                       "The selected audio stream has a sample rate, sample format, or channel layout outside supported limits.");
    }
    const auto layout = supported_layout(codec->ch_layout);
    if (!layout) {
        return failure(OperationErrorCode::unsupported,
                       "The selected audio stream channel order is ambiguous or is not mono, stereo, 3.0, 3.1, quad, 5.0, or 5.1.");
    }
    if (stream->duration != AV_NOPTS_VALUE && stream->duration > 0 && stream->time_base.num > 0 &&
        stream->time_base.den > 0) {
        const auto duration_ms = av_rescale_q(stream->duration, stream->time_base, AVRational{1, 1'000});
        if (duration_ms > 0 && static_cast<std::uint64_t>(duration_ms) > options.maximum_duration_ms) {
            return failure(OperationErrorCode::invalid_input, "The selected audio stream exceeds the configured duration limit.");
        }
    }
    std::optional<std::uint64_t> expected_stream_frames;
    if (stream->duration != AV_NOPTS_VALUE && stream->duration > 0 && stream->time_base.num > 0 &&
        stream->time_base.den > 0) {
        const auto expected = av_rescale_q(stream->duration, stream->time_base,
                                           AVRational{1, codec->sample_rate});
        if (expected > 0) expected_stream_frames = static_cast<std::uint64_t>(expected);
    }

    AVChannelLayout output_layout{};
    if (av_channel_layout_copy(&output_layout, &codec->ch_layout) < 0) {
        return failure(OperationErrorCode::internal_error, "FFmpeg could not retain the exact selected channel order.");
    }
    SwrContext* raw_resampler = nullptr;
    const int resampler_result = swr_alloc_set_opts2(&raw_resampler, &output_layout, AV_SAMPLE_FMT_FLT,
                                                      codec->sample_rate, &codec->ch_layout,
                                                      codec->sample_fmt, codec->sample_rate, 0, nullptr);
    av_channel_layout_uninit(&output_layout);
    std::unique_ptr<SwrContext, ResamplerDeleter> resampler(raw_resampler);
    if (resampler_result < 0 || resampler == nullptr || swr_init(resampler.get()) < 0) {
        return failure(OperationErrorCode::unsupported,
                       "FFmpeg cannot convert the selected audio samples without changing their channel layout.");
    }

    std::unique_ptr<AVPacket, PacketDeleter> packet(av_packet_alloc());
    std::unique_ptr<AVFrame, FrameDeleter> frame(av_frame_alloc());
    if (packet == nullptr || frame == nullptr) {
        return failure(OperationErrorCode::internal_error, "FFmpeg could not allocate audio decode packets and frames.");
    }

    DecodedLoudnessMedia decoded;
    decoded.channel_layout = *layout;
    decoded.sample_rate_hz = static_cast<std::uint32_t>(codec->sample_rate);
    decoded.container_name = format->iformat != nullptr && format->iformat->name != nullptr
                                 ? format->iformat->name : "unknown";
    decoded.codec_name = avcodec_get_name(codec->codec_id);
    const auto channels = static_cast<std::size_t>(codec->ch_layout.nb_channels);
    const auto maximum_output_frames = std::min<std::uint64_t>(
        kLoudnessClippingAuditorMaximumFrames,
        static_cast<std::uint64_t>(options.maximum_output_bytes) / (channels * sizeof(float)));
    if (maximum_output_frames == 0U) {
        return failure(OperationErrorCode::invalid_input, "The decoded audio output limit is too small for one complete frame.");
    }

    const auto append_frame = [&](const AVFrame* decoded_frame) -> OperationResult<bool> {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Loudness media decoding was cancelled.");
        }
        if (decoded_frame == nullptr || decoded_frame->nb_samples <= 0 ||
            decoded_frame->format != codec->sample_fmt ||
            (decoded_frame->sample_rate > 0 && decoded_frame->sample_rate != codec->sample_rate)) {
            return failure(OperationErrorCode::unsupported,
                           "The selected audio stream changed sample properties while decoding; partial audio was discarded.");
        }
        if ((decoded_frame->flags & AV_FRAME_FLAG_CORRUPT) != 0 || decoded_frame->decode_error_flags != 0) {
            return failure(OperationErrorCode::unsupported,
                           "FFmpeg marked an audio frame as corrupt; partial audio was discarded.");
        }
        const AVChannelLayout& frame_layout = decoded_frame->ch_layout.nb_channels > 0
                                                  ? decoded_frame->ch_layout : codec->ch_layout;
        if (!same_layout(frame_layout, codec->ch_layout)) {
            return failure(OperationErrorCode::unsupported,
                           "The selected audio stream changed its channel order while decoding; partial audio was discarded.");
        }
        const int needed = swr_get_out_samples(resampler.get(), decoded_frame->nb_samples);
        if (needed < 0) {
            return failure(OperationErrorCode::unsupported, "FFmpeg could not bound a decoded audio frame.");
        }
        const auto current_frames = decoded.frame_count;
        if (static_cast<std::uint64_t>(needed) > maximum_output_frames - current_frames) {
            return failure(OperationErrorCode::invalid_input,
                           "Decoded audio exceeds the configured frame or output-memory limit; partial audio was discarded.");
        }
        if (current_frames + static_cast<std::uint64_t>(needed) >
            (options.maximum_duration_ms * decoded.sample_rate_hz) / 1'000U + 1U) {
            return failure(OperationErrorCode::invalid_input,
                           "Decoded audio exceeds the configured duration limit; partial audio was discarded.");
        }
        const auto needed_samples = static_cast<std::size_t>(needed) * channels;
        std::vector<float> converted(needed_samples);
        std::uint8_t* output_planes[1U]{reinterpret_cast<std::uint8_t*>(converted.data())};
        const int sample_frames = swr_convert(resampler.get(), output_planes, needed,
                                               const_cast<const std::uint8_t**>(decoded_frame->extended_data),
                                               decoded_frame->nb_samples);
        if (sample_frames < 0) {
            return failure(OperationErrorCode::unsupported, "FFmpeg could not convert the selected audio frame.");
        }
        const auto sample_count = static_cast<std::size_t>(sample_frames) * channels;
        if (sample_count > converted.size()) {
            return failure(OperationErrorCode::internal_error, "FFmpeg returned more audio samples than its output bound.");
        }
        const auto sample_bytes = sample_count * sizeof(float);
        if (sample_bytes > options.maximum_output_bytes - decoded.samples.size()) {
            return failure(OperationErrorCode::invalid_input,
                           "Decoded audio exceeds the configured output-memory limit; partial audio was discarded.");
        }
        decoded.samples.reserve(decoded.samples.size() + sample_bytes);
        for (std::size_t index = 0U; index < sample_count; ++index) {
            if ((index & 0x3FFFU) == 0U && cancellation.stop_requested()) {
                return failure(OperationErrorCode::cancelled, "Loudness media decoding was cancelled.");
            }
            const auto bits = std::bit_cast<std::uint32_t>(converted[index]);
            decoded.samples.push_back(static_cast<std::byte>(bits & 0xFFU));
            decoded.samples.push_back(static_cast<std::byte>((bits >> 8U) & 0xFFU));
            decoded.samples.push_back(static_cast<std::byte>((bits >> 16U) & 0xFFU));
            decoded.samples.push_back(static_cast<std::byte>((bits >> 24U) & 0xFFU));
        }
        decoded.frame_count += static_cast<std::uint64_t>(sample_frames);
        return true;
    };

    const auto receive_frames = [&]() -> OperationResult<bool> {
        while (true) {
            if (cancellation.stop_requested()) {
                return failure(OperationErrorCode::cancelled, "Loudness media decoding was cancelled.");
            }
            const int receive_result = avcodec_receive_frame(codec.get(), frame.get());
            if (receive_result == AVERROR(EAGAIN) || receive_result == AVERROR_EOF) {
                return true;
            }
            if (receive_result < 0) {
                return ffmpeg_failure(receive_result, "Decoding the selected audio stream");
            }
            auto appended = append_frame(frame.get());
            av_frame_unref(frame.get());
            if (const auto* error = std::get_if<OperationError>(&appended)) return *error;
        }
    };

    int read_result{};
    bool decoder_eof{};
    while (!decoder_eof) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Loudness media decoding was cancelled.");
        }
        read_result = av_read_frame(format.get(), packet.get());
        if (read_result == AVERROR_EOF) break;
        if (read_result < 0) {
            return ffmpeg_failure(read_result, "Reading the selected media packets");
        }
        if (++decoded.packet_count > options.maximum_packets) {
            av_packet_unref(packet.get());
            return failure(OperationErrorCode::invalid_input,
                           "The selected media exceeds the configured packet-processing limit.");
        }
        if ((packet->flags & AV_PKT_FLAG_CORRUPT) != 0) {
            av_packet_unref(packet.get());
            return failure(OperationErrorCode::unsupported,
                           "FFmpeg marked a media packet as corrupt; partial audio was discarded.");
        }
        if (packet->stream_index != stream_index) {
            av_packet_unref(packet.get());
            continue;
        }
        int send_result = avcodec_send_packet(codec.get(), packet.get());
        if (send_result == AVERROR(EAGAIN)) {
            auto received = receive_frames();
            if (const auto* error = std::get_if<OperationError>(&received)) {
                av_packet_unref(packet.get());
                return *error;
            }
            send_result = avcodec_send_packet(codec.get(), packet.get());
        }
        av_packet_unref(packet.get());
        if (send_result < 0) {
            return ffmpeg_failure(send_result, "Submitting the selected audio packet");
        }
        auto received = receive_frames();
        if (const auto* error = std::get_if<OperationError>(&received)) return *error;
    }

    if (read_result != AVERROR_EOF) {
        return ffmpeg_failure(read_result, "Reading the selected media stream to completion");
    }
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled, "Loudness media decoding was cancelled.");
    }
    int flush_result = avcodec_send_packet(codec.get(), nullptr);
    if (flush_result == AVERROR(EAGAIN)) {
        auto received = receive_frames();
        if (const auto* error = std::get_if<OperationError>(&received)) return *error;
        flush_result = avcodec_send_packet(codec.get(), nullptr);
    }
    if (flush_result < 0 && flush_result != AVERROR_EOF) {
        return ffmpeg_failure(flush_result, "Flushing the selected audio decoder");
    }
    while (true) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Loudness media decoding was cancelled.");
        }
        const int receive_result = avcodec_receive_frame(codec.get(), frame.get());
        if (receive_result == AVERROR_EOF) {
            decoder_eof = true;
            break;
        }
        if (receive_result == AVERROR(EAGAIN)) {
            return failure(OperationErrorCode::io_error,
                           "The selected audio decoder stopped before a clean end-of-stream; partial audio was discarded.");
        }
        if (receive_result < 0) {
            return ffmpeg_failure(receive_result, "Draining the selected audio decoder");
        }
        auto appended = append_frame(frame.get());
        av_frame_unref(frame.get());
        if (const auto* error = std::get_if<OperationError>(&appended)) return *error;
    }

    while (swr_get_delay(resampler.get(), codec->sample_rate) > 0) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Loudness media decoding was cancelled.");
        }
        const int needed = swr_get_out_samples(resampler.get(), 0);
        if (needed <= 0) break;
        const auto current_frames = decoded.frame_count;
        if (static_cast<std::uint64_t>(needed) > maximum_output_frames - current_frames ||
            static_cast<std::uint64_t>(needed) >
                (options.maximum_duration_ms * decoded.sample_rate_hz) / 1'000U + 1U - current_frames) {
            return failure(OperationErrorCode::invalid_input,
                           "Delayed decoded samples exceed the configured audio limits; partial audio was discarded.");
        }
        const auto needed_samples = static_cast<std::size_t>(needed) * channels;
        std::vector<float> converted(needed_samples);
        std::uint8_t* output_planes[1U]{reinterpret_cast<std::uint8_t*>(converted.data())};
        const int sample_frames = swr_convert(resampler.get(), output_planes, needed, nullptr, 0);
        if (sample_frames < 0) return ffmpeg_failure(sample_frames, "Draining the audio sample converter");
        if (sample_frames == 0) break;
        const auto sample_count = static_cast<std::size_t>(sample_frames) * channels;
        const auto sample_bytes = sample_count * sizeof(float);
        if (sample_bytes > options.maximum_output_bytes - decoded.samples.size()) {
            return failure(OperationErrorCode::invalid_input,
                           "Delayed decoded samples exceed the configured output-memory limit; partial audio was discarded.");
        }
        decoded.samples.reserve(decoded.samples.size() + sample_bytes);
        for (std::size_t index = 0U; index < sample_count; ++index) {
            if ((index & 0x3FFFU) == 0U && cancellation.stop_requested()) {
                return failure(OperationErrorCode::cancelled, "Loudness media decoding was cancelled.");
            }
            const auto bits = std::bit_cast<std::uint32_t>(converted[index]);
            decoded.samples.push_back(static_cast<std::byte>(bits & 0xFFU));
            decoded.samples.push_back(static_cast<std::byte>((bits >> 8U) & 0xFFU));
            decoded.samples.push_back(static_cast<std::byte>((bits >> 16U) & 0xFFU));
            decoded.samples.push_back(static_cast<std::byte>((bits >> 24U) & 0xFFU));
        }
        decoded.frame_count += static_cast<std::uint64_t>(sample_frames);
    }

    if (decoded.frame_count == 0U || decoded.samples.empty()) {
        return failure(OperationErrorCode::invalid_input, "The selected media contains no decodable audio samples.");
    }
    if (expected_stream_frames && *expected_stream_frames > decoded.frame_count) {
        const auto declared_padding = static_cast<std::uint64_t>(std::max(codec->initial_padding, 0)) +
                                      static_cast<std::uint64_t>(std::max(codec->trailing_padding, 0));
        const auto tolerance_frames = std::max<std::uint64_t>(1'024U, declared_padding + 256U);
        if (*expected_stream_frames - decoded.frame_count > tolerance_frames) {
            return failure(OperationErrorCode::io_error,
                           "The selected audio ended before its declared stream duration; partial audio was discarded.");
        }
    }
    decoded.complete_decode = true;
    return decoded;
}

} // namespace

OperationResult<DecodedLoudnessMedia>
decode_loudness_media_bytes(std::span<const std::byte> bytes,
                            const LoudnessMediaDecodeOptions& options,
                            std::stop_token cancellation) {
    try {
        return decode_impl(bytes, options, cancellation);
    } catch (const std::bad_alloc&) {
        return failure(OperationErrorCode::internal_error,
                       "Loudness media decoding ran out of bounded working memory.");
    } catch (...) {
        return failure(OperationErrorCode::internal_error,
                       "Loudness media decoding stopped after an internal processing error.");
    }
}

} // namespace nudglet::diagnostics
