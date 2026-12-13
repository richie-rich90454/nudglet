// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/whisper_cpp_audio_transcription_provider.h"
#include "nudglet/diagnostics/audio_speaker_diarizer.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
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

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
#include <libswresample/swresample.h>
}

#if defined(NUDGLET_HAS_WHISPER)
#include <whisper.h>
#endif

namespace nudglet::diagnostics {
namespace {

constexpr int kWhisperSampleRate = 16'000;
constexpr std::size_t kIoBufferBytes = 32U << 10U;

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] bool media_type_has_decoder(std::string_view media_type) noexcept {
    constexpr std::array<std::string_view, 11U> supported{
        "audio/aac", "audio/flac", "audio/mp3", "audio/mpeg", "audio/mp4", "audio/ogg",
        "audio/opus", "audio/wav", "audio/wave", "audio/webm", "audio/x-flac"};
    return std::find(supported.begin(), supported.end(), media_type) != supported.end();
}

[[nodiscard]] const AVInputFormat* input_format_for_media_type(std::string_view media_type) noexcept {
    const char* name = nullptr;
    if (media_type == "audio/wav" || media_type == "audio/wave") {
        name = "wav";
    } else if (media_type == "audio/mpeg" || media_type == "audio/mp3") {
        name = "mp3";
    } else if (media_type == "audio/ogg" || media_type == "audio/opus") {
        name = "ogg";
    } else if (media_type == "audio/flac" || media_type == "audio/x-flac") {
        name = "flac";
    } else if (media_type == "audio/aac") {
        name = "aac";
    } else if (media_type == "audio/mp4") {
        name = "mov";
    } else if (media_type == "audio/webm") {
        name = "matroska";
    }
    return name != nullptr ? av_find_input_format(name) : nullptr;
}

struct MemoryInput {
    std::string_view bytes;
    std::size_t position{};
    std::stop_token cancellation;
};

[[nodiscard]] int read_memory(void* opaque, std::uint8_t* output, int requested) noexcept {
    auto* input = static_cast<MemoryInput*>(opaque);
    if (input == nullptr || output == nullptr || requested <= 0) {
        return AVERROR(EINVAL);
    }
    if (input->cancellation.stop_requested()) {
        return AVERROR_EXIT;
    }
    if (input->position >= input->bytes.size()) {
        return AVERROR_EOF;
    }
    const auto remaining = input->bytes.size() - input->position;
    const auto count = std::min(remaining, static_cast<std::size_t>(requested));
    std::memcpy(output, input->bytes.data() + input->position, count);
    input->position += count;
    return static_cast<int>(count);
}

[[nodiscard]] std::int64_t seek_memory(void* opaque, std::int64_t offset, int whence) noexcept {
    auto* input = static_cast<MemoryInput*>(opaque);
    if (input == nullptr) {
        return AVERROR(EINVAL);
    }
    if ((whence & AVSEEK_SIZE) != 0) {
        if (input->bytes.size() > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max())) {
            return AVERROR(EOVERFLOW);
        }
        return static_cast<std::int64_t>(input->bytes.size());
    }
    whence &= ~AVSEEK_FORCE;
    std::int64_t base = 0;
    switch (whence) {
    case SEEK_SET:
        base = 0;
        break;
    case SEEK_CUR:
        base = static_cast<std::int64_t>(input->position);
        break;
    case SEEK_END:
        base = static_cast<std::int64_t>(input->bytes.size());
        break;
    default:
        return AVERROR(EINVAL);
    }
    if ((offset > 0 && base > std::numeric_limits<std::int64_t>::max() - offset) ||
        (offset < 0 && base < std::numeric_limits<std::int64_t>::min() - offset)) {
        return AVERROR(EOVERFLOW);
    }
    const auto destination = base + offset;
    if (destination < 0 || static_cast<std::uint64_t>(destination) > input->bytes.size()) {
        return AVERROR(EINVAL);
    }
    input->position = static_cast<std::size_t>(destination);
    return destination;
}

[[nodiscard]] int reject_secondary_io(AVFormatContext*, AVIOContext**, const char*, int,
                                      AVDictionary**) noexcept {
    return AVERROR(EPERM);
}

struct FormatCloser {
    void operator()(AVFormatContext* value) const noexcept {
        if (value != nullptr) {
            avformat_close_input(&value);
        }
    }
};

