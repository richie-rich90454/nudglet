// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/folder_snapshot.h"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::diagnostics {

struct FolderSnapshotAccess {
    [[nodiscard]] static const std::filesystem::path& source_root(const FolderSnapshot& snapshot) noexcept {
        return snapshot.source_root_;
    }
    static void set_source_root(FolderSnapshot& snapshot, std::filesystem::path root) {
        snapshot.source_root_ = std::move(root);
    }
};

namespace {

using Json = nlohmann::json;
constexpr std::size_t kReadChunkBytes = 256U << 10U;
constexpr std::size_t kMaximumPathBytes = 32U << 10U;
constexpr std::size_t kMaximumTotalPathBytes = 64U << 20U;
constexpr std::size_t kMinimumExportBytes = 512U;
constexpr std::size_t kExportEntryOverhead = 256U;
constexpr std::size_t kExportChangeOverhead = 256U;
constexpr std::string_view kSha256HexDigits = "0123456789abcdef";
constexpr std::string_view kManifestFormat = "nudglet.folder-snapshot";
constexpr std::string_view kIntegrityAlgorithm = "SHA-256";
constexpr std::size_t kMaximumManifestNesting = 16U;
using Digest = std::array<unsigned char, 32U>;

struct SnapshotFailure final {
    OperationErrorCode code;
    const char* message;
};

struct Cancelled final {};

[[noreturn]] void fail(OperationErrorCode code, const char* message) { throw SnapshotFailure{code, message}; }

void check_cancelled(std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        throw Cancelled{};
    }
}

[[nodiscard]] OperationErrorCode filesystem_error_code(const std::error_code& error) {
    if (error == std::errc::permission_denied || error == std::errc::operation_not_permitted) {
        return OperationErrorCode::permission_denied;
    }
    if (error == std::errc::no_such_file_or_directory || error == std::errc::not_a_directory) {
        return OperationErrorCode::not_found;
    }
    return OperationErrorCode::io_error;
}

[[nodiscard]] bool is_reparse_point(const std::filesystem::path& path) noexcept {
#if defined(_WIN32)
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] bool is_symlink_or_reparse(const std::filesystem::path& path,
                                         const std::filesystem::file_status& status) noexcept {
    return std::filesystem::is_symlink(status) || is_reparse_point(path);
}

[[nodiscard]] std::uint32_t decode_utf8(std::string_view bytes, std::size_t offset, std::size_t& width) noexcept {
    const auto first = static_cast<unsigned char>(bytes[offset]);
    width = 0U;
    if (first < 0x80U) {
        width = 1U;
        return first;
    }
    std::uint32_t value = 0U;
    unsigned char minimum_second = 0x80U;
    unsigned char maximum_second = 0xbfU;
    if (first >= 0xc2U && first <= 0xdfU) {
        width = 2U;
        value = first & 0x1fU;
    } else if (first == 0xe0U) {
        width = 3U;
        value = first & 0x0fU;
        minimum_second = 0xa0U;
    } else if ((first >= 0xe1U && first <= 0xecU) || (first >= 0xeeU && first <= 0xefU)) {
        width = 3U;
        value = first & 0x0fU;
    } else if (first == 0xedU) {
        width = 3U;
        value = first & 0x0fU;
        maximum_second = 0x9fU;
    } else if (first == 0xf0U) {
        width = 4U;
        value = first & 0x07U;
        minimum_second = 0x90U;
    } else if (first >= 0xf1U && first <= 0xf3U) {
        width = 4U;
        value = first & 0x07U;
    } else if (first == 0xf4U) {
        width = 4U;
        value = first & 0x07U;
        maximum_second = 0x8fU;
    } else {
        return 0xffffffffU;
    }
    if (width > bytes.size() - offset) {
        width = 0U;
        return 0xffffffffU;
    }
    const auto second = static_cast<unsigned char>(bytes[offset + 1U]);
    if (second < minimum_second || second > maximum_second) {
        width = 0U;
        return 0xffffffffU;
    }
    value = (value << 6U) | (second & 0x3fU);
    for (std::size_t index = 2U; index < width; ++index) {
        const auto continuation = static_cast<unsigned char>(bytes[offset + index]);
        if ((continuation & 0xc0U) != 0x80U) {
            width = 0U;
            return 0xffffffffU;
        }
        value = (value << 6U) | (continuation & 0x3fU);
    }
    return value;
}

[[nodiscard]] bool unsafe_path_codepoint(std::uint32_t codepoint) noexcept {
    return codepoint < 0x20U || (codepoint >= 0x7fU && codepoint <= 0x9fU) ||
           (codepoint >= 0x202aU && codepoint <= 0x202eU) ||
           (codepoint >= 0x2066U && codepoint <= 0x2069U) || codepoint == 0x061cU || codepoint == 0x200eU ||
           codepoint == 0x200fU || codepoint == 0x2028U || codepoint == 0x2029U;
}

[[nodiscard]] std::string percent_escape_path(std::string_view bytes) {
    std::string result;
    result.reserve(bytes.size());
    const auto escape = [&result](unsigned char value) {
        constexpr char digits[] = "0123456789ABCDEF";
        result.push_back('%');
        result.push_back(digits[value >> 4U]);
        result.push_back(digits[value & 0x0fU]);
    };
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto first = static_cast<unsigned char>(bytes[offset]);
        std::size_t width = 0U;
        const auto codepoint = decode_utf8(bytes, offset, width);
        if (codepoint == 0xffffffffU || width == 0U) {
            escape(first);
            ++offset;
        } else if (unsafe_path_codepoint(codepoint) || codepoint == static_cast<std::uint32_t>('%') ||
                   codepoint == static_cast<std::uint32_t>('\\')) {
            for (std::size_t index = 0U; index < width; ++index) {
                escape(static_cast<unsigned char>(bytes[offset + index]));
            }
            offset += width;
        } else {
            result.append(bytes.data() + offset, width);
            offset += width;
        }
    }
    return result;
}

[[nodiscard]] std::string path_text(const std::filesystem::path& path) {
    const auto encoded = path.generic_u8string();
    return percent_escape_path(std::string_view(reinterpret_cast<const char*>(encoded.data()), encoded.size()));
}

[[nodiscard]] bool add_bounded(std::size_t& total, std::size_t amount, std::size_t maximum) noexcept {
    if (amount > maximum || total > maximum - amount) {
        return false;
    }
    total += amount;
    return true;
}

[[nodiscard]] std::size_t escaped_json_string_bound(std::size_t utf8_bytes,
                                                    std::size_t maximum_result_bytes) {
    if (maximum_result_bytes < kMinimumExportBytes ||
        utf8_bytes > (maximum_result_bytes - kMinimumExportBytes) / 6U) {
        fail(OperationErrorCode::invalid_input, "The snapshot exceeds the configured result limit.");
    }
    return utf8_bytes * 6U + 2U;
}

[[nodiscard]] bool valid_hex_digest(std::string_view value) noexcept {
    if (value.size() != 64U) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char character) {
        return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
    });
}

[[nodiscard]] std::string digest_hex(const Digest& digest) {
    std::string output;
    output.reserve(digest.size() * 2U);
    for (const auto byte : digest) {
        output.push_back(kSha256HexDigits[(byte >> 4U) & 0x0fU]);
        output.push_back(kSha256HexDigits[byte & 0x0fU]);
    }
    return output;
}

[[nodiscard]] std::string sha256_string(std::string_view text) {
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1 ||
        EVP_DigestUpdate(context.get(), text.data(), text.size()) != 1) {
        fail(OperationErrorCode::internal_error, "SHA-256 processing failed.");
    }
    Digest digest{};
    unsigned int digest_size = 0U;
    if (EVP_DigestFinal_ex(context.get(), digest.data(), &digest_size) != 1 || digest_size != digest.size()) {
        fail(OperationErrorCode::internal_error, "SHA-256 finalization failed.");
    }
    return digest_hex(digest);
}

[[nodiscard]] std::filesystem::path normalized_root(const std::filesystem::path& root,
                                                    std::stop_token cancellation) {
    if (root.empty()) {
        fail(OperationErrorCode::invalid_input, "A snapshot root must name a directory.");
    }
    check_cancelled(cancellation);
    std::error_code error;
    const auto absolute = std::filesystem::absolute(root, error);
    if (error) {
        fail(filesystem_error_code(error), "The snapshot root could not be resolved.");
    }
    const auto normalized = absolute.lexically_normal();
    std::filesystem::path current = normalized.root_path();
    for (const auto& component : normalized.relative_path()) {
        check_cancelled(cancellation);
        current /= component;
        const auto status = std::filesystem::symlink_status(current, error);
        if (error) {
            fail(filesystem_error_code(error), "A snapshot root path component could not be inspected.");
        }
        if (status.type() == std::filesystem::file_type::not_found) {
            fail(OperationErrorCode::not_found, "The snapshot root does not exist.");
        }
        if (is_symlink_or_reparse(current, status)) {
            fail(OperationErrorCode::invalid_input, "A snapshot root cannot contain symlinks or reparse points.");
        }
    }
    const auto status = std::filesystem::symlink_status(normalized, error);
    if (error) {
        fail(filesystem_error_code(error), "The snapshot root could not be inspected.");
    }
    if (is_symlink_or_reparse(normalized, status)) {
        fail(OperationErrorCode::invalid_input, "A snapshot root cannot be a symlink or reparse point.");
    }
    if (!std::filesystem::is_directory(status)) {
        fail(OperationErrorCode::invalid_input, "The snapshot root must be a directory.");
    }
    return normalized;
}

