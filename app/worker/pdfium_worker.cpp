// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/operation/operation_result.h"
#include "nudglet/workers/pdfium_worker_protocol.h"
#include "nudglet/workers/worker_protocol.h"

#include <fpdf_text.h>
#include <fpdfview.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <iostream>
#include <limits>
#include <new>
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
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::workers::WorkerMessage;
using nudglet::workers::WorkerMessageType;
using Json = nlohmann::json;

inline constexpr std::size_t kMaximumRequestBytes = 2U << 20U;
inline constexpr auto kMaximumPdfBytes = nudglet::workers::kPdfiumWorkerMaximumInputBytes;
inline constexpr auto kMaximumPages = nudglet::workers::kPdfiumWorkerMaximumPages;
inline constexpr auto kMaximumTextBytes = nudglet::workers::kPdfiumWorkerMaximumTextBytes;
inline constexpr auto kMaximumRenderDimension = nudglet::workers::kPdfiumWorkerMaximumRenderDimension;
inline constexpr auto kMaximumRenderPixels = nudglet::workers::kPdfiumWorkerMaximumRenderPixels;
inline constexpr std::size_t kProgressStridePages = 32U;

struct PdfRequest {
    std::string operation;
    std::filesystem::path input_path;
    std::size_t maximum_input_bytes{};
    std::uint32_t maximum_pages{};
    std::size_t maximum_text_bytes{};
    std::uint32_t maximum_render_dimension{};
    std::size_t maximum_render_pixels{};
    std::uint32_t page_index{};
    std::uint32_t dpi{};
    std::filesystem::path output_path;
};

[[nodiscard]] OperationError error(OperationErrorCode code) {
    switch (code) {
    case OperationErrorCode::invalid_input: return {code, "The bounded PDF request is invalid."};
    case OperationErrorCode::not_found: return {code, "The selected local PDF was not found."};
    case OperationErrorCode::permission_denied: return {code, "The selected local file or output location is not accessible."};
    case OperationErrorCode::io_error: return {code, "A bounded local PDF operation failed."};
    case OperationErrorCode::cancelled: return {code, "The PDF operation was cancelled."};
    case OperationErrorCode::unsupported: return {code, "The requested PDF operation is unsupported for this document."};
    case OperationErrorCode::internal_error: return {code, "The isolated PDFium worker could not complete the operation."};
    }
    return {OperationErrorCode::internal_error, "The isolated PDFium worker could not complete the operation."};
}

[[nodiscard]] OperationError invalid() { return error(OperationErrorCode::invalid_input); }
[[nodiscard]] OperationError io_error() { return error(OperationErrorCode::io_error); }

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    std::u8string encoded;
    encoded.reserve(value.size());
    for (const auto character : value) encoded.push_back(static_cast<char8_t>(static_cast<unsigned char>(character)));
    return std::filesystem::path(encoded);
}

[[nodiscard]] OperationResult<std::uint64_t> unsigned_member(const Json& value, std::string_view name) {
    const auto key = std::string(name);
    if (!value.is_object() || !value.contains(key)) return invalid();
    const auto& member = value.at(key);
    if (member.is_number_unsigned()) return member.get<std::uint64_t>();
    if (member.is_number_integer()) {
        const auto signed_value = member.get<std::int64_t>();
        if (signed_value >= 0) return static_cast<std::uint64_t>(signed_value);
    }
    return invalid();
}

[[nodiscard]] bool to_size(std::uint64_t value, std::size_t& result) noexcept {
    if (value > std::numeric_limits<std::size_t>::max()) return false;
    result = static_cast<std::size_t>(value);
    return true;
}

[[nodiscard]] bool to_u32(std::uint64_t value, std::uint32_t& result) noexcept {
    if (value > std::numeric_limits<std::uint32_t>::max()) return false;
    result = static_cast<std::uint32_t>(value);
    return true;
}

