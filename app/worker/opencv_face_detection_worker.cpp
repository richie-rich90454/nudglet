// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/opencv_face_detection_worker_protocol.h"
#include "nudglet/workers/worker_protocol.h"

#include <nlohmann/json.hpp>

#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
// OpenCV 5 moved cv::CascadeClassifier from the objdetect module to xobjdetect.
#include <opencv2/xobjdetect.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <limits>
#include <new>
#include <span>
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
using nudglet::workers::WorkerFrameDecoder;
using nudglet::workers::WorkerMessage;
using nudglet::workers::WorkerMessageType;
using namespace nudglet::workers;

inline constexpr std::size_t kMaximumRequestBytes = 1U << 20U;
inline constexpr std::size_t kMaximumModelBytes = kOpenCvFaceDetectionMaximumModelBytes;

struct Request {
    std::filesystem::path image_path;
    std::filesystem::path cascade_path;
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t stride{};
};

struct SensitiveBytesWiper {
    std::vector<std::uint8_t>& bytes;
    ~SensitiveBytesWiper() {
        volatile std::uint8_t* pointer = bytes.data();
        for (std::size_t index = 0U; index < bytes.size(); ++index) pointer[index] = 0U;
    }
};

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationError invalid(std::string message = "The bounded face-detection request is invalid.") {
    return error(OperationErrorCode::invalid_input, std::move(message));
}

[[nodiscard]] OperationError io_error(std::string message = "A local face-detection file operation failed.") {
    return error(OperationErrorCode::io_error, std::move(message));
}

[[nodiscard]] OperationError unsupported(std::string message) {
    return error(OperationErrorCode::unsupported, std::move(message));
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    std::u8string encoded;
    encoded.reserve(value.size());
    for (const auto character : value) encoded.push_back(static_cast<char8_t>(static_cast<unsigned char>(character)));
    return std::filesystem::path(encoded);
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] bool valid_path(const std::filesystem::path& path) {
    if (path.empty() || !path.is_absolute() || path != path.lexically_normal()) return false;
    const auto encoded = path_to_utf8(path);
    return !encoded.empty() && encoded.size() <= kOpenCvFaceDetectionMaximumPathBytes &&
           encoded.find('\0') == std::string::npos;
}

[[nodiscard]] bool unsigned_member(const Json& object, const char* name, std::uint64_t& output) {
    if (!object.contains(name)) return false;
    const auto& value = object.at(name);
    if (value.is_number_unsigned()) {
        output = value.get<std::uint64_t>();
        return true;
    }
    if (value.is_number_integer()) {
        const auto number = value.get<std::int64_t>();
        if (number < 0) return false;
        output = static_cast<std::uint64_t>(number);
        return true;
    }
    return false;
}