void validate_no_link_components(const std::filesystem::path& path, std::stop_token cancellation) {
    std::filesystem::path current = path.root_path();
    std::error_code error;
    for (const auto& component : path.relative_path()) {
        check_cancelled(cancellation);
        current /= component;
        const auto status = std::filesystem::symlink_status(current, error);
        if (error) {
            fail(filesystem_error_code(error), "A path component changed during snapshot processing.");
        }
        if (is_symlink_or_reparse(current, status)) {
            fail(OperationErrorCode::io_error, "A symlink or reparse point appeared during snapshot processing.");
        }
    }
}

void validate_snapshot_options(const FolderSnapshotOptions& options) {
    if (options.maximum_depth == 0U || options.maximum_depth > kFolderSnapshotHardMaximumDepth ||
        options.maximum_entries == 0U || options.maximum_entries > kFolderSnapshotHardMaximumEntries ||
        options.maximum_file_bytes == 0U || options.maximum_file_bytes > kFolderSnapshotHardMaximumFileBytes ||
        options.maximum_checksum_bytes == 0U ||
        options.maximum_checksum_bytes > kFolderSnapshotHardMaximumChecksumBytes ||
        options.maximum_result_bytes < kMinimumExportBytes ||
        options.maximum_result_bytes > kFolderSnapshotHardMaximumResultBytes) {
        fail(OperationErrorCode::invalid_input, "Folder snapshot limits are outside supported ranges.");
    }
}

struct DirectoryWork {
    std::filesystem::path absolute_path;
    std::string relative_path;
    std::size_t depth{};
    std::optional<std::int64_t> expected_modified_time_unix_ns;
};

struct TreeSnapshot {
    std::vector<FolderSnapshotEntry> entries;
    std::size_t directories{};
    std::size_t regular_files{};
    std::size_t symbolic_links{};
    std::size_t other_entries{};
    std::uint64_t checksum_bytes{};
    std::size_t result_bytes{kMinimumExportBytes};
};

#if !defined(_WIN32)
[[nodiscard]] std::int64_t timestamp_to_unix_nanoseconds(std::int64_t seconds, std::int64_t nanoseconds) {
    constexpr std::int64_t kBillion = 1'000'000'000;
    if (seconds > std::numeric_limits<std::int64_t>::max() / kBillion ||
        seconds < std::numeric_limits<std::int64_t>::min() / kBillion) {
        fail(OperationErrorCode::unsupported, "An entry modification time is outside the manifest range.");
    }
    const std::int64_t base = seconds * kBillion;
    if ((nanoseconds > 0 && base > std::numeric_limits<std::int64_t>::max() - nanoseconds) ||
        (nanoseconds < 0 && base < std::numeric_limits<std::int64_t>::min() - nanoseconds)) {
        fail(OperationErrorCode::unsupported, "An entry modification time is outside the manifest range.");
    }
    return base + nanoseconds;
}

#else
[[nodiscard]] std::int64_t windows_filetime_to_unix_nanoseconds(const FILETIME& time) {
    constexpr std::uint64_t kWindowsToUnixEpochTicks = 116'444'736'000'000'000ULL;
    const auto ticks = (static_cast<std::uint64_t>(time.dwHighDateTime) << 32U) | time.dwLowDateTime;
    if (ticks >= kWindowsToUnixEpochTicks) {
        const auto delta = ticks - kWindowsToUnixEpochTicks;
        if (delta > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) / 100U) {
            fail(OperationErrorCode::unsupported, "An entry modification time is outside the manifest range.");
        }
        return static_cast<std::int64_t>(delta * 100U);
    }
    const auto delta = kWindowsToUnixEpochTicks - ticks;
    const auto minimum_magnitude = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1U;
    if (delta > minimum_magnitude / 100U) {
        fail(OperationErrorCode::unsupported, "An entry modification time is outside the manifest range.");
    }
    const auto magnitude = delta * 100U;
    if (magnitude == minimum_magnitude) {
        return std::numeric_limits<std::int64_t>::min();
    }
    return -static_cast<std::int64_t>(magnitude);
}
#endif

#if !defined(_WIN32)
[[nodiscard]] std::int64_t stat_modified_time_ns(const struct stat& info) {
#if defined(__APPLE__)
    return timestamp_to_unix_nanoseconds(static_cast<std::int64_t>(info.st_mtime),
                                         static_cast<std::int64_t>(info.st_mtimespec.tv_nsec));
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    return timestamp_to_unix_nanoseconds(static_cast<std::int64_t>(info.st_mtime),
                                         static_cast<std::int64_t>(info.st_mtim.tv_nsec));
#else
    return timestamp_to_unix_nanoseconds(static_cast<std::int64_t>(info.st_mtime), 0);
#endif
}
#endif

struct EntryMetadata {
    std::uint64_t size{};
    std::int64_t modified_time_unix_ns{};
};

[[nodiscard]] EntryMetadata inspect_entry_metadata(const std::filesystem::path& path, bool expect_directory,
                                                   std::stop_token cancellation) {
    check_cancelled(cancellation);
    validate_no_link_components(path, cancellation);
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING,
                                FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        fail(error == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied : OperationErrorCode::io_error,
             "Entry metadata could not be inspected safely.");
    }
    struct HandleCloser {
        HANDLE value;
        ~HandleCloser() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    } closer{handle};
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(handle) != FILE_TYPE_DISK || GetFileInformationByHandle(handle, &info) == 0 ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U ||
        (((info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0U) != expect_directory)) {
        fail(OperationErrorCode::io_error, "An entry changed type during snapshot creation.");
    }
    const std::uint64_t size = expect_directory
                                   ? 0U
                                   : ((static_cast<std::uint64_t>(info.nFileSizeHigh) << 32U) | info.nFileSizeLow);
    return EntryMetadata{size, windows_filetime_to_unix_nanoseconds(info.ftLastWriteTime)};
#else
    struct stat info {};
    if (::lstat(path.c_str(), &info) != 0) {
        fail(errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied
                                               : OperationErrorCode::io_error,
             "Entry metadata could not be inspected safely.");
    }
    const bool type_matches = expect_directory ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode);
    if (!type_matches || info.st_size < 0) {
        fail(OperationErrorCode::io_error, "An entry changed type during snapshot creation.");
    }
    return EntryMetadata{expect_directory ? 0U : static_cast<std::uint64_t>(info.st_size),
                         stat_modified_time_ns(info)};
#endif
}

class ChecksumBudget final {
public:
    explicit ChecksumBudget(std::uint64_t maximum) : maximum_(maximum) {}

    void ensure(std::size_t amount) const {
        if (amount > maximum_ || used_ > maximum_ - static_cast<std::uint64_t>(amount)) {
            fail(OperationErrorCode::invalid_input, "Checksum reads exceed the configured byte limit.");
        }
    }

    void charge(std::size_t amount) {
        ensure(amount);
        used_ += static_cast<std::uint64_t>(amount);
    }

    [[nodiscard]] std::uint64_t used() const noexcept { return used_; }

private:
    std::uint64_t maximum_{};
    std::uint64_t used_{};
};

