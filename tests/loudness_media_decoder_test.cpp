// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/loudness_media_decoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
}

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationResult;
using nudglet::diagnostics::DecodedLoudnessMedia;
using nudglet::diagnostics::LoudnessChannelLayout;
using nudglet::diagnostics::LoudnessMediaDecodeOptions;
using nudglet::diagnostics::decode_loudness_media_bytes;

struct MemoryOutput {
    std::vector<std::byte> bytes;
};

#if LIBAVFORMAT_VERSION_MAJOR >= 62
int write_memory(void* opaque, const std::uint8_t* data, int size) noexcept {
#else
int write_memory(void* opaque, std::uint8_t* data, int size) noexcept {
#endif
    auto* output = static_cast<MemoryOutput*>(opaque);
    if (output == nullptr || data == nullptr || size < 0) return AVERROR(EINVAL);
    try {
        const auto* begin = reinterpret_cast<const std::byte*>(data);
        output->bytes.insert(output->bytes.end(), begin, begin + size);
        return size;
    } catch (...) {
        return AVERROR(ENOMEM);
    }
}

struct FormatDeleter {
    void operator()(AVFormatContext* value) const noexcept {
        if (value != nullptr) avformat_free_context(value);
    }
};
struct CodecDeleter {
    void operator()(AVCodecContext* value) const noexcept { avcodec_free_context(&value); }
};
struct FrameDeleter {
    void operator()(AVFrame* value) const noexcept { av_frame_free(&value); }
};
struct PacketDeleter {
    void operator()(AVPacket* value) const noexcept { av_packet_free(&value); }
};
struct IoDeleter {
    void operator()(AVIOContext* value) const noexcept { if (value != nullptr) avio_context_free(&value); }
};

[[nodiscard]] std::optional<std::vector<std::byte>> make_short_flac() {
    const AVCodec* encoder = avcodec_find_encoder(AV_CODEC_ID_FLAC);
    if (encoder == nullptr) return std::nullopt;
    AVFormatContext* raw_format{};
    if (avformat_alloc_output_context2(&raw_format, nullptr, "flac", nullptr) < 0 || raw_format == nullptr)
        return std::nullopt;
    std::unique_ptr<AVFormatContext, FormatDeleter> format(raw_format);
    AVStream* stream = avformat_new_stream(format.get(), nullptr);
    if (stream == nullptr) return std::nullopt;
    std::unique_ptr<AVCodecContext, CodecDeleter> codec(avcodec_alloc_context3(encoder));
    if (codec == nullptr) return std::nullopt;
    codec->sample_rate = 48'000;
    codec->sample_fmt = AV_SAMPLE_FMT_S16;
#if LIBAVCODEC_VERSION_MAJOR >= 61
    const void* supported_sample_formats = nullptr;
    int supported_sample_format_count = 0;
    if (avcodec_get_supported_config(nullptr, encoder, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0U,
                                    &supported_sample_formats, &supported_sample_format_count) == 0 &&
        supported_sample_formats != nullptr) {
        const auto* sample_formats = static_cast<const AVSampleFormat*>(supported_sample_formats);
        bool supports_s16 = false;
        for (int index = 0; index < supported_sample_format_count; ++index)
            supports_s16 = supports_s16 || sample_formats[index] == AV_SAMPLE_FMT_S16;
        if (!supports_s16) return std::nullopt;
    }
#else
    if (encoder->sample_fmts != nullptr) {
        bool supports_s16 = false;
        for (const auto* sample_format = encoder->sample_fmts; *sample_format != AV_SAMPLE_FMT_NONE;
             ++sample_format) {
            supports_s16 = supports_s16 || *sample_format == AV_SAMPLE_FMT_S16;
        }
        if (!supports_s16) return std::nullopt;
    }
#endif
    av_channel_layout_default(&codec->ch_layout, 2);
    codec->time_base = AVRational{1, codec->sample_rate};
    if ((format->oformat->flags & AVFMT_GLOBALHEADER) != 0) codec->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(codec.get(), encoder, nullptr) < 0 ||
        avcodec_parameters_from_context(stream->codecpar, codec.get()) < 0) return std::nullopt;
    stream->time_base = codec->time_base;

    MemoryOutput output;
    constexpr int io_buffer_size = 8 * 1024;
    auto* io_buffer = static_cast<std::uint8_t*>(av_malloc(io_buffer_size));
    if (io_buffer == nullptr) return std::nullopt;
    AVIOContext* raw_io = avio_alloc_context(io_buffer, io_buffer_size, 1, &output, nullptr,
                                             write_memory, nullptr);
    if (raw_io == nullptr) {
        av_free(io_buffer);
        return std::nullopt;
    }
    std::unique_ptr<AVIOContext, IoDeleter> io(raw_io);
    format->pb = io.get();
    format->flags |= AVFMT_FLAG_CUSTOM_IO;
    if (avformat_write_header(format.get(), nullptr) < 0) return std::nullopt;

    std::unique_ptr<AVFrame, FrameDeleter> frame(av_frame_alloc());
    std::unique_ptr<AVPacket, PacketDeleter> packet(av_packet_alloc());
    if (frame == nullptr || packet == nullptr) return std::nullopt;
    frame->format = codec->sample_fmt;
    frame->sample_rate = codec->sample_rate;
    frame->nb_samples = codec->frame_size > 0 ? codec->frame_size : 4'096;
    if (av_channel_layout_copy(&frame->ch_layout, &codec->ch_layout) < 0 ||
        av_frame_get_buffer(frame.get(), 0) < 0 ||
        av_samples_set_silence(frame->extended_data, 0, frame->nb_samples,
                               codec->ch_layout.nb_channels, codec->sample_fmt) < 0) return std::nullopt;
    frame->pts = 0;
    if (avcodec_send_frame(codec.get(), frame.get()) < 0) return std::nullopt;

    const auto write_packets = [&]() {
        while (true) {
            const int received = avcodec_receive_packet(codec.get(), packet.get());
            if (received == AVERROR(EAGAIN) || received == AVERROR_EOF) return true;
            if (received < 0) return false;
            av_packet_rescale_ts(packet.get(), codec->time_base, stream->time_base);
            packet->stream_index = stream->index;
            const int written = av_interleaved_write_frame(format.get(), packet.get());
            av_packet_unref(packet.get());
            if (written < 0) return false;
        }
    };
    if (!write_packets() || avcodec_send_frame(codec.get(), nullptr) < 0 || !write_packets() ||
        av_write_trailer(format.get()) < 0) return std::nullopt;
    avio_flush(io.get());
    format->pb = nullptr;
    if (output.bytes.empty()) return std::nullopt;
    return output.bytes;
}