[[nodiscard]] OperationResult<Request> parse_request(std::string_view payload) {
    if (payload.empty() || payload.size() > kWorkerProtocolMaximumJsonBytes)
        return invalid("Face-detection request is empty or exceeds its JSON bound.");
    try {
        const auto value = Json::parse(payload.begin(), payload.end(), nullptr, true, false);
        if (!value.is_object() || value.size() != 8U || !value.contains("protocol_version") ||
            !value.contains("operation") || !value.contains("image_path") || !value.contains("cascade_path") ||
            !value.contains("width") || !value.contains("height") || !value.contains("stride") ||
            !value.contains("maximum_faces") || !value.at("operation").is_string() ||
            value.at("operation") != "detect_rgb24" || !value.at("image_path").is_string() ||
            !value.at("cascade_path").is_string()) {
            return invalid("Face-detection request has an unsupported shape or operation.");
        }
        std::uint64_t version{};
        std::uint64_t width{};
        std::uint64_t height{};
        std::uint64_t stride{};
        std::uint64_t maximum_faces{};
        if (!unsigned_member(value, "protocol_version", version) ||
            version != kOpenCvFaceDetectionWorkerProtocolVersion ||
            !unsigned_member(value, "width", width) || width == 0U ||
            width > kOpenCvFaceDetectionMaximumDimension ||
            !unsigned_member(value, "height", height) || height == 0U ||
            height > kOpenCvFaceDetectionMaximumDimension ||
            width * height > kOpenCvFaceDetectionMaximumPixels ||
            !unsigned_member(value, "stride", stride) || width > std::numeric_limits<std::size_t>::max() / 3U ||
            stride != width * 3U || height > std::numeric_limits<std::size_t>::max() / stride ||
            height * stride > kOpenCvFaceDetectionMaximumImageBytes ||
            !unsigned_member(value, "maximum_faces", maximum_faces) ||
            maximum_faces != kOpenCvFaceDetectionMaximumFaces) {
            return invalid("Face-detection image geometry or count limit is outside supported bounds.");
        }
        const auto image_text = value.at("image_path").get<std::string>();
        const auto cascade_text = value.at("cascade_path").get<std::string>();
        if (image_text.empty() || image_text.size() > kOpenCvFaceDetectionMaximumPathBytes ||
            cascade_text.empty() || cascade_text.size() > kOpenCvFaceDetectionMaximumPathBytes ||
            image_text.find('\0') != std::string::npos || cascade_text.find('\0') != std::string::npos) {
            return invalid("Face-detection paths are empty or exceed their bounded length.");
        }
        Request request{path_from_utf8(image_text), path_from_utf8(cascade_text),
                        static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
                        static_cast<std::size_t>(stride)};
        if (!valid_path(request.image_path) || !valid_path(request.cascade_path))
            return invalid("Face-detection inputs must be absolute normalized local paths.");
        return request;
    } catch (const Json::exception&) {
        return invalid("Face-detection request JSON is malformed.");
    } catch (const std::filesystem::filesystem_error&) {
        return invalid("Face-detection paths could not be represented safely.");
    }
}

