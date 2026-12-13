// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/ffmpeg_image_decoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace nudglet::diagnostics {
namespace {

[[nodiscard]] OperationError fail(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] std::string ffmpeg_message(int value) {
    std::array<char, AV_ERROR_MAX_STRING_SIZE> buffer{};
    if (av_strerror(value, buffer.data(), buffer.size()) < 0) return "unknown media decoder error";
    return buffer.data();
}

[[nodiscard]] OperationError ffmpeg_fail(int value, std::string_view action) {
    if (value == AVERROR_EXIT) return fail(OperationErrorCode::cancelled, std::string(action) + " was cancelled.");
    const auto code = value == AVERROR_DECODER_NOT_FOUND || value == AVERROR_STREAM_NOT_FOUND
                          ? OperationErrorCode::unsupported : OperationErrorCode::io_error;
    return fail(code, std::string(action) + " failed: " + ffmpeg_message(value));
}

[[nodiscard]] int interrupt_on_stop(void* opaque) noexcept {
    const auto* cancellation = static_cast<const std::stop_token*>(opaque);
    return cancellation != nullptr && cancellation->stop_requested() ? 1 : 0;
}

[[nodiscard]] std::string path_as_utf8(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto utf8 = path.u8string();
    return std::string(reinterpret_cast<const char*>(utf8.data()), utf8.size());
#else
    return path.string();
#endif
}

[[nodiscard]] bool allowed_image_container(const AVInputFormat* input_format) noexcept {
    if (input_format == nullptr || input_format->name == nullptr) return false;
    const std::string_view name(input_format->name);
    return name == "image2" || name == "jpeg_pipe" || name == "png_pipe" || name == "bmp_pipe" ||
           name == "tiff_pipe" || name == "webp_pipe" || name == "gif" || name == "gif_pipe";
}

[[nodiscard]] bool has_extension(const char* extensions, std::string_view expected) noexcept {
    if (extensions == nullptr || expected.empty()) return false;
    const std::string_view values(extensions);
    std::size_t offset = 0U;
    while (offset <= values.size()) {
        const auto separator = values.find(',', offset);
        const auto end = separator == std::string_view::npos ? values.size() : separator;
        if (values.substr(offset, end - offset) == expected) return true;
        if (separator == std::string_view::npos) break;
        offset = separator + 1U;
    }
    return false;
}

[[nodiscard]] bool has_name(const char* names, std::string_view expected) noexcept {
    if (names == nullptr || expected.empty()) return false;
    const std::string_view values(names);
    std::size_t offset = 0U;
    while (offset <= values.size()) {
        const auto separator = values.find(',', offset);
        const auto end = separator == std::string_view::npos ? values.size() : separator;
        if (values.substr(offset, end - offset) == expected) return true;
        if (separator == std::string_view::npos) break;
        offset = separator + 1U;
    }
    return false;
}

[[nodiscard]] bool supports_iso_bmff_still_images() noexcept {
    const AVInputFormat* format = av_find_input_format("mov");
    return format != nullptr && has_name(format->name, "mov") &&
           (has_extension(format->extensions, "heic") || has_extension(format->extensions, "heif") ||
            has_extension(format->extensions, "avif"));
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

struct ScaleDeleter {
    void operator()(SwsContext* context) const noexcept { sws_freeContext(context); }
};

struct AvioDeleter {
    void operator()(AVIOContext* context) const noexcept {
        if (context != nullptr) avio_context_free(&context);
    }
};

[[nodiscard]] bool valid_options(const RasterImageDecodeOptions& options) noexcept {
    return options.maximum_input_bytes != 0U &&
           options.maximum_input_bytes <= kRasterImageDecoderMaximumInputBytes &&
           options.maximum_pixels != 0U && options.maximum_pixels <= kRasterImageDecoderMaximumPixels &&
           options.maximum_dimension != 0U && options.maximum_dimension <= kRasterImageDecoderMaximumDimension &&
           options.maximum_output_bytes != 0U &&
           options.maximum_output_bytes <= kRasterImageDecoderMaximumOutputBytes;
}

[[nodiscard]] OperationResult<DecodedRasterImage> decode_opened_image(
    std::unique_ptr<AVFormatContext, FormatDeleter> format,
    const RasterImageDecodeOptions& options, std::stop_token cancellation) {
    if (format == nullptr ||
        (!allowed_image_container(format->iformat) &&
         !(options.allow_iso_bmff_still_image && supports_iso_bmff_still_images() &&
           format->iformat != nullptr && has_name(format->iformat->name, "mov")))) {
        if (options.allow_iso_bmff_still_image && !supports_iso_bmff_still_images()) {
            return fail(OperationErrorCode::unsupported,
                        "The linked FFmpeg build does not expose HEIF/AVIF still-image container support.");
        }
        return fail(OperationErrorCode::unsupported, "The selected file is not a supported still-image container.");
    }
    int result = avformat_find_stream_info(format.get(), nullptr);
    if (result < 0) return ffmpeg_fail(result, "Reading image stream metadata");
    if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Image decoding was cancelled.");

    const int stream_index = av_find_best_stream(format.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (stream_index < 0) return ffmpeg_fail(stream_index, "Finding the image frame");
    AVStream* stream = format->streams[stream_index];
    if (stream == nullptr || stream->codecpar == nullptr) {
        return fail(OperationErrorCode::unsupported, "The selected image has no usable decoder parameters.");
    }
    const AVCodec* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    if (decoder == nullptr) return fail(OperationErrorCode::unsupported, "The linked FFmpeg build has no image decoder.");
    std::unique_ptr<AVCodecContext, CodecDeleter> codec(avcodec_alloc_context3(decoder));
    if (codec == nullptr) return fail(OperationErrorCode::internal_error, "FFmpeg could not allocate an image decoder.");
    result = avcodec_parameters_to_context(codec.get(), stream->codecpar);
    if (result < 0) return ffmpeg_fail(result, "Loading image decoder parameters");
    codec->max_pixels = static_cast<std::int64_t>(options.maximum_pixels);
    codec->thread_count = 2;
    result = avcodec_open2(codec.get(), decoder, nullptr);
    if (result < 0) return ffmpeg_fail(result, "Opening the image decoder");

    std::unique_ptr<AVPacket, PacketDeleter> packet(av_packet_alloc());
    std::unique_ptr<AVFrame, FrameDeleter> frame(av_frame_alloc());
    if (packet == nullptr || frame == nullptr) {
        return fail(OperationErrorCode::internal_error, "FFmpeg could not allocate image decode buffers.");
    }
    bool frame_ready = false;
    std::size_t packets_read = 0U;
    while (!frame_ready) {
        if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Image decoding was cancelled.");
        result = av_read_frame(format.get(), packet.get());
        if (result < 0) {
            if (result != AVERROR_EOF) return ffmpeg_fail(result, "Reading the selected image");
            result = avcodec_send_packet(codec.get(), nullptr);
            if (result < 0 && result != AVERROR_EOF) return ffmpeg_fail(result, "Flushing the image decoder");
            result = avcodec_receive_frame(codec.get(), frame.get());
            if (result < 0) return ffmpeg_fail(result, "Decoding the selected image");
            frame_ready = true;
            continue;
        }
        ++packets_read;
        if (packets_read > 100'000U) {
            return fail(OperationErrorCode::invalid_input, "The image container exceeds the bounded packet scan.");
        }
        const bool selected_stream = packet->stream_index == stream_index;
        result = selected_stream ? avcodec_send_packet(codec.get(), packet.get()) : 0;
        av_packet_unref(packet.get());
        if (result < 0 && result != AVERROR(EAGAIN)) return ffmpeg_fail(result, "Submitting image data");
        if (selected_stream) {
            result = avcodec_receive_frame(codec.get(), frame.get());
            if (result == 0) frame_ready = true;
            else if (result != AVERROR(EAGAIN) && result != AVERROR_EOF)
                return ffmpeg_fail(result, "Decoding the selected image");
        }
    }
    if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Image decoding was cancelled.");
    if (frame->width <= 0 || frame->height <= 0 ||
        static_cast<std::uint32_t>(frame->width) > options.maximum_dimension ||
        static_cast<std::uint32_t>(frame->height) > options.maximum_dimension) {
        return fail(OperationErrorCode::invalid_input, "Decoded image dimensions exceed the configured limits.");
    }
    const auto width = static_cast<std::size_t>(frame->width);
    const auto height = static_cast<std::size_t>(frame->height);
    if (width > options.maximum_pixels / height || width > std::numeric_limits<std::size_t>::max() / 4U) {
        return fail(OperationErrorCode::invalid_input, "Decoded image pixel count exceeds the configured limit.");
    }
    const auto pixel_count = width * height;
    const auto row_stride = width * 3U;
    if (height > std::numeric_limits<std::size_t>::max() / row_stride) {
        return fail(OperationErrorCode::invalid_input, "Decoded image buffer size overflows the supported range.");
    }
    const auto output_size = row_stride * height;
    const auto conversion_stride = width * (options.preserve_alpha ? 4U : 3U);
    if (height > std::numeric_limits<std::size_t>::max() / conversion_stride) {
        return fail(OperationErrorCode::invalid_input, "Decoded image buffer size overflows the supported range.");
    }
    const auto conversion_size = conversion_stride * height;
    if (conversion_size > options.maximum_output_bytes || output_size > options.maximum_output_bytes ||
        conversion_stride > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return fail(OperationErrorCode::invalid_input, "Decoded image exceeds the configured output limit.");
    }
    DecodedRasterImage output;
    output.width = static_cast<std::uint32_t>(frame->width);
    output.height = static_cast<std::uint32_t>(frame->height);
    output.row_stride = row_stride;
    if (options.validate_only) return output;

    std::unique_ptr<SwsContext, ScaleDeleter> scale(sws_getContext(frame->width, frame->height,
        static_cast<AVPixelFormat>(frame->format), frame->width, frame->height,
        options.preserve_alpha ? AV_PIX_FMT_RGBA : AV_PIX_FMT_RGB24,
        SWS_BILINEAR, nullptr, nullptr, nullptr));
    if (scale == nullptr) return fail(OperationErrorCode::unsupported, "FFmpeg cannot convert the image to the requested pixel format.");
    std::vector<std::uint8_t> converted_pixels(conversion_size);
    std::uint8_t* destination[4]{converted_pixels.data(), nullptr, nullptr, nullptr};
    int destination_stride[4]{static_cast<int>(conversion_stride), 0, 0, 0};
    const int converted = sws_scale(scale.get(), frame->data, frame->linesize, 0, frame->height,
                                    destination, destination_stride);
    if (converted != frame->height) return fail(OperationErrorCode::io_error, "FFmpeg returned an incomplete image conversion.");
    if (options.preserve_alpha) {
        output.alpha8.resize(pixel_count);
        for (std::size_t pixel = 0U; pixel < pixel_count; ++pixel) {
            if ((pixel & 0xffffU) == 0U && cancellation.stop_requested())
                return fail(OperationErrorCode::cancelled, "Image decoding was cancelled.");
            const auto source_offset = pixel * 4U;
            const auto rgb_offset = pixel * 3U;
            output.alpha8[pixel] = converted_pixels[source_offset + 3U];
            converted_pixels[rgb_offset] = converted_pixels[source_offset];
            converted_pixels[rgb_offset + 1U] = converted_pixels[source_offset + 1U];
            converted_pixels[rgb_offset + 2U] = converted_pixels[source_offset + 2U];
        }
        converted_pixels.resize(output_size);
    }
    output.rgb24 = std::move(converted_pixels);
    if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Image decoding was cancelled.");
    return output;
}

struct MemoryInput {
    std::span<const std::uint8_t> bytes;
    std::size_t offset{};
    const std::stop_token* cancellation{};
};

[[nodiscard]] int read_memory(void* opaque, std::uint8_t* destination, int destination_size) noexcept {
    auto* input = static_cast<MemoryInput*>(opaque);
    if (input == nullptr || destination == nullptr || destination_size <= 0) return AVERROR(EINVAL);
    if (input->cancellation != nullptr && input->cancellation->stop_requested()) return AVERROR_EXIT;
    if (input->offset >= input->bytes.size()) return AVERROR_EOF;
    const auto count = std::min(static_cast<std::size_t>(destination_size),
                                input->bytes.size() - input->offset);
    std::memcpy(destination, input->bytes.data() + input->offset, count);
    input->offset += count;
    return static_cast<int>(count);
}

[[nodiscard]] std::int64_t seek_memory(void* opaque, std::int64_t offset, int whence) noexcept {
    auto* input = static_cast<MemoryInput*>(opaque);
    if (input == nullptr || input->bytes.size() > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max()))
        return AVERROR(EINVAL);
    if (input->cancellation != nullptr && input->cancellation->stop_requested()) return AVERROR_EXIT;
    if ((whence & AVSEEK_SIZE) != 0) return static_cast<std::int64_t>(input->bytes.size());
    whence &= ~AVSEEK_FORCE;
    std::int64_t base{};
    if (whence == SEEK_SET) base = 0;
    else if (whence == SEEK_CUR) base = static_cast<std::int64_t>(input->offset);
    else if (whence == SEEK_END) base = static_cast<std::int64_t>(input->bytes.size());
    else return AVERROR(EINVAL);
    if ((offset > 0 && base > std::numeric_limits<std::int64_t>::max() - offset) ||
        (offset < 0 && base < std::numeric_limits<std::int64_t>::min() - offset)) return AVERROR(EINVAL);
    const auto target = base + offset;
    if (target < 0 || target > static_cast<std::int64_t>(input->bytes.size())) return AVERROR(EINVAL);
    input->offset = static_cast<std::size_t>(target);
    return target;
}

} // namespace

OperationResult<DecodedRasterImage>
decode_raster_image_file(const std::filesystem::path& path, const RasterImageDecodeOptions& options,
                         std::stop_token cancellation) {
    if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Image decoding was cancelled.");
    if (path.empty() || !valid_options(options)) {
        return fail(OperationErrorCode::invalid_input, "Image decoder limits or path are outside supported bounds.");
    }

    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        return fail(OperationErrorCode::invalid_input, "The selected image must be an ordinary non-symlink file.");
    }
    const auto input_bytes = std::filesystem::file_size(path, filesystem_error);
    if (filesystem_error) return fail(OperationErrorCode::io_error, "The selected image size could not be read.");
    if (input_bytes == 0U || input_bytes > options.maximum_input_bytes) {
        return fail(OperationErrorCode::invalid_input, "The selected image is empty or exceeds the input byte limit.");
    }
    const auto path_text = path_as_utf8(path);
    if (path_text.empty() || path_text.find('\0') != std::string::npos) {
        return fail(OperationErrorCode::invalid_input, "The selected image path is not valid UTF-8.");
    }