[[nodiscard]] OperationResult<PdfRequest> parse_request(std::string_view payload) {
    try {
        const auto json = Json::parse(payload.begin(), payload.end(), nullptr, true, false);
        if (!json.is_object() || !json.contains("operation") || !json.at("operation").is_string() ||
            !json.contains("input_path") || !json.at("input_path").is_string()) {
            return invalid();
        }
        PdfRequest request;
        request.operation = json.at("operation").get<std::string>();
        const auto& input_path = json.at("input_path").get_ref<const std::string&>();
        if (input_path.find('\0') != std::string::npos) return invalid();
        request.input_path = path_from_utf8(input_path);

        const auto input_limit = unsigned_member(json, "maximum_input_bytes");
        const auto page_limit = unsigned_member(json, "maximum_pages");
        const auto text_limit = unsigned_member(json, "maximum_text_bytes");
        const auto render_dimension_limit = unsigned_member(json, "maximum_render_dimension");
        const auto render_pixels_limit = unsigned_member(json, "maximum_render_pixels");
        if (!std::holds_alternative<std::uint64_t>(input_limit) ||
            !std::holds_alternative<std::uint64_t>(page_limit) ||
            !std::holds_alternative<std::uint64_t>(text_limit) ||
            !std::holds_alternative<std::uint64_t>(render_dimension_limit) ||
            !std::holds_alternative<std::uint64_t>(render_pixels_limit) ||
            !to_size(std::get<std::uint64_t>(input_limit), request.maximum_input_bytes) ||
            !to_u32(std::get<std::uint64_t>(page_limit), request.maximum_pages) ||
            !to_size(std::get<std::uint64_t>(text_limit), request.maximum_text_bytes) ||
            !to_u32(std::get<std::uint64_t>(render_dimension_limit), request.maximum_render_dimension) ||
            !to_size(std::get<std::uint64_t>(render_pixels_limit), request.maximum_render_pixels)) {
            return invalid();
        }
        if (request.input_path.empty() || !request.input_path.is_absolute() ||
            request.input_path != request.input_path.lexically_normal() ||
            json.at("input_path").get_ref<const std::string&>().size() > 32'768U ||
            request.maximum_input_bytes == 0U || request.maximum_input_bytes > kMaximumPdfBytes ||
            request.maximum_pages == 0U || request.maximum_pages > kMaximumPages ||
            request.maximum_text_bytes == 0U || request.maximum_text_bytes > kMaximumTextBytes ||
            request.maximum_render_dimension == 0U || request.maximum_render_dimension > kMaximumRenderDimension ||
            request.maximum_render_pixels == 0U || request.maximum_render_pixels > kMaximumRenderPixels) {
            return invalid();
        }

        if (request.operation == "inspect") {
            if (json.size() != 7U) return invalid();
        } else if (request.operation == "extract_text" ||
                   request.operation == "extract_text_layout") {
            if (json.size() != 8U) return invalid();
            const auto page_index = unsigned_member(json, "page_index");
            if (!std::holds_alternative<std::uint64_t>(page_index) ||
                !to_u32(std::get<std::uint64_t>(page_index), request.page_index)) return invalid();
        } else if (request.operation == "render_rgb24") {
            if (json.size() != 10U || !json.contains("output_path") || !json.at("output_path").is_string()) {
                return invalid();
            }
            const auto page_index = unsigned_member(json, "page_index");
            const auto dpi = unsigned_member(json, "dpi");
            if (!std::holds_alternative<std::uint64_t>(page_index) ||
                !std::holds_alternative<std::uint64_t>(dpi) ||
                !to_u32(std::get<std::uint64_t>(page_index), request.page_index) ||
                !to_u32(std::get<std::uint64_t>(dpi), request.dpi)) return invalid();
            const auto& output_path = json.at("output_path").get_ref<const std::string&>();
            if (output_path.empty() || output_path.size() > 32'768U ||
                output_path.find('\0') != std::string::npos) return invalid();
            request.output_path = path_from_utf8(output_path);
            if (!request.output_path.is_absolute() || request.output_path != request.output_path.lexically_normal() ||
                request.output_path.filename().empty() || request.dpi < nudglet::workers::kPdfiumWorkerMinimumDpi ||
                request.dpi > nudglet::workers::kPdfiumWorkerMaximumDpi) {
                return invalid();
            }
        } else {
            return {OperationErrorCode::unsupported, "The requested PDF worker operation is unsupported."};
        }
        return request;
    } catch (const Json::exception&) {
        return invalid();
    } catch (const std::filesystem::filesystem_error&) {
        return invalid();
    }
}

[[nodiscard]] bool write_frame(WorkerMessageType type, std::string_view request_id, const Json& payload) {
    std::string json;
    try {
        json = payload.dump(-1, ' ', false, Json::error_handler_t::strict);
    } catch (const Json::exception&) {
        return false;
    }
    const auto encoded = nudglet::workers::encode_worker_frame(
        {nudglet::workers::kWorkerProtocolVersion, type, std::string(request_id), std::move(json)});
    const auto* frame = std::get_if<std::vector<std::uint8_t>>(&encoded);
    if (frame == nullptr) return false;
    std::cout.write(reinterpret_cast<const char*>(frame->data()), static_cast<std::streamsize>(frame->size()));
    std::cout.flush();
    return static_cast<bool>(std::cout);
}

[[nodiscard]] bool send_error(std::string_view request_id, OperationErrorCode code) {
    return write_frame(WorkerMessageType::error, request_id, Json{{"error_code", nudglet::to_string(code)}});
}

[[nodiscard]] OperationResult<bool> read_protocol_request(std::vector<WorkerMessage>& messages) {
    nudglet::workers::WorkerFrameDecoder decoder;
    std::array<std::uint8_t, 8U << 10U> buffer{};
    std::size_t total = 0U;
    for (;;) {
        std::cin.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        const auto read_count = std::cin.gcount();
        if (read_count > 0) {
            const auto amount = static_cast<std::size_t>(read_count);
            if (amount > kMaximumRequestBytes - total) return invalid();
            total += amount;
            const auto decoded = decoder.feed(std::span<const std::uint8_t>(buffer.data(), amount));
            if (const auto* error_value = std::get_if<OperationError>(&decoded)) return *error_value;
            const auto& batch = std::get<std::vector<WorkerMessage>>(decoded);
            if (batch.size() > 2U - messages.size()) return invalid();
            messages.insert(messages.end(), batch.begin(), batch.end());
        }
        if (std::cin.eof()) break;
        if (!std::cin) return io_error();
    }
    if (decoder.buffered_bytes() != 0U || messages.size() != 2U) return invalid();
    if (messages[0].type != WorkerMessageType::hello || messages[1].type != WorkerMessageType::request ||
        messages[0].request_id != messages[1].request_id) return invalid();
    return true;
}

