// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/ffmpeg_image_encoder.h"

extern "C" {
#include <libavcodec/avcodec.h>
}

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>

namespace nudglet::diagnostics {
namespace {

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return failure(OperationErrorCode::cancelled, "PNG encoding was cancelled.");
}

struct CodecDeleter {
    void operator()(AVCodecContext* context) const noexcept { avcodec_free_context(&context); }
};

struct FrameDeleter {
    void operator()(AVFrame* frame) const noexcept { av_frame_free(&frame); }
};

struct PacketDeleter {
    void operator()(AVPacket* packet) const noexcept { av_packet_free(&packet); }
};

} // namespace

OperationResult<std::vector<std::uint8_t>>
encode_raster_png(const RgbaRasterView& image, std::size_t maximum_output_bytes,
                  std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    if (image.width == 0U || image.height == 0U ||
        image.width > kRasterImageEncoderMaximumDimension || image.height > kRasterImageEncoderMaximumDimension ||
        image.width > kRasterImageEncoderMaximumPixels / image.height || maximum_output_bytes == 0U ||
        maximum_output_bytes > kRasterImageEncoderMaximumOutputBytes) {
        return failure(OperationErrorCode::invalid_input, "PNG dimensions or limits exceed the supported bounds.");
    }
    const auto minimum_row_bytes = static_cast<std::size_t>(image.width) * 4U;
    if (image.row_stride < minimum_row_bytes ||
        image.row_stride > kRasterImageEncoderMaximumOutputBytes ||
        static_cast<std::size_t>(image.height - 1U) >
            (std::numeric_limits<std::size_t>::max() - minimum_row_bytes) / image.row_stride) {
        return failure(OperationErrorCode::invalid_input, "The RGBA row stride is invalid or overflows the image buffer.");
    }
    const auto required_bytes = static_cast<std::size_t>(image.height - 1U) * image.row_stride + minimum_row_bytes;
    if (required_bytes > image.rgba8.size() || image.rgba8.size() > kRasterImageEncoderMaximumOutputBytes ||
        image.row_stride > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return failure(OperationErrorCode::invalid_input, "The RGBA pixel buffer exceeds the supported bounds.");
    }

    const AVCodec* encoder = avcodec_find_encoder(AV_CODEC_ID_PNG);
    if (encoder == nullptr) return failure(OperationErrorCode::unsupported, "The linked FFmpeg build has no PNG encoder.");
#if LIBAVCODEC_VERSION_MAJOR >= 61
    const void* supported_formats = nullptr;
    int supported_format_count = 0;
    if (avcodec_get_supported_config(nullptr, encoder, AV_CODEC_CONFIG_PIX_FORMAT, 0U, &supported_formats,
                                    &supported_format_count) == 0 &&
        supported_formats != nullptr) {
        const auto* formats = static_cast<const AVPixelFormat*>(supported_formats);
        bool rgba_supported = false;
        for (int index = 0; index < supported_format_count; ++index)
            rgba_supported = rgba_supported || formats[index] == AV_PIX_FMT_RGBA;
        if (!rgba_supported)
            return failure(OperationErrorCode::unsupported, "The linked PNG encoder does not support RGBA output.");
    }
#else
    if (encoder->pix_fmts != nullptr) {
        bool rgba_supported = false;
        for (const auto* format = encoder->pix_fmts; *format != AV_PIX_FMT_NONE; ++format)
            rgba_supported = rgba_supported || *format == AV_PIX_FMT_RGBA;
        if (!rgba_supported)
            return failure(OperationErrorCode::unsupported, "The linked PNG encoder does not support RGBA output.");
    }
#endif

    std::unique_ptr<AVCodecContext, CodecDeleter> context(avcodec_alloc_context3(encoder));
    if (context == nullptr) return failure(OperationErrorCode::internal_error, "Could not allocate the PNG encoder.");
    context->width = static_cast<int>(image.width);
    context->height = static_cast<int>(image.height);
    context->pix_fmt = AV_PIX_FMT_RGBA;
    context->time_base = AVRational{1, 1};
    context->thread_count = 1;
    context->compression_level = 6;
    int status = avcodec_open2(context.get(), encoder, nullptr);
    if (status < 0) return failure(OperationErrorCode::unsupported, "The linked PNG encoder could not open RGBA mode.");

    std::unique_ptr<AVFrame, FrameDeleter> frame(av_frame_alloc());
    std::unique_ptr<AVPacket, PacketDeleter> packet(av_packet_alloc());
    if (frame == nullptr || packet == nullptr)
        return failure(OperationErrorCode::internal_error, "Could not allocate PNG encoding buffers.");
    frame->format = AV_PIX_FMT_RGBA;
    frame->width = context->width;
    frame->height = context->height;
    frame->pts = 0;
    status = av_frame_get_buffer(frame.get(), 32);
    if (status < 0) return failure(OperationErrorCode::internal_error, "Could not allocate PNG frame pixels.");
    status = av_frame_make_writable(frame.get());
    if (status < 0) return failure(OperationErrorCode::internal_error, "The PNG frame pixels are not writable.");
    for (std::uint32_t row = 0U; row < image.height; ++row) {
        if ((row & 0x3fU) == 0U && cancellation.stop_requested()) return cancelled();
        std::copy_n(image.rgba8.data() + static_cast<std::size_t>(row) * image.row_stride,
                    minimum_row_bytes,
                    frame->data[0] + static_cast<std::size_t>(row) * frame->linesize[0]);
    }

    std::vector<std::uint8_t> encoded;
    const auto drain = [&](bool flushing) -> OperationResult<bool> {
        for (;;) {
            if (cancellation.stop_requested()) return cancelled();
            status = avcodec_receive_packet(context.get(), packet.get());
            if (status == AVERROR_EOF) return true;
            if (status == AVERROR(EAGAIN)) return !flushing;
            if (status < 0) return failure(OperationErrorCode::io_error, "The PNG encoder failed to emit image data.");
            if (packet->size < 0 || static_cast<std::size_t>(packet->size) > maximum_output_bytes - encoded.size())
                return failure(OperationErrorCode::io_error, "The encoded PNG exceeds the configured output limit.");
            encoded.insert(encoded.end(), packet->data, packet->data + packet->size);
            av_packet_unref(packet.get());
        }
    };

    status = avcodec_send_frame(context.get(), frame.get());
    if (status < 0) return failure(OperationErrorCode::io_error, "The PNG encoder rejected the image pixels.");
    auto drained = drain(false);
    if (std::holds_alternative<OperationError>(drained)) return std::get<OperationError>(std::move(drained));
    status = avcodec_send_frame(context.get(), nullptr);
    if (status == AVERROR(EAGAIN)) {
        drained = drain(false);
        if (std::holds_alternative<OperationError>(drained)) return std::get<OperationError>(std::move(drained));
        status = avcodec_send_frame(context.get(), nullptr);
    }
    if (status < 0 && status != AVERROR_EOF)
        return failure(OperationErrorCode::io_error, "The PNG encoder could not finish the image.");
    if (status != AVERROR_EOF) {
        drained = drain(true);
        if (std::holds_alternative<OperationError>(drained)) return std::get<OperationError>(std::move(drained));
        if (!std::get<bool>(drained))
            return failure(OperationErrorCode::io_error, "The PNG encoder returned an incomplete image.");
    }
    if (cancellation.stop_requested()) return cancelled();
    if (encoded.empty()) return failure(OperationErrorCode::io_error, "The PNG encoder returned no image bytes.");
    return encoded;
}

} // namespace nudglet::diagnostics
