// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "nudglet/diagnostics/watermark_studio.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace nudglet::watermark_studio_app {

struct BatchExportFile {
    std::filesystem::path destination;
    std::span<const std::uint8_t> bytes;
};

struct BatchExportReport {
    bool committed{};
    bool cancelled{};
    std::size_t bytes_written{};
    OperationErrorCode error_code{OperationErrorCode::io_error};
    std::string message;
    // Indices identify file destinations or their staging files that could not be removed.
    std::vector<std::size_t> residual_file_indices;
    // Actual paths that may remain after a failed transaction, including hidden staging files.
    std::vector<std::filesystem::path> residual_paths;
};

namespace detail {

inline constexpr std::size_t kMaximumBatchFileCount =
    diagnostics::kWatermarkStudioMaximumBatchItems * 2U;
inline constexpr std::size_t kMaximumReadChunk = 64U << 10U;

struct FileIdentity {
#if defined(_WIN32)
    DWORD volume_serial{};
    DWORD index_high{};
    DWORD index_low{};
#else
    dev_t device{};
    ino_t inode{};
#endif
    bool valid{};
};

struct FileWriteOutcome {
    bool success{};
    bool residual{};
    bool cancelled{};
    OperationErrorCode error_code{OperationErrorCode::io_error};
    std::string message;
    FileIdentity identity;
};

[[nodiscard]] inline bool remove_if_identity(const std::filesystem::path& path,
                                             const FileIdentity& identity) noexcept;

[[nodiscard]] inline OperationErrorCode filesystem_error_code(const std::error_code& error) noexcept {
    if (error == std::errc::permission_denied) return OperationErrorCode::permission_denied;
    if (error == std::errc::file_exists) return OperationErrorCode::invalid_input;
    return OperationErrorCode::io_error;
}

[[nodiscard]] inline std::optional<std::filesystem::path> normalized_path(
    const std::filesystem::path& path) {
    std::error_code error;
    auto absolute = std::filesystem::absolute(path, error);
    if (error) return std::nullopt;
    return absolute.lexically_normal();
}

[[nodiscard]] inline bool same_path(const std::filesystem::path& first,
                                    const std::filesystem::path& second) {
    const auto left = normalized_path(first);
    const auto right = normalized_path(second);
    if (!left || !right) return true;
#if defined(_WIN32)
    const auto& a = left->native();
    const auto& b = right->native();
    if (a.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        b.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) return false;
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b.c_str(),
                                static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
#else
    return *left == *right;
#endif
}

[[nodiscard]] inline bool remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    std::error_code error;
    const auto absolute = path.is_absolute() ? path : std::filesystem::absolute(path, error);
    if (error) return true;
    const auto native = absolute.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = absolute.root_path().native();
    return root.empty() || GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] inline bool same_identity(const FileIdentity& expected,
#if defined(_WIN32)
                                        const BY_HANDLE_FILE_INFORMATION& actual) noexcept {
    return expected.valid && expected.volume_serial == actual.dwVolumeSerialNumber &&
        expected.index_high == actual.nFileIndexHigh && expected.index_low == actual.nFileIndexLow;
}
#else
                                        const struct stat& actual) noexcept {
    return expected.valid && expected.device == actual.st_dev && expected.inode == actual.st_ino;
}
#endif

inline void capture_identity(FileIdentity& identity,
#if defined(_WIN32)
                             const BY_HANDLE_FILE_INFORMATION& info) noexcept {
    identity.volume_serial = info.dwVolumeSerialNumber;
    identity.index_high = info.nFileIndexHigh;
    identity.index_low = info.nFileIndexLow;
#else
                             const struct stat& info) noexcept {
    identity.device = info.st_dev;
    identity.inode = info.st_ino;
#endif
    identity.valid = true;
}

