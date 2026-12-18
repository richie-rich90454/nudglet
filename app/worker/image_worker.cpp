// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/ffmpeg_image_encoder.h"
#include "nudglet/workers/image_worker_protocol.h"
#include "nudglet/workers/worker_protocol.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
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
using nudglet::workers::ImageWorkerDecodeRequest;
using nudglet::workers::ImageWorkerEncodeRequest;
using nudglet::workers::ImageWorkerPixelFormat;
using nudglet::workers::WorkerFrameDecoder;
using nudglet::workers::WorkerMessage;
using nudglet::workers::WorkerMessageType;
using namespace nudglet::workers;

inline constexpr std::size_t kMaximumRequestBytes = kImageWorkerMaximumRequestBytes;

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationError invalid(std::string message = "The bounded image request is invalid.") {
    return error(OperationErrorCode::invalid_input, std::move(message));
}

[[nodiscard]] OperationError io_error(std::string message = "A local image worker file operation failed.") {
    return error(OperationErrorCode::io_error, std::move(message));
}

[[nodiscard]] OperationError permission_denied(std::string message = "A local image worker file was not accessible.") {
    return error(OperationErrorCode::permission_denied, std::move(message));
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
    return !encoded.empty() && encoded.size() <= kImageWorkerMaximumPathBytes &&
           encoded.find('\0') == std::string::npos;
}

#if defined(_WIN32)
using NativeFile = HANDLE;
const NativeFile kInvalidNativeFile = INVALID_HANDLE_VALUE;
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

  private:
    NativeFile handle_{kInvalidNativeFile};
    std::uint64_t size_{};
};