struct AvioCloser {
    void operator()(AVIOContext* value) const noexcept {
        if (value != nullptr) {
            avio_context_free(&value);
        }
    }
};

struct CodecCloser {
    void operator()(AVCodecContext* value) const noexcept {
        avcodec_free_context(&value);
    }
};

struct PacketCloser {
    void operator()(AVPacket* value) const noexcept {
        av_packet_free(&value);
    }
};

struct FrameCloser {
    void operator()(AVFrame* value) const noexcept {
        av_frame_free(&value);
    }
};

struct ResamplerCloser {
    void operator()(SwrContext* value) const noexcept {
        swr_free(&value);
    }
};

struct ChannelLayoutCloser {
    void operator()(AVChannelLayout* value) const noexcept {
        av_channel_layout_uninit(value);
    }
};

using FormatPtr = std::unique_ptr<AVFormatContext, FormatCloser>;
using AvioPtr = std::unique_ptr<AVIOContext, AvioCloser>;
using CodecPtr = std::unique_ptr<AVCodecContext, CodecCloser>;
using PacketPtr = std::unique_ptr<AVPacket, PacketCloser>;
using FramePtr = std::unique_ptr<AVFrame, FrameCloser>;
using ResamplerPtr = std::unique_ptr<SwrContext, ResamplerCloser>;

struct DecodedAudio {
    std::vector<float> samples;
    std::uint64_t duration_ms{};
};

[[nodiscard]] OperationResult<bool> append_resampled_frame(
    SwrContext* resampler, const AVFrame* frame, std::vector<float>& samples,
    std::size_t maximum_decoded_bytes, std::uint64_t maximum_duration_ms,
    std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled, "Audio transcription was cancelled by the caller.");
    }
    const auto delay = swr_get_delay(resampler, frame->sample_rate);
    if (delay < 0 || frame->nb_samples < 0 || delay > std::numeric_limits<std::int64_t>::max() - frame->nb_samples) {
        return failure(OperationErrorCode::invalid_input, "The selected audio contains invalid sample bounds.");
    }
    const auto needed = av_rescale_rnd(delay + frame->nb_samples, kWhisperSampleRate,
                                       frame->sample_rate, AV_ROUND_UP);
    if (needed < 0 || static_cast<std::uint64_t>(needed) > std::numeric_limits<std::size_t>::max()) {
        return failure(OperationErrorCode::invalid_input, "Decoded audio exceeds the configured memory limit.");
    }
    const auto output_samples = static_cast<std::size_t>(needed);
    if (output_samples > (maximum_decoded_bytes / sizeof(float)) -
                             std::min(samples.size(), maximum_decoded_bytes / sizeof(float))) {
        return failure(OperationErrorCode::invalid_input, "Decoded audio exceeds the configured memory limit.");
    }
    const auto maximum_samples = static_cast<std::uint64_t>(maximum_duration_ms) *
                                 static_cast<std::uint64_t>(kWhisperSampleRate) / 1'000U;
    if (static_cast<std::uint64_t>(samples.size()) + static_cast<std::uint64_t>(output_samples) > maximum_samples) {
        return failure(OperationErrorCode::invalid_input, "Decoded audio exceeds the configured duration limit.");
    }
    std::vector<float> chunk(output_samples);
    std::uint8_t* output_data[1U]{reinterpret_cast<std::uint8_t*>(chunk.data())};
    const std::uint8_t** input_data = const_cast<const std::uint8_t**>(frame->extended_data);
    const int converted = swr_convert(resampler, output_data, static_cast<int>(needed), input_data, frame->nb_samples);
    if (converted < 0) {
        return failure(OperationErrorCode::unsupported, "The selected audio could not be converted for local recognition.");
    }
    chunk.resize(static_cast<std::size_t>(converted));
    if (chunk.size() > (maximum_decoded_bytes / sizeof(float)) - samples.size()) {
        return failure(OperationErrorCode::invalid_input, "Decoded audio exceeds the configured memory limit.");
    }
    samples.insert(samples.end(), chunk.begin(), chunk.end());
    return true;
}