[[nodiscard]] inline FileWriteOutcome write_one(const std::filesystem::path& path,
                                                 std::span<const std::uint8_t> bytes,
                                                 std::stop_token cancellation) {
    FileWriteOutcome outcome;
    const auto fail = [&](OperationErrorCode code, std::string message, bool cancelled = false) {
        outcome.error_code = code;
        outcome.message = std::move(message);
        outcome.cancelled = cancelled;
        return outcome;
    };
    if (cancellation.stop_requested())
        return fail(OperationErrorCode::cancelled, "Batch export was cancelled before file creation.", true);
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES,
        0U, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_WRITE_THROUGH |
            FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        return fail(code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
            ? OperationErrorCode::invalid_input : OperationErrorCode::io_error,
            code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
                ? "An output appeared during export; existing files were not overwritten."
                : "A new batch output could not be created.");
    }
    bool success = GetFileType(file) == FILE_TYPE_DISK;
    BY_HANDLE_FILE_INFORMATION info{};
    success = success && GetFileInformationByHandle(file, &info) != 0 &&
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U;
    if (success) capture_identity(outcome.identity, info);
    std::string failure = success ? std::string{} : "The output handle is not an ordinary file.";
    std::size_t offset{};
    while (success && offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            failure = "Batch export was cancelled while writing; the batch will be rolled back.";
            success = false;
            outcome.cancelled = true;
            break;
        }
        const DWORD request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD written{};
        if (WriteFile(file, bytes.data() + offset, request, &written, nullptr) == 0 || written == 0U) {
            failure = "A complete batch output could not be written.";
            success = false;
        } else offset += static_cast<std::size_t>(written);
    }
    if (success && (cancellation.stop_requested() || FlushFileBuffers(file) == 0)) {
        failure = cancellation.stop_requested()
            ? "Batch export was cancelled while flushing; the batch will be rolled back."
            : "A batch output could not be flushed to disk.";
        success = false;
        outcome.cancelled = cancellation.stop_requested();
    }
    LARGE_INTEGER zero{};
    if (success && SetFilePointerEx(file, zero, nullptr, FILE_BEGIN) == 0) {
        failure = "A batch output could not be rewound for read-back verification.";
        success = false;
    }
    std::array<std::uint8_t, kMaximumReadChunk> readback{};
    offset = 0U;
    while (success && offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            failure = "Batch export was cancelled during read-back; the batch will be rolled back.";
            success = false;
            outcome.cancelled = true;
            break;
        }
        const DWORD request = static_cast<DWORD>(std::min<std::size_t>(readback.size(), bytes.size() - offset));
        DWORD received{};
        if (ReadFile(file, readback.data(), request, &received, nullptr) == 0 || received == 0U ||
            !std::equal(readback.begin(), readback.begin() + received,
                        bytes.begin() + static_cast<std::ptrdiff_t>(offset))) {
            failure = "Persisted batch output bytes did not match the rendered artifact.";
            success = false;
        } else offset += static_cast<std::size_t>(received);
    }
    std::uint8_t trailing{};
    DWORD trailing_count{};
    LARGE_INTEGER final_size{};
    if (success && (ReadFile(file, &trailing, 1U, &trailing_count, nullptr) == 0 || trailing_count != 0U ||
        GetFileSizeEx(file, &final_size) == 0 || final_size.QuadPart < 0 ||
        static_cast<std::uint64_t>(final_size.QuadPart) != bytes.size() || cancellation.stop_requested())) {
        failure = cancellation.stop_requested()
            ? "Batch export was cancelled after read-back; the batch will be rolled back."
            : "Persisted batch output size verification failed.";
        success = false;
        outcome.cancelled = cancellation.stop_requested();
    }
    if (!success) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        if (SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition)) == 0)
            outcome.residual = true;
    }
    const bool closed = CloseHandle(file) != 0;
    if (!closed) {
        if (success) failure = "A verified batch output could not be closed cleanly.";
        success = false;
        outcome.residual = true;
    }
    if (!success) {
        if (outcome.identity.valid && outcome.residual) {
            const auto cleanup = remove_if_identity(path, outcome.identity);
            outcome.residual = !cleanup;
        }
        return fail(outcome.cancelled ? OperationErrorCode::cancelled : OperationErrorCode::io_error,
                    std::move(failure), outcome.cancelled);
    }
    outcome.success = true;
    return outcome;