class RegularFileReader final {
public:
    RegularFileReader(const std::filesystem::path& path, std::uint64_t expected_size,
                      std::int64_t expected_modified_time_unix_ns,
                      std::stop_token cancellation)
        : cancellation_(cancellation), expected_size_(expected_size),
          expected_modified_time_unix_ns_(expected_modified_time_unix_ns) {
        check_cancelled(cancellation_);
        validate_no_link_components(path, cancellation_);
#if defined(_WIN32)
        handle_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
                              nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            fail(error == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied : OperationErrorCode::io_error,
                 "A regular file could not be opened safely.");
        }
        if (GetFileType(handle_) != FILE_TYPE_DISK || GetFileInformationByHandle(handle_, &initial_information_) == 0 ||
            (initial_information_.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) !=
                0U) {
            close();
            fail(OperationErrorCode::io_error, "A file changed type during snapshot creation.");
        }
        const std::uint64_t size = (static_cast<std::uint64_t>(initial_information_.nFileSizeHigh) << 32U) |
                                   static_cast<std::uint64_t>(initial_information_.nFileSizeLow);
        version_ = {static_cast<std::uint64_t>(initial_information_.dwVolumeSerialNumber),
                    (static_cast<std::uint64_t>(initial_information_.nFileIndexHigh) << 32U) |
                        initial_information_.nFileIndexLow,
                    size,
                    (static_cast<std::uint64_t>(initial_information_.ftLastWriteTime.dwHighDateTime) << 32U) |
                        initial_information_.ftLastWriteTime.dwLowDateTime};
        const auto modified = windows_filetime_to_unix_nanoseconds(initial_information_.ftLastWriteTime);
#else
        int flags = O_RDONLY;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
#ifdef O_NONBLOCK
        flags |= O_NONBLOCK;
#endif
        descriptor_ = ::open(path.c_str(), flags);
        if (descriptor_ < 0) {
            fail(errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied
                                                   : OperationErrorCode::io_error,
                 "A regular file could not be opened safely.");
        }
        if (::fstat(descriptor_, &initial_information_) != 0 || !S_ISREG(initial_information_.st_mode) ||
            initial_information_.st_size < 0) {
            close();
            fail(OperationErrorCode::io_error, "A file changed type during snapshot creation.");
        }
        const auto size = static_cast<std::uint64_t>(initial_information_.st_size);
        version_ = posix_version(initial_information_);
        const auto modified = stat_modified_time_ns(initial_information_);
#endif
        if (size != expected_size_ || modified != expected_modified_time_unix_ns_) {
            close();
            fail(OperationErrorCode::io_error, "A file changed during snapshot creation.");
        }
    }

    RegularFileReader(const RegularFileReader&) = delete;
    RegularFileReader& operator=(const RegularFileReader&) = delete;
    ~RegularFileReader() { close(); }

    void read_exact(unsigned char* output, std::size_t amount, ChecksumBudget& budget) {
        budget.ensure(amount);
        std::size_t completed = 0U;
        while (completed < amount) {
            check_cancelled(cancellation_);
            const std::size_t request = std::min(amount - completed, kReadChunkBytes);
#if defined(_WIN32)
            DWORD bytes_read = 0U;
            if (ReadFile(handle_, output + completed, static_cast<DWORD>(request), &bytes_read, nullptr) == 0 ||
                bytes_read == 0U) {
                fail(OperationErrorCode::io_error, "A file could not be read completely.");
            }
            const auto actual = static_cast<std::size_t>(bytes_read);
#else
            const ssize_t bytes_read = ::read(descriptor_, output + completed, request);
            if (bytes_read < 0) {
                if (errno == EINTR) {
                    continue;
                }
                fail(OperationErrorCode::io_error, "A file could not be read completely.");
            }
            if (bytes_read == 0) {
                fail(OperationErrorCode::io_error, "A file changed during snapshot creation.");
            }
            const auto actual = static_cast<std::size_t>(bytes_read);
#endif
            budget.charge(actual);
            completed += actual;
        }
    }

    void ensure_stable() {
        check_cancelled(cancellation_);
#if defined(_WIN32)
        BY_HANDLE_FILE_INFORMATION current{};
        if (GetFileInformationByHandle(handle_, &current) == 0 ||
            current.dwVolumeSerialNumber != initial_information_.dwVolumeSerialNumber ||
            current.nFileIndexHigh != initial_information_.nFileIndexHigh ||
            current.nFileIndexLow != initial_information_.nFileIndexLow ||
            current.nFileSizeHigh != initial_information_.nFileSizeHigh ||
            current.nFileSizeLow != initial_information_.nFileSizeLow ||
            current.ftLastWriteTime.dwHighDateTime != initial_information_.ftLastWriteTime.dwHighDateTime ||
            current.ftLastWriteTime.dwLowDateTime != initial_information_.ftLastWriteTime.dwLowDateTime ||
            current.dwFileAttributes != initial_information_.dwFileAttributes) {
            fail(OperationErrorCode::io_error, "A file changed during snapshot creation.");
        }
#else
        struct stat current {};
        if (::fstat(descriptor_, &current) != 0 || posix_version(current) != version_ ||
            current.st_mode != initial_information_.st_mode) {
            fail(OperationErrorCode::io_error, "A file changed during snapshot creation.");
        }
#endif
    }

private:
#if !defined(_WIN32)
    [[nodiscard]] static std::array<std::uint64_t, 7U> posix_version(const struct stat& info) noexcept {
        std::uint64_t modification_nanoseconds = 0U;
        std::uint64_t change_nanoseconds = 0U;
#if defined(__APPLE__)
        modification_nanoseconds = static_cast<std::uint64_t>(info.st_mtimespec.tv_nsec);
        change_nanoseconds = static_cast<std::uint64_t>(info.st_ctimespec.tv_nsec);
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
        modification_nanoseconds = static_cast<std::uint64_t>(info.st_mtim.tv_nsec);
        change_nanoseconds = static_cast<std::uint64_t>(info.st_ctim.tv_nsec);
#endif
        return {static_cast<std::uint64_t>(info.st_dev), static_cast<std::uint64_t>(info.st_ino),
                static_cast<std::uint64_t>(info.st_size), static_cast<std::uint64_t>(info.st_mtime),
                modification_nanoseconds, static_cast<std::uint64_t>(info.st_ctime), change_nanoseconds};
    }
#endif

    void close() noexcept {
#if defined(_WIN32)
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
#else
        if (descriptor_ >= 0) {
            (void)::close(descriptor_);
            descriptor_ = -1;
        }
#endif
    }

    std::stop_token cancellation_;
    std::uint64_t expected_size_{};
    std::int64_t expected_modified_time_unix_ns_{};
    std::array<std::uint64_t, 7U> version_{};
#if defined(_WIN32)
    HANDLE handle_{INVALID_HANDLE_VALUE};
    BY_HANDLE_FILE_INFORMATION initial_information_{};
#else
    int descriptor_{-1};
    struct stat initial_information_ {};
#endif
};

[[nodiscard]] std::string checksum_file(const std::filesystem::path& path, std::uint64_t size,
                                        std::int64_t modified_time_unix_ns,
                                        ChecksumBudget& budget, std::stop_token cancellation) {
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1) {
        fail(OperationErrorCode::internal_error, "SHA-256 could not be initialized.");
    }
    RegularFileReader reader(path, size, modified_time_unix_ns, cancellation);
    std::array<unsigned char, kReadChunkBytes> buffer{};
    std::uint64_t remaining = size;
    while (remaining > 0U) {
        check_cancelled(cancellation);
        const auto amount = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buffer.size()));
        reader.read_exact(buffer.data(), amount, budget);
        if (EVP_DigestUpdate(context.get(), buffer.data(), amount) != 1) {
            fail(OperationErrorCode::internal_error, "SHA-256 processing failed.");
        }
        remaining -= static_cast<std::uint64_t>(amount);
    }
    reader.ensure_stable();
    Digest digest{};
    unsigned int digest_size = 0U;
    if (EVP_DigestFinal_ex(context.get(), digest.data(), &digest_size) != 1 || digest_size != digest.size()) {
        fail(OperationErrorCode::internal_error, "SHA-256 finalization failed.");
    }
    return digest_hex(digest);
}

void append_entry(TreeSnapshot& tree, FolderSnapshotEntry entry, const FolderSnapshotOptions& options) {
    if (entry.relative_path.size() > kMaximumPathBytes) {
        fail(OperationErrorCode::invalid_input, "A relative path exceeds the supported size limit.");
    }
    const auto path_export_size = escaped_json_string_bound(entry.relative_path.size(), options.maximum_result_bytes);
    std::size_t amount = kExportEntryOverhead + path_export_size;
    if (entry.sha256.has_value()) {
        amount += entry.sha256->size() + 2U;
    }
    if (amount > options.maximum_result_bytes || tree.result_bytes > options.maximum_result_bytes - amount) {
        fail(OperationErrorCode::invalid_input, "The snapshot exceeds the configured result limit.");
    }
    tree.result_bytes += amount;
    tree.entries.push_back(std::move(entry));
}