[[nodiscard]] OperationResult<LocalFile> open_local_file(const std::filesystem::path& path,
                                                         std::uint64_t maximum_bytes) {
    if (!valid_path(path)) return invalid("Image input path is outside its supported bounds.");
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
            return OperationError{OperationErrorCode::not_found, "Image input was not found."};
        }
        if (code == ERROR_ACCESS_DENIED) return permission_denied("Image input could not be opened.");
        return io_error("Image input could not be opened.");
    }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    LARGE_INTEGER file_size{};
    const bool metadata_ok = GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof(tag)) != 0 &&
                             GetFileSizeEx(handle, &file_size) != 0;
    if (!metadata_ok || (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U ||
        (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U || file_size.QuadPart <= 0 ||
        static_cast<unsigned long long>(file_size.QuadPart) > maximum_bytes) {
        CloseHandle(handle);
        return invalid("Image input is not an ordinary bounded local file.");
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
        if (errno == ENOENT) return OperationError{OperationErrorCode::not_found, "Image input was not found."};
        if (errno == EACCES) return permission_denied("Image input could not be opened.");
        if (errno == ELOOP) return invalid("Image input cannot be a symbolic link.");
        return io_error("Image input could not be opened.");
    }
    struct stat info {};
    if (::fstat(descriptor, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
        static_cast<std::uintmax_t>(info.st_size) > maximum_bytes) {
        ::close(descriptor);
        return invalid("Image input is not an ordinary bounded local file.");
    }
    return LocalFile{descriptor, static_cast<std::uint64_t>(info.st_size)};
#endif
}

// Reads exactly `count` bytes from an already bounded local file into an owned buffer.
[[nodiscard]] OperationResult<std::vector<std::uint8_t>> read_exact(LocalFile& file, std::size_t count) {
    if (count == 0U || count > file.size()) return invalid("The requested read exceeds the selected file.");
    std::vector<std::uint8_t> bytes(count);
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const int received = file.read(bytes.data() + offset, bytes.size() - offset);
        if (received < 0) return io_error("The selected image file could not be read.");
        if (received == 0) return io_error("The selected image file ended unexpectedly.");
        offset += static_cast<std::size_t>(received);
    }
    return bytes;
}

[[nodiscard]] OperationResult<std::vector<std::uint8_t>> read_whole_file(const std::filesystem::path& path,
                                                                        std::uint64_t maximum_bytes) {
    auto opened = open_local_file(path, maximum_bytes);
    if (const auto* failure = std::get_if<OperationError>(&opened)) return *failure;
    auto file = std::move(std::get<LocalFile>(opened));
    return read_exact(file, static_cast<std::size_t>(file.size()));
}

[[nodiscard]] bool png_signature(std::span<const std::uint8_t> bytes) noexcept {
    constexpr std::array<std::uint8_t, 8U> kSignature{0x89U, 0x50U, 0x4EU, 0x47U,
                                                      0x0DU, 0x0AU, 0x1AU, 0x0AU};
    return bytes.size() >= kSignature.size() &&
           std::equal(kSignature.begin(), kSignature.end(), bytes.begin());
}

[[nodiscard]] OperationResult<Json> process_decode(const ImageWorkerDecodeRequest& request) {
    const auto path = path_from_utf8(request.image_path);
    auto bytes = read_whole_file(path, request.maximum_input_bytes);
    if (const auto* failure = std::get_if<OperationError>(&bytes)) return *failure;
    const auto& input = std::get<std::vector<std::uint8_t>>(bytes);

    nudglet::diagnostics::RasterImageDecodeOptions options;
    options.maximum_input_bytes = request.maximum_input_bytes;
    options.maximum_pixels = request.maximum_pixels;
    options.maximum_dimension = request.maximum_dimension;
    // Four bytes per pixel are needed while the decoder conversion carries alpha.
    options.maximum_output_bytes = std::min<std::size_t>(
        nudglet::diagnostics::kRasterImageDecoderMaximumOutputBytes,
        request.maximum_pixels * 4U);
    options.preserve_alpha = true;

    auto decoded = nudglet::diagnostics::decode_raster_image_bytes(
        std::span<const std::uint8_t>(input.data(), input.size()), options);
    if (const auto* failure = std::get_if<OperationError>(&decoded)) return *failure;
    const auto& image = std::get<nudglet::diagnostics::DecodedRasterImage>(decoded);
    const bool alpha_opaque =
        std::all_of(image.alpha8.begin(), image.alpha8.end(), [](std::uint8_t value) { return value == 0xFFU; });
    return Json{{"protocol_version", kImageWorkerProtocolVersion},
                {"operation", "decode_rgb24"},
                {"width", image.width},
                {"height", image.height},
                {"row_stride", image.row_stride},
                {"rgb24_bytes", image.rgb24.size()},
                {"alpha_opaque", alpha_opaque}};
}

[[nodiscard]] OperationResult<bool> write_new_file_exclusive(const std::filesystem::path& path,
                                                             std::span<const std::uint8_t> bytes) {
    if (bytes.empty()) return internal("The encoded image is empty.");
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        if (code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS) {
            return invalid("The image output already exists and is never replaced.");
        }
        if (code == ERROR_ACCESS_DENIED) return permission_denied("The image output could not be created.");
        if (code == ERROR_PATH_NOT_FOUND) return invalid("The image output directory does not exist.");
        return io_error("The image output could not be created.");
    }
    std::size_t offset = 0U;
    bool success = true;
    while (offset < bytes.size()) {
        const auto requested = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD written = 0U;
        if (!WriteFile(handle, bytes.data() + offset, requested, &written, nullptr) || written == 0U) {
            success = false;
            break;
        }
        offset += written;
    }
    if (success && !FlushFileBuffers(handle)) success = false;
    CloseHandle(handle);
    if (!success) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        return io_error("The bounded image output could not be written completely.");
    }
    return true;
#else
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                                  S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        const auto code = errno;
        if (code == EEXIST) return invalid("The image output already exists and is never replaced.");
        if (code == EACCES || code == EPERM) return permission_denied("The image output could not be created.");
        if (code == ENOENT) return invalid("The image output directory does not exist.");
        return io_error("The image output could not be created.");
    }
    std::size_t offset = 0U;
    bool success = true;
    while (offset < bytes.size()) {
        const auto written = ::write(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            success = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (success && ::fsync(descriptor) != 0) success = false;
    ::close(descriptor);
    if (!success) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        return io_error("The bounded image output could not be written completely.");
    }
    return true;
#endif
}

[[nodiscard]] OperationResult<bool> verify_output(const std::filesystem::path& path,
                                                  std::span<const std::uint8_t> expected) {
    auto read_back = read_whole_file(path, std::max<std::uint64_t>(expected.size(), 1U));
    if (const auto* failure = std::get_if<OperationError>(&read_back)) return *failure;
    const auto& verified = std::get<std::vector<std::uint8_t>>(read_back);
    if (verified.size() != expected.size() || !std::equal(expected.begin(), expected.end(), verified.begin()) ||
        !png_signature(verified)) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        return io_error("The written image output did not match the encoded PNG on read-back.");
    }
    return true;
}