#else
    int flags = O_RDWR | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int file = ::open(path.c_str(), flags, S_IRUSR | S_IWUSR);
    if (file < 0) {
        const int code = errno;
        return fail(code == EEXIST ? OperationErrorCode::invalid_input
                    : code == EACCES ? OperationErrorCode::permission_denied : OperationErrorCode::io_error,
            code == EEXIST ? "An output appeared during export; existing files were not overwritten."
                           : "A new batch output could not be created.");
    }
    struct stat info{};
    bool success = ::fstat(file, &info) == 0 && S_ISREG(info.st_mode);
    if (success) capture_identity(outcome.identity, info);
    std::string failure = success ? std::string{} : "The output handle is not an ordinary file.";
    std::size_t offset{};
    while (success && offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            failure = "Batch export was cancelled while writing; the batch will be rolled back.";
            success = false;
            outcome.cancelled = true;
            break;
        }
        const auto amount = std::min<std::size_t>(bytes.size() - offset, 1U << 20U);
        const auto written = ::write(file, bytes.data() + offset, amount);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            failure = "A complete batch output could not be written.";
            success = false;
        } else offset += static_cast<std::size_t>(written);
    }
    if (success && (cancellation.stop_requested() || ::fsync(file) != 0)) {
        failure = cancellation.stop_requested()
            ? "Batch export was cancelled while flushing; the batch will be rolled back."
            : "A batch output could not be flushed to disk.";
        success = false;
        outcome.cancelled = cancellation.stop_requested();
    }
    if (success && ::lseek(file, 0, SEEK_SET) < 0) {
        failure = "A batch output could not be rewound for read-back verification.";
        success = false;
    }
    std::array<std::uint8_t, kMaximumReadChunk> readback{};
    offset = 0U;
    while (success && offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            failure = "Batch export was cancelled during read-back; the batch will be rolled back.";
            success = false;
            outcome.cancelled = true;
            break;
        }
        const auto request = std::min<std::size_t>(readback.size(), bytes.size() - offset);
        const auto received = ::read(file, readback.data(), request);
        if (received < 0 && errno == EINTR) continue;
        if (received <= 0 || !std::equal(readback.begin(),
                readback.begin() + static_cast<std::ptrdiff_t>(received),
                bytes.begin() + static_cast<std::ptrdiff_t>(offset))) {
            failure = "Persisted batch output bytes did not match the rendered artifact.";
            success = false;
        } else offset += static_cast<std::size_t>(received);
    }
    std::uint8_t trailing{};
    ssize_t trailing_count{};
    do { trailing_count = ::read(file, &trailing, 1U); } while (trailing_count < 0 && errno == EINTR);
    struct stat final_info{};
    if (success && (trailing_count != 0 || ::fstat(file, &final_info) != 0 || !S_ISREG(final_info.st_mode) ||
        !same_identity(outcome.identity, final_info) || final_info.st_size < 0 ||
        static_cast<std::uint64_t>(final_info.st_size) != bytes.size() || cancellation.stop_requested())) {
        failure = cancellation.stop_requested()
            ? "Batch export was cancelled after read-back; the batch will be rolled back."
            : "Persisted batch output identity or size verification failed.";
        success = false;
        outcome.cancelled = cancellation.stop_requested();
    }
    const bool closed = ::close(file) == 0;
    if (success && !closed) {
        failure = "A verified batch output could not be closed cleanly.";
        success = false;
    }
    if (!success) {
        if (outcome.identity.valid) outcome.residual = !remove_if_identity(path, outcome.identity);
        else outcome.residual = true;
        return fail(outcome.cancelled ? OperationErrorCode::cancelled : OperationErrorCode::io_error,
                    std::move(failure), outcome.cancelled);
    }
    outcome.success = true;
    return outcome;
#endif
}