[[nodiscard]] TreeSnapshot scan_tree(const std::filesystem::path& root, const FolderSnapshotOptions& options,
                                    std::stop_token cancellation) {
    TreeSnapshot tree;
    ChecksumBudget checksum_budget(options.maximum_checksum_bytes);
    std::vector<DirectoryWork> pending{{root, {}, 0U, std::nullopt}};
    std::size_t total_path_bytes = 0U;
    std::size_t visited = 0U;
    while (!pending.empty()) {
        check_cancelled(cancellation);
        DirectoryWork directory = std::move(pending.back());
        pending.pop_back();
        const auto directory_status = std::filesystem::symlink_status(directory.absolute_path);
        if (is_symlink_or_reparse(directory.absolute_path, directory_status) ||
            !std::filesystem::is_directory(directory_status)) {
            fail(OperationErrorCode::io_error, "A directory changed type during snapshot traversal.");
        }
        const auto initial_directory_metadata =
            inspect_entry_metadata(directory.absolute_path, true, cancellation);
        if (directory.expected_modified_time_unix_ns.has_value() &&
            initial_directory_metadata.modified_time_unix_ns != *directory.expected_modified_time_unix_ns) {
            fail(OperationErrorCode::io_error, "A directory changed during snapshot traversal.");
        }
        std::error_code error;
        std::filesystem::directory_iterator iterator(directory.absolute_path,
                                                     std::filesystem::directory_options::none, error);
        if (error) {
            fail(filesystem_error_code(error), "A directory could not be enumerated completely.");
        }
        std::vector<std::filesystem::directory_entry> children;
        const std::filesystem::directory_iterator end;
        while (iterator != end) {
            check_cancelled(cancellation);
            if (visited >= options.maximum_entries) {
                fail(OperationErrorCode::invalid_input, "The directory exceeds the configured entry limit.");
            }
            const auto& child_path = iterator->path();
            const std::size_t native_units = child_path.native().size();
            if (native_units > std::numeric_limits<std::size_t>::max() /
                                   sizeof(std::filesystem::path::value_type) ||
                !add_bounded(total_path_bytes, native_units * sizeof(std::filesystem::path::value_type),
                             kMaximumTotalPathBytes)) {
                fail(OperationErrorCode::invalid_input, "Directory paths exceed the supported size limit.");
            }
            ++visited;
            children.push_back(*iterator);
            iterator.increment(error);
            if (error) {
                fail(filesystem_error_code(error), "A directory could not be read completely.");
            }
        }
        const auto final_directory_metadata = inspect_entry_metadata(directory.absolute_path, true, cancellation);
        if (final_directory_metadata.modified_time_unix_ns != initial_directory_metadata.modified_time_unix_ns) {
            fail(OperationErrorCode::io_error, "A directory changed during snapshot traversal.");
        }
        std::sort(children.begin(), children.end(), [](const auto& left, const auto& right) {
            const auto left_name = path_text(left.path().filename());
            const auto right_name = path_text(right.path().filename());
            return left_name != right_name ? left_name < right_name : left.path().native() < right.path().native();
        });
        std::vector<DirectoryWork> child_directories;
        for (const auto& child : children) {
            check_cancelled(cancellation);
            const auto absolute_path = child.path();
            const std::string name = path_text(absolute_path.filename());
            if (name.empty() || name == "." || name == "..") {
                fail(OperationErrorCode::io_error, "A directory entry has an invalid name.");
            }
            std::string relative_path = directory.relative_path;
            if (!relative_path.empty()) {
                relative_path.push_back('/');
            }
            relative_path += name;
            if (relative_path.size() > kMaximumPathBytes ||
                !add_bounded(total_path_bytes, relative_path.size() + 1U, kMaximumTotalPathBytes)) {
                fail(OperationErrorCode::invalid_input, "Directory paths exceed the supported size limit.");
            }
            const auto status = child.symlink_status(error);
            if (error) {
                fail(filesystem_error_code(error), "A directory entry could not be inspected.");
            }
            FolderSnapshotEntry entry;
            entry.relative_path = relative_path;
            if (is_symlink_or_reparse(absolute_path, status)) {
                entry.type = FolderSnapshotEntryType::symbolic_link;
                append_entry(tree, std::move(entry), options);
                ++tree.symbolic_links;
            } else if (std::filesystem::is_directory(status)) {
                entry.type = FolderSnapshotEntryType::directory;
                const auto metadata = inspect_entry_metadata(absolute_path, true, cancellation);
                entry.modified_time_unix_ns = metadata.modified_time_unix_ns;
                append_entry(tree, std::move(entry), options);
                ++tree.directories;
                const auto child_depth = directory.depth + 1U;
                if (child_depth > options.maximum_depth) {
                    fail(OperationErrorCode::invalid_input, "The directory exceeds the configured depth limit.");
                }
                child_directories.push_back(
                    DirectoryWork{absolute_path, relative_path, child_depth, metadata.modified_time_unix_ns});
            } else if (std::filesystem::is_regular_file(status)) {
                entry.type = FolderSnapshotEntryType::regular_file;
                const auto metadata = inspect_entry_metadata(absolute_path, false, cancellation);
                entry.size_bytes = metadata.size;
                entry.modified_time_unix_ns = metadata.modified_time_unix_ns;
                if (options.include_sha256) {
                    if (*entry.size_bytes > options.maximum_file_bytes) {
                        fail(OperationErrorCode::invalid_input,
                             "A file exceeds the configured checksum size limit.");
                    }
                    entry.sha256 = checksum_file(absolute_path, *entry.size_bytes,
                                                 *entry.modified_time_unix_ns, checksum_budget, cancellation);
                }
                const auto final_metadata = inspect_entry_metadata(absolute_path, false, cancellation);
                if (final_metadata.size != *entry.size_bytes ||
                    final_metadata.modified_time_unix_ns != *entry.modified_time_unix_ns) {
                    fail(OperationErrorCode::io_error, "A file changed during snapshot creation.");
                }
                append_entry(tree, std::move(entry), options);
                ++tree.regular_files;
            } else {
                entry.type = FolderSnapshotEntryType::other;
                append_entry(tree, std::move(entry), options);
                ++tree.other_entries;
            }
        }
        for (auto child = child_directories.rbegin(); child != child_directories.rend(); ++child) {
            pending.push_back(std::move(*child));
        }
    }
    std::sort(tree.entries.begin(), tree.entries.end(), [](const auto& left, const auto& right) {
        return left.relative_path < right.relative_path;
    });
    tree.checksum_bytes = checksum_budget.used();
    return tree;
}

[[nodiscard]] bool valid_relative_path(std::string_view path) {
    if (path.empty() || path.size() > kMaximumPathBytes || path.front() == '/' || path.back() == '/' ||
        path.find('\\') != std::string_view::npos) {
        return false;
    }
    std::string decoded;
    decoded.reserve(path.size());
    for (std::size_t offset = 0U; offset < path.size(); ++offset) {
        const char character = path[offset];
        if (character != '%') {
            decoded.push_back(character);
            continue;
        }
        if (offset + 2U >= path.size()) {
            return false;
        }
        const auto digit = [](char value) -> int {
            if (value >= '0' && value <= '9') return value - '0';
            if (value >= 'A' && value <= 'F') return value - 'A' + 10;
            return -1;
        };
        const int high = digit(path[offset + 1U]);
        const int low = digit(path[offset + 2U]);
        if (high < 0 || low < 0) {
            return false;
        }
        const char byte = static_cast<char>((high << 4) | low);
        if (byte == '\0') {
            return false;
        }
        decoded.push_back(byte);
        offset += 2U;
    }
    if (percent_escape_path(decoded) != path) {
        return false;
    }
    std::size_t offset = 0U;
    while (offset <= decoded.size()) {
        const auto slash = decoded.find('/', offset);
        const auto end = slash == std::string::npos ? decoded.size() : slash;
        const auto component = std::string_view(decoded).substr(offset, end - offset);
        if (component.empty() || component == "." || component == "..") {
            return false;
        }
        if (slash == std::string::npos) {
            break;
        }
        offset = slash + 1U;
    }
    return true;
}

[[nodiscard]] bool entry_valid(const FolderSnapshotEntry& entry) {
    if (!valid_relative_path(entry.relative_path)) {
        return false;
    }
    switch (entry.type) {
    case FolderSnapshotEntryType::regular_file:
        return entry.size_bytes.has_value() && entry.modified_time_unix_ns.has_value() &&
               *entry.size_bytes <= kFolderSnapshotHardMaximumFileBytes &&
               (!entry.sha256.has_value() || valid_hex_digest(*entry.sha256));
    case FolderSnapshotEntryType::directory:
        return !entry.size_bytes.has_value() && entry.modified_time_unix_ns.has_value() && !entry.sha256.has_value();
    case FolderSnapshotEntryType::symbolic_link:
        return !entry.size_bytes.has_value() && !entry.modified_time_unix_ns.has_value() && !entry.sha256.has_value();
    case FolderSnapshotEntryType::other:
        return !entry.size_bytes.has_value() && !entry.modified_time_unix_ns.has_value() &&
               !entry.sha256.has_value();
    }
    return false;
}