#if defined(_WIN32)
struct FileInfo {
    DWORD volume{};
    DWORD index_high{};
    DWORD index_low{};
    DWORD size_high{};
    DWORD size_low{};
    FILETIME last_write{};
};

[[nodiscard]] bool file_info(HANDLE handle, FileInfo& result) noexcept {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(handle, &info)) return false;
    if ((info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0U) return false;
    result = {info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow,
              info.nFileSizeHigh, info.nFileSizeLow, info.ftLastWriteTime};
    return true;
}

[[nodiscard]] bool same_file_info(const FileInfo& left, const FileInfo& right) noexcept {
    return left.volume == right.volume && left.index_high == right.index_high && left.index_low == right.index_low &&
           left.size_high == right.size_high && left.size_low == right.size_low &&
           left.last_write.dwHighDateTime == right.last_write.dwHighDateTime &&
           left.last_write.dwLowDateTime == right.last_write.dwLowDateTime;
}

[[nodiscard]] OperationResult<std::vector<std::uint8_t>> read_local_pdf(const std::filesystem::path& path,
                                                                         std::size_t maximum_bytes) {
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        return error(code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND
                         ? OperationErrorCode::not_found
                         : (code == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied
                                                        : OperationErrorCode::io_error));
    }
    struct HandleGuard { HANDLE value; ~HandleGuard() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); } } guard{handle};
    FileInfo before{};
    if (!file_info(handle, before)) return error(OperationErrorCode::invalid_input);
    const auto file_size = (static_cast<std::uint64_t>(before.size_high) << 32U) | before.size_low;
    if (file_size == 0U || file_size > maximum_bytes || file_size > std::numeric_limits<std::size_t>::max()) {
        return invalid();
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(file_size));
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD read = 0U;
        if (!ReadFile(handle, bytes.data() + offset, amount, &read, nullptr) || read == 0U) return io_error();
        offset += read;
    }
    std::uint8_t extra{};
    DWORD extra_read = 0U;
    if (!ReadFile(handle, &extra, 1U, &extra_read, nullptr) || extra_read != 0U) return io_error();
    FileInfo after{};
    if (!file_info(handle, after) || !same_file_info(before, after)) return io_error();
    return bytes;
}

class OutputFile {
  public:
    explicit OutputFile(const std::filesystem::path& path) {
        handle_ = CreateFileW(path.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH,
                              nullptr);
    }
    ~OutputFile() {
        if (!committed_ && handle_ != INVALID_HANDLE_VALUE) {
            FILE_DISPOSITION_INFO disposition{};
            disposition.DeleteFile = TRUE;
            static_cast<void>(SetFileInformationByHandle(handle_, FileDispositionInfo, &disposition,
                                                         sizeof(disposition)));
        }
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    }
    [[nodiscard]] bool open() const noexcept { return handle_ != INVALID_HANDLE_VALUE; }
    [[nodiscard]] bool write(std::span<const std::uint8_t> bytes) noexcept {
        std::size_t offset = 0U;
        while (offset < bytes.size()) {
            const auto amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
            DWORD written = 0U;
            if (!WriteFile(handle_, bytes.data() + offset, amount, &written, nullptr) || written == 0U) return false;
            offset += written;
        }
        if (!FlushFileBuffers(handle_)) return false;
        committed_ = true;
        return true;
    }

  private:
    HANDLE handle_{INVALID_HANDLE_VALUE};
    bool committed_{};
};

[[nodiscard]] OperationResult<bool> write_new_artifact(const std::filesystem::path& path,
                                                        std::span<const std::uint8_t> bytes) {
    std::error_code status_error;
    if (!std::filesystem::is_directory(path.parent_path(), status_error) || status_error) return io_error();
    OutputFile file(path);
    if (!file.open()) {
        const auto code = GetLastError();
        return error(code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
                         ? OperationErrorCode::invalid_input
                         : (code == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied
                                                        : OperationErrorCode::io_error));
    }
    if (!file.write(bytes)) return io_error();
    return true;
}

#else
struct FileDescriptor {
    int value{-1};
    ~FileDescriptor() { if (value >= 0) static_cast<void>(::close(value)); }
    FileDescriptor() = default;
    explicit FileDescriptor(int descriptor) : value(descriptor) {}
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
};

struct FileTimeParts { std::int64_t seconds{}; std::int64_t nanoseconds{}; };

[[nodiscard]] FileTimeParts modification_time(const struct stat& value) noexcept {
#if defined(__APPLE__)
    return {static_cast<std::int64_t>(value.st_mtimespec.tv_sec),
            static_cast<std::int64_t>(value.st_mtimespec.tv_nsec)};
#else
    return {static_cast<std::int64_t>(value.st_mtim.tv_sec),
            static_cast<std::int64_t>(value.st_mtim.tv_nsec)};
#endif
}

