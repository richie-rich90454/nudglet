// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif

#include "nudglet/operation/operation_result.h"
#include "nudglet/workers/podofo_searchable_pdf_worker_protocol.h"
#include "nudglet/workers/worker_protocol.h"

#include <podofo/podofo.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>
#include <optional>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
// Windows.h defines GetObject/DrawText as ANSI/Unicode macros that collide
// with the PoDoFo member functions used below.
#undef GetObject
#undef DrawText
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::workers::PodofoSearchablePdfOcrBlock;
using nudglet::workers::PodofoSearchablePdfPage;
using nudglet::workers::PodofoSearchablePdfPageState;
using nudglet::workers::PodofoSearchablePdfWorkerRequest;
using nudglet::workers::WorkerFrameDecoder;
using nudglet::workers::WorkerMessage;
using nudglet::workers::WorkerMessageType;
using Json = nlohmann::json;
namespace fs = std::filesystem;

inline constexpr std::size_t kMaximumRequestBytes = 2U << 20U;
inline constexpr std::string_view kRequiredPodofoVersion{"1.1.3"};

[[nodiscard]] bool write_frame(WorkerMessageType type, std::string_view request_id, const Json& payload);

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationError invalid(std::string message) {
    return failure(OperationErrorCode::invalid_input, std::move(message));
}

[[nodiscard]] OperationError unsupported(std::string message) {
    return failure(OperationErrorCode::unsupported, std::move(message));
}

[[nodiscard]] OperationError io_error(std::string message) {
    return failure(OperationErrorCode::io_error, std::move(message));
}

[[nodiscard]] fs::path path_from_utf8(std::string_view value) {
    std::u8string encoded;
    encoded.reserve(value.size());
    for (const auto character : value) {
        encoded.push_back(static_cast<char8_t>(static_cast<unsigned char>(character)));
    }
    return fs::path(encoded);
}

[[nodiscard]] std::string path_to_utf8(const fs::path& value) {
    const auto encoded = value.u8string();
    std::string result;
    result.reserve(encoded.size());
    for (const auto character : encoded) result.push_back(static_cast<char>(character));
    return result;
}

[[nodiscard]] bool path_is_absolute_utf8(std::string_view value) {
    try {
        return path_from_utf8(value).is_absolute();
    } catch (const fs::filesystem_error&) {
        return false;
    }
}

[[nodiscard]] bool is_pdf_path(const fs::path& path) {
    auto extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
        return static_cast<char>(std::tolower(value));
    });
    return extension == ".pdf";
}

[[nodiscard]] bool path_string_safe(std::string_view path) {
    return !path.empty() && path.size() <= nudglet::workers::kPodofoSearchablePdfWorkerMaximumPathBytes &&
           path.find('\0') == std::string_view::npos && path_is_absolute_utf8(path);
}

struct RandomHex {
    std::string value;
    explicit RandomHex(std::size_t byte_count) {
        static constexpr char digits[] = "0123456789abcdef";
        std::random_device source;
        value.reserve(byte_count * 2U);
        for (std::size_t index = 0U; index < byte_count; ++index) {
            const auto byte = static_cast<unsigned char>(source() & 0xFFU);
            value.push_back(digits[byte >> 4U]);
            value.push_back(digits[byte & 0x0FU]);
        }
    }
};

