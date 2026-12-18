// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/media_worker_protocol.h"
#include "nudglet/workers/worker_protocol.h"

#include <nlohmann/json.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace {

using Json = nlohmann::json;
using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::workers::MediaWorkerProbeRequest;
using nudglet::workers::MediaWorkerStreamType;
using nudglet::workers::WorkerFrameDecoder;
using nudglet::workers::WorkerMessage;
using nudglet::workers::WorkerMessageType;
using namespace nudglet::workers;

inline constexpr std::size_t kMaximumRequestBytes = 1U << 20U;
inline constexpr int kAvioBufferBytes = 32 * 1024;

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationError invalid(std::string message = "The bounded media probe request is invalid.") {
    return error(OperationErrorCode::invalid_input, std::move(message));
}

[[nodiscard]] OperationError io_error(std::string message = "A local media worker file operation failed.") {
    return error(OperationErrorCode::io_error, std::move(message));
}

[[nodiscard]] OperationError unsupported(std::string message) {
    return error(OperationErrorCode::unsupported, std::move(message));
}

[[nodiscard]] OperationError internal(std::string message) {
    return error(OperationErrorCode::internal_error, std::move(message));
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    std::u8string encoded;
    encoded.reserve(value.size());
    for (const auto character : value) {
        encoded.push_back(static_cast<char8_t>(static_cast<unsigned char>(character)));
    }
    return std::filesystem::path(encoded);
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] bool valid_path(const std::filesystem::path& path) {
    if (path.empty() || !path.is_absolute() || path != path.lexically_normal()) return false;
    const auto encoded = path_to_utf8(path);
    return !encoded.empty() && encoded.size() <= kMediaWorkerMaximumMediaPathBytes &&
           encoded.find('\0') == std::string::npos;
}

#if defined(_WIN32)
using NativeFile = HANDLE;
constexpr NativeFile kInvalidNativeFile = INVALID_HANDLE_VALUE;
void close_native_file(NativeFile handle) noexcept {
    if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
}
#else
using NativeFile = int;
constexpr NativeFile kInvalidNativeFile = -1;
void close_native_file(NativeFile handle) noexcept {
    if (handle >= 0) ::close(handle);
}
#endif

// Owns one already validated ordinary local file opened without following a symbolic link.
class LocalFile final {
  public:
    LocalFile() = default;
    LocalFile(NativeFile handle, std::uint64_t size) noexcept : handle_(handle), size_(size) {}
    LocalFile(const LocalFile&) = delete;
    LocalFile& operator=(const LocalFile&) = delete;
    LocalFile(LocalFile&& other) noexcept : handle_(other.handle_), size_(other.size_) {
        other.handle_ = kInvalidNativeFile;
        other.size_ = 0U;
    }
    LocalFile& operator=(LocalFile&& other) noexcept {
        if (this != &other) {
            close_native_file(handle_);
            handle_ = other.handle_;
            size_ = other.size_;
            other.handle_ = kInvalidNativeFile;
            other.size_ = 0U;
        }
        return *this;
    }
    ~LocalFile() { close_native_file(handle_); }

    [[nodiscard]] NativeFile handle() const noexcept { return handle_; }
    [[nodiscard]] std::uint64_t size() const noexcept { return size_; }

    [[nodiscard]] int read(std::uint8_t* destination, std::size_t count) noexcept {
#if defined(_WIN32)
        DWORD received{};
        if (!ReadFile(handle_, destination, static_cast<DWORD>(count), &received, nullptr)) return -1;
        return static_cast<int>(received);
#else
        for (;;) {
            const auto received = ::read(handle_, destination, count);
            if (received < 0 && errno == EINTR) continue;
            return received < 0 ? -1 : static_cast<int>(received);
        }
#endif
    }

    [[nodiscard]] std::int64_t seek(std::int64_t offset, int whence) noexcept {
#if defined(_WIN32)
        LARGE_INTEGER distance{};
        distance.QuadPart = offset;
        LARGE_INTEGER position{};
        const DWORD method = whence == SEEK_SET ? FILE_BEGIN : whence == SEEK_CUR ? FILE_CURRENT : FILE_END;
        if (!SetFilePointerEx(handle_, distance, &position, method)) return -1;
        return position.QuadPart;
#else
        const auto result = ::lseek(handle_, static_cast<off_t>(offset), whence);
        return result < 0 ? -1 : static_cast<std::int64_t>(result);
#endif
    }