[[nodiscard]] OperationResult<DecodedAudio> decode_audio(
    std::string_view bytes, std::string_view media_type, std::size_t maximum_decoded_bytes,
    std::uint64_t maximum_duration_ms, std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled, "Audio transcription was cancelled by the caller.");
    }
    const auto* input_format = input_format_for_media_type(media_type);
    if (input_format == nullptr) {
        return failure(OperationErrorCode::unsupported, "The local audio decoder does not support the selected format.");
    }
    if (maximum_decoded_bytes < sizeof(float) || maximum_decoded_bytes > kWhisperCppHardMaximumDecodedAudioBytes ||
        maximum_duration_ms == 0U || maximum_duration_ms > kWhisperCppHardMaximumDurationMs) {
        return failure(OperationErrorCode::invalid_input, "The local audio resource limits are outside supported bounds.");
    }

    MemoryInput memory{bytes, 0U, cancellation};
    auto* buffer = static_cast<std::uint8_t*>(av_malloc(kIoBufferBytes));
    if (buffer == nullptr) {
        return failure(OperationErrorCode::internal_error, "The local audio decoder could not allocate its input buffer.");
    }
    AvioPtr io(avio_alloc_context(buffer, static_cast<int>(kIoBufferBytes), 0, &memory,
                                  read_memory, nullptr, seek_memory));
    if (!io) {
        av_free(buffer);
        return failure(OperationErrorCode::internal_error, "The local audio decoder could not initialize its input buffer.");
    }
    FormatPtr format(avformat_alloc_context());
    if (!format) {
        return failure(OperationErrorCode::internal_error, "The local audio decoder could not allocate its container context.");
    }
    format->pb = io.get();
    format->flags |= AVFMT_FLAG_CUSTOM_IO;
    format->io_open = reject_secondary_io;
    format->probesize = static_cast<std::int64_t>(std::min<std::size_t>(bytes.size(), 8U << 20U));
    format->max_analyze_duration = 5LL * AV_TIME_BASE;
    auto* opened_format = format.release();
    const int open_status = avformat_open_input(&opened_format, nullptr, input_format, nullptr);
    if (open_status < 0 || opened_format == nullptr) {
        if (opened_format != nullptr) {
            avformat_close_input(&opened_format);
        }
        return failure(OperationErrorCode::unsupported, "The selected audio container could not be opened.");
    }
    format.reset(opened_format);
    if (avformat_find_stream_info(format.get(), nullptr) < 0 || cancellation.stop_requested()) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Audio transcription was cancelled by the caller.");
        }
        return failure(OperationErrorCode::unsupported, "The selected audio has no readable stream information.");
    }
    const int stream_index = av_find_best_stream(format.get(), AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (stream_index < 0) {
        return failure(OperationErrorCode::unsupported, "The selected recording has no decodable audio stream.");
    }
    auto* stream = format->streams[stream_index];
    if (stream == nullptr || stream->codecpar == nullptr) {
        return failure(OperationErrorCode::unsupported, "The selected recording has invalid audio stream metadata.");
    }
    const auto* decoder = avcodec_find_decoder(stream->codecpar->codec_id);
    if (decoder == nullptr) {
        return failure(OperationErrorCode::unsupported, "This FFmpeg build has no decoder for the selected audio codec.");
    }
    CodecPtr codec(avcodec_alloc_context3(decoder));
    if (!codec || avcodec_parameters_to_context(codec.get(), stream->codecpar) < 0) {
        return failure(OperationErrorCode::internal_error, "The local audio decoder could not initialize the audio codec.");
    }
    codec->thread_count = 4;
    codec->thread_type = FF_THREAD_FRAME;
    if (avcodec_open2(codec.get(), decoder, nullptr) < 0 || codec->sample_rate <= 0 ||
        codec->sample_rate > 768'000 || codec->ch_layout.nb_channels <= 0 ||
        codec->ch_layout.nb_channels > 64 || !av_channel_layout_check(&codec->ch_layout)) {
        return failure(OperationErrorCode::unsupported, "The selected audio codec has unsupported sample metadata.");
    }
    AVChannelLayout output_layout{};
    av_channel_layout_default(&output_layout, 1);
    SwrContext* raw_resampler = nullptr;
    const int resampler_status = swr_alloc_set_opts2(&raw_resampler, &output_layout, AV_SAMPLE_FMT_FLT,
                                                     kWhisperSampleRate, &codec->ch_layout,
                                                     codec->sample_fmt, codec->sample_rate, 0, nullptr);
    av_channel_layout_uninit(&output_layout);
    ResamplerPtr resampler(raw_resampler);
    if (resampler_status < 0 || !resampler || swr_init(resampler.get()) < 0) {
        return failure(OperationErrorCode::unsupported, "The selected audio format cannot be resampled locally.");
    }
    PacketPtr packet(av_packet_alloc());
    FramePtr frame(av_frame_alloc());
    if (!packet || !frame) {
        return failure(OperationErrorCode::internal_error, "The local audio decoder could not allocate its frame buffers.");
    }

    DecodedAudio decoded;
    decoded.samples.reserve(std::min(maximum_decoded_bytes / sizeof(float),
                                     static_cast<std::size_t>(kWhisperSampleRate) * 60U));
    const auto consume_frames = [&]() -> OperationResult<bool> {
        while (true) {
            if (cancellation.stop_requested()) {
                return failure(OperationErrorCode::cancelled, "Audio transcription was cancelled by the caller.");
            }
            const int receive_status = avcodec_receive_frame(codec.get(), frame.get());
            if (receive_status == AVERROR(EAGAIN) || receive_status == AVERROR_EOF) {
                return true;
            }
            if (receive_status < 0) {
                return failure(OperationErrorCode::unsupported, "The selected audio stream could not be decoded.");
            }
            if (frame->sample_rate != codec->sample_rate || frame->format != codec->sample_fmt ||
                (frame->ch_layout.nb_channels > 0 &&
                 av_channel_layout_compare(&frame->ch_layout, &codec->ch_layout) != 0)) {
                av_frame_unref(frame.get());
                return failure(OperationErrorCode::unsupported, "The selected audio stream changes sample format while decoding.");
            }
            auto appended = append_resampled_frame(resampler.get(), frame.get(), decoded.samples,
                                                   maximum_decoded_bytes, maximum_duration_ms, cancellation);
            av_frame_unref(frame.get());
            if (const auto* decode_error = std::get_if<OperationError>(&appended)) {
                return *decode_error;
            }
        }
    };

    int status = 0;
    while ((status = av_read_frame(format.get(), packet.get())) >= 0) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Audio transcription was cancelled by the caller.");
        }
        if (packet->stream_index == stream_index) {
            status = avcodec_send_packet(codec.get(), packet.get());
            av_packet_unref(packet.get());
            if (status < 0) {
                return failure(OperationErrorCode::unsupported, "The selected audio stream could not be decoded.");
            }
            auto consumed = consume_frames();
            if (const auto* decode_error = std::get_if<OperationError>(&consumed)) {
                return *decode_error;
            }
        } else {
            av_packet_unref(packet.get());
        }
    }
    if (status != AVERROR_EOF) {
        return failure(cancellation.stop_requested() ? OperationErrorCode::cancelled : OperationErrorCode::unsupported,
                       cancellation.stop_requested() ? "Audio transcription was cancelled by the caller."
                                                     : "The selected audio stream could not be read.");
    }
    if (avcodec_send_packet(codec.get(), nullptr) < 0) {
        return failure(OperationErrorCode::unsupported, "The selected audio stream could not be finalized.");
    }
    auto consumed = consume_frames();
    if (const auto* decode_error = std::get_if<OperationError>(&consumed)) {
        return *decode_error;
    }
    while (true) {
        const auto delayed = swr_get_delay(resampler.get(), kWhisperSampleRate);
        if (delayed <= 0) {
            break;
        }
        if (static_cast<std::uint64_t>(delayed) > maximum_decoded_bytes / sizeof(float) - decoded.samples.size()) {
            return failure(OperationErrorCode::invalid_input, "Decoded audio exceeds the configured memory limit.");
        }
        std::vector<float> chunk(static_cast<std::size_t>(delayed));
        std::uint8_t* output_data[1U]{reinterpret_cast<std::uint8_t*>(chunk.data())};
        const int converted = swr_convert(resampler.get(), output_data, static_cast<int>(chunk.size()), nullptr, 0);
        if (converted < 0) {
            return failure(OperationErrorCode::unsupported, "The selected audio could not be finalized for local recognition.");
        }
        chunk.resize(static_cast<std::size_t>(converted));
        decoded.samples.insert(decoded.samples.end(), chunk.begin(), chunk.end());
        if (converted == 0) {
            break;
        }
    }
    if (decoded.samples.empty()) {
        return failure(OperationErrorCode::invalid_input, "The selected recording contains no decodable audio samples.");
    }
    decoded.duration_ms = (static_cast<std::uint64_t>(decoded.samples.size()) * 1'000U) /
                          static_cast<std::uint64_t>(kWhisperSampleRate);
    if (decoded.duration_ms == 0U || decoded.duration_ms > maximum_duration_ms) {
        return failure(OperationErrorCode::invalid_input, "Decoded audio exceeds the configured duration limit.");
    }
    return decoded;
}