[[nodiscard]] OperationResult<Json> process_encode(const ImageWorkerEncodeRequest& request) {
    const auto pixel_path = path_from_utf8(request.pixel_path);
    const auto output_path = path_from_utf8(request.output_path);
    if (!valid_path(output_path)) return invalid("Image output must be an absolute normalized local path.");
    if (pixel_path == output_path) return invalid("The pixel input and image output must be different files.");

    const auto channels = request.pixel_format == ImageWorkerPixelFormat::rgb24 ? 3U : 4U;
    const auto minimum_row_bytes = static_cast<std::size_t>(request.width) * channels;
    const auto required_bytes =
        static_cast<std::size_t>(request.height - 1U) * request.row_stride + minimum_row_bytes;

    auto pixels = read_whole_file(pixel_path, kImageWorkerMaximumPixelBytes);
    if (const auto* failure = std::get_if<OperationError>(&pixels)) return *failure;
    const auto& pixel_bytes = std::get<std::vector<std::uint8_t>>(pixels);
    if (pixel_bytes.size() < required_bytes) {
        return invalid("The pixel file is smaller than the declared dimensions and stride require.");
    }

    std::vector<std::uint8_t> rgba;
    nudglet::diagnostics::RgbaRasterView view;
    view.width = request.width;
    view.height = request.height;
    if (request.pixel_format == ImageWorkerPixelFormat::rgba8) {
        view.row_stride = request.row_stride;
        view.rgba8 = std::span<const std::uint8_t>(pixel_bytes.data(), required_bytes);
    } else {
        // Convert packed RGB24 rows into tightly packed RGBA8 with an opaque alpha plane.
        const auto rgba_stride = static_cast<std::size_t>(request.width) * 4U;
        if (static_cast<std::size_t>(request.height) > std::numeric_limits<std::size_t>::max() / rgba_stride) {
            return invalid("The converted RGBA image size overflows the supported range.");
        }
        rgba.resize(rgba_stride * request.height);
        for (std::uint32_t row = 0U; row < request.height; ++row) {
            const auto* source = pixel_bytes.data() + static_cast<std::size_t>(row) * request.row_stride;
            auto* destination = rgba.data() + static_cast<std::size_t>(row) * rgba_stride;
            for (std::uint32_t column = 0U; column < request.width; ++column) {
                destination[column * 4U] = source[column * 3U];
                destination[column * 4U + 1U] = source[column * 3U + 1U];
                destination[column * 4U + 2U] = source[column * 3U + 2U];
                destination[column * 4U + 3U] = 0xFFU;
            }
        }
        view.row_stride = rgba_stride;
        view.rgba8 = std::span<const std::uint8_t>(rgba.data(), rgba.size());
    }

    auto encoded = nudglet::diagnostics::encode_raster_png(view, request.maximum_output_bytes);
    if (const auto* failure = std::get_if<OperationError>(&encoded)) return *failure;
    const auto& png = std::get<std::vector<std::uint8_t>>(encoded);
    if (!png_signature(png)) return internal("The PNG encoder returned an unexpected signature.");

    auto written = write_new_file_exclusive(output_path, std::span<const std::uint8_t>(png.data(), png.size()));
    if (const auto* failure = std::get_if<OperationError>(&written)) return *failure;
    auto verified = verify_output(output_path, std::span<const std::uint8_t>(png.data(), png.size()));
    if (const auto* failure = std::get_if<OperationError>(&verified)) return *failure;

    return Json{{"protocol_version", kImageWorkerProtocolVersion},
                {"operation", "encode_png"},
                {"width", request.width},
                {"height", request.height},
                {"output_bytes", png.size()}};
}

[[nodiscard]] OperationResult<Json> process_request(const ImageWorkerRequest& request) {
    return std::visit(
        [](const auto& value) -> OperationResult<Json> {
            using Request = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<Request, ImageWorkerDecodeRequest>) return process_decode(value);
            else return process_encode(value);
        },
        request);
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
                                 "The isolated local image worker could not complete the operation."};
    }
    return write_frame(WorkerMessageType::error, request_id,
                       Json{{"protocol_version", kImageWorkerProtocolVersion},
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
    auto parsed = decode_image_worker_request(request_message.payload_json);
    if (const auto* failure = std::get_if<OperationError>(&parsed)) {
        return send_error(request_message.request_id, *failure) ? 0 : 3;
    }
    auto result = process_request(std::get<ImageWorkerRequest>(parsed));
    if (const auto* failure = std::get_if<OperationError>(&result)) {
        return send_error(request_message.request_id, *failure) ? 0 : 3;
    }
    return write_frame(WorkerMessageType::result, request_message.request_id,
                       std::get<Json>(std::move(result)))
               ? 0
               : 3;
}