  private:
    NativeFile handle_{kInvalidNativeFile};
    std::uint64_t size_{};
};

[[nodiscard]] OperationResult<LocalFile> open_local_file(const std::filesystem::path& path,
                                                         std::uint64_t maximum_bytes) {
    if (!valid_path(path)) return invalid("Media input path is outside its supported bounds.");
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
            return OperationError{OperationErrorCode::not_found, "Media input was not found."};
        }
        if (code == ERROR_ACCESS_DENIED) {
            return OperationError{OperationErrorCode::permission_denied, "Media input could not be opened."};
        }
        return io_error("Media input could not be opened.");
    }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    LARGE_INTEGER file_size{};
    const bool metadata_ok = GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof(tag)) != 0 &&
                             GetFileSizeEx(handle, &file_size) != 0;
    if (!metadata_ok || (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U ||
        (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U || file_size.QuadPart <= 0 ||
        static_cast<unsigned long long>(file_size.QuadPart) > maximum_bytes) {
        CloseHandle(handle);
        return invalid("Media input is not an ordinary bounded local file.");
    }
    return LocalFile{handle, static_cast<std::uint64_t>(file_size.QuadPart)};
#else
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(path.c_str(), flags);
    if (descriptor < 0) {
        if (errno == ENOENT) {
            return OperationError{OperationErrorCode::not_found, "Media input was not found."};
        }
        if (errno == EACCES) {
            return OperationError{OperationErrorCode::permission_denied, "Media input could not be opened."};
        }
        if (errno == ELOOP) return invalid("Media input cannot be a symbolic link.");
        return io_error("Media input could not be opened.");
    }
    struct stat info {};
    if (::fstat(descriptor, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
        static_cast<std::uintmax_t>(info.st_size) > maximum_bytes) {
        ::close(descriptor);
        return invalid("Media input is not an ordinary bounded local file.");
    }
    return LocalFile{descriptor, static_cast<std::uint64_t>(info.st_size)};
#endif
}

struct ProbeSource {
    LocalFile* file{};
    std::uint64_t maximum_bytes{};
    std::uint64_t consumed{};
    bool exhausted{};
};

[[nodiscard]] int read_probe(void* opaque, std::uint8_t* destination, int destination_size) noexcept {
    auto* source = static_cast<ProbeSource*>(opaque);
    if (source == nullptr || source->file == nullptr || destination == nullptr || destination_size <= 0) {
        return AVERROR(EINVAL);
    }
    if (source->consumed >= source->maximum_bytes) {
        source->exhausted = true;
        return AVERROR_EOF;
    }
    const auto remaining = source->maximum_bytes - source->consumed;
    const auto requested = static_cast<std::size_t>(std::min<std::uint64_t>(
        std::min<std::uint64_t>(remaining, static_cast<std::uint64_t>(destination_size)),
        static_cast<std::uint64_t>(std::numeric_limits<int>::max())));
    const int received = source->file->read(destination, requested);
    if (received < 0) return AVERROR(EIO);
    if (received == 0) return AVERROR_EOF;
    source->consumed += static_cast<std::uint64_t>(received);
    return received;
}

[[nodiscard]] std::int64_t seek_probe(void* opaque, std::int64_t offset, int whence) noexcept {
    auto* source = static_cast<ProbeSource*>(opaque);
    if (source == nullptr || source->file == nullptr) return AVERROR(EINVAL);
    if ((whence & AVSEEK_SIZE) != 0) {
        if (source->file->size() > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return AVERROR(EINVAL);
        }
        return static_cast<std::int64_t>(source->file->size());
    }
    whence &= ~AVSEEK_FORCE;
    if (whence != SEEK_SET && whence != SEEK_CUR && whence != SEEK_END) return AVERROR(EINVAL);
    const auto result = source->file->seek(offset, whence);
    return result < 0 ? AVERROR(EIO) : result;
}

[[nodiscard]] int interrupt_probe(void* opaque) noexcept {
    const auto* source = static_cast<const ProbeSource*>(opaque);
    return source != nullptr && source->exhausted ? 1 : 0;
}

struct FormatDeleter {
    void operator()(AVFormatContext* context) const noexcept {
        if (context != nullptr) avformat_close_input(&context);
    }
};

struct AvioDeleter {
    void operator()(AVIOContext* context) const noexcept {
        if (context != nullptr) avio_context_free(&context);
    }
};

[[nodiscard]] std::string ffmpeg_message(int value) {
    std::array<char, AV_ERROR_MAX_STRING_SIZE> buffer{};
    if (av_strerror(value, buffer.data(), buffer.size()) < 0) return "unknown media probe error";
    return buffer.data();
}

[[nodiscard]] OperationError ffmpeg_fail(int value, std::string_view action) {
    if (value == AVERROR_EXIT) {
        return invalid("The media probe exceeded its bounded read budget.");
    }
    return io_error(std::string(action) + " failed: " + ffmpeg_message(value));
}

[[nodiscard]] std::optional<std::string> bounded_ascii(const char* value) {
    if (value == nullptr) return std::nullopt;
    const std::string_view text(value);
    if (text.empty() || text.size() > kMediaWorkerMaximumStringBytes) return std::nullopt;
    for (const char character : text) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x20U || byte > 0x7EU) return std::nullopt;
    }
    return std::string(text);
}

