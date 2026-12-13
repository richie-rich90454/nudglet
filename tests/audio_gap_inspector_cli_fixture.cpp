// SPDX-License-Identifier: GPL-3.0-only
#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/mem.h>
#include <libavutil/samplefmt.h>
}

namespace {

constexpr std::uint32_t kSampleRate = 8'000U;
constexpr std::size_t kLeadingSilenceFrames = 3'200U;
constexpr std::size_t kSignalFrames = 6'400U;
constexpr std::size_t kTrailingSilenceFrames = 3'200U;

enum class FlacWriteResult { written, unavailable, failed };

[[nodiscard]] std::vector<std::int16_t> make_samples() {
    std::vector<std::int16_t> samples(kLeadingSilenceFrames + kSignalFrames + kTrailingSilenceFrames, 0);
    std::fill(samples.begin() + static_cast<std::ptrdiff_t>(kLeadingSilenceFrames),
              samples.begin() + static_cast<std::ptrdiff_t>(kLeadingSilenceFrames + kSignalFrames),
              static_cast<std::int16_t>(12'000));
    return samples;
}

void append_u16_le(std::string& output, std::uint16_t value) {
    output.push_back(static_cast<char>(value & 0xFFU));
    output.push_back(static_cast<char>((value >> 8U) & 0xFFU));
}

void append_u32_le(std::string& output, std::uint32_t value) {
    for (unsigned int shift = 0U; shift < 32U; shift += 8U)
        output.push_back(static_cast<char>((value >> shift) & 0xFFU));
}

[[nodiscard]] bool write_wave(const std::filesystem::path& path) {
    const auto samples = make_samples();
    const auto sample_bytes = samples.size() * sizeof(std::int16_t);
    if (sample_bytes > std::numeric_limits<std::uint32_t>::max() - 36U) return false;

    std::string bytes;
    bytes.reserve(44U + sample_bytes);
    bytes.append("RIFF", 4U);
    append_u32_le(bytes, static_cast<std::uint32_t>(36U + sample_bytes));
    bytes.append("WAVEfmt ", 8U);
    append_u32_le(bytes, 16U);
    append_u16_le(bytes, 1U);
    append_u16_le(bytes, 1U);
    append_u32_le(bytes, kSampleRate);
    append_u32_le(bytes, kSampleRate * 2U);
    append_u16_le(bytes, 2U);
    append_u16_le(bytes, 16U);
    bytes.append("data", 4U);
    append_u32_le(bytes, static_cast<std::uint32_t>(sample_bytes));
    for (const auto sample : samples)
        append_u16_le(bytes, static_cast<std::uint16_t>(sample));

    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return output.good();
}

[[nodiscard]] bool verify_trim(const std::filesystem::path& source_path,
                               const std::filesystem::path& output_path) {
    std::ifstream source_file(source_path, std::ios::binary);
    std::ifstream output_file(output_path, std::ios::binary);
    if (!source_file || !output_file) return false;
    const std::string source{std::istreambuf_iterator<char>(source_file), std::istreambuf_iterator<char>()};
    const std::string output{std::istreambuf_iterator<char>(output_file), std::istreambuf_iterator<char>()};
    constexpr std::size_t source_data_offset = 44U;
    constexpr std::size_t first_retained_byte = kLeadingSilenceFrames * sizeof(std::int16_t);
    constexpr std::size_t retained_bytes = kSignalFrames * sizeof(std::int16_t);
    if (source.size() != source_data_offset +
            (kLeadingSilenceFrames + kSignalFrames + kTrailingSilenceFrames) * sizeof(std::int16_t) ||
        output.size() != source_data_offset + retained_bytes ||
        source.compare(0U, 4U, "RIFF") != 0 || source.compare(8U, 4U, "WAVE") != 0 ||
        output.compare(0U, 4U, "RIFF") != 0 || output.compare(8U, 4U, "WAVE") != 0 ||
        output.compare(36U, 4U, "data") != 0) return false;
    const auto read_u32_le = [](const std::string& bytes, std::size_t offset) {
        return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset])) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 1U])) << 8U) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 2U])) << 16U) |
               (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 3U])) << 24U);
    };
    return read_u32_le(output, 4U) == output.size() - 8U &&
           read_u32_le(output, 40U) == retained_bytes &&
           output.compare(source_data_offset, retained_bytes, source,
                          source_data_offset + first_retained_byte, retained_bytes) == 0;
}