[[nodiscard]] bool validate_model(const WhisperCppAudioTranscriptionProviderOptions& options) noexcept {
    if (options.model_path.empty() || options.maximum_model_bytes == 0U ||
        options.maximum_model_bytes > kWhisperCppHardMaximumModelBytes || options.thread_count == 0U ||
        options.thread_count > kWhisperCppHardMaximumThreads || options.maximum_decoded_audio_bytes < sizeof(float) ||
        options.maximum_decoded_audio_bytes > kWhisperCppHardMaximumDecodedAudioBytes ||
        options.maximum_duration_ms == 0U || options.maximum_duration_ms > kWhisperCppHardMaximumDurationMs) {
        return false;
    }
    std::error_code error;
    const auto model_status = std::filesystem::symlink_status(options.model_path, error);
    if (error || !std::filesystem::is_regular_file(model_status)) {
        return false;
    }
#if defined(_WIN32)
    const DWORD attributes = GetFileAttributesW(options.model_path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0U) {
        return false;
    }
#endif
    const auto size = std::filesystem::file_size(options.model_path, error);
    return !error && size > 0U && size <= options.maximum_model_bytes;
}

#if defined(NUDGLET_HAS_WHISPER)
void discard_whisper_log(enum ggml_log_level, const char*, void*) noexcept {}