[[nodiscard]] MediaWorkerStreamType stream_type(AVMediaType type) noexcept {
    switch (type) {
    case AVMEDIA_TYPE_VIDEO: return MediaWorkerStreamType::video;
    case AVMEDIA_TYPE_AUDIO: return MediaWorkerStreamType::audio;
    case AVMEDIA_TYPE_SUBTITLE: return MediaWorkerStreamType::subtitle;
    case AVMEDIA_TYPE_DATA: return MediaWorkerStreamType::data;
    case AVMEDIA_TYPE_ATTACHMENT: return MediaWorkerStreamType::attachment;
    default: return MediaWorkerStreamType::other;
    }
}

[[nodiscard]] std::optional<std::uint64_t> duration_microseconds(std::int64_t duration) noexcept {
    if (duration < 0) return std::nullopt;
    constexpr std::uint64_t kMicrosecondsPerSecond = 1'000'000U;
    const auto total = static_cast<std::uint64_t>(duration);
    const auto seconds = total / static_cast<std::uint64_t>(AV_TIME_BASE);
    const auto remainder = total % static_cast<std::uint64_t>(AV_TIME_BASE);
    return seconds * kMicrosecondsPerSecond +
           remainder * kMicrosecondsPerSecond / static_cast<std::uint64_t>(AV_TIME_BASE);
}

