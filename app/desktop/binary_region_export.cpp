// SPDX-License-Identifier: GPL-3.0-only
#include "binary_region_export.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <limits>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

constexpr std::size_t kIoChunkBytes = 64U << 10U;

[[nodiscard]] OperationError io_error(std::string message) {
    return OperationError{OperationErrorCode::io_error, std::move(message)};
}

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled_error() {
    return OperationError{OperationErrorCode::cancelled, "Binary region saving was cancelled."};
}

[[nodiscard]] OperationError output_open_error(
#if defined(_WIN32)
    DWORD error
#else
    int error
#endif
) {
#if defined(_WIN32)
    if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS) {
        return invalid_input("The destination already exists; choose a new filename.");
    }
    if (error == ERROR_ACCESS_DENIED) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The destination could not be created with exclusive access."};
    }
#else
    if (error == EEXIST) {
        return invalid_input("The destination already exists; choose a new filename.");
    }
    if (error == EACCES || error == EPERM) {
        return OperationError{OperationErrorCode::permission_denied,
                              "The destination could not be created with exclusive access."};
    }
#endif
    return io_error("The destination could not be created with exclusive access.");
}

#if defined(_WIN32)
[[nodiscard]] OperationResult<BinaryRegionSaveReport>
save_region_windows(const std::filesystem::path& destination_path, std::string_view bytes,
                    std::stop_token cancellation) {
    HANDLE file = CreateFileW(destination_path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0U,
                              nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) return output_open_error(GetLastError());

    bool success = true;
    bool cancelled = false;
    std::size_t written = 0U;
    while (written < bytes.size()) {
        if (cancellation.stop_requested()) {
            cancelled = true;
            success = false;
            break;
        }
        const auto request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - written, kIoChunkBytes));
        DWORD actual = 0U;
        if (!WriteFile(file, bytes.data() + written, request, &actual, nullptr) || actual == 0U) {
            success = false;
            break;
        }
        written += static_cast<std::size_t>(actual);
    }
    if (success && cancellation.stop_requested()) {
        cancelled = true;
        success = false;
    }
    if (success && !FlushFileBuffers(file)) success = false;

    LARGE_INTEGER file_size{};
    if (success && (!GetFileSizeEx(file, &file_size) || file_size.QuadPart < 0 ||
                    static_cast<unsigned long long>(file_size.QuadPart) != bytes.size())) {
        success = false;
    }
    LARGE_INTEGER start{};
    if (success && !SetFilePointerEx(file, start, nullptr, FILE_BEGIN)) success = false;

    std::array<char, kIoChunkBytes> buffer{};
    std::size_t verified = 0U;
    while (success && verified < bytes.size()) {
        if (cancellation.stop_requested()) {
            cancelled = true;
            success = false;
            break;
        }
        const auto request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - verified, buffer.size()));
        DWORD actual = 0U;
        if (!ReadFile(file, buffer.data(), request, &actual, nullptr) || actual == 0U ||
            !std::equal(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(actual),
                        bytes.begin() + static_cast<std::ptrdiff_t>(verified))) {
            success = false;
            break;
        }
        verified += static_cast<std::size_t>(actual);
    }
    if (success) {
        char extra{};
        DWORD actual = 0U;
        if (!ReadFile(file, &extra, 1U, &actual, nullptr) || actual != 0U) success = false;
    }
    if (success && cancellation.stop_requested()) {
        cancelled = true;
        success = false;
    }

    if (!success) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        (void)SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    }
    const bool closed = CloseHandle(file) != 0;
    if (success && !closed) success = false;
    if (!success) {
        if (cancelled) return cancelled_error();
        return io_error("The new binary region could not be completely written and verified; any partial file was removed when possible.");
    }
    return BinaryRegionSaveReport{written, true};
}