[[nodiscard]] std::size_t validate_snapshot_entries(const FolderSnapshot& snapshot, std::size_t maximum_entries,
                                                    std::size_t maximum_result_bytes,
                                                    std::stop_token cancellation) {
    if (snapshot.schema_version != 1U || snapshot.entries.size() > maximum_entries ||
        maximum_result_bytes < kMinimumExportBytes || maximum_result_bytes > kFolderSnapshotHardMaximumResultBytes) {
        fail(OperationErrorCode::invalid_input, "The folder snapshot is not valid for this operation.");
    }
    std::size_t size = kMinimumExportBytes;
    std::uint64_t checksummed_bytes = 0U;
    std::string_view previous;
    for (std::size_t index = 0U; index < snapshot.entries.size(); ++index) {
        check_cancelled(cancellation);
        const auto& entry = snapshot.entries[index];
        if (!entry_valid(entry) || (index > 0U && previous >= entry.relative_path)) {
            fail(OperationErrorCode::invalid_input, "The folder snapshot contains invalid or unsorted entries.");
        }
        if (entry.sha256.has_value()) {
            const auto file_size = *entry.size_bytes;
            if (file_size > kFolderSnapshotHardMaximumChecksumBytes ||
                checksummed_bytes > kFolderSnapshotHardMaximumChecksumBytes - file_size) {
                fail(OperationErrorCode::invalid_input, "Checksummed entries exceed the supported byte limit.");
            }
            checksummed_bytes += file_size;
        }
        previous = entry.relative_path;
        const auto path_size = escaped_json_string_bound(entry.relative_path.size(), maximum_result_bytes);
        std::size_t amount = kExportEntryOverhead + path_size;
        if (entry.sha256.has_value()) {
            amount += entry.sha256->size() + 2U;
        }
        if (amount > maximum_result_bytes || size > maximum_result_bytes - amount) {
            fail(OperationErrorCode::invalid_input, "The folder snapshot exceeds the configured result limit.");
        }
        size += amount;
    }
    return size;
}

[[nodiscard]] Json entry_to_json(const FolderSnapshotEntry& entry) {
    return Json{{"modified_time_unix_ns", entry.modified_time_unix_ns.has_value() ? Json(*entry.modified_time_unix_ns)
                                                                                   : Json(nullptr)},
                {"path", entry.relative_path},
                {"sha256", entry.sha256.has_value() ? Json(*entry.sha256) : Json(nullptr)},
                {"size_bytes", entry.size_bytes.has_value() ? Json(*entry.size_bytes) : Json(nullptr)},
                {"type", to_string(entry.type)}};
}

[[nodiscard]] Json snapshot_payload(const FolderSnapshot& snapshot) {
    Json entries = Json::array();
    for (const auto& entry : snapshot.entries) {
        entries.push_back(entry_to_json(entry));
    }
    return Json{{"entries", std::move(entries)}, {"schema_version", snapshot.schema_version}};
}

[[nodiscard]] bool json_has_exact_keys(const Json& value, std::initializer_list<std::string_view> expected) {
    if (!value.is_object() || value.size() != expected.size()) {
        return false;
    }
    return std::all_of(expected.begin(), expected.end(), [&value](std::string_view key) {
        return value.contains(std::string(key));
    });
}

[[nodiscard]] std::optional<std::int64_t> json_optional_int64(const Json& value) {
    if (value.is_null()) {
        return std::nullopt;
    }
    if (!value.is_number_integer()) {
        fail(OperationErrorCode::invalid_input, "The manifest contains a malformed timestamp.");
    }
    try {
        if (value.is_number_unsigned() && value.get<std::uint64_t>() >
                                               static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            fail(OperationErrorCode::invalid_input, "The manifest contains an out-of-range timestamp.");
        }
        return value.get<std::int64_t>();
    } catch (const Json::exception&) {
        fail(OperationErrorCode::invalid_input, "The manifest contains an out-of-range timestamp.");
    }
}

[[nodiscard]] std::optional<std::uint64_t> json_optional_uint64(const Json& value) {
    if (value.is_null()) {
        return std::nullopt;
    }
    if (!value.is_number_integer()) {
        fail(OperationErrorCode::invalid_input, "The manifest contains a malformed file size.");
    }
    try {
        if (value.is_number_unsigned()) {
            return value.get<std::uint64_t>();
        }
        const auto signed_value = value.get<std::int64_t>();
        if (signed_value < 0) {
            fail(OperationErrorCode::invalid_input, "The manifest contains a negative file size.");
        }
        return static_cast<std::uint64_t>(signed_value);
    } catch (const Json::exception&) {
        fail(OperationErrorCode::invalid_input, "The manifest contains an out-of-range file size.");
    }
}

[[nodiscard]] FolderSnapshotEntryType parse_entry_type(const Json& value) {
    if (!value.is_string()) {
        fail(OperationErrorCode::invalid_input, "The manifest contains an invalid entry type.");
    }
    const auto type = value.get<std::string>();
    if (type == "regular_file") return FolderSnapshotEntryType::regular_file;
    if (type == "directory") return FolderSnapshotEntryType::directory;
    if (type == "symbolic_link") return FolderSnapshotEntryType::symbolic_link;
    if (type == "other") return FolderSnapshotEntryType::other;
    fail(OperationErrorCode::invalid_input, "The manifest contains an unsupported entry type.");
}

[[nodiscard]] FolderSnapshot parse_manifest(std::string_view contents, const FolderSnapshotManifestOptions& options,
                                            std::stop_token cancellation) {
    bool duplicate_keys = false;
    bool excessive_nesting = false;
    std::vector<std::set<std::string, std::less<>>> key_stack;
    const auto callback = [&duplicate_keys, &excessive_nesting, &key_stack](int depth, Json::parse_event_t event,
                                                                            Json& parsed) -> bool {
        if (depth < 0 || static_cast<std::size_t>(depth) > kMaximumManifestNesting) {
            excessive_nesting = true;
            return false;
        }
        if (event == Json::parse_event_t::object_start) {
            key_stack.emplace_back();
        } else if (event == Json::parse_event_t::key) {
            if (key_stack.empty() || !parsed.is_string()) {
                duplicate_keys = true;
            } else if (!key_stack.back().insert(parsed.get<std::string>()).second) {
                duplicate_keys = true;
            }
        } else if (event == Json::parse_event_t::object_end) {
            if (!key_stack.empty()) {
                key_stack.pop_back();
            }
        }
        return true;
    };

    check_cancelled(cancellation);
    Json envelope;
    try {
        envelope = Json::parse(contents.begin(), contents.end(), callback, true, false);
    } catch (const Json::exception&) {
        fail(OperationErrorCode::invalid_input, "The snapshot manifest is malformed JSON.");
    }
    if (duplicate_keys || excessive_nesting ||
        !json_has_exact_keys(envelope, {"format", "integrity", "payload"}) ||
        !envelope["format"].is_string() || envelope["format"].get<std::string>() != std::string(kManifestFormat) ||
        !json_has_exact_keys(envelope["integrity"], {"algorithm", "sha256"}) ||
        !envelope["integrity"]["algorithm"].is_string() ||
        envelope["integrity"]["algorithm"].get<std::string>() != std::string(kIntegrityAlgorithm) ||
        !envelope["integrity"]["sha256"].is_string() ||
        !valid_hex_digest(envelope["integrity"]["sha256"].get<std::string>()) ||
        !json_has_exact_keys(envelope["payload"], {"entries", "schema_version"}) ||
        !envelope["payload"]["entries"].is_array() || !envelope["payload"]["schema_version"].is_number_integer() ||
        json_optional_uint64(envelope["payload"]["schema_version"]) != std::optional<std::uint64_t>{1U}) {
        fail(OperationErrorCode::invalid_input, "The snapshot manifest has an invalid structure.");
    }

    const auto canonical_payload = envelope["payload"].dump(-1, ' ', false, Json::error_handler_t::strict);
    if (sha256_string(canonical_payload) != envelope["integrity"]["sha256"].get<std::string>()) {
        fail(OperationErrorCode::invalid_input, "The snapshot manifest integrity check failed.");
    }
    if (envelope["payload"]["entries"].size() > options.maximum_entries) {
        fail(OperationErrorCode::invalid_input, "The snapshot manifest exceeds the configured entry limit.");
    }

    FolderSnapshot snapshot;
    const auto& input_entries = envelope["payload"]["entries"];
    snapshot.entries.reserve(input_entries.size());
    for (const auto& item : input_entries) {
        check_cancelled(cancellation);
        if (!json_has_exact_keys(item,
                                 {"modified_time_unix_ns", "path", "sha256", "size_bytes", "type"}) ||
            !item["path"].is_string() ||
            (!item["sha256"].is_null() && !item["sha256"].is_string())) {
            fail(OperationErrorCode::invalid_input, "The snapshot manifest contains an invalid entry.");
        }
        FolderSnapshotEntry entry;
        entry.relative_path = item["path"].get<std::string>();
        entry.type = parse_entry_type(item["type"]);
        entry.size_bytes = json_optional_uint64(item["size_bytes"]);
        entry.modified_time_unix_ns = json_optional_int64(item["modified_time_unix_ns"]);
        if (item["sha256"].is_string()) {
            entry.sha256 = item["sha256"].get<std::string>();
        }
        snapshot.entries.push_back(std::move(entry));
    }
    snapshot.result_bytes = validate_snapshot_entries(snapshot, options.maximum_entries,
                                                     options.maximum_result_bytes, cancellation);
    for (const auto& entry : snapshot.entries) {
        switch (entry.type) {
        case FolderSnapshotEntryType::directory: ++snapshot.directories_seen; break;
        case FolderSnapshotEntryType::regular_file: ++snapshot.regular_files_seen; break;
        case FolderSnapshotEntryType::symbolic_link: ++snapshot.symbolic_links_seen; break;
        case FolderSnapshotEntryType::other: ++snapshot.other_entries_seen; break;
        }
    }
    return snapshot;
}