[[nodiscard]] OperationResult<std::vector<std::uint8_t>> read_bounded_no_follow(
    const std::filesystem::path& path, std::size_t maximum_bytes, std::string_view description) {
    if (!valid_path(path)) return invalid(std::string(description) + " path is outside its supported bounds.");
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND
            ? OperationResult<std::vector<std::uint8_t>>{OperationError{OperationErrorCode::not_found,
                  std::string(description) + " was not found."}}
            : OperationResult<std::vector<std::uint8_t>>{io_error(std::string(description) + " could not be opened.")};
    }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    LARGE_INTEGER file_size{};
    const bool metadata_ok = GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof(tag)) != 0 &&
                             GetFileSizeEx(handle, &file_size) != 0;
    if (!metadata_ok || (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U ||
        (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U || file_size.QuadPart <= 0 ||
        static_cast<unsigned long long>(file_size.QuadPart) > maximum_bytes) {
        CloseHandle(handle);
        return invalid(std::string(description) + " is not an ordinary bounded local file.");
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(file_size.QuadPart));
    std::size_t offset = 0U;
    bool okay = true;
    while (okay && offset < bytes.size()) {
        const DWORD amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD received{};
        okay = ReadFile(handle, bytes.data() + offset, amount, &received, nullptr) != 0 && received != 0U;
        offset += received;
    }
    std::uint8_t extra{};
    DWORD extra_count{};
    okay = okay && ReadFile(handle, &extra, 1U, &extra_count, nullptr) != 0 && extra_count == 0U;
    CloseHandle(handle);
    if (!okay || offset != bytes.size()) return io_error(std::string(description) + " changed or could not be read completely.");
    return bytes;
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
        if (errno == ENOENT) return OperationError{OperationErrorCode::not_found,
                                                   std::string(description) + " was not found."};
        if (errno == ELOOP) return invalid(std::string(description) + " cannot be a symbolic link.");
        return io_error(std::string(description) + " could not be opened.");
    }
    struct stat info{};
    if (::fstat(descriptor, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
        static_cast<std::uintmax_t>(info.st_size) > maximum_bytes) {
        ::close(descriptor);
        return invalid(std::string(description) + " is not an ordinary bounded local file.");
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(info.st_size));
    std::size_t offset = 0U;
    bool okay = true;
    while (okay && offset < bytes.size()) {
        const auto received = ::read(descriptor, bytes.data() + offset,
                                     std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        if (received < 0 && errno == EINTR) continue;
        if (received <= 0) okay = false;
        else offset += static_cast<std::size_t>(received);
    }
    std::uint8_t extra{};
    const auto extra_count = okay ? ::read(descriptor, &extra, 1U) : -1;
    okay = okay && extra_count == 0;
    ::close(descriptor);
    if (!okay || offset != bytes.size()) return io_error(std::string(description) + " changed or could not be read completely.");
    return bytes;
#endif
}

[[nodiscard]] OperationResult<Json> process_request(const Request& request) {
    const auto expected_bytes = static_cast<std::size_t>(request.height) * request.stride;
    auto image_result = read_bounded_no_follow(request.image_path, kOpenCvFaceDetectionMaximumImageBytes,
                                                "RGB24 image artifact");
    if (const auto* failure = std::get_if<OperationError>(&image_result)) return *failure;
    auto image_bytes = std::move(std::get<std::vector<std::uint8_t>>(image_result));
    SensitiveBytesWiper wipe_image{image_bytes};
    if (image_bytes.size() != expected_bytes)
        return invalid("RGB24 artifact size does not match its declared geometry.");

    auto model_result = read_bounded_no_follow(request.cascade_path, kMaximumModelBytes, "Local cascade model");
    if (const auto* failure = std::get_if<OperationError>(&model_result)) return *failure;
    auto model_bytes = std::move(std::get<std::vector<std::uint8_t>>(model_result));
    SensitiveBytesWiper wipe_model{model_bytes};
    const std::string model_text(reinterpret_cast<const char*>(model_bytes.data()), model_bytes.size());

    try {
        cv::FileStorage storage(model_text, cv::FileStorage::READ | cv::FileStorage::MEMORY);
        if (!storage.isOpened()) return unsupported("The selected local cascade model could not be loaded.");
        cv::CascadeClassifier detector;
        if (!detector.read(storage.getFirstTopLevelNode()) || detector.empty())
            return unsupported("The selected local cascade model is unsupported or invalid.");

        const cv::Mat rgb(static_cast<int>(request.height), static_cast<int>(request.width), CV_8UC3,
                          image_bytes.data(), request.stride);
        cv::Mat gray;
        cv::cvtColor(rgb, gray, cv::COLOR_RGB2GRAY);
        cv::equalizeHist(gray, gray);
        std::vector<cv::Rect> detections;
        detector.detectMultiScale(gray, detections, 1.1, 4, 0, cv::Size(24, 24));
        const auto capped = detections.size() >= kOpenCvFaceDetectionMaximumFaces;
        const auto face_count = static_cast<std::uint32_t>(std::min<std::size_t>(
            detections.size(), kOpenCvFaceDetectionMaximumFaces));
        return Json{{"protocol_version", kOpenCvFaceDetectionWorkerProtocolVersion},
                    {"width", request.width}, {"height", request.height},
                    {"face_count", face_count}, {"complete", !capped},
                    {"detector", "haar_frontal_face"}};
    } catch (const cv::Exception&) {
        return unsupported("The local face detector could not process the bounded image with this cascade.");
    } catch (const std::bad_alloc&) {
        return error(OperationErrorCode::unsupported, "The local face detector exceeded available bounded memory.");
    }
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
    if (failure.message.empty() || failure.message.size() > 512U)
        failure = OperationError{OperationErrorCode::internal_error,
                                 "The isolated local face-detection worker could not complete the operation."};
    return write_frame(WorkerMessageType::error, request_id,
                       Json{{"protocol_version", kOpenCvFaceDetectionWorkerProtocolVersion},
                            {"code", error_code_name(failure.code)}, {"message", failure.message}});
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
    auto parsed = parse_request(request_message.payload_json);
    if (const auto* failure = std::get_if<OperationError>(&parsed))
        return send_error(request_message.request_id, *failure) ? 0 : 3;
    auto result = process_request(std::get<Request>(parsed));
    if (const auto* failure = std::get_if<OperationError>(&result))
        return send_error(request_message.request_id, *failure) ? 0 : 3;
    return write_frame(WorkerMessageType::result, request_message.request_id,
                       std::get<Json>(std::move(result))) ? 0 : 3;
}