#else
[[nodiscard]] OperationResult<BinaryRegionSaveReport>
save_region_posix(const std::filesystem::path& destination_path, std::string_view bytes,
                  std::stop_token cancellation) {
    const int file = ::open(destination_path.c_str(), O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW | O_RDWR,
                            S_IRUSR | S_IWUSR);
    if (file < 0) return output_open_error(errno);

    bool success = true;
    bool cancelled = false;
    std::size_t written = 0U;
    while (written < bytes.size()) {
        if (cancellation.stop_requested()) {
            cancelled = true;
            success = false;
            break;
        }
        const auto request = std::min<std::size_t>(bytes.size() - written, kIoChunkBytes);
        const auto actual = ::write(file, bytes.data() + written, request);
        if (actual < 0 && errno == EINTR) continue;
        if (actual <= 0) {
            success = false;
            break;
        }
        written += static_cast<std::size_t>(actual);
    }
    if (success && cancellation.stop_requested()) {
        cancelled = true;
        success = false;
    }
    if (success && ::fsync(file) != 0) success = false;

    struct stat status {};
    if (success && (::fstat(file, &status) != 0 || status.st_size < 0 ||
                    static_cast<std::uintmax_t>(status.st_size) != bytes.size())) {
        success = false;
    }

    std::array<char, kIoChunkBytes> buffer{};
    std::size_t verified = 0U;
    while (success && verified < bytes.size()) {
        if (cancellation.stop_requested()) {
            cancelled = true;
            success = false;
            break;
        }
        const auto request = std::min<std::size_t>(bytes.size() - verified, buffer.size());
        const auto actual = ::pread(file, buffer.data(), request, static_cast<off_t>(verified));
        if (actual < 0 && errno == EINTR) continue;
        if (actual <= 0 ||
            !std::equal(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(actual),
                        bytes.begin() + static_cast<std::ptrdiff_t>(verified))) {
            success = false;
            break;
        }
        verified += static_cast<std::size_t>(actual);
    }
    if (success) {
        char extra{};
        ssize_t actual{};
        do {
            actual = ::pread(file, &extra, 1U, static_cast<off_t>(bytes.size()));
        } while (actual < 0 && errno == EINTR);
        if (actual != 0) success = false;
    }
    if (success && cancellation.stop_requested()) {
        cancelled = true;
        success = false;
    }

    const bool closed = ::close(file) == 0;
    if (success && !closed) success = false;
    if (!success) {
        std::error_code remove_error;
        std::filesystem::remove(destination_path, remove_error);
        if (cancelled) return cancelled_error();
        return io_error("The new binary region could not be completely written and verified; any partial file was removed when possible.");
    }
    return BinaryRegionSaveReport{written, true};
}
#endif

} // namespace

OperationResult<BinaryRegionSaveReport>
save_binary_region_new_file(const std::filesystem::path& source_path,
                            const std::filesystem::path& destination_path,
                            std::string_view region_bytes,
                            std::stop_token cancellation) {
    if (region_bytes.size() > diagnostics::kBinaryHexInspectorMaximumRegionBytes) {
        return invalid_input("The selected binary region exceeds the 16 MiB save limit.");
    }
    if (cancellation.stop_requested()) return cancelled_error();
    if (source_path.empty() || destination_path.empty() || destination_path.filename().empty()) {
        return invalid_input("Choose an existing source and a destination filename.");
    }

    std::error_code filesystem_error;
    const auto source_status = std::filesystem::symlink_status(source_path, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(source_status) ||
        !std::filesystem::is_regular_file(source_status)) {
        return invalid_input("The source must be an existing ordinary file.");
    }

    const bool same_file = std::filesystem::equivalent(source_path, destination_path, filesystem_error);
    if (same_file) {
        return invalid_input("The destination must not replace the selected source file.");
    }
    if (filesystem_error && filesystem_error != std::errc::no_such_file_or_directory) {
        return io_error("The selected source and destination paths could not be compared safely.");
    }

    filesystem_error.clear();
    const auto destination_status = std::filesystem::symlink_status(destination_path, filesystem_error);
    if (filesystem_error && filesystem_error != std::errc::no_such_file_or_directory) {
        return io_error("The destination path could not be inspected.");
    }
    if (!filesystem_error && destination_status.type() != std::filesystem::file_type::not_found) {
        return invalid_input("The destination already exists; choose a new filename.");
    }

    auto parent = destination_path.parent_path();
    if (parent.empty()) parent = ".";
    filesystem_error.clear();
    const auto parent_status = std::filesystem::status(parent, filesystem_error);
    if (filesystem_error || !std::filesystem::is_directory(parent_status)) {
        return OperationError{filesystem_error == std::errc::permission_denied
                                  ? OperationErrorCode::permission_denied
                                  : OperationErrorCode::invalid_input,
                              "The destination directory must already exist."};
    }

#if defined(_WIN32)
    const auto& native_path = destination_path.native();
    if (native_path.rfind(L"\\\\", 0U) == 0U ||
        (!destination_path.root_path().empty() &&
         GetDriveTypeW(destination_path.root_path().c_str()) == DRIVE_REMOTE)) {
        return invalid_input("Choose a local destination; network paths are not accepted.");
    }
    return save_region_windows(destination_path, region_bytes, cancellation);
#else
    return save_region_posix(destination_path, region_bytes, cancellation);
#endif
}

} // namespace nudglet::desktop