#if !defined(_WIN32)
[[nodiscard]] std::array<std::uint64_t, 7U> stat_version(const struct stat& info) noexcept {
    std::uint64_t modification_nanoseconds = 0U;
    std::uint64_t change_nanoseconds = 0U;
#if defined(__APPLE__)
    modification_nanoseconds = static_cast<std::uint64_t>(info.st_mtimespec.tv_nsec);
    change_nanoseconds = static_cast<std::uint64_t>(info.st_ctimespec.tv_nsec);
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    modification_nanoseconds = static_cast<std::uint64_t>(info.st_mtim.tv_nsec);
    change_nanoseconds = static_cast<std::uint64_t>(info.st_ctim.tv_nsec);
#endif
    return {static_cast<std::uint64_t>(info.st_dev), static_cast<std::uint64_t>(info.st_ino),
            static_cast<std::uint64_t>(info.st_size), static_cast<std::uint64_t>(info.st_mtime),
            modification_nanoseconds, static_cast<std::uint64_t>(info.st_ctime), change_nanoseconds};
}
#endif

[[nodiscard]] std::vector<char> read_manifest_file(const std::filesystem::path& path, std::size_t maximum_bytes,
                                                   std::stop_token cancellation) {
    validate_no_link_components(path, cancellation);
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        fail(error == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied : OperationErrorCode::io_error,
             "The snapshot manifest could not be opened safely.");
    }
    struct HandleCloser {
        HANDLE value;
        ~HandleCloser() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    } closer{handle};
    BY_HANDLE_FILE_INFORMATION initial{};
    if (GetFileType(handle) != FILE_TYPE_DISK || GetFileInformationByHandle(handle, &initial) == 0 ||
        (initial.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0U) {
        fail(OperationErrorCode::invalid_input, "The snapshot manifest must be a regular file.");
    }
    const std::uint64_t size = (static_cast<std::uint64_t>(initial.nFileSizeHigh) << 32U) | initial.nFileSizeLow;
#else
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
#ifdef O_NONBLOCK
    flags |= O_NONBLOCK;
#endif
    const int descriptor = ::open(path.c_str(), flags);
    if (descriptor < 0) {
        fail(errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied
                                               : OperationErrorCode::io_error,
             "The snapshot manifest could not be opened safely.");
    }
    struct DescriptorCloser {
        int value;
        ~DescriptorCloser() { if (value >= 0) (void)::close(value); }
    } closer{descriptor};
    struct stat initial {};
    if (::fstat(descriptor, &initial) != 0 || !S_ISREG(initial.st_mode) || initial.st_size < 0) {
        fail(OperationErrorCode::invalid_input, "The snapshot manifest must be a regular file.");
    }
    const auto size = static_cast<std::uint64_t>(initial.st_size);
#endif
    if (size > maximum_bytes || size > std::numeric_limits<std::size_t>::max()) {
        fail(OperationErrorCode::invalid_input, "The snapshot manifest exceeds the configured size limit.");
    }
    std::vector<char> contents(static_cast<std::size_t>(size));
    std::size_t offset = 0U;
    while (offset < contents.size()) {
        check_cancelled(cancellation);
        const auto request = std::min(contents.size() - offset, kReadChunkBytes);
#if defined(_WIN32)
        DWORD amount = 0U;
        if (ReadFile(handle, contents.data() + offset, static_cast<DWORD>(request), &amount, nullptr) == 0 ||
            amount == 0U) {
            fail(OperationErrorCode::io_error, "The snapshot manifest could not be read completely.");
        }
        offset += static_cast<std::size_t>(amount);
#else
        const auto amount = ::read(descriptor, contents.data() + offset, request);
        if (amount < 0) {
            if (errno == EINTR) continue;
            fail(OperationErrorCode::io_error, "The snapshot manifest could not be read completely.");
        }
        if (amount == 0) {
            fail(OperationErrorCode::io_error, "The snapshot manifest changed while being read.");
        }
        offset += static_cast<std::size_t>(amount);
#endif
    }
#if defined(_WIN32)
    BY_HANDLE_FILE_INFORMATION current{};
    if (GetFileInformationByHandle(handle, &current) == 0 ||
        current.dwVolumeSerialNumber != initial.dwVolumeSerialNumber ||
        current.nFileIndexHigh != initial.nFileIndexHigh || current.nFileIndexLow != initial.nFileIndexLow ||
        current.nFileSizeHigh != initial.nFileSizeHigh || current.nFileSizeLow != initial.nFileSizeLow ||
        current.ftLastWriteTime.dwHighDateTime != initial.ftLastWriteTime.dwHighDateTime ||
        current.ftLastWriteTime.dwLowDateTime != initial.ftLastWriteTime.dwLowDateTime) {
        fail(OperationErrorCode::io_error, "The snapshot manifest changed while being read.");
    }
#else
    struct stat current {};
    if (::fstat(descriptor, &current) != 0 || stat_version(current) != stat_version(initial) ||
        current.st_mode != initial.st_mode) {
        fail(OperationErrorCode::io_error, "The snapshot manifest changed while being read.");
    }
#endif
    return contents;
}

[[nodiscard]] bool is_inside(const std::filesystem::path& parent, const std::filesystem::path& root) {
    std::error_code error;
    auto current = parent;
    while (!current.empty()) {
        if (std::filesystem::equivalent(current, root, error) && !error) {
            return true;
        }
        error.clear();
        const auto next = current.parent_path();
        if (next == current) {
            break;
        }
        current = next;
    }
    return false;
}

[[nodiscard]] std::filesystem::path validate_output_path(const FolderSnapshot& snapshot,
                                                         const std::filesystem::path& output_path,
                                                         std::stop_token cancellation) {
    if (output_path.empty() || output_path.filename().empty()) {
        fail(OperationErrorCode::invalid_input, "An explicit manifest output file is required.");
    }
    std::error_code error;
    const auto absolute = std::filesystem::absolute(output_path, error);
    if (error) {
        fail(filesystem_error_code(error), "The manifest output path could not be resolved.");
    }
    const auto normalized = absolute.lexically_normal();
    const auto parent = normalized.parent_path();
    if (parent.empty()) {
        fail(OperationErrorCode::invalid_input, "The manifest output must have an existing parent directory.");
    }
    validate_no_link_components(parent, cancellation);
    const auto parent_status = std::filesystem::symlink_status(parent, error);
    if (error || !std::filesystem::is_directory(parent_status) || is_symlink_or_reparse(parent, parent_status)) {
        fail(error ? filesystem_error_code(error) : OperationErrorCode::invalid_input,
             "The manifest output parent must be an existing real directory.");
    }
    const auto target_status = std::filesystem::symlink_status(normalized, error);
    if (error && error != std::errc::no_such_file_or_directory) {
        fail(filesystem_error_code(error), "The manifest output path could not be inspected.");
    }
    if (!error && target_status.type() != std::filesystem::file_type::not_found) {
        fail(OperationErrorCode::invalid_input, "The manifest output path must not already exist.");
    }
    const auto& source_root = FolderSnapshotAccess::source_root(snapshot);
    if (!source_root.empty() && is_inside(parent, source_root)) {
        fail(OperationErrorCode::invalid_input, "A snapshot manifest must be written outside its source tree.");
    }
    return normalized;
}

[[nodiscard]] std::string make_temporary_name() {
    static std::atomic<std::uint64_t> counter{0U};
    const auto clock_value = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#if defined(_WIN32)
    const auto process_id = static_cast<std::uint64_t>(GetCurrentProcessId());
#else
    const auto process_id = static_cast<std::uint64_t>(::getpid());
#endif
    return ".nudglet-snapshot-" + std::to_string(process_id) + "-" + std::to_string(clock_value) + "-" +
           std::to_string(counter.fetch_add(1U, std::memory_order_relaxed));
}