void silence_whisper_logs() noexcept {
    // whisper.cpp's logger is process-global. Suppressing it prevents the upstream library from
    // printing selected model paths or decoder diagnostics that bypass this adapter's safe errors.
    whisper_log_set(discard_whisper_log, nullptr);
}

struct WhisperCallbacks {
    std::stop_token cancellation;
    const std::function<void(double, std::string_view)>* report_progress{};
    bool progress_callback_failed{};
};

void whisper_progress(struct whisper_context*, struct whisper_state*, int progress, void* opaque) noexcept {
    auto* callbacks = static_cast<WhisperCallbacks*>(opaque);
    if (callbacks == nullptr || callbacks->report_progress == nullptr || !*callbacks->report_progress) {
        return;
    }
    try {
        const auto bounded = std::clamp(progress, 0, 100);
        (*callbacks->report_progress)(static_cast<double>(bounded) / 100.0, "local recognition");
    } catch (...) {
        callbacks->progress_callback_failed = true;
    }
}

bool whisper_abort(void* opaque) noexcept {
    const auto* callbacks = static_cast<const WhisperCallbacks*>(opaque);
    return callbacks == nullptr || callbacks->cancellation.stop_requested() || callbacks->progress_callback_failed;
}

struct WhisperContextCloser {
    void operator()(whisper_context* value) const noexcept {
        if (value != nullptr) {
            whisper_free(value);
        }
    }
};

[[nodiscard]] std::string whisper_model_path_utf8(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
#else
    return path.string();
#endif
}

[[nodiscard]] std::optional<std::string> whisper_language(std::string_view requested) {
    if (requested == "auto") {
        return std::string{"auto"};
    }
    const auto separator = requested.find('-');
    std::string primary(requested.substr(0U, separator));
    std::transform(primary.begin(), primary.end(), primary.begin(), [](char value) {
        return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
    });
    return whisper_lang_id(primary.c_str()) >= 0 ? std::optional<std::string>{primary} : std::nullopt;
}
#endif

} // namespace

WhisperCppAudioTranscriptionProvider::WhisperCppAudioTranscriptionProvider(
    WhisperCppAudioTranscriptionProviderOptions options)
    : options_(std::move(options)),
      disclosure_{"whisper-cpp-local", "Local Whisper.cpp", AudioTranscriptionProviderKind::local,
                  "whisper.cpp", "Caller-selected local model", "This device",
                  "Audio and transcript are processed in memory and are not retained by this adapter.",
                  false, true, true,
                  {"audio/aac", "audio/flac", "audio/mp3", "audio/mpeg", "audio/mp4", "audio/ogg",
                   "audio/opus", "audio/wav", "audio/wave", "audio/webm", "audio/x-flac"}} {}

const AudioTranscriptionProviderDisclosure& WhisperCppAudioTranscriptionProvider::disclosure() const noexcept {
    return disclosure_;
}