[[nodiscard]] OperationResult<Json> process_request(const MediaWorkerProbeRequest& request) {
    const auto path = path_from_utf8(request.media_path);
    if (!valid_path(path)) return invalid("Media input must be an absolute normalized local path.");
    auto opened = open_local_file(path, kMediaWorkerMaximumInputBytes);
    if (const auto* failure = std::get_if<OperationError>(&opened)) return *failure;
    auto file = std::move(std::get<LocalFile>(opened));

    ProbeSource source{&file, static_cast<std::uint64_t>(request.maximum_probe_bytes), 0U, false};
    auto* buffer = static_cast<std::uint8_t*>(av_malloc(static_cast<std::size_t>(kAvioBufferBytes)));
    if (buffer == nullptr) return internal("FFmpeg could not allocate media probe buffers.");
    AVIOContext* raw_io =
        avio_alloc_context(buffer, kAvioBufferBytes, 0, &source, read_probe, nullptr, seek_probe);
    if (raw_io == nullptr) {
        av_free(buffer);
        return internal("FFmpeg could not allocate the bounded media reader.");
    }
    std::unique_ptr<AVIOContext, AvioDeleter> io(raw_io);

    AVFormatContext* raw_format = avformat_alloc_context();
    if (raw_format == nullptr) return internal("FFmpeg could not allocate a media probe context.");
    raw_format->pb = io.get();
    raw_format->flags |= AVFMT_FLAG_CUSTOM_IO;
    raw_format->probesize = static_cast<std::int64_t>(std::min<std::uint64_t>(
        static_cast<std::uint64_t>(request.maximum_probe_bytes), 8U << 20U));
    raw_format->max_analyze_duration = 2LL * AV_TIME_BASE;
    raw_format->interrupt_callback.callback = interrupt_probe;
    raw_format->interrupt_callback.opaque = &source;

    // Only the demuxer's own private IO is permitted. Nested playlist or concat readers cannot
    // open another file or a network protocol because none is whitelisted.
    AVDictionary* options = nullptr;
    av_dict_set(&options, "protocol_whitelist", "data", 0);
    AVFormatContext* opened_format = raw_format;
    int result = avformat_open_input(&opened_format, nullptr, nullptr, &options);
    av_dict_free(&options);
    if (result < 0) {
        if (opened_format != nullptr) avformat_close_input(&opened_format);
        if (source.exhausted) return invalid("The media probe exceeded its bounded read budget.");
        return ffmpeg_fail(result, "Opening the selected media file");
    }
    std::unique_ptr<AVFormatContext, FormatDeleter> format(opened_format);
    if (format->iformat == nullptr || format->iformat->name == nullptr) {
        return unsupported("The selected media file has no recognized container.");
    }
    result = avformat_find_stream_info(format.get(), nullptr);
    if (result < 0) {
        if (source.exhausted) return invalid("The media probe exceeded its bounded read budget.");
        return ffmpeg_fail(result, "Reading media stream metadata");
    }
    if (source.exhausted) return invalid("The media probe exceeded its bounded read budget.");
    if (format->nb_streams > kMediaWorkerMaximumStreams) {
        return invalid("The selected media file contains more streams than the worker can report.");
    }

    const auto format_name = bounded_ascii(format->iformat->name);
    if (!format_name) return unsupported("The media container name is empty, over-long, or not printable ASCII.");
    const auto format_long_name = bounded_ascii(format->iformat->long_name).value_or(std::string{});

    Json streams = Json::array();
    for (unsigned index = 0U; index < format->nb_streams; ++index) {
        AVStream* stream = format->streams[index];
        if (stream == nullptr || stream->codecpar == nullptr) {
            return invalid("A media stream has no codec parameters.");
        }
        const auto* parameters = stream->codecpar;
        const auto codec_name = bounded_ascii(avcodec_get_name(parameters->codec_id)).value_or("unknown");
        std::uint32_t width = 0U;
        std::uint32_t height = 0U;
        std::uint32_t sample_rate = 0U;
        std::uint32_t channels = 0U;
        if (parameters->codec_type == AVMEDIA_TYPE_VIDEO) {
            if (parameters->width < 0 || parameters->height < 0 ||
                static_cast<std::uint32_t>(parameters->width) > kMediaWorkerMaximumDimension ||
                static_cast<std::uint32_t>(parameters->height) > kMediaWorkerMaximumDimension) {
                return invalid("A media stream dimension exceeds the bounded limit.");
            }
            width = static_cast<std::uint32_t>(parameters->width);
            height = static_cast<std::uint32_t>(parameters->height);
        } else if (parameters->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (parameters->sample_rate < 0 ||
                static_cast<std::uint32_t>(parameters->sample_rate) > kMediaWorkerMaximumSampleRateHz) {
                return invalid("A media stream sample rate exceeds the bounded limit.");
            }
            sample_rate = static_cast<std::uint32_t>(parameters->sample_rate);
            if (parameters->ch_layout.nb_channels > 0 &&
                static_cast<std::uint32_t>(parameters->ch_layout.nb_channels) >
                    kMediaWorkerMaximumChannels) {
                return invalid("A media stream channel count exceeds the bounded limit.");
            }
            channels = parameters->ch_layout.nb_channels > 0
                           ? static_cast<std::uint32_t>(parameters->ch_layout.nb_channels)
                           : 0U;
        }
        streams.push_back(Json{{"index", index},
                               {"type", std::string(to_string(stream_type(parameters->codec_type)))},
                               {"codec_name", codec_name},
                               {"width", width},
                               {"height", height},
                               {"sample_rate_hz", sample_rate},
                               {"channels", channels}});
    }

    const auto duration = format->duration == AV_NOPTS_VALUE
                              ? std::optional<std::uint64_t>{}
                              : duration_microseconds(format->duration);
    return Json{{"protocol_version", kMediaWorkerProtocolVersion},
                {"format_name", *format_name},
                {"format_long_name", format_long_name},
                {"duration_microseconds", duration ? Json(*duration) : Json(nullptr)},
                {"stream_count", streams.size()},
                {"streams", std::move(streams)}};
}