void write_manifest_atomically(const std::filesystem::path& target, std::string_view contents,
                               std::stop_token cancellation) {
#if defined(_WIN32)
    std::filesystem::path temporary;
    HANDLE handle = INVALID_HANDLE_VALUE;
    for (std::size_t attempt = 0U; attempt < 32U; ++attempt) {
        check_cancelled(cancellation);
        temporary = target.parent_path() / (make_temporary_name() + ".tmp");
        handle = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                             FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH,
                             nullptr);
        if (handle != INVALID_HANDLE_VALUE) break;
        if (GetLastError() != ERROR_FILE_EXISTS && GetLastError() != ERROR_ALREADY_EXISTS) {
            fail(GetLastError() == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied
                                                       : OperationErrorCode::io_error,
                 "A new manifest staging file could not be created.");
        }
    }
    if (handle == INVALID_HANDLE_VALUE) {
        fail(OperationErrorCode::io_error, "A unique manifest staging path could not be reserved.");
    }
    bool complete = false;
    try {
        std::size_t offset = 0U;
        while (offset < contents.size()) {
            check_cancelled(cancellation);
            const auto request = std::min(contents.size() - offset, static_cast<std::size_t>(1U << 20U));
            DWORD written = 0U;
            if (WriteFile(handle, contents.data() + offset, static_cast<DWORD>(request), &written, nullptr) == 0 ||
                written == 0U) {
                fail(OperationErrorCode::io_error, "The snapshot manifest could not be written completely.");
            }
            offset += static_cast<std::size_t>(written);
        }
        if (FlushFileBuffers(handle) == 0) {
            fail(OperationErrorCode::io_error, "The snapshot manifest could not be flushed to disk.");
        }
        CloseHandle(handle);
        handle = INVALID_HANDLE_VALUE;
        check_cancelled(cancellation);
        if (MoveFileExW(temporary.c_str(), target.c_str(), MOVEFILE_WRITE_THROUGH) == 0) {
            const DWORD error = GetLastError();
            fail(error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS ? OperationErrorCode::invalid_input
                                                                              : OperationErrorCode::io_error,
                 "The new snapshot manifest could not be published without replacement.");
        }
        complete = true;
    } catch (...) {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
        if (!complete) DeleteFileW(temporary.c_str());
        throw;
    }
#else
    const auto parent = target.parent_path();
    int parent_flags = O_RDONLY;
#ifdef O_CLOEXEC
    parent_flags |= O_CLOEXEC;
#endif
#ifdef O_DIRECTORY
    parent_flags |= O_DIRECTORY;
#endif
#ifdef O_NOFOLLOW
    parent_flags |= O_NOFOLLOW;
#endif
    const int parent_fd = ::open(parent.c_str(), parent_flags);
    if (parent_fd < 0) {
        fail(errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied
                                               : OperationErrorCode::io_error,
             "The manifest output directory could not be opened safely.");
    }
    struct ParentCloser {
        int value;
        ~ParentCloser() { if (value >= 0) (void)::close(value); }
    } parent_closer{parent_fd};

    const auto target_name = target.filename().native();
    std::string temporary_name;
    int output_fd = -1;
    for (std::size_t attempt = 0U; attempt < 32U; ++attempt) {
        check_cancelled(cancellation);
        temporary_name = make_temporary_name() + ".tmp";
        int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
        output_fd = ::openat(parent_fd, temporary_name.c_str(), flags, 0600);
        if (output_fd >= 0) break;
        if (errno != EEXIST) {
            fail(errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied
                                                   : OperationErrorCode::io_error,
                 "A new manifest staging file could not be created.");
        }
    }
    if (output_fd < 0) {
        fail(OperationErrorCode::io_error, "A unique manifest staging path could not be reserved.");
    }
    bool linked = false;
    try {
        std::size_t offset = 0U;
        while (offset < contents.size()) {
            check_cancelled(cancellation);
            const auto request = std::min(contents.size() - offset, static_cast<std::size_t>(1U << 20U));
            const auto written = ::write(output_fd, contents.data() + offset, request);
            if (written < 0) {
                if (errno == EINTR) continue;
                fail(OperationErrorCode::io_error, "The snapshot manifest could not be written completely.");
            }
            if (written == 0) {
                fail(OperationErrorCode::io_error, "The snapshot manifest could not be written completely.");
            }
            offset += static_cast<std::size_t>(written);
        }
        if (::fsync(output_fd) != 0) {
            fail(OperationErrorCode::io_error, "The snapshot manifest could not be flushed to disk.");
        }
        if (::close(output_fd) != 0) {
            output_fd = -1;
            fail(OperationErrorCode::io_error, "The snapshot manifest staging file could not be closed.");
        }
        output_fd = -1;
        check_cancelled(cancellation);
        if (::linkat(parent_fd, temporary_name.c_str(), parent_fd, target_name.c_str(), 0) != 0) {
            fail(errno == EEXIST ? OperationErrorCode::invalid_input : OperationErrorCode::io_error,
                 "The new snapshot manifest could not be published without replacement.");
        }
        linked = true;
        if (::unlinkat(parent_fd, temporary_name.c_str(), 0) != 0 || ::fsync(parent_fd) != 0) {
            fail(OperationErrorCode::io_error, "The completed snapshot manifest could not be finalized.");
        }
    } catch (...) {
        if (output_fd >= 0) (void)::close(output_fd);
        (void)::unlinkat(parent_fd, temporary_name.c_str(), 0);
        if (linked) (void)::unlinkat(parent_fd, target_name.c_str(), 0);
        throw;
    }
#endif
}

} // namespace

OperationResult<FolderSnapshot> create_folder_snapshot(const std::filesystem::path& root,
                                                       const FolderSnapshotOptions& options,
                                                       std::stop_token cancellation) {
    try {
        validate_snapshot_options(options);
        check_cancelled(cancellation);
        const auto normalized = normalized_root(root, cancellation);
        auto tree = scan_tree(normalized, options, cancellation);
        FolderSnapshot snapshot;
        snapshot.entries = std::move(tree.entries);
        snapshot.directories_seen = tree.directories;
        snapshot.regular_files_seen = tree.regular_files;
        snapshot.symbolic_links_seen = tree.symbolic_links;
        snapshot.other_entries_seen = tree.other_entries;
        snapshot.checksum_bytes_read = tree.checksum_bytes;
        snapshot.result_bytes = tree.result_bytes;
        FolderSnapshotAccess::set_source_root(snapshot, normalized);
        return snapshot;
    } catch (const Cancelled&) {
        return OperationError{OperationErrorCode::cancelled, "Folder snapshot creation was cancelled."};
    } catch (const SnapshotFailure& error) {
        return OperationError{error.code, error.message};
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error, "Insufficient memory for folder snapshot creation."};
    } catch (const std::filesystem::filesystem_error& error) {
        return OperationError{filesystem_error_code(error.code()), "The directory tree could not be scanned safely."};
    } catch (const std::exception&) {
        return OperationError{OperationErrorCode::internal_error, "Folder snapshot creation failed unexpectedly."};
    }
}