OperationResult<AudioTranscriptionProviderResponse> WhisperCppAudioTranscriptionProvider::transcribe(
    const AudioTranscriptionProviderRequest& request, std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled, "Audio transcription was cancelled by the caller.");
    }
    if (!whisper_cpp_backend_available()) {
        return failure(OperationErrorCode::unsupported, "Local Whisper.cpp recognition is unavailable in this build.");
    }
    if (!validate_model(options_)) {
        return failure(OperationErrorCode::not_found, "The selected local Whisper model is unavailable or exceeds its configured limit.");
    }
    if (request.audio_bytes.empty() || request.audio_bytes.size() > kAudioTranscriberHardMaximumInputBytes ||
        request.maximum_segments == 0U || request.maximum_segments > kAudioTranscriberHardMaximumSegments ||
        request.maximum_text_bytes == 0U || request.maximum_text_bytes > kAudioTranscriberHardMaximumTextBytes ||
        request.maximum_intervals == 0U || request.maximum_intervals > kAudioTranscriberHardMaximumIntervals ||
        request.maximum_speakers == 0U || request.maximum_speakers > kAudioTranscriberHardMaximumSpeakers ||
        !media_type_has_decoder(request.media_type)) {
        return failure(OperationErrorCode::invalid_input, "The selected audio or transcript limits are not supported by the local provider.");
    }
#if !defined(NUDGLET_HAS_WHISPER)
    (void)request;
    return failure(OperationErrorCode::unsupported, "Local Whisper.cpp recognition is unavailable in this build.");