[[nodiscard]] OperationResult<std::vector<char>> read_bounded_regular_file(const fs::path& path,
                                                                           std::size_t maximum_bytes,
                                                                           std::string_view description) {
    if (!path.is_absolute()) return invalid(std::string(description) + " path must be absolute.");
#if defined(_WIN32)
    const auto handle = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const auto code = ::GetLastError();
        return failure(code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND ? OperationErrorCode::not_found
                         : code == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied
                                                       : OperationErrorCode::io_error,
                       std::string(description) + " could not be opened as a local file.");
    }
    BY_HANDLE_FILE_INFORMATION before{};
    if (!::GetFileInformationByHandle(handle, &before)) {
        ::CloseHandle(handle);
        return io_error(std::string(description) + " metadata could not be read.");
    }
    if ((before.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U ||
        (before.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) {
        ::CloseHandle(handle);
        return invalid(std::string(description) + " must be a regular non-reparse local file.");
    }
    const auto file_size = (static_cast<std::uint64_t>(before.nFileSizeHigh) << 32U) | before.nFileSizeLow;
    if (file_size == 0U || file_size > maximum_bytes || file_size > std::numeric_limits<std::size_t>::max()) {
        ::CloseHandle(handle);
        return invalid(std::string(description) + " is empty or exceeds its configured byte limit.");
    }
    std::vector<char> bytes(static_cast<std::size_t>(file_size));
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto remaining = bytes.size() - offset;
        const auto requested = static_cast<DWORD>(std::min<std::size_t>(remaining, 1U << 20U));
        DWORD count = 0U;
        if (!::ReadFile(handle, bytes.data() + offset, requested, &count, nullptr) || count == 0U) {
            ::CloseHandle(handle);
            return io_error(std::string(description) + " changed or ended while being read.");
        }
        offset += count;
    }
    char extra{};
    DWORD extra_count = 0U;
    BY_HANDLE_FILE_INFORMATION after{};
    const bool stable = ::ReadFile(handle, &extra, 1U, &extra_count, nullptr) && extra_count == 0U &&
                        ::GetFileInformationByHandle(handle, &after) && before.nFileSizeHigh == after.nFileSizeHigh &&
                        before.nFileSizeLow == after.nFileSizeLow && before.ftLastWriteTime.dwHighDateTime == after.ftLastWriteTime.dwHighDateTime &&
                        before.ftLastWriteTime.dwLowDateTime == after.ftLastWriteTime.dwLowDateTime;
    ::CloseHandle(handle);
    if (!stable) return io_error(std::string(description) + " changed while being read.");
    return bytes;
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (descriptor < 0) {
        return failure(errno == ENOENT ? OperationErrorCode::not_found
                       : errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied
                                                           : OperationErrorCode::io_error,
                       std::string(description) + " could not be opened as a local file.");
    }
    struct stat before{};
    if (::fstat(descriptor, &before) != 0) {
        ::close(descriptor);
        return io_error(std::string(description) + " metadata could not be read.");
    }
    if (!S_ISREG(before.st_mode)) {
        ::close(descriptor);
        return invalid(std::string(description) + " must be a regular non-symlink local file.");
    }
    if (before.st_size <= 0 || static_cast<std::uintmax_t>(before.st_size) > maximum_bytes ||
        static_cast<std::uintmax_t>(before.st_size) > std::numeric_limits<std::size_t>::max()) {
        ::close(descriptor);
        return invalid(std::string(description) + " is empty or exceeds its configured byte limit.");
    }
    std::vector<char> bytes(static_cast<std::size_t>(before.st_size));
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto count = ::read(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            ::close(descriptor);
            return io_error(std::string(description) + " changed or ended while being read.");
        }
        offset += static_cast<std::size_t>(count);
    }
    char extra{};
    ssize_t extra_count{};
    do {
        extra_count = ::read(descriptor, &extra, 1U);
    } while (extra_count < 0 && errno == EINTR);
    struct stat after{};
    const bool stable = extra_count == 0 && ::fstat(descriptor, &after) == 0 && before.st_dev == after.st_dev &&
                        before.st_ino == after.st_ino && before.st_size == after.st_size &&
                        before.st_mtime == after.st_mtime && before.st_ctime == after.st_ctime;
    ::close(descriptor);
    if (!stable) return io_error(std::string(description) + " changed while being read.");
    return bytes;
#endif
}

[[nodiscard]] bool has_supported_sfnt_signature(std::span<const char> bytes) noexcept {
    if (bytes.size() < 12U) return false;
    const std::string_view signature(bytes.data(), 4U);
    return signature == std::string_view("\x00\x01\x00\x00", 4U) || signature == "OTTO" ||
           signature == "true";
}

[[nodiscard]] bool contains_signature_marker(std::span<const char> bytes) noexcept {
    const std::string_view source(bytes.data(), bytes.size());
    return source.find("/ByteRange") != std::string_view::npos ||
           source.find("/DocMDP") != std::string_view::npos ||
           source.find("/Type/Sig") != std::string_view::npos ||
           source.find("/Type /Sig") != std::string_view::npos ||
           source.find("/FT/Sig") != std::string_view::npos ||
           source.find("/FT /Sig") != std::string_view::npos;
}

[[nodiscard]] bool contains_encryption_marker(std::span<const char> bytes) noexcept {
    return std::string_view(bytes.data(), bytes.size()).find("/Encrypt") != std::string_view::npos;
}

struct OutputLimitExceeded final {};

struct BoundedOutputBytes {
    std::vector<char> bytes;
    std::size_t limit{};

    [[nodiscard]] std::size_t size() const noexcept { return bytes.size(); }
    [[nodiscard]] char* data() noexcept { return bytes.data(); }
    [[nodiscard]] const char* data() const noexcept { return bytes.data(); }
    void resize(std::size_t new_size) {
        if (new_size > limit) throw OutputLimitExceeded{};
        bytes.resize(new_size);
    }
};

class ScratchOutput final {
  public:
    ScratchOutput(fs::path parent, fs::path target) : parent_(std::move(parent)), target_(std::move(target)) {}
    ScratchOutput(const ScratchOutput&) = delete;
    ScratchOutput& operator=(const ScratchOutput&) = delete;
    ~ScratchOutput() { cleanup(); }

    [[nodiscard]] OperationResult<bool> initialize() {
        for (unsigned attempt = 0U; attempt < 64U; ++attempt) {
            const auto name = std::string(".nudglet-podofo-") + RandomHex(16U).value;
            directory_ = parent_ / path_from_utf8(name);
#if defined(_WIN32)
            if (::CreateDirectoryW(directory_.c_str(), nullptr) != 0) {
                stage_ = directory_ / L"result.pdf";
                return true;
            }
            if (::GetLastError() == ERROR_ALREADY_EXISTS) continue;
            return io_error("A private PDF staging directory could not be created.");
#else
            if (::mkdir(directory_.c_str(), S_IRWXU) == 0) {
                stage_ = directory_ / "result.pdf";
                return true;
            }
            if (errno == EEXIST) continue;
            return io_error("A private PDF staging directory could not be created.");
#endif
        }
        return io_error("A unique private PDF staging directory could not be created.");
    }

