// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/audio_gap_inspector.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
}

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <limits>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::AudioGapInspectorOptions;
using nudglet::diagnostics::AudioGapInspectorReport;
using nudglet::diagnostics::AudioRegionKind;
using nudglet::diagnostics::AudioSampleEncoding;
using nudglet::diagnostics::inspect_audio_gaps;

struct EncodedOutput {
    std::vector<std::byte> bytes;
};

#if LIBAVFORMAT_VERSION_MAJOR >= 62
int write_encoded_output(void* opaque, const std::uint8_t* data, int size) noexcept {
#else
int write_encoded_output(void* opaque, std::uint8_t* data, int size) noexcept {
#endif
    auto* output = static_cast<EncodedOutput*>(opaque);
    if (output == nullptr || data == nullptr || size < 0) return AVERROR(EINVAL);
    try {
        const auto* begin = reinterpret_cast<const std::byte*>(data);
        output->bytes.insert(output->bytes.end(), begin, begin + size);
        return size;
    } catch (...) {
        return AVERROR(ENOMEM);
    }
}

struct AvFormatDeleter {
    void operator()(AVFormatContext* value) const noexcept {
        if (value != nullptr) avformat_free_context(value);
    }
};
struct AvCodecDeleter {
    void operator()(AVCodecContext* value) const noexcept { avcodec_free_context(&value); }
};
struct AvFrameDeleter {
    void operator()(AVFrame* value) const noexcept { av_frame_free(&value); }
};
struct AvPacketDeleter {
    void operator()(AVPacket* value) const noexcept { av_packet_free(&value); }
};
struct AvIoDeleter {
    void operator()(AVIOContext* value) const noexcept {
        if (value != nullptr) avio_context_free(&value);
    }
};

[[nodiscard]] std::optional<std::vector<std::byte>> make_short_flac() {
    const AVCodec* encoder = avcodec_find_encoder(AV_CODEC_ID_FLAC);
    if (encoder == nullptr) return std::nullopt;
    AVFormatContext* raw_format{};
    if (avformat_alloc_output_context2(&raw_format, nullptr, "flac", nullptr) < 0 || raw_format == nullptr)
        return std::nullopt;
    std::unique_ptr<AVFormatContext, AvFormatDeleter> format(raw_format);
    AVStream* stream = avformat_new_stream(format.get(), nullptr);
    if (stream == nullptr) return std::nullopt;
    std::unique_ptr<AVCodecContext, AvCodecDeleter> codec(avcodec_alloc_context3(encoder));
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

    EncodedOutput output;
    constexpr int io_buffer_size = 8 * 1024;
    auto* io_buffer = static_cast<std::uint8_t*>(av_malloc(io_buffer_size));
    if (io_buffer == nullptr) return std::nullopt;
    AVIOContext* raw_io = avio_alloc_context(io_buffer, io_buffer_size, 1, &output, nullptr,
                                             write_encoded_output, nullptr);
    if (raw_io == nullptr) {
        av_free(io_buffer);
        return std::nullopt;
    }
    std::unique_ptr<AVIOContext, AvIoDeleter> io(raw_io);
    format->pb = io.get();
    format->flags |= AVFMT_FLAG_CUSTOM_IO;
    if (avformat_write_header(format.get(), nullptr) < 0) return std::nullopt;

    std::unique_ptr<AVFrame, AvFrameDeleter> frame(av_frame_alloc());
    std::unique_ptr<AVPacket, AvPacketDeleter> packet(av_packet_alloc());
    if (frame == nullptr || packet == nullptr) return std::nullopt;
    frame->format = codec->sample_fmt;
    frame->sample_rate = codec->sample_rate;
    frame->nb_samples = codec->frame_size > 0 ? codec->frame_size : 4'096;
    if (av_channel_layout_copy(&frame->ch_layout, &codec->ch_layout) < 0 ||
        av_frame_get_buffer(frame.get(), 0) < 0) return std::nullopt;
    auto* samples = reinterpret_cast<std::int16_t*>(frame->data[0]);
    const auto sample_count = static_cast<std::size_t>(frame->nb_samples) * 2U;
    std::fill_n(samples, sample_count, static_cast<std::int16_t>(12'000));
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

void append_u16(std::string& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<char>(value & 0xFFU));
    bytes.push_back(static_cast<char>((value >> 8U) & 0xFFU));
}

void append_u32(std::string& bytes, std::uint32_t value) {
    for (unsigned int shift = 0U; shift < 32U; shift += 8U) {
        bytes.push_back(static_cast<char>((value >> shift) & 0xFFU));
    }
}

void append_u64(std::string& bytes, std::uint64_t value) {
    for (unsigned int shift = 0U; shift < 64U; shift += 8U) {
        bytes.push_back(static_cast<char>((value >> shift) & 0xFFU));
    }
}

void append_u16_be(std::string& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<char>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<char>(value & 0xFFU));
}

void append_u32_be(std::string& bytes, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        bytes.push_back(static_cast<char>((value >> static_cast<unsigned int>(shift)) & 0xFFU));
    }
}

void append_chunk(std::string& bytes, std::string_view name, std::string_view content) {
    REQUIRE(name.size() == 4U);
    bytes.append(name);
    append_u32(bytes, static_cast<std::uint32_t>(content.size()));
    bytes.append(content);
    if ((content.size() & 1U) != 0U) {
        bytes.push_back('\0');
    }
}

void append_chunk_be(std::string& bytes, std::string_view name, std::string_view content) {
    REQUIRE(name.size() == 4U);
    bytes.append(name);
    append_u32_be(bytes, static_cast<std::uint32_t>(content.size()));
    bytes.append(content);
    if ((content.size() & 1U) != 0U) bytes.push_back('\0');
}

std::string make_wave(std::uint16_t format_tag, std::uint16_t channels, std::uint32_t sample_rate,
                      std::uint16_t bits_per_sample, std::string_view sample_data) {
    const auto block_align = static_cast<std::uint16_t>(channels * (bits_per_sample / 8U));
    std::string format;
    append_u16(format, format_tag);
    append_u16(format, channels);
    append_u32(format, sample_rate);
    append_u32(format, sample_rate * block_align);
    append_u16(format, block_align);
    append_u16(format, bits_per_sample);

    std::string body = "WAVE";
    append_chunk(body, "fmt ", format);
    append_chunk(body, "data", sample_data);

    std::string wave = "RIFF";
    append_u32(wave, static_cast<std::uint32_t>(body.size()));
    wave.append(body);
    return wave;
}

std::string make_rifx_pcm16(std::uint16_t sample) {
    std::string format;
    append_u16_be(format, 1U);
    append_u16_be(format, 1U);
    append_u32_be(format, 8'000U);
    append_u32_be(format, 16'000U);
    append_u16_be(format, 2U);
    append_u16_be(format, 16U);
    std::string samples;
    append_u16_be(samples, sample);
    std::string body = "WAVE";
    append_chunk_be(body, "fmt ", format);
    append_chunk_be(body, "data", samples);
    std::string bytes = "RIFX";
    append_u32_be(bytes, static_cast<std::uint32_t>(body.size()));
    bytes.append(body);
    return bytes;
}

std::string make_extensible_pcm16(std::uint16_t sample) {
    std::string format;
    append_u16(format, 0xFFFEU);
    append_u16(format, 1U);
    append_u32(format, 8'000U);
    append_u32(format, 16'000U);
    append_u16(format, 2U);
    append_u16(format, 16U);
    append_u16(format, 22U);
    append_u16(format, 16U);
    append_u32(format, 0x00000004U); // Front center.
    append_u32(format, 1U);
    append_u16(format, 0U);
    append_u16(format, 0x0010U);
    format.append(std::string_view("\x80\x00\x00\xAA\x00\x38\x9B\x71", 8U));
    std::string samples;
    append_u16(samples, sample);
    std::string body = "WAVE";
    append_chunk(body, "fmt ", format);
    append_chunk(body, "data", samples);
    std::string bytes = "RIFF";
    append_u32(bytes, static_cast<std::uint32_t>(body.size()));
    bytes.append(body);
    return bytes;
}

std::string make_rf64_pcm16(std::uint16_t sample) {
    std::string format;
    append_u16(format, 1U);
    append_u16(format, 1U);
    append_u32(format, 8'000U);
    append_u32(format, 16'000U);
    append_u16(format, 2U);
    append_u16(format, 16U);
    std::string samples;
    append_u16(samples, sample);
    std::string ds64;
    append_u64(ds64, 0U);
    append_u64(ds64, samples.size());
    append_u64(ds64, samples.size() / 2U);
    append_u32(ds64, 0U);
    std::string body = "WAVE";
    append_chunk(body, "ds64", ds64);
    append_chunk(body, "fmt ", format);
    body.append("data");
    append_u32(body, std::numeric_limits<std::uint32_t>::max());
    body.append(samples);
    std::string bytes = "RF64";
    append_u32(bytes, std::numeric_limits<std::uint32_t>::max());
    bytes.append(body);
    const std::uint64_t riff_size = bytes.size() - 8U;
    for (std::size_t index = 0U; index < 8U; ++index) {
        bytes[20U + index] = static_cast<char>((riff_size >> (index * 8U)) & 0xFFU);
    }
    return bytes;
}

void append_pcm16(std::string& data, std::int16_t sample) {
    append_u16(data, std::bit_cast<std::uint16_t>(sample));
}

AudioGapInspectorReport report_of(const OperationResult<AudioGapInspectorReport>& result) {
    REQUIRE(std::holds_alternative<AudioGapInspectorReport>(result));
    return std::get<AudioGapInspectorReport>(result);
}

OperationError error_of(const OperationResult<AudioGapInspectorReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

TEST_CASE("Audio inspector reports silence, an internal gap, low volume, transitions, and a trim preview") {
    constexpr std::uint32_t sample_rate = 8'000U;
    std::string samples;
    const auto append_run = [&samples](std::int16_t sample, std::size_t frames) {
        for (std::size_t frame = 0U; frame < frames; ++frame) {
            append_pcm16(samples, sample);
        }
    };
    append_run(0, sample_rate);           // Leading silence: 1.0 seconds.
    append_run(12'000, sample_rate);      // Program audio: 1.0 seconds.
    append_run(0, sample_rate * 3U / 5U); // Internal gap: 0.6 seconds.
    append_run(300, sample_rate / 2U);    // Low-volume audio: 0.5 seconds.
    append_run(12'000, sample_rate);      // Program audio: 1.0 seconds.
    append_run(0, sample_rate);           // Trailing silence: 1.0 seconds.
    const auto wave = make_wave(1U, 1U, sample_rate, 16U, samples);

    AudioGapInspectorOptions options;
    options.analysis_window_ms = 100U;
    options.minimum_silence_ms = 250U;
    options.minimum_gap_ms = 300U;
    options.minimum_low_volume_ms = 300U;
    options.silence_threshold_dbfs = -55.0;
    options.low_volume_threshold_dbfs = -30.0;
    options.abrupt_transition_db = 10.0;
    options.repeated_segment_ms = 1'000U;
    options.repeated_segment_hop_ms = 1'000U;
    const auto report = report_of(inspect_audio_gaps(wave, options));

    CHECK(report.container_format == "RIFF/WAVE");
    CHECK(report.channels == 1U);
    CHECK(report.sample_rate_hz == sample_rate);
    CHECK(report.bits_per_sample == 16U);
    CHECK(report.frame_count == 40'800U);
    CHECK(report.duration_ms == 5'100U);

    const auto leading = std::find_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == AudioRegionKind::silence && finding.start_frame == 0U;
    });
    REQUIRE(leading != report.findings.end());
    CHECK(leading->long_silence);
    CHECK_FALSE(leading->unexpected_gap);

    const auto gap = std::find_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == AudioRegionKind::silence && finding.unexpected_gap;
    });
    REQUIRE(gap != report.findings.end());
    CHECK(gap->long_silence);
    CHECK(gap->start_ms == 2'000U);
    CHECK(gap->end_ms == 2'600U);

    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == AudioRegionKind::low_volume && finding.start_ms == 2'600U &&
               finding.end_ms == 3'100U;
    }));
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == AudioRegionKind::abrupt_transition && finding.level_change_db >= 10.0;
    }));

    REQUIRE(report.trim_preview.has_value());
    CHECK(report.trim_preview->retained_start_frame == 8'000U);
    CHECK(report.trim_preview->retained_end_frame == 32'800U);
    CHECK(report.trim_preview->leading_frames_suggested_for_trim == 8'000U);
    CHECK(report.trim_preview->trailing_frames_suggested_for_trim == 8'000U);
    CHECK(wave.size() == report.input_bytes);
}

TEST_CASE("Audio inspector groups byte-identical non-silent segments without rewriting them") {
    constexpr std::uint32_t sample_rate = 8'000U;
    std::string samples;
    for (std::uint32_t frame = 0U; frame < sample_rate * 2U; ++frame) {
        append_pcm16(samples, 5'000);
    }
    const auto wave = make_wave(1U, 1U, sample_rate, 16U, samples);
    const auto original = wave;

    AudioGapInspectorOptions options;
    options.repeated_segment_ms = 1'000U;
    options.repeated_segment_hop_ms = 1'000U;
    const auto report = report_of(inspect_audio_gaps(wave, options));

    REQUIRE(report.repeated_segments.size() == 1U);
    CHECK(report.repeated_segments.front().frame_count == sample_rate);
    CHECK(report.repeated_segments.front().duration_ms == 1'000U);
    REQUIRE(report.repeated_segments.front().occurrences.size() == 2U);
    CHECK(report.repeated_segments.front().occurrences[0].start_frame == 0U);
    CHECK(report.repeated_segments.front().occurrences[1].start_frame == sample_rate);
    CHECK(wave == original);
}

TEST_CASE("Audio inspector accepts PCM and IEEE float layouts and rejects unsupported or malformed input") {
    std::string pcm24;
    pcm24.append(std::string_view("\0\0\x80\xff\xff\x7f", 6U));
    const auto pcm24_report = report_of(inspect_audio_gaps(make_wave(1U, 1U, 8'000U, 24U, pcm24)));
    CHECK(pcm24_report.bits_per_sample == 24U);
    CHECK(pcm24_report.overall_peak_dbfs <= 0.0);

    std::string float_samples;
    const auto positive_float = std::bit_cast<std::uint32_t>(0.5F);
    append_u32(float_samples, positive_float);
    const auto float_report = report_of(inspect_audio_gaps(make_wave(3U, 1U, 8'000U, 32U, float_samples)));
    CHECK(float_report.sample_encoding == nudglet::diagnostics::AudioSampleEncoding::ieee_float);
    CHECK(float_report.overall_rms_dbfs == Catch::Approx(-6.0206).margin(0.001));

    const auto compressed = make_wave(6U, 1U, 8'000U, 16U, std::string_view("\0\0", 2U));
    CHECK(error_of(inspect_audio_gaps(compressed)).code == OperationErrorCode::unsupported);

    auto truncated = make_wave(1U, 1U, 8'000U, 16U, std::string_view("\0\0", 2U));
    truncated.pop_back();
    CHECK(error_of(inspect_audio_gaps(truncated)).code == OperationErrorCode::invalid_input);

    std::string non_finite;
    append_u32(non_finite, 0x7FC0'0000U); // IEEE-754 quiet NaN.
    const auto nan_wave = make_wave(3U, 1U, 8'000U, 32U, non_finite);
    CHECK(error_of(inspect_audio_gaps(nan_wave)).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Audio inspector parses RIFX, RF64, and WAVE_FORMAT_EXTENSIBLE PCM safely") {
    const auto rifx = report_of(inspect_audio_gaps(make_rifx_pcm16(0x4000U)));
    CHECK(rifx.container_format == "RIFX/WAVE");
    CHECK(rifx.overall_peak_dbfs == Catch::Approx(-6.0206).margin(0.001));
    CHECK_FALSE(rifx.trim_output_supported);
    CHECK_FALSE(rifx.trim_preview.has_value());

    const auto rf64 = report_of(inspect_audio_gaps(make_rf64_pcm16(0x4000U)));
    CHECK(rf64.container_format == "RF64/WAVE");
    CHECK(rf64.frame_count == 1U);
    CHECK(rf64.overall_peak_dbfs == Catch::Approx(-6.0206).margin(0.001));
    CHECK_FALSE(rf64.trim_output_supported);

    const auto extensible = report_of(inspect_audio_gaps(make_extensible_pcm16(0x4000U)));
    CHECK(extensible.container_format == "RIFF/WAVE");
    CHECK(extensible.frame_count == 1U);
    CHECK(extensible.overall_peak_dbfs == Catch::Approx(-6.0206).margin(0.001));
    CHECK(extensible.trim_output_supported);
}

TEST_CASE("Audio inspector decodes compressed FLAC through the bounded local media path") {
    const auto encoded = make_short_flac();
    if (!encoded) {
        SUCCEED("The linked FFmpeg build does not expose a FLAC encoder; media-decoding coverage is available when it does.");
        return;
    }
    const std::string_view media(reinterpret_cast<const char*>(encoded->data()), encoded->size());
    AudioGapInspectorOptions options;
    const auto report = report_of(inspect_audio_gaps(media, options));
    CHECK(report.decoded_from_media);
    CHECK(report.container_format.find("flac") != std::string::npos);
    CHECK(report.source_codec == "flac");
    CHECK(report.sample_encoding == AudioSampleEncoding::ieee_float);
    CHECK(report.bits_per_sample == 32U);
    CHECK(report.channels == 2U);
    CHECK(report.sample_rate_hz == 48'000U);
    CHECK(report.frame_count > 0U);
    CHECK(report.sample_data_bytes == report.frame_count * report.channels * sizeof(float));
    CHECK_FALSE(report.trim_output_supported);
    CHECK_FALSE(report.trim_preview.has_value());
    CHECK(report.overall_peak_dbfs < 0.0);
}

TEST_CASE("Audio inspector enforces size, option, and cancellation limits") {
    const auto wave = make_wave(1U, 1U, 8'000U, 16U, std::string_view("\0\0", 2U));

    AudioGapInspectorOptions too_small;
    too_small.maximum_input_bytes = 1U;
    CHECK(error_of(inspect_audio_gaps(wave, too_small)).code == OperationErrorCode::invalid_input);

    AudioGapInspectorOptions invalid_thresholds;
    invalid_thresholds.low_volume_threshold_dbfs = -60.0;
    CHECK(error_of(inspect_audio_gaps(wave, invalid_thresholds)).code == OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    CHECK(error_of(inspect_audio_gaps(wave, {}, cancellation.get_token())).code == OperationErrorCode::cancelled);
}

} // namespace