    AVFormatContext* raw_format = avformat_alloc_context();
    if (raw_format == nullptr) return fail(OperationErrorCode::internal_error, "FFmpeg could not allocate an image context.");
    raw_format->probesize = static_cast<std::int64_t>(std::min<std::size_t>(options.maximum_input_bytes, 8U << 20U));
    raw_format->max_analyze_duration = 2LL * AV_TIME_BASE;
    raw_format->interrupt_callback.callback = interrupt_on_stop;
    raw_format->interrupt_callback.opaque = &cancellation;
    AVFormatContext* opened_format = raw_format;
    int result = avformat_open_input(&opened_format, path_text.c_str(), nullptr, nullptr);
    if (result < 0) {
        if (opened_format != nullptr) avformat_close_input(&opened_format);
        return ffmpeg_fail(result, "Opening the selected image");
    }
    std::unique_ptr<AVFormatContext, FormatDeleter> format(opened_format);
    return decode_opened_image(std::move(format), options, cancellation);
}

OperationResult<DecodedRasterImage>
decode_raster_image_bytes(std::span<const std::uint8_t> bytes, const RasterImageDecodeOptions& options,
                          std::stop_token cancellation) {
    if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Image decoding was cancelled.");
    if (!valid_options(options) || bytes.empty() || bytes.size() > options.maximum_input_bytes) {
        return fail(OperationErrorCode::invalid_input, "Image decoder limits or input bytes are outside supported bounds.");
    }
    if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max())) {
        return fail(OperationErrorCode::invalid_input, "Image input exceeds the supported addressable size.");
    }
    if (options.allow_iso_bmff_still_image && !supports_iso_bmff_still_images()) {
        return fail(OperationErrorCode::unsupported,
                    "The linked FFmpeg build does not expose HEIF/AVIF still-image container support.");
    }

    MemoryInput memory{bytes, 0U, &cancellation};
    constexpr int kAvioBufferBytes = 32 * 1024;
    auto* buffer = static_cast<std::uint8_t*>(av_malloc(static_cast<std::size_t>(kAvioBufferBytes)));
    if (buffer == nullptr) return fail(OperationErrorCode::internal_error, "FFmpeg could not allocate image input buffers.");
    AVIOContext* raw_io = avio_alloc_context(buffer, kAvioBufferBytes, 0, &memory, read_memory, nullptr, seek_memory);
    if (raw_io == nullptr) {
        av_free(buffer);
        return fail(OperationErrorCode::internal_error, "FFmpeg could not allocate an in-memory image reader.");
    }
    std::unique_ptr<AVIOContext, AvioDeleter> io(raw_io);

    AVFormatContext* raw_format = avformat_alloc_context();
    if (raw_format == nullptr) return fail(OperationErrorCode::internal_error, "FFmpeg could not allocate an image context.");
    raw_format->pb = io.get();
    raw_format->flags |= AVFMT_FLAG_CUSTOM_IO;
    raw_format->probesize = static_cast<std::int64_t>(std::min<std::size_t>(bytes.size(), 8U << 20U));
    raw_format->max_analyze_duration = 2LL * AV_TIME_BASE;
    raw_format->interrupt_callback.callback = interrupt_on_stop;
    raw_format->interrupt_callback.opaque = &cancellation;
    AVFormatContext* opened_format = raw_format;
    const int result = avformat_open_input(&opened_format, nullptr, nullptr, nullptr);
    if (result < 0) {
        if (opened_format != nullptr) avformat_close_input(&opened_format);
        return ffmpeg_fail(result, "Opening the in-memory image");
    }
    std::unique_ptr<AVFormatContext, FormatDeleter> format(opened_format);
    return decode_opened_image(std::move(format), options, cancellation);
}

} // namespace nudglet::diagnostics