    [[nodiscard]] OperationResult<bool> publish(std::span<const char> bytes) {
#if defined(_WIN32)
        const auto handle = ::CreateFileW(stage_.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                          FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            return io_error("A new private PDF staging file could not be created.");
        }
        std::size_t offset = 0U;
        bool success = true;
        while (offset < bytes.size()) {
            const auto requested = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
            DWORD written = 0U;
            if (!::WriteFile(handle, bytes.data() + offset, requested, &written, nullptr) || written == 0U) {
                success = false;
                break;
            }
            offset += written;
        }
        if (success && !::FlushFileBuffers(handle)) success = false;
        ::CloseHandle(handle);
        if (!success) return io_error("The bounded PDF staging file could not be written completely.");
        if (!::MoveFileExW(stage_.c_str(), target_.c_str(), MOVEFILE_WRITE_THROUGH)) {
            const auto code = ::GetLastError();
            return failure(code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS ? OperationErrorCode::invalid_input
                           : code == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied
                                                         : OperationErrorCode::io_error,
                           "The new PDF output path could not be published without replacing an existing file.");
        }
        published_ = true;
        return true;
#else
        const auto directory_name = directory_.filename().native();
        const int parent_fd = ::open(parent_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (parent_fd < 0) return io_error("The output directory could not be opened safely.");
        const int scratch_fd = ::openat(parent_fd, directory_name.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (scratch_fd < 0) {
            ::close(parent_fd);
            return io_error("The private PDF staging directory could not be opened safely.");
        }
        const int file_fd = ::openat(scratch_fd, "result.pdf", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                                     S_IRUSR | S_IWUSR);
        if (file_fd < 0) {
            ::close(scratch_fd);
            ::close(parent_fd);
            return io_error("A new private PDF staging file could not be created.");
        }
        std::size_t offset = 0U;
        bool success = true;
        while (offset < bytes.size()) {
            const auto written = ::write(file_fd, bytes.data() + offset, bytes.size() - offset);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) { success = false; break; }
            offset += static_cast<std::size_t>(written);
        }
        if (success && ::fsync(file_fd) != 0) success = false;
        struct stat staged{};
        if (success && ::fstat(file_fd, &staged) != 0) success = false;
        ::close(file_fd);
        if (!success) {
            ::close(scratch_fd);
            ::close(parent_fd);
            return io_error("The bounded PDF staging file could not be written completely.");
        }
        const auto target_name = target_.filename().native();
        if (::linkat(scratch_fd, "result.pdf", parent_fd, target_name.c_str(), 0) != 0) {
            const auto code = errno;
            ::close(scratch_fd);
            ::close(parent_fd);
            return failure(code == EEXIST ? OperationErrorCode::invalid_input
                           : code == EACCES || code == EPERM ? OperationErrorCode::permission_denied
                                                            : OperationErrorCode::io_error,
                           "The new PDF output path could not be published without replacing an existing file.");
        }
        published_ = true;
        struct stat visible{};
        if (::fstatat(parent_fd, target_name.c_str(), &visible, AT_SYMLINK_NOFOLLOW) != 0 ||
            visible.st_dev != staged.st_dev || visible.st_ino != staged.st_ino) {
            ::close(scratch_fd);
            ::close(parent_fd);
            return io_error("The published PDF output did not match its private staging file.");
        }
        const bool durable = ::fsync(parent_fd) == 0;
        ::close(scratch_fd);
        ::close(parent_fd);
        if (!durable) return io_error("The PDF was created, but its output directory could not be synchronized.");
        return true;
#endif
    }

  private:
    void cleanup() noexcept {
        if (directory_.empty()) return;
#if defined(_WIN32)
        if (!published_ && !stage_.empty()) static_cast<void>(::DeleteFileW(stage_.c_str()));
        static_cast<void>(::RemoveDirectoryW(directory_.c_str()));
#else
        if (!stage_.empty()) static_cast<void>(::unlink(stage_.c_str()));
        static_cast<void>(::rmdir(directory_.c_str()));
#endif
    }

    fs::path parent_;
    fs::path target_;
    fs::path directory_;
    fs::path stage_;
    bool published_{};
};

[[nodiscard]] OperationResult<bool> write_new_pdf(const fs::path& output_path, const fs::path& input_path,
                                                   std::span<const char> bytes) {
    if (!output_path.is_absolute() || !input_path.is_absolute() || !is_pdf_path(output_path) ||
        output_path.filename().empty() || output_path.filename() == "." || output_path.filename() == "..") {
        return invalid("The PDF output path must be an absolute .pdf file path.");
    }
    std::error_code error_code;
    const auto parent = fs::canonical(output_path.parent_path(), error_code);
    if (error_code || !fs::is_directory(parent, error_code) || error_code) {
        return failure(OperationErrorCode::not_found, "The selected PDF output directory does not exist.");
    }
    const auto canonical_source = fs::canonical(input_path, error_code);
    if (error_code) return failure(OperationErrorCode::not_found, "The selected source PDF does not exist.");
    const auto target = parent / output_path.filename();
    if (target == canonical_source) return invalid("The PDF output path must differ from the source PDF path.");
    const auto target_status = fs::symlink_status(target, error_code);
    if (!error_code && target_status.type() != fs::file_type::not_found) {
        return invalid("The PDF output path already exists; existing files are never overwritten.");
    }
    if (error_code && error_code != std::errc::no_such_file_or_directory) {
        return io_error("The PDF output path could not be checked safely.");
    }
    error_code.clear();

    ScratchOutput staging(parent, target);
    const auto initialized = staging.initialize();
    if (const auto* issue = std::get_if<OperationError>(&initialized)) return *issue;
    return staging.publish(bytes);
}

[[nodiscard]] bool close_enough(double lhs, double rhs) noexcept {
    return std::isfinite(lhs) && std::isfinite(rhs) &&
           std::abs(lhs - rhs) <= nudglet::workers::kPodofoSearchablePdfWorkerGeometryTolerancePoints;
}

[[nodiscard]] OperationResult<bool> validate_page_geometry(PoDoFo::PdfMemDocument& document,
                                                            const PodofoSearchablePdfWorkerRequest& request) {
    const auto page_count = document.GetPages().GetCount();
    if (page_count != request.pages.size()) {
        return invalid("The OCR page count does not match the source PDF page count.");
    }
    if (page_count == 0U || page_count > nudglet::workers::kPodofoSearchablePdfWorkerMaximumPages) {
        return unsupported("The source PDF page count is outside the writer's supported range.");
    }
    for (unsigned index = 0U; index < page_count; ++index) {
        const auto& page = document.GetPages().GetPageAt(index);
        const auto& expected = request.pages[index];
        if (page.GetRotation() != 0U) {
            return unsupported("Rotated PDF pages are not supported by this writer; no text was written.");
        }
        double raw_rotation = 0.0;
        if (page.TryGetRotationRaw(raw_rotation) && (!std::isfinite(raw_rotation) || raw_rotation != 0.0)) {
            return unsupported("A source PDF page has a nonzero or invalid raw rotation; no text was written.");
        }
        if (page.GetObject().GetDictionary().HasKey("UserUnit")) {
            return unsupported("PDF /UserUnit page scaling is not supported by the writer.");
        }
        const auto media = page.GetMediaBox();
        const auto crop = page.GetCropBox();
        if (!media.IsValid() || !crop.IsValid() || !std::isfinite(media.X) || !std::isfinite(media.Y) ||
            !std::isfinite(media.Width) || !std::isfinite(media.Height) || !std::isfinite(crop.X) ||
            !std::isfinite(crop.Y) || !std::isfinite(crop.Width) || !std::isfinite(crop.Height) ||
            media.Width <= 0.0 || media.Height <= 0.0 || media.Width > nudglet::workers::kPodofoSearchablePdfWorkerMaximumPageDimensionPoints ||
            media.Height > nudglet::workers::kPodofoSearchablePdfWorkerMaximumPageDimensionPoints) {
            return unsupported("The source PDF contains invalid or unsupported page geometry.");
        }
        if (!close_enough(media.X, 0.0) || !close_enough(media.Y, 0.0) || !close_enough(crop.X, media.X) ||
            !close_enough(crop.Y, media.Y) || !close_enough(crop.Width, media.Width) ||
            !close_enough(crop.Height, media.Height)) {
            return unsupported("Offset media boxes or cropped pages are not supported by the writer.");
        }
        if (expected.rotation_degrees != 0U || !close_enough(expected.display_width_points, media.Width) ||
            !close_enough(expected.display_height_points, media.Height)) {
            return invalid("OCR page dimensions do not match the source PDF geometry.");
        }
    }
    return true;
}

[[nodiscard]] OperationResult<bool> validate_font_and_document(const std::vector<char>& font_bytes,
                                                               PoDoFo::PdfMemDocument& document,
                                                               std::span<const char> source_bytes) {
    if (!has_supported_sfnt_signature(font_bytes)) {
        return unsupported("Only explicit TrueType/OpenType SFNT font files are supported.");
    }
    if (document.GetEncrypt() != nullptr) {
        return unsupported("Encrypted source PDFs are not supported and were not modified.");
    }
    if (contains_signature_marker(source_bytes)) {
        return unsupported("Signed or certification-marked source PDFs are rejected to avoid invalidating signatures.");
    }
    if (!document.HasOwnerPermissions()) {
        return unsupported("The source PDF does not grant owner permissions for modification.");
    }
    return true;
}

[[nodiscard]] OperationResult<bool> append_text_layer(PoDoFo::PdfMemDocument& document,
                                                       const PodofoSearchablePdfWorkerRequest& request,
                                                       const PoDoFo::PdfFont& font,
                                                       std::string_view request_id,
                                                       const std::function<std::optional<OperationError>()>& poll_cancel) {
    for (std::size_t page_index = 0U; page_index < request.pages.size(); ++page_index) {
        if (const auto cancelled = poll_cancel(); cancelled.has_value()) return *cancelled;
        const auto& source_page = request.pages[page_index];
        if (source_page.state == PodofoSearchablePdfPageState::no_text) {
            if (!write_frame(WorkerMessageType::progress, request_id,
                             Json{{"phase", "write_text_layer"}, {"completed_pages", page_index + 1U},
                                  {"total_pages", request.pages.size()}})) {
                return io_error("The PDF worker could not report progress.");
            }
            continue;
        }

        auto& page = document.GetPages().GetPageAt(static_cast<unsigned>(page_index));
        bool page_has_text = false;
        try {
            PoDoFo::PdfPainter painter;
            painter.SetCanvas(page);
            painter.TextState.SetRenderingMode(PoDoFo::PdfTextRenderingMode::Invisible);
            for (const auto& block : source_page.blocks) {
                if (const auto cancelled = poll_cancel(); cancelled.has_value()) return *cancelled;
                const auto font_size = block.height_points * 0.8;
                if (!std::isfinite(font_size) || font_size <= 0.0) {
                    return unsupported("An OCR box has unsupported text-height geometry.");
                }
                painter.TextState.SetFont(font, font_size);
                double text_width = 0.0;
                if (!font.TryGetStringLength(block.text, painter.TextState.GetState(), text_width) ||
                    !std::isfinite(text_width) || text_width <= 0.0) {
                    return unsupported("The selected font cannot encode or measure an OCR block; no output was published.");
                }
                auto horizontal_scale = std::min(1.0, block.width_points / text_width);
                if (!std::isfinite(horizontal_scale) ||
                    horizontal_scale < nudglet::workers::kPodofoSearchablePdfWorkerMinimumHorizontalScale) {
                    return unsupported("An OCR block cannot fit its box without excessive horizontal compression.");
                }
                painter.TextState.SetFontScale(horizontal_scale);
                double fitted_width = 0.0;
                if (!font.TryGetStringLength(block.text, painter.TextState.GetState(), fitted_width) ||
                    !std::isfinite(fitted_width) || fitted_width <= 0.0 ||
                    fitted_width > block.width_points + nudglet::workers::kPodofoSearchablePdfWorkerGeometryTolerancePoints) {
                    return unsupported("The selected font cannot place an OCR block within its declared box.");
                }
                const auto pdf_x = block.x_points;
                const auto pdf_y = source_page.display_height_points - block.y_points - block.height_points +
                                   (block.height_points - font_size) * 0.15;
                if (!std::isfinite(pdf_x) || !std::isfinite(pdf_y) || pdf_x < 0.0 || pdf_y < 0.0 ||
                    pdf_x + fitted_width > source_page.display_width_points +
                                                nudglet::workers::kPodofoSearchablePdfWorkerGeometryTolerancePoints ||
                    pdf_y + font_size > source_page.display_height_points +
                                           nudglet::workers::kPodofoSearchablePdfWorkerGeometryTolerancePoints) {
                    return unsupported("A transformed OCR baseline falls outside the source page geometry.");
                }
                painter.DrawText(block.text, pdf_x, pdf_y);
                page_has_text = true;
            }
            painter.FinishDrawing();
        } catch (const PoDoFo::PdfError&) {
            return unsupported("PoDoFo rejected the source page, selected font, or text encoding.");
        }
        if (!page_has_text) {
            return invalid("A complete OCR page did not produce a searchable text block.");
        }
        if (!write_frame(WorkerMessageType::progress, request_id,
                         Json{{"phase", "write_text_layer"}, {"completed_pages", page_index + 1U},
                              {"total_pages", request.pages.size()}})) {
            return io_error("The PDF worker could not report progress.");
        }
    }
    return true;
}

[[nodiscard]] bool write_all_stdout(std::span<const std::uint8_t> bytes) {
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
#if defined(_WIN32)
        const auto amount = static_cast<unsigned>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        const auto written = ::_write(::_fileno(stdout), bytes.data() + offset, amount);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        offset += static_cast<std::size_t>(written);
#else
        const auto written = ::write(STDOUT_FILENO, bytes.data() + offset, bytes.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        offset += static_cast<std::size_t>(written);
#endif
    }
    return true;
}

[[nodiscard]] bool write_frame(WorkerMessageType type, std::string_view request_id, const Json& payload) {
    try {
        auto frame = nudglet::workers::encode_worker_frame(
            WorkerMessage{nudglet::workers::kWorkerProtocolVersion, type, std::string(request_id),
                          payload.dump(-1, ' ', false, Json::error_handler_t::strict)});
        const auto* bytes = std::get_if<std::vector<std::uint8_t>>(&frame);
        return bytes != nullptr && write_all_stdout(*bytes);
    } catch (const Json::exception&) {
        return false;
    }
}

[[nodiscard]] std::string error_code_name(OperationErrorCode code) {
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

[[nodiscard]] bool send_error(std::string_view request_id, const OperationError& error_value) {
    auto message = error_value.message;
    if (message.empty() || message.size() > 512U) {
        message = "The isolated PoDoFo worker could not complete the bounded operation.";
    }
    return write_frame(WorkerMessageType::error, request_id,
                       Json{{"protocol_version", nudglet::workers::kPodofoSearchablePdfWorkerProtocolVersion},
                            {"code", error_code_name(error_value.code)}, {"message", std::move(message)}});
}

[[nodiscard]] bool read_exact_stdin(char* destination, std::size_t bytes) {
    std::size_t offset = 0U;
    while (offset < bytes) {
#if defined(_WIN32)
        const auto requested = static_cast<unsigned>(std::min<std::size_t>(bytes - offset, 1U << 20U));
        const auto count = ::_read(::_fileno(stdin), destination + offset, requested);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        offset += static_cast<std::size_t>(count);
#else
        const auto count = ::read(STDIN_FILENO, destination + offset, bytes - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        offset += static_cast<std::size_t>(count);
#endif
    }
    return true;
}

[[nodiscard]] std::uint32_t read_u32_be(const std::uint8_t* bytes) noexcept {
    return (static_cast<std::uint32_t>(bytes[0]) << 24U) | (static_cast<std::uint32_t>(bytes[1]) << 16U) |
           (static_cast<std::uint32_t>(bytes[2]) << 8U) | static_cast<std::uint32_t>(bytes[3]);
}

[[nodiscard]] OperationResult<WorkerMessage> read_one_message() {
    std::array<std::uint8_t, 4U> header{};
    if (!read_exact_stdin(reinterpret_cast<char*>(header.data()), header.size())) {
        return io_error("The worker did not receive a complete framed request.");
    }
    const auto body_size = static_cast<std::size_t>(read_u32_be(header.data()));
    if (body_size == 0U || body_size > nudglet::workers::kWorkerProtocolMaximumJsonBytes ||
        body_size > kMaximumRequestBytes) {
        return invalid("The worker frame length is outside the protocol limits.");
    }
    std::vector<std::uint8_t> frame(header.begin(), header.end());
    frame.resize(header.size() + body_size);
    if (!read_exact_stdin(reinterpret_cast<char*>(frame.data() + header.size()), body_size)) {
        return io_error("The worker request frame ended before its declared length.");
    }
    WorkerFrameDecoder decoder;
    const auto decoded = decoder.feed(frame);
    const auto* messages = std::get_if<std::vector<WorkerMessage>>(&decoded);
    if (messages == nullptr || messages->size() != 1U || decoder.buffered_bytes() != 0U) {
        return invalid("The worker received a malformed protocol frame.");
    }
    return messages->front();
}

[[nodiscard]] OperationResult<WorkerMessage> read_initial_request() {
    const auto hello_result = read_one_message();
    const auto* hello_error = std::get_if<OperationError>(&hello_result);
    if (hello_error != nullptr) return *hello_error;
    const auto& hello = std::get<WorkerMessage>(hello_result);
    if (hello.type != WorkerMessageType::hello || hello.payload_json != "{}") {
        return invalid("The worker conversation must begin with an empty protocol hello frame.");
    }
    const auto request_result = read_one_message();
    const auto* request_error = std::get_if<OperationError>(&request_result);
    if (request_error != nullptr) return *request_error;
    auto request = std::get<WorkerMessage>(request_result);
    if (request.type != WorkerMessageType::request || request.request_id != hello.request_id) {
        return invalid("The worker conversation must contain one request matching its hello identifier.");
    }
    return request;
}

enum class CancellationPoll { none, cancelled, protocol_error };

class CancellationMonitor final {
  public:
    explicit CancellationMonitor(std::string request_id) : request_id_(std::move(request_id)) {}

    [[nodiscard]] CancellationPoll poll() {
        if (cancelled_) return CancellationPoll::cancelled;
        if (closed_) return CancellationPoll::none;
        std::array<std::uint8_t, 16U << 10U> buffer{};
        for (;;) {
            std::size_t available = 0U;
#if defined(_WIN32)
            DWORD pipe_bytes = 0U;
            if (!::PeekNamedPipe(::GetStdHandle(STD_INPUT_HANDLE), nullptr, 0U, nullptr, &pipe_bytes, nullptr)) {
                const auto code = ::GetLastError();
                if (code == ERROR_BROKEN_PIPE || code == ERROR_NO_DATA) {
                    closed_ = true;
                    if (decoder_.buffered_bytes() != 0U) return CancellationPoll::protocol_error;
                    return CancellationPoll::none;
                }
                return CancellationPoll::protocol_error;
            }
            if (pipe_bytes == 0U) return CancellationPoll::none;
            available = std::min<std::size_t>(buffer.size(), pipe_bytes);
            const auto count = ::_read(::_fileno(stdin), buffer.data(), static_cast<unsigned>(available));
#else
            struct pollfd descriptor { STDIN_FILENO, POLLIN, 0 };
            const auto ready = ::poll(&descriptor, 1U, 0);
            if (ready < 0 && errno == EINTR) continue;
            if (ready < 0) return CancellationPoll::protocol_error;
            if (ready == 0 || (descriptor.revents & POLLIN) == 0) {
                if ((descriptor.revents & (POLLHUP | POLLERR | POLLNVAL)) != 0) {
                    closed_ = true;
                    if (decoder_.buffered_bytes() != 0U) return CancellationPoll::protocol_error;
                }
                return CancellationPoll::none;
            }
            const auto count = ::read(STDIN_FILENO, buffer.data(), buffer.size());
#endif
            if (count < 0 && errno == EINTR) continue;
            if (count == 0) {
                closed_ = true;
                if (decoder_.buffered_bytes() != 0U) return CancellationPoll::protocol_error;
                return CancellationPoll::none;
            }
            if (count < 0) return CancellationPoll::protocol_error;
            const auto amount = static_cast<std::size_t>(count);
            if (amount > kMaximumRequestBytes - bytes_received_) return CancellationPoll::protocol_error;
            bytes_received_ += amount;
            const auto decoded = decoder_.feed(std::span<const std::uint8_t>(buffer.data(), amount));
            const auto* issue = std::get_if<OperationError>(&decoded);
            if (issue != nullptr) return CancellationPoll::protocol_error;
            for (const auto& message : std::get<std::vector<WorkerMessage>>(decoded)) {
                if (message.type != WorkerMessageType::cancel || message.request_id != request_id_ ||
                    message.payload_json != "{}" || cancelled_) {
                    return CancellationPoll::protocol_error;
                }
                cancelled_ = true;
            }
            if (cancelled_) return CancellationPoll::cancelled;
            if (amount < buffer.size()) return CancellationPoll::none;
        }
    }

  private:
    std::string request_id_;
    WorkerFrameDecoder decoder_;
    std::size_t bytes_received_{};
    bool closed_{};
    bool cancelled_{};
};

[[nodiscard]] OperationResult<bool> validate_request_paths(const PodofoSearchablePdfWorkerRequest& request,
                                                           fs::path& input_path, fs::path& output_path,
                                                           fs::path& font_path) {
    if (!path_string_safe(request.input_path_utf8) || !path_string_safe(request.output_path_utf8) ||
        !path_string_safe(request.font_path_utf8)) {
        return invalid("Input, output, and font paths must be absolute bounded local paths.");
    }
    try {
        input_path = path_from_utf8(request.input_path_utf8);
        output_path = path_from_utf8(request.output_path_utf8);
        font_path = path_from_utf8(request.font_path_utf8);
    } catch (const fs::filesystem_error&) {
        return invalid("One or more worker paths could not be represented on this platform.");
    }
    if (!is_pdf_path(input_path) || !is_pdf_path(output_path) || output_path.filename().empty() ||
        output_path.filename() == "." || output_path.filename() == "..") {
        return invalid("Source and destination must be absolute .pdf file paths.");
    }
    if (input_path == output_path) {
        return invalid("The PDF output path must differ from the source PDF path.");
    }
    return true;
}

[[nodiscard]] OperationResult<Json> process_request(const PodofoSearchablePdfWorkerRequest& request,
                                                     std::string_view request_id,
                                                     CancellationMonitor& cancellation) {
    fs::path input_path;
    fs::path output_path;
    fs::path font_path;
    const auto paths = validate_request_paths(request, input_path, output_path, font_path);
    if (const auto* issue = std::get_if<OperationError>(&paths)) return *issue;

    const auto first_cancel = cancellation.poll();
    if (first_cancel == CancellationPoll::cancelled) {
        return failure(OperationErrorCode::cancelled, "The PDF text-layer operation was cancelled.");
    }
    if (first_cancel == CancellationPoll::protocol_error) {
        return invalid("The PDF worker received a malformed cancellation frame.");
    }

    auto source_result = read_bounded_regular_file(
        input_path, nudglet::workers::kPodofoSearchablePdfWorkerMaximumInputBytes, "The source PDF");
    if (const auto* issue = std::get_if<OperationError>(&source_result)) return *issue;
    auto source_bytes = std::get<std::vector<char>>(std::move(source_result));
    if (contains_encryption_marker(source_bytes)) {
        return unsupported("Encrypted source PDFs are not supported and were not modified.");
    }
    auto font_result = read_bounded_regular_file(
        font_path, nudglet::workers::kPodofoSearchablePdfWorkerMaximumFontBytes, "The selected font");
    if (const auto* issue = std::get_if<OperationError>(&font_result)) return *issue;
    auto font_bytes = std::get<std::vector<char>>(std::move(font_result));

    if (contains_signature_marker(source_bytes)) {
        return unsupported("Signed or certification-marked source PDFs are rejected to avoid invalidating signatures.");
    }
    const auto after_read_cancel = cancellation.poll();
    if (after_read_cancel == CancellationPoll::cancelled) {
        return failure(OperationErrorCode::cancelled, "The PDF text-layer operation was cancelled.");
    }
    if (after_read_cancel == CancellationPoll::protocol_error) {
        return invalid("The PDF worker received a malformed cancellation frame.");
    }

    try {
        PoDoFo::PdfMemDocument document;
        const auto source_view = PoDoFo::bufferview(source_bytes.data(), source_bytes.size());
        document.LoadFromBuffer(source_view, PoDoFo::PdfLoadOptions::None, {});

        const auto valid_document = validate_font_and_document(font_bytes, document, source_bytes);
        if (const auto* issue = std::get_if<OperationError>(&valid_document)) return *issue;
        const auto geometry = validate_page_geometry(document, request);
        if (const auto* issue = std::get_if<OperationError>(&geometry)) return *issue;

        if (!has_supported_sfnt_signature(font_bytes)) {
            return unsupported("Only explicit TrueType/OpenType SFNT font files are supported.");
        }
        PoDoFo::PdfFont* selected_font = nullptr;
        try {
            const auto font_view = PoDoFo::bufferview(font_bytes.data(), font_bytes.size());
            selected_font = &document.GetFonts().GetOrCreateFontFromBuffer(font_view, 0U);
        } catch (const PoDoFo::PdfError&) {
            return unsupported("PoDoFo could not load the selected local TrueType/OpenType font.");
        }
        if (selected_font == nullptr) return unsupported("PoDoFo did not create the selected local font.");

        // Poll between every page and OCR block so a cancel frame can stop work before serialization.
        const auto poll_cancellation = [&cancellation]() -> std::optional<OperationError> {
            const auto state = cancellation.poll();
            if (state == CancellationPoll::cancelled) {
                return failure(OperationErrorCode::cancelled, "The PDF text-layer operation was cancelled.");
            }
            if (state == CancellationPoll::protocol_error) {
                return invalid("The PDF worker received a malformed cancellation frame.");
            }
            return std::nullopt;
        };
        const auto before_write_cancel = poll_cancellation();
        if (before_write_cancel.has_value()) return *before_write_cancel;
        const auto layer_result = append_text_layer(document, request, *selected_font, request_id, poll_cancellation);
        if (const auto* issue = std::get_if<OperationError>(&layer_result)) return *issue;
        const auto before_save_cancel = poll_cancellation();
        if (before_save_cancel.has_value()) return *before_save_cancel;

        BoundedOutputBytes bounded_output;
        bounded_output.limit = request.maximum_output_bytes;
        try {
            PoDoFo::ContainerStreamDevice<BoundedOutputBytes> output_device(bounded_output);
            document.Save(output_device, PoDoFo::PdfSaveOptions::None);
            output_device.Flush();
        } catch (const OutputLimitExceeded&) {
            return invalid("The serialized PDF exceeded the configured output-byte limit.");
        } catch (const PoDoFo::PdfError&) {
            return unsupported("PoDoFo could not serialize this source PDF with the requested text layer.");
        }
        if (bounded_output.bytes.size() < 8U || bounded_output.bytes.size() > request.maximum_output_bytes ||
            std::string_view(bounded_output.bytes.data(), 5U) != "%PDF-") {
            return io_error("PoDoFo returned an invalid or out-of-bounds PDF artifact.");
        }
        const auto save_cancel = poll_cancellation();
        if (save_cancel.has_value()) return *save_cancel;

        const auto publish_result = write_new_pdf(output_path, input_path, bounded_output.bytes);
        if (const auto* issue = std::get_if<OperationError>(&publish_result)) return *issue;

        std::size_t block_count = 0U;
        std::size_t no_text_pages = 0U;
        for (const auto& page : request.pages) {
            block_count += page.blocks.size();
            if (page.state == PodofoSearchablePdfPageState::no_text) ++no_text_pages;
        }
        Json limitations = Json::array({
            "Only unencrypted, unsigned PDFs with zero page rotation, zero-origin media boxes, and no distinct crop box are accepted.",
            "PDF /UserUnit scaling, malformed or unsupported page geometry, and OCR boxes outside page bounds are rejected.",
            "Only explicit local TrueType/OpenType SFNT font files are accepted; missing glyphs or boxes requiring more than 65 percent horizontal compression are rejected.",
            "OCR text blocks must be single-line and cannot contain control characters; language tags and confidence values are accepted as input metadata but are not written into the output PDF.",
            "The worker appends invisible text to the existing page content and does not rasterize or independently compare rendered pages.",
            "The worker does not certify PDF/A, PDF/UA, tagged-PDF structure, OCR correctness, or signature preservation.",
            "The caller must run independent PDF structure, searchable-text, page-geometry, and visual-render verification before presenting the artifact as verified."
        });
        return Json{{"operation", "add_searchable_text"},
                    {"protocol_version", nudglet::workers::kPodofoSearchablePdfWorkerProtocolVersion},
                    {"podofo_api_release", kRequiredPodofoVersion},
                    {"source_bytes", source_bytes.size()},
                    {"output_bytes", bounded_output.bytes.size()},
                    {"page_count", request.pages.size()},
                    {"text_block_count", block_count},
                    {"no_text_page_count", no_text_pages},
                    {"output_path", path_to_utf8(output_path)},
                    {"original_page_content_retained", true},
                    {"text_rendering_mode", "invisible"},
                    {"visual_preservation_independently_verified", false},
                    {"limitations", std::move(limitations)}};
    } catch (const PoDoFo::PdfError&) {
        return invalid("PoDoFo could not parse the source PDF or its page tree.");
    } catch (const std::bad_alloc&) {
        return failure(OperationErrorCode::internal_error, "The bounded PDF worker exhausted its memory budget.");
    } catch (const fs::filesystem_error&) {
        return io_error("A bounded local PDF filesystem operation failed.");
    } catch (const std::exception&) {
        return failure(OperationErrorCode::internal_error, "The isolated PoDoFo worker could not complete the operation.");
    } catch (...) {
        return failure(OperationErrorCode::internal_error, "The isolated PoDoFo worker could not complete the operation.");
    }
}

int worker_main() {
    const auto request_message_result = read_initial_request();
    if (const auto* issue = std::get_if<OperationError>(&request_message_result)) return 2;
    const auto& request_message = std::get<WorkerMessage>(request_message_result);
    if (!write_frame(WorkerMessageType::hello, request_message.request_id, Json::object())) return 3;

    const auto parsed = nudglet::workers::decode_podofo_searchable_pdf_worker_request(request_message.payload_json);
    if (const auto* issue = std::get_if<OperationError>(&parsed)) {
        return send_error(request_message.request_id, *issue) ? 0 : 3;
    }
    CancellationMonitor cancellation(request_message.request_id);
    const auto result = process_request(std::get<PodofoSearchablePdfWorkerRequest>(parsed),
                                        request_message.request_id, cancellation);
    if (const auto* issue = std::get_if<OperationError>(&result)) {
        return send_error(request_message.request_id, *issue) ? 0 : 3;
    }
    return write_frame(WorkerMessageType::result, request_message.request_id, std::get<Json>(result)) ? 0 : 3;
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