[[nodiscard]] inline bool remove_if_identity(const std::filesystem::path& path,
                                             const FileIdentity& identity) noexcept {
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE |
        FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const bool matches = GetFileInformationByHandle(file, &info) != 0 &&
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
        same_identity(identity, info);
    bool removed = false;
    if (matches) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        removed = SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition)) != 0;
    }
    (void)CloseHandle(file);
    return removed;
#else
    struct stat info{};
    if (::lstat(path.c_str(), &info) != 0) return errno == ENOENT;
    if (!S_ISREG(info.st_mode) || !same_identity(identity, info)) return false;
    return ::unlink(path.c_str()) == 0;
#endif
}

[[nodiscard]] inline bool has_identity(const std::filesystem::path& path,
                                        const FileIdentity& identity) noexcept {
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE |
        FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool matches = GetFileInformationByHandle(file, &info) != 0 &&
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
        same_identity(identity, info);
    (void)CloseHandle(file);
    return matches;
#else
    struct stat info{};
    return ::lstat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode) && same_identity(identity, info);
#endif
}

[[nodiscard]] inline std::filesystem::path staging_path_for(
    const std::filesystem::path& destination, std::size_t file_index, std::uint64_t nonce,
    std::size_t attempt) {
    const auto parent = destination.parent_path().empty()
        ? std::filesystem::path(".") : destination.parent_path();
    return parent / (".nudglet-watermark-" + std::to_string(nonce) + "-" +
        std::to_string(file_index) + "-" + std::to_string(attempt) + ".tmp");
}

[[nodiscard]] inline bool publish_staged_file(const std::filesystem::path& staging,
                                               const std::filesystem::path& destination) noexcept {
#if defined(_WIN32)
    // MoveFileW fails when the final name already exists; staging is in the same directory.
    return MoveFileW(staging.c_str(), destination.c_str()) != 0;
#else
    // link() publishes an already-verified inode without replacing an existing destination.
    return ::link(staging.c_str(), destination.c_str()) == 0;
#endif
}

[[nodiscard]] inline bool finalize_published_file(const std::filesystem::path& destination) noexcept {
#if defined(_WIN32)
    // Staging files are hidden; clear that attribute only after a complete verified file is published.
    return SetFileAttributesW(destination.c_str(), FILE_ATTRIBUTE_NORMAL) != 0;
#else
    (void)destination;
    return true;
#endif
}

[[nodiscard]] inline bool remove_staging_link(const std::filesystem::path& staging) noexcept {
#if defined(_WIN32)
    return DeleteFileW(staging.c_str()) != 0;
#else
    return ::unlink(staging.c_str()) == 0;
#endif
}

} // namespace detail