template <typename T>
const T& require_value(const OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<T>(result));
    return std::get<T>(result);
}

} // namespace

TEST_CASE("Loudness media decoder preserves an exact supported FLAC channel layout") {
    const auto encoded = make_short_flac();
    if (!encoded) {
        SUCCEED("The linked FFmpeg build does not expose its FLAC encoder; decoder coverage remains available in builds that do.");
        return;
    }
    const auto decoded_result = decode_loudness_media_bytes(*encoded);
    const auto& decoded = require_value(decoded_result);
    CHECK(decoded.complete_decode);
    CHECK(decoded.container_name.find("flac") != std::string::npos);
    CHECK(decoded.codec_name == "flac");
    CHECK(decoded.channel_layout == LoudnessChannelLayout::stereo);
    CHECK(decoded.sample_rate_hz == 48'000U);
    CHECK(decoded.frame_count > 0U);
    CHECK(decoded.samples.size() == decoded.frame_count * 2U * sizeof(float));
    CHECK(decoded.packet_count > 0U);
}

TEST_CASE("Loudness media decoder refuses partial, oversized, and cancelled work") {
    const auto encoded = make_short_flac();
    if (!encoded) {
        SUCCEED("The linked FFmpeg build does not expose its FLAC encoder; decoder limit coverage is available in builds that do.");
        return;
    }
    auto truncated = *encoded;
    truncated.resize(std::max<std::size_t>(1U, truncated.size() / 2U));
    const auto truncated_result = decode_loudness_media_bytes(truncated);
    CHECK(std::holds_alternative<OperationError>(truncated_result));

    LoudnessMediaDecodeOptions output_limit;
    output_limit.maximum_output_bytes = sizeof(float);
    const auto output_limited = decode_loudness_media_bytes(*encoded, output_limit);
    CHECK(std::holds_alternative<OperationError>(output_limited));

    LoudnessMediaDecodeOptions duration_limit;
    duration_limit.maximum_duration_ms = 1U;
    const auto duration_limited = decode_loudness_media_bytes(*encoded, duration_limit);
    CHECK(std::holds_alternative<OperationError>(duration_limited));

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = decode_loudness_media_bytes(*encoded, {}, cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    CHECK(std::get<OperationError>(cancelled).code == nudglet::OperationErrorCode::cancelled);
}

TEST_CASE("Loudness media decoder rejects malformed containers and unsupported limits") {
    const std::array<std::byte, 8U> invalid_bytes{};
    const auto invalid = decode_loudness_media_bytes(invalid_bytes);
    CHECK(std::holds_alternative<OperationError>(invalid));

    LoudnessMediaDecodeOptions invalid_options;
    invalid_options.maximum_input_bytes = nudglet::diagnostics::kLoudnessClippingAuditorMaximumInputBytes + 1U;
    const auto invalid_limit = decode_loudness_media_bytes(invalid_bytes, invalid_options);
    REQUIRE(std::holds_alternative<OperationError>(invalid_limit));
    CHECK(std::get<OperationError>(invalid_limit).code == nudglet::OperationErrorCode::invalid_input);
}