[[nodiscard]] const char* error_code_name(OperationErrorCode code) noexcept {
    switch (code) {
    case OperationErrorCode::invalid_input: return "invalid_input";
    case OperationErrorCode::not_found: return "not_found";
    case OperationErrorCode::permission_denied: return "permission_denied";
    case OperationErrorCode::io_error: return "io_error";
    case OperationErrorCode::cancelled: return "cancelled";
    case OperationErrorCode::unsupported: return "unsupported";
    case OperationErrorCode::internal_error: return "internal_error";
    }
    return "internal_error";
}

[[nodiscard]] bool write_frame(WorkerMessageType type, std::string_view request_id, const Json& payload) {
    try {
        const auto encoded = payload.dump(-1, ' ', false, Json::error_handler_t::strict);
        auto frame = nudglet::workers::encode_worker_frame(
            WorkerMessage{nudglet::workers::kWorkerProtocolVersion, type, std::string(request_id), encoded});
        const auto* bytes = std::get_if<std::vector<std::uint8_t>>(&frame);
        if (bytes == nullptr) return false;
        std::cout.write(reinterpret_cast<const char*>(bytes->data()), static_cast<std::streamsize>(bytes->size()));
        std::cout.flush();
        return static_cast<bool>(std::cout);
    } catch (const Json::exception&) {
        return false;
    }
}

[[nodiscard]] bool send_error(std::string_view request_id, OperationError failure) {
    if (failure.message.empty() || failure.message.size() > 512U) {
        failure = OperationError{OperationErrorCode::internal_error,
                                 "The isolated local media worker could not complete the operation."};
    }
    return write_frame(WorkerMessageType::error, request_id,
                       Json{{"protocol_version", kMediaWorkerProtocolVersion},
                            {"code", error_code_name(failure.code)},
                            {"message", failure.message}});
}

[[nodiscard]] bool read_request_frames(std::vector<WorkerMessage>& messages) {
    WorkerFrameDecoder decoder;
    std::array<std::uint8_t, 8U << 10U> buffer{};
    std::size_t received_bytes = 0U;
    while (std::cin) {
        std::cin.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        const auto read_count = std::cin.gcount();
        if (read_count < 0) return false;
        const auto amount = static_cast<std::size_t>(read_count);
        if (amount == 0U) break;
        if (amount > kMaximumRequestBytes - received_bytes) return false;
        received_bytes += amount;
        auto decoded = decoder.feed(std::span<const std::uint8_t>(buffer.data(), amount));
        auto* values = std::get_if<std::vector<WorkerMessage>>(&decoded);
        if (values == nullptr || values->size() > 2U - messages.size()) return false;
        messages.insert(messages.end(), std::make_move_iterator(values->begin()),
                        std::make_move_iterator(values->end()));
    }
    return !std::cin.bad() && decoder.buffered_bytes() == 0U && messages.size() == 2U &&
           messages[0].type == WorkerMessageType::hello && messages[1].type == WorkerMessageType::request &&
           messages[0].request_id == messages[1].request_id;
}

} // namespace

int main() {
#if defined(_WIN32)
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1) return 2;
#endif
    std::vector<WorkerMessage> messages;
    if (!read_request_frames(messages)) return 2;
    const auto& request_message = messages[1];
    if (!write_frame(WorkerMessageType::hello, request_message.request_id, Json::object())) return 3;
    auto parsed = decode_media_worker_probe_request(request_message.payload_json);
    if (const auto* failure = std::get_if<OperationError>(&parsed)) {
        return send_error(request_message.request_id, *failure) ? 0 : 3;
    }
    auto result = process_request(std::get<MediaWorkerProbeRequest>(parsed));
    if (const auto* failure = std::get_if<OperationError>(&result)) {
        return send_error(request_message.request_id, *failure) ? 0 : 3;
    }
    return write_frame(WorkerMessageType::result, request_message.request_id,
                       std::get<Json>(std::move(result)))
               ? 0
               : 3;
}