// Stages and byte-verifies every file before exclusive publication. Multi-file publication is not
// a single operating-system primitive, so any failed publication or cancellation rolls back files
// already published and reports every path that could not be removed.
[[nodiscard]] inline BatchExportReport write_batch_atomically(
    std::span<const std::filesystem::path> protected_inputs,
    std::span<const BatchExportFile> files,
    std::stop_token cancellation = {}) {
    BatchExportReport report;
    const auto fail = [&](OperationErrorCode code, std::string message, bool cancelled = false) {
        report.error_code = code;
        report.cancelled = cancelled;
        report.message = std::move(message);
        return report;
    };
    if (files.empty() || files.size() > detail::kMaximumBatchFileCount) {
        return fail(OperationErrorCode::invalid_input,
                    "The output batch must contain between one and 200 files.");
    }
    const auto parent = files.front().destination.parent_path().empty()
        ? std::filesystem::path(".") : files.front().destination.parent_path();
    if (detail::remote_path(parent))
        return fail(OperationErrorCode::unsupported, "Watermark batches can only be written to local folders.");
    std::error_code error;
    const auto parent_status = std::filesystem::symlink_status(parent, error);
    if (error || std::filesystem::is_symlink(parent_status) || !std::filesystem::is_directory(parent_status))
        return fail(OperationErrorCode::invalid_input,
                    "The batch output folder must be an existing non-symlink directory.");
    const auto normalized_parent = detail::normalized_path(parent);
    if (!normalized_parent)
        return fail(OperationErrorCode::io_error, "The batch output folder could not be resolved safely.");

    std::size_t aggregate_bytes{};
    for (std::size_t index = 0U; index < files.size(); ++index) {
        const auto& file = files[index];
        if (file.destination.empty() || file.destination.filename().empty() || file.bytes.empty() ||
            file.bytes.size() > diagnostics::kWatermarkStudioMaximumOutputBytes ||
            file.bytes.size() > diagnostics::kWatermarkStudioMaximumBatchOutputBytes - aggregate_bytes) {
            return fail(OperationErrorCode::invalid_input,
                        "A batch output path or artifact exceeds its supported limit.");
        }
        aggregate_bytes += file.bytes.size();
        const auto file_parent = file.destination.parent_path().empty()
            ? std::filesystem::path(".") : file.destination.parent_path();
        if (!detail::same_path(file_parent, *normalized_parent))
            return fail(OperationErrorCode::invalid_input,
                        "All batch outputs must be in the same selected folder.");
        if (detail::remote_path(file.destination))
            return fail(OperationErrorCode::unsupported, "Watermark batches can only be written to local folders.");
        const auto normalized_destination = detail::normalized_path(file.destination);
        if (!normalized_destination)
            return fail(OperationErrorCode::io_error, "A batch output path could not be resolved safely.");
        for (std::size_t previous = 0U; previous < index; ++previous) {
            if (detail::same_path(*normalized_destination, files[previous].destination))
                return fail(OperationErrorCode::invalid_input,
                            "Each batch output must use a distinct new filename.");
        }
        for (const auto& input : protected_inputs) {
            error.clear();
            if (std::filesystem::equivalent(input, file.destination, error))
                return fail(OperationErrorCode::invalid_input,
                            "A batch output must not replace a selected source or watermark image.");
            if (error && error != std::errc::no_such_file_or_directory)
                return fail(OperationErrorCode::io_error,
                            "A selected input and batch output could not be compared safely.");
        }
        error.clear();
        const auto status = std::filesystem::symlink_status(file.destination, error);
        if (error && error != std::errc::no_such_file_or_directory)
            return fail(detail::filesystem_error_code(error), "A batch output path could not be inspected.");
        if (!error && status.type() != std::filesystem::file_type::not_found)
            return fail(OperationErrorCode::invalid_input,
                        "A batch output already exists; no files were written.");
    }
    if (aggregate_bytes > diagnostics::kWatermarkStudioMaximumBatchOutputBytes)
        return fail(OperationErrorCode::invalid_input, "The batch exceeds its 256 MiB output limit.");
    if (cancellation.stop_requested())
        return fail(OperationErrorCode::cancelled, "Batch export was cancelled before output creation.", true);

    std::vector<detail::FileIdentity> identities(files.size());
    std::vector<std::filesystem::path> staging_paths(files.size());
    std::vector<bool> staging_exists(files.size(), false);
    std::vector<bool> published(files.size(), false);
    std::vector<bool> residual_by_file(files.size(), false);
    report.residual_paths.reserve(files.size() * 2U);
    report.residual_file_indices.reserve(files.size());
    const auto cleanup = [&]() {
        for (std::size_t reverse = files.size(); reverse != 0U; --reverse) {
            const auto index = reverse - 1U;
            if (published[index] &&
                !detail::remove_if_identity(files[index].destination, identities[index])) {
                report.residual_paths.push_back(files[index].destination);
                residual_by_file[index] = true;
            }
            if (staging_exists[index] &&
                !detail::remove_if_identity(staging_paths[index], identities[index])) {
                report.residual_paths.push_back(staging_paths[index]);
                residual_by_file[index] = true;
            }
        }
        for (std::size_t index = 0U; index < residual_by_file.size(); ++index) {
            if (residual_by_file[index]) {
                report.residual_file_indices.push_back(index);
                report.bytes_written += files[index].bytes.size();
            }
        }
    };
    const auto fail_and_cleanup = [&](OperationErrorCode code, std::string message,
                                      bool cancelled = false) {
        report.error_code = code;
        report.cancelled = cancelled;
        report.message = std::move(message);
        cleanup();
        if (!report.residual_paths.empty())
            report.message += " Some staged or final outputs could not be removed and need review.";
        else if (!cancelled)
            report.message += " No new output files remain.";
        return report;
    };

    static std::atomic<std::uint64_t> next_nonce{};
    const auto clock_nonce = static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    const auto nonce = clock_nonce ^ next_nonce.fetch_add(1U, std::memory_order_relaxed);
    for (std::size_t index = 0U; index < files.size(); ++index) {
        if (cancellation.stop_requested()) {
            return fail_and_cleanup(OperationErrorCode::cancelled,
                "Batch export was cancelled while staging; all staged files are being removed.", true);
        }
        bool staged = false;
        detail::FileWriteOutcome last_outcome;
        for (std::size_t attempt = 0U; attempt < 8U; ++attempt) {
            staging_paths[index] = detail::staging_path_for(files[index].destination,
                index, nonce, attempt);
            last_outcome = detail::write_one(staging_paths[index], files[index].bytes, cancellation);
            if (last_outcome.success) {
                staged = true;
                staging_exists[index] = true;
                identities[index] = last_outcome.identity;
                break;
            }
            if (last_outcome.residual) {
                staging_exists[index] = true;
                identities[index] = last_outcome.identity;
            }
            if (last_outcome.error_code != OperationErrorCode::invalid_input ||
                last_outcome.cancelled) break;
            error.clear();
            const auto collision_status = std::filesystem::symlink_status(staging_paths[index], error);
            if (error || collision_status.type() == std::filesystem::file_type::not_found) break;
        }
        if (!staged) {
            return fail_and_cleanup(last_outcome.error_code, last_outcome.message,
                                    last_outcome.cancelled);
        }
    }

    for (std::size_t index = 0U; index < files.size(); ++index) {
        if (cancellation.stop_requested()) {
            return fail_and_cleanup(OperationErrorCode::cancelled,
                "Batch export was cancelled before publication; all staged files are being removed.", true);
        }
        if (!detail::publish_staged_file(staging_paths[index], files[index].destination)) {
#if defined(_WIN32)
            const DWORD code = GetLastError();
            const auto error_code = code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
                ? OperationErrorCode::invalid_input : OperationErrorCode::io_error;
#else
            const int code = errno;
            const auto error_code = code == EEXIST ? OperationErrorCode::invalid_input
                : code == EACCES ? OperationErrorCode::permission_denied : OperationErrorCode::io_error;
#endif
            return fail_and_cleanup(error_code,
                error_code == OperationErrorCode::invalid_input
                    ? "A final output appeared during batch publication; existing files were not overwritten."
                    : "A verified staged output could not be published without replacing an existing file.");
        }
        published[index] = true;
        if (!detail::has_identity(files[index].destination, identities[index])) {
            return fail_and_cleanup(OperationErrorCode::io_error,
                "A published output no longer matches its verified staged file.");
        }
#if defined(_WIN32)
        staging_exists[index] = false;
        if (!detail::finalize_published_file(files[index].destination)) {
            return fail_and_cleanup(OperationErrorCode::io_error,
                "A published output could not be made visible as a normal file.");
        }
#else
        // A hard link publishes the inode without replacing a destination; remove the hidden staging name.
        if (!detail::remove_staging_link(staging_paths[index])) {
            return fail_and_cleanup(OperationErrorCode::io_error,
                "A staged output was published but its temporary name could not be removed.");
        }
        staging_exists[index] = false;
#endif
        if (cancellation.stop_requested()) {
            return fail_and_cleanup(OperationErrorCode::cancelled,
                "Batch export was cancelled during publication; published outputs are being rolled back.", true);
        }
    }
    report.committed = true;
    report.bytes_written = aggregate_bytes;
    report.message = "Every staged batch output was verified and published; no existing file was replaced.";
    return report;
}

} // namespace nudglet::watermark_studio_app