[[nodiscard]] OperationResult<std::vector<std::uint8_t>> read_local_pdf(const std::filesystem::path& path,
                                                                         std::size_t maximum_bytes) {
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        return error(errno == ENOENT ? OperationErrorCode::not_found
                                     : (errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied
                                                                         : OperationErrorCode::io_error));
    }
    FileDescriptor file(descriptor);
    struct stat before{};
    if (::fstat(descriptor, &before) != 0) return io_error();
    if (!S_ISREG(before.st_mode) || before.st_size <= 0 ||
        static_cast<std::uint64_t>(before.st_size) > maximum_bytes ||
        static_cast<std::uint64_t>(before.st_size) > std::numeric_limits<std::size_t>::max()) {
        return invalid();
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(before.st_size));
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto count = ::read(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return io_error();
        offset += static_cast<std::size_t>(count);
    }
    std::uint8_t extra{};
    ssize_t extra_read = 0;
    do { extra_read = ::read(descriptor, &extra, 1U); } while (extra_read < 0 && errno == EINTR);
    if (extra_read != 0) return io_error();
    struct stat after{};
    if (::fstat(descriptor, &after) != 0 || before.st_dev != after.st_dev || before.st_ino != after.st_ino ||
        before.st_size != after.st_size || modification_time(before).seconds != modification_time(after).seconds ||
        modification_time(before).nanoseconds != modification_time(after).nanoseconds) return io_error();
    return bytes;
}

