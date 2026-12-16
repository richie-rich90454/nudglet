// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "scan_batch_deskewer_output.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <system_error>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace scan = nudglet::diagnostics;
constexpr std::size_t kWriteChunkBytes = 64U << 10U;

#if defined(_WIN32)
[[nodiscard]] bool windows_remote_or_unclassified(const std::filesystem::path& path) {
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    if (root.empty()) return true;
    const UINT type = GetDriveTypeW(root.c_str());
    return type != DRIVE_FIXED && type != DRIVE_REMOVABLE &&
           type != DRIVE_CDROM && type != DRIVE_RAMDISK;
}
#endif

[[nodiscard]] std::string temporary_name() {
    static std::atomic<std::uint64_t> sequence{};
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    return ".nudglet-scan-page-" + std::to_string(ticks) + "-" +
           std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed)) + ".tmp";
}

class StagedExclusiveFile final {
public:
    StagedExclusiveFile(const std::filesystem::path& destination, std::string& error)
        : destination_(destination) {
        if (destination.filename().empty()) {
            error = "The generated output file name is invalid.";
            return;
        }
#if defined(_WIN32)
        const auto parent = destination.parent_path().empty()
            ? std::filesystem::path(L".") : destination.parent_path();
        if (windows_remote_or_unclassified(parent)) {
            error = "Windows network, unknown, and non-local output locations are not accepted.";
            return;
        }
        temporary_ = parent / std::filesystem::path(temporary_name());
        handle_ = CreateFileW(temporary_.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OPEN_REPARSE_POINT,
                              nullptr);
        if (handle_ == INVALID_HANDLE_VALUE)
            error = "A private temporary page file could not be created.";
#else
        std::error_code filesystem_error;
        const auto parent = std::filesystem::canonical(
            destination.parent_path().empty() ? std::filesystem::path(".") : destination.parent_path(),
            filesystem_error);
        if (filesystem_error || parent.empty()) {
            error = "The output folder could not be resolved.";
            return;
        }
        directory_ = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (directory_ < 0) {
            error = "The output folder could not be opened as an ordinary directory.";
            return;
        }
        target_name_ = destination.filename().string();
        for (std::size_t attempt = 0U; attempt < 16U; ++attempt) {
            temporary_name_ = temporary_name();
            file_ = ::openat(directory_, temporary_name_.c_str(),
                             O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (file_ >= 0) break;
            if (errno != EEXIST) break;
        }
        if (file_ < 0) {
            error = "A private temporary page file could not be created.";
            return;
        }
        if (::fstat(file_, &created_stat_) != 0) {
            error = "The private temporary page file could not be identified.";
            (void)::unlinkat(directory_, temporary_name_.c_str(), 0);
            ::close(file_);
            file_ = -1;
        }
#endif
    }

    ~StagedExclusiveFile() {
#if defined(_WIN32)
        if (handle_ != INVALID_HANDLE_VALUE) {
            if (!published_) {
                FILE_DISPOSITION_INFO disposition{};
                disposition.DeleteFile = TRUE;
                (void)SetFileInformationByHandle(handle_, FileDispositionInfo, &disposition,
                                                 sizeof(disposition));
            }
            CloseHandle(handle_);
        }
#else
        if (file_ >= 0) {
            if (!published_ && directory_ >= 0 && !temporary_name_.empty()) {
                struct stat current {};
                if (::fstatat(directory_, temporary_name_.c_str(), &current, AT_SYMLINK_NOFOLLOW) == 0 &&
                    current.st_dev == created_stat_.st_dev && current.st_ino == created_stat_.st_ino)
                    (void)::unlinkat(directory_, temporary_name_.c_str(), 0);
            }
            ::close(file_);
        }
        if (directory_ >= 0) ::close(directory_);
#endif
    }

    StagedExclusiveFile(const StagedExclusiveFile&) = delete;
    StagedExclusiveFile& operator=(const StagedExclusiveFile&) = delete;

    [[nodiscard]] bool valid() const noexcept {
#if defined(_WIN32)
        return handle_ != INVALID_HANDLE_VALUE;
#else
        return file_ >= 0;
#endif
    }

    [[nodiscard]] bool write(std::span<const std::uint8_t> bytes,
                             std::stop_token cancellation) noexcept {
        std::size_t offset = 0U;
        while (offset < bytes.size()) {
            if (cancellation.stop_requested()) return false;
            const auto count = std::min(kWriteChunkBytes, bytes.size() - offset);
#if defined(_WIN32)
            DWORD written{};
            if (!WriteFile(handle_, bytes.data() + offset, static_cast<DWORD>(count), &written, nullptr) ||
                written == 0U) return false;
            offset += static_cast<std::size_t>(written);
#else
            const auto written = ::write(file_, bytes.data() + offset, count);
            if (written < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (written == 0) return false;
            offset += static_cast<std::size_t>(written);
#endif
        }
        return true;
    }

    [[nodiscard]] bool read(std::span<std::uint8_t> bytes,
                            std::stop_token cancellation) noexcept {
        std::size_t offset = 0U;
        while (offset < bytes.size()) {
            if (cancellation.stop_requested()) return false;
#if defined(_WIN32)
            const auto count = std::min<std::size_t>(kWriteChunkBytes, bytes.size() - offset);
            DWORD received{};
            if (!ReadFile(handle_, bytes.data() + offset, static_cast<DWORD>(count), &received, nullptr) ||
                received == 0U) return false;
            offset += static_cast<std::size_t>(received);
#else
            const auto received = ::read(file_, bytes.data() + offset, bytes.size() - offset);
            if (received < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (received == 0) return false;
            offset += static_cast<std::size_t>(received);
#endif
        }
        return true;
    }

    [[nodiscard]] bool seek_to_start() noexcept {
#if defined(_WIN32)
        LARGE_INTEGER zero{};
        return SetFilePointerEx(handle_, zero, nullptr, FILE_BEGIN) != 0;
#else
        return ::lseek(file_, 0, SEEK_SET) == 0;
#endif
    }

    [[nodiscard]] bool flush() noexcept {
#if defined(_WIN32)
        return FlushFileBuffers(handle_) != 0;
#else
        return ::fsync(file_) == 0;
#endif
    }

    [[nodiscard]] bool publish(std::stop_token cancellation, std::string& error) {
        if (cancellation.stop_requested()) {
            error = "Export was cancelled before the page was published.";
            return false;
        }
#if defined(_WIN32)
        if (!MoveFileW(temporary_.c_str(), destination_.c_str())) {
            error = "The verified page could not be published without replacing an existing path.";
            return false;
        }
        published_ = true;
        return true;
#else
        if (::linkat(directory_, temporary_name_.c_str(), directory_, target_name_.c_str(), 0) != 0) {
            error = errno == EEXIST
                ? "The destination already exists; existing files are never replaced."
                : "The verified page could not be published without replacing an existing path.";
            return false;
        }
        if (::unlinkat(directory_, temporary_name_.c_str(), 0) != 0) {
            error = "The page was published, but its private temporary link could not be removed.";
            return false;
        }
        published_ = true;
        return true;
#endif
    }

private:
    std::filesystem::path destination_;
    std::filesystem::path temporary_;
    bool published_{};
#if defined(_WIN32)
    HANDLE handle_{INVALID_HANDLE_VALUE};
#else
    int directory_{-1};
    int file_{-1};
    std::string target_name_;
    std::string temporary_name_;
    struct stat created_stat_ {};
#endif
};

} // namespace

ScanBatchPagePublishResult write_scan_batch_page_ppm(
    const std::filesystem::path& destination,
    const scan::ScanPageDeskewResult& page,
    std::stop_token cancellation) {
    ScanBatchPagePublishResult result;
    if (cancellation.stop_requested()) {
        result.cancelled = true;
        result.error = "Export was cancelled before the page was prepared.";
        return result;
    }
    const auto width = static_cast<std::size_t>(page.output_width);
    const auto height = static_cast<std::size_t>(page.output_height);
    if (page.output_width == 0U || page.output_height == 0U ||
        page.output_width > scan::kScanBatchDeskewerMaximumDimension ||
        page.output_height > scan::kScanBatchDeskewerMaximumDimension ||
        width > std::numeric_limits<std::size_t>::max() / height) {
        result.error = "A candidate page preview is outside the export bounds.";
        return result;
    }
    const auto pixels = width * height;
    if (pixels > scan::kScanBatchDeskewerMaximumPagePixels ||
        pixels > std::numeric_limits<std::size_t>::max() / 4U ||
        page.preview_rgba.size() != pixels * 4U) {
        result.error = "A candidate page preview is outside the export bounds.";
        return result;
    }
    const auto row_size = static_cast<std::size_t>(page.output_width) * 3U;
    std::vector<std::uint8_t> row(row_size);
    const std::string header = "P6\n" + std::to_string(page.output_width) + " " +
        std::to_string(page.output_height) + "\n255\n";
    StagedExclusiveFile file(destination, result.error);
    if (!file.valid()) return result;
    const auto header_bytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t*>(header.data()), header.size());
    if (!file.write(header_bytes, cancellation)) {
        result.cancelled = cancellation.stop_requested();
        result.error = result.cancelled ? "Export was cancelled; the private page was removed."
                                        : "The new page file could not be written completely.";
        return result;
    }
    const auto fill_row = [&](std::uint32_t y) {
        const auto source_row = static_cast<std::size_t>(y) * page.output_width * 4U;
        for (std::uint32_t x = 0U; x < page.output_width; ++x) {
            if ((x & 0x0fffU) == 0U && cancellation.stop_requested()) return false;
            const auto source = source_row + static_cast<std::size_t>(x) * 4U;
            const auto target = static_cast<std::size_t>(x) * 3U;
            const auto alpha = static_cast<unsigned int>(page.preview_rgba[source + 3U]);
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                const auto color = static_cast<unsigned int>(page.preview_rgba[source + channel]);
                row[target + channel] = static_cast<std::uint8_t>(
                    (color * alpha + 255U * (255U - alpha) + 127U) / 255U);
            }
        }
        return true;
    };
    for (std::uint32_t y = 0U; y < page.output_height; ++y) {
        if (cancellation.stop_requested()) {
            result.cancelled = true;
            result.error = "Export was cancelled; the private page was removed.";
            return result;
        }
        if (!fill_row(y)) {
            result.cancelled = true;
            result.error = "Export was cancelled while converting a page row; the private page was removed.";
            return result;
        }
        if (!file.write(row, cancellation)) {
            result.cancelled = cancellation.stop_requested();
            result.error = result.cancelled ? "Export was cancelled; the private page was removed."
                                            : "The new page file could not be written completely.";
            return result;
        }
    }
    if (!file.flush() || !file.seek_to_start()) {
        result.error = "The private page could not be flushed and read back for verification.";
        return result;
    }
    std::vector<std::uint8_t> header_check(header.size());
    if (!file.read(header_check, cancellation) ||
        !std::equal(header_check.begin(), header_check.end(), header_bytes.begin(), header_bytes.end())) {
        result.cancelled = cancellation.stop_requested();
        result.error = result.cancelled ? "Export was cancelled during read-back; the private page was removed."
                                        : "The page file did not match its generated PPM header during read-back.";
        return result;
    }
    std::vector<std::uint8_t> verification_row(row_size);
    for (std::uint32_t y = 0U; y < page.output_height; ++y) {
        if (cancellation.stop_requested()) {
            result.cancelled = true;
            result.error = "Export was cancelled during read-back; the private page was removed.";
            return result;
        }
        if (!fill_row(y) || !file.read(verification_row, cancellation) || verification_row != row) {
            result.cancelled = cancellation.stop_requested();
            result.error = result.cancelled ? "Export was cancelled during read-back; the private page was removed."
                                            : "The page file failed byte-for-byte read-back verification.";
            return result;
        }
    }
    if (!file.flush()) {
        result.error = "The verified page could not be flushed before publication.";
        return result;
    }
    if (!file.publish(cancellation, result.error)) {
        result.cancelled = cancellation.stop_requested();
        return result;
    }
    result.success = true;
    result.bytes = header.size() + row_size * page.output_height;
    return result;
}

} // namespace nudglet::desktop