#else
    const auto language = whisper_language(request.requested_language);
    if (!language.has_value()) {
        return failure(OperationErrorCode::unsupported, "The local Whisper model does not support the selected language tag.");
    }
    if (request.report_progress) {
        try {
            request.report_progress(0.0, "decoding local audio");
        } catch (...) {
            return failure(OperationErrorCode::internal_error, "The progress callback could not complete.");
        }
    }
    auto decoded_result = decode_audio(request.audio_bytes, request.media_type,
                                       options_.maximum_decoded_audio_bytes,
                                       options_.maximum_duration_ms, cancellation);
    if (const auto* decode_error = std::get_if<OperationError>(&decoded_result)) {
        return *decode_error;
    }
    auto decoded = std::get<DecodedAudio>(std::move(decoded_result));
    if (decoded.samples.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return failure(OperationErrorCode::invalid_input, "Decoded audio exceeds the local recognizer's sample limit.");
    }
    if (request.duration_ms.has_value() && decoded.duration_ms > *request.duration_ms) {
        return failure(OperationErrorCode::invalid_input, "Decoded audio exceeds the declared input duration.");
    }
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled, "Audio transcription was cancelled by the caller.");
    }

    whisper_context_params context_options = whisper_context_default_params();
    context_options.use_gpu = false;
    static std::once_flag whisper_log_once;
    std::call_once(whisper_log_once, silence_whisper_logs);
    const auto model_path = whisper_model_path_utf8(options_.model_path);
    std::unique_ptr<whisper_context, WhisperContextCloser> context(
        whisper_init_from_file_with_params(model_path.c_str(), context_options));
    if (!context) {
        return failure(OperationErrorCode::io_error, "The selected local Whisper model could not be loaded.");
    }
    auto parameters = whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
    parameters.n_threads = static_cast<int>(options_.thread_count);
    parameters.language = language->c_str();
    parameters.detect_language = *language == "auto";
    parameters.no_context = true;
    parameters.print_realtime = false;
    parameters.print_progress = false;
    parameters.print_timestamps = false;
    parameters.print_special = false;
    parameters.print_colors = false;
    WhisperCallbacks callbacks{cancellation, &request.report_progress, false};
    parameters.progress_callback = whisper_progress;
    parameters.progress_callback_user_data = &callbacks;
    parameters.abort_callback = whisper_abort;
    parameters.abort_callback_user_data = &callbacks;
    const int result = whisper_full(context.get(), parameters, decoded.samples.data(),
                                    static_cast<int>(decoded.samples.size()));
    if (callbacks.progress_callback_failed) {
        return failure(OperationErrorCode::internal_error, "The progress callback could not complete.");
    }
    if (cancellation.stop_requested()) {
        return failure(OperationErrorCode::cancelled, "Audio transcription was cancelled by the caller.");
    }
    if (result != 0) {
        return failure(OperationErrorCode::io_error, "The local Whisper recognizer could not complete transcription.");
    }

    AudioTranscriptionProviderResponse response;
    const int language_id = whisper_full_lang_id(context.get());
    if (language_id >= 0) {
        const char* detected = whisper_lang_str(language_id);
        if (detected != nullptr) {
            response.detected_language = detected;
        }
    }
    const int segment_count = whisper_full_n_segments(context.get());
    if (segment_count < 0 || static_cast<std::size_t>(segment_count) > request.maximum_segments) {
        return failure(OperationErrorCode::invalid_input, "The transcript exceeds the configured segment limit.");
    }
    std::size_t text_bytes = 0U;
    response.segments.reserve(static_cast<std::size_t>(segment_count));
    for (int index = 0; index < segment_count; ++index) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Audio transcription was cancelled by the caller.");
        }
        const char* text = whisper_full_get_segment_text(context.get(), index);
        if (text == nullptr) {
            return failure(OperationErrorCode::io_error, "The local recognizer returned an invalid transcript segment.");
        }
        const std::string_view segment_text(text);
        if (segment_text.size() > request.maximum_text_bytes - std::min(text_bytes, request.maximum_text_bytes)) {
            return failure(OperationErrorCode::invalid_input, "The transcript exceeds the configured text limit.");
        }
        text_bytes += segment_text.size();
        const auto start_ticks = whisper_full_get_segment_t0(context.get(), index);
        const auto end_ticks = whisper_full_get_segment_t1(context.get(), index);
        if (start_ticks < 0 || end_ticks < start_ticks) {
            return failure(OperationErrorCode::io_error, "The local recognizer returned invalid transcript timestamps.");
        }
        const auto start_ms = std::min(static_cast<std::uint64_t>(start_ticks) * 10U, decoded.duration_ms);
        const auto end_ms = std::min(static_cast<std::uint64_t>(end_ticks) * 10U, decoded.duration_ms);
        if (start_ms >= end_ms) {
            return failure(OperationErrorCode::io_error, "The local recognizer returned an empty transcript interval.");
        }
        response.segments.push_back({start_ms, end_ms, std::string(segment_text), std::nullopt});
    }
    if (request.request_speaker_separation && !response.segments.empty()) {
        if (request.report_progress) {
            try {
                request.report_progress(0.94, "grouping transcript segments by local acoustic voice features");
            } catch (...) {
                return failure(OperationErrorCode::internal_error, "The progress callback could not complete.");
            }
        }
        const auto grouped = diarize_audio_segments(decoded.samples, kWhisperSampleRate, response.segments,
            std::min(request.maximum_speakers, kAudioSpeakerDiarizerHardMaximumSpeakers), cancellation);
        if (const auto* grouping_error = std::get_if<OperationError>(&grouped)) {
            return *grouping_error;
        }
        const auto& assignments = std::get<AudioSpeakerDiarizationResult>(grouped).speaker_ids;
        if (assignments.size() != response.segments.size()) {
            return failure(OperationErrorCode::internal_error, "Local speaker grouping returned an invalid result.");
        }
        for (std::size_t index = 0U; index < response.segments.size(); ++index) {
            response.segments[index].speaker_id = assignments[index];
        }
    }
    response.processed_intervals.push_back({0U, decoded.duration_ms});
    response.transcription_complete = true;
    if (request.report_progress) {
        try {
            request.report_progress(1.0, "transcription complete");
        } catch (...) {
            return failure(OperationErrorCode::internal_error, "The progress callback could not complete.");
        }
    }
    return response;
#endif
}

bool whisper_cpp_backend_available() noexcept {
#if defined(NUDGLET_HAS_WHISPER)
    return true;
#else
    return false;
#endif
}

OperationResult<std::unique_ptr<WhisperCppAudioTranscriptionProvider>>
make_whisper_cpp_audio_transcription_provider(WhisperCppAudioTranscriptionProviderOptions options) {
    if (!whisper_cpp_backend_available()) {
        return failure(OperationErrorCode::unsupported, "Local Whisper.cpp recognition is unavailable in this build.");
    }
    if (!validate_model(options)) {
        return failure(OperationErrorCode::invalid_input, "The selected local model or runtime limits are invalid.");
    }
    return std::make_unique<WhisperCppAudioTranscriptionProvider>(std::move(options));
}

} // namespace nudglet::diagnostics