[[nodiscard]] OperationResult<bool> write_new_artifact(const std::filesystem::path& path,
                                                        std::span<const std::uint8_t> bytes) {
    const auto parent = path.parent_path();
    const auto filename = path.filename();
    if (parent.empty() || filename.empty()) return invalid();
    std::error_code status_error;
    if (!std::filesystem::is_directory(parent, status_error) || status_error) return io_error();
    const int directory_descriptor = ::open(parent.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
    if (directory_descriptor < 0) {
        return error(errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied
                                                       : OperationErrorCode::io_error);
    }
    FileDescriptor directory(directory_descriptor);
    const auto filename_utf8 = filename.native();
    const int descriptor = ::openat(directory_descriptor, filename_utf8.c_str(),
                                    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        return error(errno == EEXIST ? OperationErrorCode::invalid_input
                                     : (errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied
                                                                         : OperationErrorCode::io_error));
    }
    FileDescriptor output(descriptor);
    std::size_t offset = 0U;
    bool ok = true;
    while (offset < bytes.size()) {
        const auto written = ::write(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) { ok = false; break; }
        offset += static_cast<std::size_t>(written);
    }
    if (ok && ::fsync(descriptor) != 0) ok = false;
    if (!ok) {
        struct stat created{};
        struct stat current{};
        if (::fstat(descriptor, &created) == 0 &&
            ::fstatat(directory_descriptor, filename_utf8.c_str(), &current, AT_SYMLINK_NOFOLLOW) == 0 &&
            created.st_dev == current.st_dev && created.st_ino == current.st_ino) {
            static_cast<void>(::unlinkat(directory_descriptor, filename_utf8.c_str(), 0));
        }
        return io_error();
    }
    return true;
}
#endif

struct PdfiumLibrary {
    PdfiumLibrary() { FPDF_InitLibrary(); }
    ~PdfiumLibrary() { FPDF_DestroyLibrary(); }
};

struct DocumentGuard {
    FPDF_DOCUMENT value{};
    DocumentGuard() = default;
    explicit DocumentGuard(FPDF_DOCUMENT handle) : value(handle) {}
    DocumentGuard(const DocumentGuard&) = delete;
    DocumentGuard& operator=(const DocumentGuard&) = delete;
    DocumentGuard(DocumentGuard&& other) noexcept : value(std::exchange(other.value, nullptr)) {}
    DocumentGuard& operator=(DocumentGuard&& other) noexcept {
        if (this != &other) {
            if (value != nullptr) FPDF_CloseDocument(value);
            value = std::exchange(other.value, nullptr);
        }
        return *this;
    }
    ~DocumentGuard() { if (value != nullptr) FPDF_CloseDocument(value); }
};

struct PageGuard {
    FPDF_PAGE value{};
    PageGuard() = default;
    explicit PageGuard(FPDF_PAGE handle) : value(handle) {}
    PageGuard(const PageGuard&) = delete;
    PageGuard& operator=(const PageGuard&) = delete;
    PageGuard(PageGuard&& other) noexcept : value(std::exchange(other.value, nullptr)) {}
    PageGuard& operator=(PageGuard&& other) noexcept {
        if (this != &other) {
            if (value != nullptr) FPDF_ClosePage(value);
            value = std::exchange(other.value, nullptr);
        }
        return *this;
    }
    ~PageGuard() { if (value != nullptr) FPDF_ClosePage(value); }
};

struct TextPageGuard {
    FPDF_TEXTPAGE value{};
    TextPageGuard() = default;
    explicit TextPageGuard(FPDF_TEXTPAGE handle) : value(handle) {}
    TextPageGuard(const TextPageGuard&) = delete;
    TextPageGuard& operator=(const TextPageGuard&) = delete;
    TextPageGuard(TextPageGuard&& other) noexcept : value(std::exchange(other.value, nullptr)) {}
    TextPageGuard& operator=(TextPageGuard&& other) noexcept {
        if (this != &other) {
            if (value != nullptr) FPDFText_ClosePage(value);
            value = std::exchange(other.value, nullptr);
        }
        return *this;
    }
    ~TextPageGuard() { if (value != nullptr) FPDFText_ClosePage(value); }
};

struct BitmapGuard {
    FPDF_BITMAP value{};
    BitmapGuard() = default;
    explicit BitmapGuard(FPDF_BITMAP handle) : value(handle) {}
    BitmapGuard(const BitmapGuard&) = delete;
    BitmapGuard& operator=(const BitmapGuard&) = delete;
    BitmapGuard(BitmapGuard&& other) noexcept : value(std::exchange(other.value, nullptr)) {}
    BitmapGuard& operator=(BitmapGuard&& other) noexcept {
        if (this != &other) {
            if (value != nullptr) FPDFBitmap_Destroy(value);
            value = std::exchange(other.value, nullptr);
        }
        return *this;
    }
    ~BitmapGuard() { if (value != nullptr) FPDFBitmap_Destroy(value); }
};

struct LoadedPdf {
    std::vector<std::uint8_t> bytes;
    DocumentGuard document;
    std::uint32_t page_count{};
};

[[nodiscard]] OperationResult<LoadedPdf> load_pdf(const PdfRequest& request,
                                                  std::vector<std::uint8_t> bytes) {
    LoadedPdf loaded;
    loaded.bytes = std::move(bytes);
    loaded.document.value = FPDF_LoadMemDocument64(loaded.bytes.data(), loaded.bytes.size(), nullptr);
    if (loaded.document.value == nullptr) {
        const auto pdfium_error = FPDF_GetLastError();
        if (pdfium_error == FPDF_ERR_PASSWORD || pdfium_error == FPDF_ERR_SECURITY) {
            return error(OperationErrorCode::unsupported);
        }
        if (pdfium_error == FPDF_ERR_FORMAT || pdfium_error == FPDF_ERR_FILE || pdfium_error == FPDF_ERR_PAGE) {
            return invalid();
        }
        return io_error();
    }
    const auto count = FPDF_GetPageCount(loaded.document.value);
    if (count <= 0 || static_cast<std::uint64_t>(count) > request.maximum_pages ||
        static_cast<std::uint64_t>(count) > kMaximumPages) return invalid();
    loaded.page_count = static_cast<std::uint32_t>(count);
    return std::move(loaded);
}

struct PdfiumPageGeometry {
    std::uint32_t page_index{};
    double width_points{};
    double height_points{};
};

[[nodiscard]] OperationResult<PdfiumPageGeometry> page_geometry(FPDF_DOCUMENT document,
                                                                std::uint32_t page_index) {
    PageGuard page(FPDF_LoadPage(document, static_cast<int>(page_index)));
    if (page.value == nullptr) return io_error();
    const auto width = FPDF_GetPageWidth(page.value);
    const auto height = FPDF_GetPageHeight(page.value);
    if (!std::isfinite(width) || !std::isfinite(height) || width <= 0.0 || height <= 0.0 ||
        width > 1'000'000.0 || height > 1'000'000.0) return invalid();
    return PdfiumPageGeometry{page_index, width, height};
}

[[nodiscard]] std::string utf16_to_utf8(std::span<const unsigned short> units, std::size_t maximum_bytes,
                                        bool& truncated) {
    std::string output;
    output.reserve(std::min<std::size_t>(maximum_bytes, units.size() * 2U));
    for (std::size_t index = 0U; index < units.size(); ++index) {
        std::uint32_t code_point = units[index];
        if (code_point == 0U) break;
        if (code_point >= 0xD800U && code_point <= 0xDBFFU) {
            if (index + 1U < units.size() && units[index + 1U] >= 0xDC00U && units[index + 1U] <= 0xDFFFU) {
                code_point = 0x10000U + ((code_point - 0xD800U) << 10U) + (units[++index] - 0xDC00U);
            } else {
                code_point = 0xFFFDU;
            }
        } else if (code_point >= 0xDC00U && code_point <= 0xDFFFU) {
            code_point = 0xFFFDU;
        }
        std::array<char, 4U> encoded{};
        std::size_t amount = 0U;
        if (code_point <= 0x7FU) {
            encoded[0] = static_cast<char>(code_point);
            amount = 1U;
        } else if (code_point <= 0x7FFU) {
            encoded[0] = static_cast<char>(0xC0U | (code_point >> 6U));
            encoded[1] = static_cast<char>(0x80U | (code_point & 0x3FU));
            amount = 2U;
        } else if (code_point <= 0xFFFFU) {
            encoded[0] = static_cast<char>(0xE0U | (code_point >> 12U));
            encoded[1] = static_cast<char>(0x80U | ((code_point >> 6U) & 0x3FU));
            encoded[2] = static_cast<char>(0x80U | (code_point & 0x3FU));
            amount = 3U;
        } else {
            encoded[0] = static_cast<char>(0xF0U | (code_point >> 18U));
            encoded[1] = static_cast<char>(0x80U | ((code_point >> 12U) & 0x3FU));
            encoded[2] = static_cast<char>(0x80U | ((code_point >> 6U) & 0x3FU));
            encoded[3] = static_cast<char>(0x80U | (code_point & 0x3FU));
            amount = 4U;
        }
        if (amount > maximum_bytes - output.size()) {
            truncated = true;
            break;
        }
        output.append(encoded.data(), amount);
    }
    return output;
}

[[nodiscard]] OperationResult<Json> inspect_document(const PdfRequest& request, std::string_view request_id,
                                                      const LoadedPdf& loaded, std::size_t input_bytes) {
    Json pages = Json::array();
    pages.get_ref<Json::array_t&>().reserve(loaded.page_count);
    for (std::uint32_t index = 0U; index < loaded.page_count; ++index) {
        const auto geometry = page_geometry(loaded.document.value, index);
        if (const auto* error_value = std::get_if<OperationError>(&geometry)) return *error_value;
        const auto& page = std::get<PdfiumPageGeometry>(geometry);
        pages.push_back(Json{{"page_index", page.page_index}, {"width_points", page.width_points},
                             {"height_points", page.height_points}});
        if ((index + 1U) % kProgressStridePages == 0U) {
            if (!write_frame(WorkerMessageType::progress, request_id,
                             Json{{"phase", "inspect"}, {"completed_pages", index + 1U},
                                  {"total_pages", loaded.page_count}})) {
                return io_error();
            }
        }
    }
    return Json{{"operation", request.operation}, {"input_bytes", input_bytes},
                {"page_count", loaded.page_count}, {"pages", std::move(pages)}};
}

[[nodiscard]] OperationResult<Json> extract_page_text(const PdfRequest& request, const LoadedPdf& loaded,
                                                       std::size_t input_bytes) {
    if (request.page_index >= loaded.page_count) return invalid();
    PageGuard page(FPDF_LoadPage(loaded.document.value, static_cast<int>(request.page_index)));
    if (page.value == nullptr) return io_error();
    TextPageGuard text_page{FPDFText_LoadPage(page.value)};
    if (text_page.value == nullptr) return io_error();
    const auto characters = FPDFText_CountChars(text_page.value);
    if (characters < 0) return io_error();
    const auto total_characters = static_cast<std::size_t>(characters);
    const auto maximum_units = request.maximum_text_bytes;
    const auto units_to_read = std::min(total_characters, maximum_units);
    std::vector<unsigned short> text_units(units_to_read + 1U, 0U);
    if (units_to_read > 0U) {
        const auto extracted = FPDFText_GetText(text_page.value, 0, static_cast<int>(units_to_read), text_units.data());
        if (extracted < 0) return io_error();
        const auto available = extracted > 0 ? std::min<std::size_t>(static_cast<std::size_t>(extracted - 1), units_to_read)
                                             : 0U;
        text_units.resize(available);
    } else {
        text_units.clear();
    }
    bool truncated = total_characters > units_to_read;
    auto utf8 = utf16_to_utf8(text_units, request.maximum_text_bytes, truncated);
    return Json{{"operation", request.operation}, {"input_bytes", input_bytes},
                {"page_count", loaded.page_count}, {"page_index", request.page_index},
                {"page_character_count", total_characters}, {"text_truncated", truncated},
                {"text_utf8", std::move(utf8)}};
}

[[nodiscard]] std::string utf8_code_point(unsigned long code_point) {
    if (code_point == 0UL || code_point > 0x10FFFFUL ||
        (code_point >= 0xD800UL && code_point <= 0xDFFFUL)) return {};
    std::string output;
    if (code_point <= 0x7FUL) {
        output.push_back(static_cast<char>(code_point));
    } else if (code_point <= 0x7FFUL) {
        output.push_back(static_cast<char>(0xC0UL | (code_point >> 6U)));
        output.push_back(static_cast<char>(0x80UL | (code_point & 0x3FUL)));
    } else if (code_point <= 0xFFFFUL) {
        output.push_back(static_cast<char>(0xE0UL | (code_point >> 12U)));
        output.push_back(static_cast<char>(0x80UL | ((code_point >> 6U) & 0x3FUL)));
        output.push_back(static_cast<char>(0x80UL | (code_point & 0x3FUL)));
    } else {
        output.push_back(static_cast<char>(0xF0UL | (code_point >> 18U)));
        output.push_back(static_cast<char>(0x80UL | ((code_point >> 12U) & 0x3FUL)));
        output.push_back(static_cast<char>(0x80UL | ((code_point >> 6U) & 0x3FUL)));
        output.push_back(static_cast<char>(0x80UL | (code_point & 0x3FUL)));
    }
    return output;
}

struct PositionedGlyph {
    std::string text;
    double left{};
    double top{};
    double right{};
    double bottom{};
    double center_y{};
};

struct PositionedLine {
    double center_y{};
    std::vector<PositionedGlyph> glyphs;
};

[[nodiscard]] OperationResult<Json> extract_page_text_layout(const PdfRequest& request,
                                                              const LoadedPdf& loaded,
                                                              std::size_t input_bytes) {
    if (request.page_index >= loaded.page_count) return invalid();
    PageGuard page(FPDF_LoadPage(loaded.document.value, static_cast<int>(request.page_index)));
    if (page.value == nullptr) return io_error();
    TextPageGuard text_page{FPDFText_LoadPage(page.value)};
    if (text_page.value == nullptr) return io_error();
    const auto page_width = static_cast<double>(FPDF_GetPageWidth(page.value));
    const auto page_height = static_cast<double>(FPDF_GetPageHeight(page.value));
    if (!std::isfinite(page_width) || !std::isfinite(page_height) || page_width <= 0.0 ||
        page_height <= 0.0 || page_width > 14'400.0 || page_height > 14'400.0) return invalid();
    const int count = FPDFText_CountChars(text_page.value);
    if (count < 0) return io_error();
    const auto total_characters = static_cast<std::size_t>(count);
    const auto characters_to_read = std::min(total_characters,
        nudglet::workers::kPdfiumWorkerMaximumLayoutCharacters);
    bool truncated = total_characters > characters_to_read;
    std::vector<PositionedGlyph> glyphs;
    glyphs.reserve(characters_to_read);
    std::vector<double> glyph_heights;
    glyph_heights.reserve(characters_to_read);
    for (std::size_t index = 0U; index < characters_to_read; ++index) {
        const auto unicode = FPDFText_GetUnicode(text_page.value, static_cast<int>(index));
        const auto text = utf8_code_point(unicode);
        if (text.empty()) continue;
        double left{};
        double right{};
        double bottom{};
        double top{};
        if (FPDFText_GetCharBox(text_page.value, static_cast<int>(index), &left, &right, &bottom, &top) == 0 ||
            !std::isfinite(left) || !std::isfinite(right) || !std::isfinite(bottom) || !std::isfinite(top) ||
            right <= left || top <= bottom) {
            truncated = true;
            continue;
        }
        const double text_left = std::clamp(left, 0.0, page_width);
        const double text_right = std::clamp(right, 0.0, page_width);
        const double text_top = std::clamp(page_height - top, 0.0, page_height);
        const double text_bottom = std::clamp(page_height - bottom, 0.0, page_height);
        if (text_right <= text_left || text_bottom <= text_top) {
            truncated = true;
            continue;
        }
        glyphs.push_back({text, text_left, text_top, text_right, text_bottom,
                          (text_top + text_bottom) * 0.5});
        glyph_heights.push_back(text_bottom - text_top);
    }
    std::sort(glyph_heights.begin(), glyph_heights.end());
    const double median_height = glyph_heights.empty()
        ? 10.0
        : glyph_heights[glyph_heights.size() / 2U];
    const double line_tolerance = std::max(1.0, median_height * 0.45);
    const double word_gap = std::max(0.8, median_height * 0.28);
    std::sort(glyphs.begin(), glyphs.end(), [](const PositionedGlyph& left, const PositionedGlyph& right) {
        if (left.center_y != right.center_y) return left.center_y < right.center_y;
        return left.left < right.left;
    });

    std::vector<PositionedLine> lines;
    for (auto& glyph : glyphs) {
        if (lines.empty() || std::abs(glyph.center_y - lines.back().center_y) > line_tolerance) {
            lines.push_back({glyph.center_y, {}});
        }
        auto& line = lines.back();
        const auto line_count = static_cast<double>(line.glyphs.size());
        line.center_y = ((line.center_y * line_count) + glyph.center_y) / (line_count + 1.0);
        line.glyphs.push_back(std::move(glyph));
    }

    Json spans = Json::array();
    std::size_t text_bytes = 0U;
    std::size_t span_count = 0U;
    for (std::size_t line_index = 0U; line_index < lines.size(); ++line_index) {
        auto& line = lines[line_index];
        std::sort(line.glyphs.begin(), line.glyphs.end(), [](const PositionedGlyph& left,
                                                             const PositionedGlyph& right) {
            return left.left < right.left;
        });
        std::string token;
        double token_left{};
        double token_top{};
        double token_right{};
        double token_bottom{};
        auto flush_token = [&]() -> bool {
            if (token.empty()) return true;
            if (span_count >= nudglet::workers::kPdfiumWorkerMaximumLayoutSpans ||
                token.size() > request.maximum_text_bytes - std::min(text_bytes, request.maximum_text_bytes)) {
                truncated = true;
                return false;
            }
            spans.push_back(Json{{"text_utf8", token}, {"x_points", token_left},
                                 {"y_points", token_top}, {"width_points", token_right - token_left},
                                 {"height_points", token_bottom - token_top},
                                 {"line_index", line_index}});
            text_bytes += token.size();
            ++span_count;
            token.clear();
            return true;
        };
        for (const auto& glyph : line.glyphs) {
            const bool unicode_space = glyph.text == " " || glyph.text == "\t" || glyph.text == "\n" ||
                glyph.text == "\r" || glyph.text == "\xC2\xA0" || glyph.text == "\xE3\x80\x80";
            if (unicode_space) {
                if (!flush_token()) break;
                continue;
            }
            const double gap = token.empty() ? 0.0 : glyph.left - token_right;
            if (!token.empty() && gap > word_gap) {
                if (!flush_token()) break;
            }
            if (token.empty()) {
                token_left = glyph.left;
                token_top = glyph.top;
                token_right = glyph.right;
                token_bottom = glyph.bottom;
            } else {
                token_top = std::min(token_top, glyph.top);
                token_right = std::max(token_right, glyph.right);
                token_bottom = std::max(token_bottom, glyph.bottom);
            }
            token.append(glyph.text);
        }
        if (truncated) break;
        if (!flush_token()) break;
    }
    return Json{{"operation", request.operation}, {"input_bytes", input_bytes},
                {"page_count", loaded.page_count}, {"page_index", request.page_index},
                {"page_width_points", page_width}, {"page_height_points", page_height},
                {"layout_truncated", truncated}, {"spans", std::move(spans)}};
}

[[nodiscard]] OperationResult<Json> render_page(const PdfRequest& request, const LoadedPdf& loaded,
                                                 std::size_t input_bytes) {
    if (request.page_index >= loaded.page_count) return invalid();
    PageGuard page(FPDF_LoadPage(loaded.document.value, static_cast<int>(request.page_index)));
    if (page.value == nullptr) return io_error();
    const auto width_points = FPDF_GetPageWidth(page.value);
    const auto height_points = FPDF_GetPageHeight(page.value);
    if (!std::isfinite(width_points) || !std::isfinite(height_points) || width_points <= 0.0 || height_points <= 0.0) {
        return invalid();
    }
    const auto width_scaled = std::ceil(width_points * static_cast<double>(request.dpi) / 72.0);
    const auto height_scaled = std::ceil(height_points * static_cast<double>(request.dpi) / 72.0);
    if (!std::isfinite(width_scaled) || !std::isfinite(height_scaled) || width_scaled <= 0.0 || height_scaled <= 0.0 ||
        width_scaled > request.maximum_render_dimension || height_scaled > request.maximum_render_dimension) {
        return invalid();
    }
    const auto width = static_cast<std::uint32_t>(width_scaled);
    const auto height = static_cast<std::uint32_t>(height_scaled);
    if (width > request.maximum_render_pixels / height) return invalid();
    const auto pixel_count = static_cast<std::size_t>(width) * height;
    if (pixel_count > request.maximum_render_pixels || width > std::numeric_limits<std::uint32_t>::max() / 3U) {
        return invalid();
    }
    const auto stride = width * 3U;
    if (stride > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
        pixel_count > std::numeric_limits<std::size_t>::max() / 3U) return invalid();
    std::vector<std::uint8_t> bgr(pixel_count * 3U);
    const auto byte_count = bgr.size();
    BitmapGuard bitmap(FPDFBitmap_CreateEx(static_cast<int>(width), static_cast<int>(height), FPDFBitmap_BGR,
                                           bgr.data(), static_cast<int>(stride)));
    if (bitmap.value == nullptr) return io_error();
    FPDFBitmap_FillRect(bitmap.value, 0, 0, static_cast<int>(width), static_cast<int>(height), 0xFFFFFFFFU);
    FPDF_RenderPageBitmap(bitmap.value, page.value, 0, 0, static_cast<int>(width), static_cast<int>(height), 0,
                          FPDF_ANNOT);
    for (std::size_t offset = 0U; offset < bgr.size(); offset += 3U) std::swap(bgr[offset], bgr[offset + 2U]);
    const auto written = write_new_artifact(request.output_path, bgr);
    if (const auto* error_value = std::get_if<OperationError>(&written)) return *error_value;
    return Json{{"operation", request.operation}, {"input_bytes", input_bytes}, {"page_count", loaded.page_count},
                {"page_index", request.page_index}, {"dpi", request.dpi}, {"width_pixels", width},
                {"height_pixels", height}, {"pixel_format", "rgb24"}, {"row_stride_bytes", stride},
                {"byte_count", byte_count}, {"page_width_points", width_points},
                {"page_height_points", height_points}};
}

[[nodiscard]] OperationResult<Json> dispatch(const PdfRequest& request, std::string_view request_id) {
    auto bytes_result = read_local_pdf(request.input_path, request.maximum_input_bytes);
    if (const auto* error_value = std::get_if<OperationError>(&bytes_result)) return *error_value;
    auto bytes = std::get<std::vector<std::uint8_t>>(std::move(bytes_result));
    const auto input_bytes = bytes.size();
    PdfiumLibrary library;
    auto loaded_result = load_pdf(request, std::move(bytes));
    if (const auto* error_value = std::get_if<OperationError>(&loaded_result)) return *error_value;
    auto loaded = std::get<LoadedPdf>(std::move(loaded_result));
    if (request.operation == "inspect") return inspect_document(request, request_id, loaded, input_bytes);
    if (request.operation == "extract_text") return extract_page_text(request, loaded, input_bytes);
    if (request.operation == "extract_text_layout")
        return extract_page_text_layout(request, loaded, input_bytes);
    if (request.operation == "render_rgb24") return render_page(request, loaded, input_bytes);
    return {OperationErrorCode::unsupported, "The requested PDF worker operation is unsupported."};
}

int worker_main() {
    std::vector<WorkerMessage> messages;
    const auto read_result = read_protocol_request(messages);
    if (std::holds_alternative<OperationError>(read_result)) return 2;
    const auto& request_message = messages[1];
    if (!write_frame(WorkerMessageType::hello, request_message.request_id, Json::object())) return 3;
    const auto parsed = parse_request(request_message.payload_json);
    if (const auto* parse_error = std::get_if<OperationError>(&parsed)) {
        return send_error(request_message.request_id, parse_error->code) ? 0 : 3;
    }
    try {
        const auto result = dispatch(std::get<PdfRequest>(parsed), request_message.request_id);
        if (const auto* operation_error = std::get_if<OperationError>(&result)) {
            return send_error(request_message.request_id, operation_error->code) ? 0 : 3;
        }
        return write_frame(WorkerMessageType::result, request_message.request_id,
                           std::get<Json>(result)) ? 0 : 3;
    } catch (const std::bad_alloc&) {
        return send_error(request_message.request_id, OperationErrorCode::internal_error) ? 0 : 3;
    } catch (const std::exception&) {
        return send_error(request_message.request_id, OperationErrorCode::internal_error) ? 0 : 3;
    } catch (...) {
        return send_error(request_message.request_id, OperationErrorCode::internal_error) ? 0 : 3;
    }
}

} // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
    static_cast<void>(::_setmode(::_fileno(stdin), _O_BINARY));
    static_cast<void>(::_setmode(::_fileno(stdout), _O_BINARY));
#endif
    if (argc != 2 || std::string_view(argv[1]) != "--protocol-stdio-v1") return 64;
    return worker_main();
}