struct FormatDeleter {
    void operator()(AVFormatContext* value) const noexcept {
        if (value == nullptr) return;
        if (value->pb != nullptr) avio_closep(&value->pb);
        avformat_free_context(value);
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

[[nodiscard]] FlacWriteResult write_flac(const std::filesystem::path& path) {
    const AVCodec* encoder = avcodec_find_encoder(AV_CODEC_ID_FLAC);
    if (encoder == nullptr) return FlacWriteResult::unavailable;
    bool supports_s16 = false;
#if LIBAVCODEC_VERSION_MAJOR >= 61
    const void* supported_sample_formats = nullptr;
    int supported_sample_format_count = 0;
    if (avcodec_get_supported_config(nullptr, encoder, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0U,
                                    &supported_sample_formats, &supported_sample_format_count) == 0 &&
        supported_sample_formats != nullptr) {
        const auto* formats = static_cast<const AVSampleFormat*>(supported_sample_formats);
        for (int index = 0; index < supported_sample_format_count; ++index)
            supports_s16 = supports_s16 || formats[index] == AV_SAMPLE_FMT_S16;
    }
#else
    if (encoder->sample_fmts == nullptr) return FlacWriteResult::unavailable;
    for (const auto* format = encoder->sample_fmts; *format != AV_SAMPLE_FMT_NONE; ++format)
        supports_s16 = supports_s16 || *format == AV_SAMPLE_FMT_S16;
#endif
    if (!supports_s16) return FlacWriteResult::unavailable;

    AVFormatContext* raw_format{};
    const auto path_utf8 = path.u8string();
    const std::string path_text(reinterpret_cast<const char*>(path_utf8.data()), path_utf8.size());
    if (avformat_alloc_output_context2(&raw_format, nullptr, "flac", path_text.c_str()) < 0 ||
        raw_format == nullptr) return FlacWriteResult::failed;
    std::unique_ptr<AVFormatContext, FormatDeleter> format(raw_format);
    AVStream* stream = avformat_new_stream(format.get(), nullptr);
    if (stream == nullptr) return FlacWriteResult::failed;
    std::unique_ptr<AVCodecContext, CodecDeleter> codec(avcodec_alloc_context3(encoder));
    if (codec == nullptr) return FlacWriteResult::failed;
    codec->sample_rate = static_cast<int>(kSampleRate);
    codec->sample_fmt = AV_SAMPLE_FMT_S16;
    av_channel_layout_default(&codec->ch_layout, 1);
    codec->time_base = AVRational{1, codec->sample_rate};
    if ((format->oformat->flags & AVFMT_GLOBALHEADER) != 0) codec->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(codec.get(), encoder, nullptr) < 0 ||
        avcodec_parameters_from_context(stream->codecpar, codec.get()) < 0) return FlacWriteResult::failed;
    stream->time_base = codec->time_base;
    if (avio_open(&format->pb, path_text.c_str(), AVIO_FLAG_WRITE) < 0 ||
        avformat_write_header(format.get(), nullptr) < 0) return FlacWriteResult::failed;

    std::unique_ptr<AVPacket, PacketDeleter> packet(av_packet_alloc());
    if (packet == nullptr) return FlacWriteResult::failed;
    const auto samples = make_samples();
    const auto encode_pending = [&]() {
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

    const std::size_t preferred_frame_size = codec->frame_size > 0
        ? static_cast<std::size_t>(codec->frame_size) : 4'608U;
    for (std::size_t offset = 0U; offset < samples.size();) {
        const auto count = std::min(preferred_frame_size, samples.size() - offset);
        std::unique_ptr<AVFrame, FrameDeleter> frame(av_frame_alloc());
        if (frame == nullptr) return FlacWriteResult::failed;
        frame->format = codec->sample_fmt;
        frame->sample_rate = codec->sample_rate;
        frame->nb_samples = static_cast<int>(count);
        if (av_channel_layout_copy(&frame->ch_layout, &codec->ch_layout) < 0 ||
            av_frame_get_buffer(frame.get(), 0) < 0 || av_frame_make_writable(frame.get()) < 0)
            return FlacWriteResult::failed;
        auto* output_samples = reinterpret_cast<std::int16_t*>(frame->data[0]);
        std::copy_n(samples.begin() + static_cast<std::ptrdiff_t>(offset), count, output_samples);
        frame->pts = static_cast<std::int64_t>(offset);
        if (avcodec_send_frame(codec.get(), frame.get()) < 0 || !encode_pending()) return FlacWriteResult::failed;
        offset += count;
    }
    if (avcodec_send_frame(codec.get(), nullptr) < 0 || !encode_pending() ||
        av_write_trailer(format.get()) < 0) return FlacWriteResult::failed;
    return FlacWriteResult::written;
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 4 && std::string_view(argv[1]) == "--verify-trim")
        return verify_trim(std::filesystem::path(argv[2]), std::filesystem::path(argv[3])) ? 0 : 1;
    if (argc != 3) return 64;
    const std::string_view mode(argv[1]);
    const std::filesystem::path path(argv[2]);
    if (mode == "--wave") return write_wave(path) ? 0 : 1;
    if (mode == "--flac") {
        const auto result = write_flac(path);
        if (result == FlacWriteResult::written) return 0;
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        return result == FlacWriteResult::unavailable ? 77 : 1;
    }
    return 64;
}