OperationResult<FolderSnapshotComparisonReport>
compare_folder_snapshots(const FolderSnapshot& before, const FolderSnapshot& after,
                         std::size_t maximum_result_bytes, std::stop_token cancellation) {
    try {
        const auto before_bytes = validate_snapshot_entries(before, kFolderSnapshotHardMaximumEntries,
                                                            kFolderSnapshotHardMaximumResultBytes, cancellation);
        const auto after_bytes = validate_snapshot_entries(after, kFolderSnapshotHardMaximumEntries,
                                                           kFolderSnapshotHardMaximumResultBytes, cancellation);
        (void)before_bytes;
        (void)after_bytes;
        if (maximum_result_bytes < kMinimumExportBytes ||
            maximum_result_bytes > kFolderSnapshotHardMaximumResultBytes) {
            fail(OperationErrorCode::invalid_input, "Snapshot comparison limits are outside supported ranges.");
        }
        FolderSnapshotComparisonReport report;
        std::size_t logical_bytes = kMinimumExportBytes;
        std::size_t left = 0U;
        std::size_t right = 0U;
        const auto append_change = [&](FolderSnapshotChange change) {
            const auto path_bytes = escaped_json_string_bound(change.relative_path.size(), maximum_result_bytes);
            const std::size_t amount = kExportChangeOverhead + path_bytes + change.changed_fields.size() * 48U;
            if (amount > maximum_result_bytes || logical_bytes > maximum_result_bytes - amount) {
                fail(OperationErrorCode::invalid_input, "The snapshot comparison exceeds the configured result limit.");
            }
            logical_bytes += amount;
            report.changes.push_back(std::move(change));
        };
        while (left < before.entries.size() || right < after.entries.size()) {
            check_cancelled(cancellation);
            if (right == after.entries.size() ||
                (left < before.entries.size() && before.entries[left].relative_path < after.entries[right].relative_path)) {
                append_change(FolderSnapshotChange{FolderSnapshotChangeKind::removed,
                                                   before.entries[left].relative_path, {}});
                ++report.removed_count;
                ++left;
                continue;
            }
            if (left == before.entries.size() ||
                after.entries[right].relative_path < before.entries[left].relative_path) {
                append_change(FolderSnapshotChange{FolderSnapshotChangeKind::added,
                                                   after.entries[right].relative_path, {}});
                ++report.added_count;
                ++right;
                continue;
            }
            const auto& old_entry = before.entries[left];
            const auto& new_entry = after.entries[right];
            std::vector<FolderSnapshotChangedField> fields;
            if (old_entry.type != new_entry.type) fields.push_back(FolderSnapshotChangedField::type);
            if (old_entry.size_bytes != new_entry.size_bytes) fields.push_back(FolderSnapshotChangedField::size);
            if (old_entry.modified_time_unix_ns != new_entry.modified_time_unix_ns) {
                fields.push_back(FolderSnapshotChangedField::modified_time);
            }
            if (old_entry.sha256.has_value() && new_entry.sha256.has_value() && old_entry.sha256 != new_entry.sha256) {
                fields.push_back(FolderSnapshotChangedField::checksum);
            }
            if (!fields.empty()) {
                append_change(FolderSnapshotChange{FolderSnapshotChangeKind::changed, old_entry.relative_path,
                                                   std::move(fields)});
                ++report.changed_count;
            }
            ++left;
            ++right;
        }
        report.result_bytes = logical_bytes;
        return report;
    } catch (const Cancelled&) {
        return OperationError{OperationErrorCode::cancelled, "Folder snapshot comparison was cancelled."};
    } catch (const SnapshotFailure& error) {
        return OperationError{error.code, error.message};
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error, "Insufficient memory for snapshot comparison."};
    } catch (const std::exception&) {
        return OperationError{OperationErrorCode::internal_error, "Folder snapshot comparison failed unexpectedly."};
    }
}

OperationResult<std::string> serialize_folder_snapshot_manifest(const FolderSnapshot& snapshot,
                                                                const FolderSnapshotManifestOptions& options,
                                                                std::stop_token cancellation) {
    try {
        if (options.maximum_manifest_bytes == 0U ||
            options.maximum_manifest_bytes > kFolderSnapshotHardMaximumManifestBytes || options.maximum_entries == 0U ||
            options.maximum_entries > kFolderSnapshotHardMaximumEntries ||
            options.maximum_result_bytes < kMinimumExportBytes ||
            options.maximum_result_bytes > kFolderSnapshotHardMaximumResultBytes) {
            fail(OperationErrorCode::invalid_input, "Manifest limits are outside supported ranges.");
        }
        (void)validate_snapshot_entries(snapshot, options.maximum_entries, options.maximum_result_bytes, cancellation);
        check_cancelled(cancellation);
        const Json payload = snapshot_payload(snapshot);
        const auto canonical_payload = payload.dump(-1, ' ', false, Json::error_handler_t::strict);
        const auto integrity = sha256_string(canonical_payload);
        const Json envelope{{"format", std::string(kManifestFormat)},
                            {"integrity", Json{{"algorithm", std::string(kIntegrityAlgorithm)},
                                                {"sha256", integrity}}},
                            {"payload", payload}};
        const auto manifest = envelope.dump(-1, ' ', false, Json::error_handler_t::strict);
        if (manifest.size() > options.maximum_manifest_bytes) {
            fail(OperationErrorCode::invalid_input, "The serialized manifest exceeds the configured size limit.");
        }
        return manifest;
    } catch (const Cancelled&) {
        return OperationError{OperationErrorCode::cancelled, "Snapshot manifest serialization was cancelled."};
    } catch (const SnapshotFailure& error) {
        return OperationError{error.code, error.message};
    } catch (const Json::exception&) {
        return OperationError{OperationErrorCode::invalid_input, "The snapshot cannot be serialized as valid JSON."};
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error, "Insufficient memory to serialize the snapshot."};
    } catch (const std::exception&) {
        return OperationError{OperationErrorCode::internal_error, "Snapshot manifest serialization failed."};
    }
}

OperationResult<FolderSnapshotManifestWriteReport>
write_folder_snapshot_manifest(const FolderSnapshot& snapshot, const std::filesystem::path& output_path,
                               const FolderSnapshotManifestOptions& options, std::stop_token cancellation) {
    try {
        check_cancelled(cancellation);
        const auto serialized = serialize_folder_snapshot_manifest(snapshot, options, cancellation);
        if (std::holds_alternative<OperationError>(serialized)) {
            return std::get<OperationError>(serialized);
        }
        const auto& manifest = std::get<std::string>(serialized);
        const auto target = validate_output_path(snapshot, output_path, cancellation);
        check_cancelled(cancellation);
        write_manifest_atomically(target, manifest, cancellation);
        return FolderSnapshotManifestWriteReport{manifest.size(), sha256_string(manifest)};
    } catch (const Cancelled&) {
        return OperationError{OperationErrorCode::cancelled, "Snapshot manifest writing was cancelled."};
    } catch (const SnapshotFailure& error) {
        return OperationError{error.code, error.message};
    } catch (const std::filesystem::filesystem_error& error) {
        return OperationError{filesystem_error_code(error.code()), "The manifest output path could not be handled safely."};
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error, "Insufficient memory to write the snapshot manifest."};
    } catch (const std::exception&) {
        return OperationError{OperationErrorCode::internal_error, "Snapshot manifest writing failed unexpectedly."};
    }
}

OperationResult<FolderSnapshot> load_folder_snapshot_manifest(const std::filesystem::path& manifest_path,
                                                              const FolderSnapshotManifestOptions& options,
                                                              std::stop_token cancellation) {
    try {
        if (options.maximum_manifest_bytes == 0U ||
            options.maximum_manifest_bytes > kFolderSnapshotHardMaximumManifestBytes || options.maximum_entries == 0U ||
            options.maximum_entries > kFolderSnapshotHardMaximumEntries ||
            options.maximum_result_bytes < kMinimumExportBytes ||
            options.maximum_result_bytes > kFolderSnapshotHardMaximumResultBytes) {
            fail(OperationErrorCode::invalid_input, "Manifest limits are outside supported ranges.");
        }
        if (manifest_path.empty()) {
            fail(OperationErrorCode::invalid_input, "A snapshot manifest path is required.");
        }
        std::error_code error;
        const auto absolute = std::filesystem::absolute(manifest_path, error);
        if (error) {
            fail(filesystem_error_code(error), "The manifest path could not be resolved.");
        }
        const auto normalized = absolute.lexically_normal();
        const auto bytes = read_manifest_file(normalized, options.maximum_manifest_bytes, cancellation);
        const auto parsed = parse_manifest(std::string_view(bytes.data(), bytes.size()), options, cancellation);
        return parsed;
    } catch (const Cancelled&) {
        return OperationError{OperationErrorCode::cancelled, "Snapshot manifest loading was cancelled."};
    } catch (const SnapshotFailure& error) {
        return OperationError{error.code, error.message};
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error, "Insufficient memory to load the snapshot manifest."};
    } catch (const std::filesystem::filesystem_error& error) {
        return OperationError{filesystem_error_code(error.code()), "The snapshot manifest could not be read safely."};
    } catch (const std::exception&) {
        return OperationError{OperationErrorCode::internal_error, "Snapshot manifest loading failed unexpectedly."};
    }
}

std::string_view to_string(FolderSnapshotEntryType type) noexcept {
    switch (type) {
    case FolderSnapshotEntryType::regular_file: return "regular_file";
    case FolderSnapshotEntryType::directory: return "directory";
    case FolderSnapshotEntryType::symbolic_link: return "symbolic_link";
    case FolderSnapshotEntryType::other: return "other";
    }
    return "other";
}

std::string_view to_string(FolderSnapshotChangeKind kind) noexcept {
    switch (kind) {
    case FolderSnapshotChangeKind::added: return "added";
    case FolderSnapshotChangeKind::removed: return "removed";
    case FolderSnapshotChangeKind::changed: return "changed";
    }
    return "changed";
}

std::string_view to_string(FolderSnapshotChangedField field) noexcept {
    switch (field) {
    case FolderSnapshotChangedField::type: return "type";
    case FolderSnapshotChangedField::size: return "size";
    case FolderSnapshotChangedField::modified_time: return "modified_time";
    case FolderSnapshotChangedField::checksum: return "checksum";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
