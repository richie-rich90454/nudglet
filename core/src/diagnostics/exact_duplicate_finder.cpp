// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/exact_duplicate_finder.h"

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <new>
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
namespace {

constexpr std::size_t kReadChunkBytes = 256U << 10U;
constexpr std::size_t kMaximumPathBytes = 32U << 10U;
constexpr std::size_t kMaximumTotalPathBytes = 64U << 20U;
constexpr std::size_t kMinimumResultBytes = 512U;
constexpr std::size_t kExportGroupOverhead = 256U;
constexpr std::size_t kExportFileOverhead = 160U;
constexpr std::string_view kSha256HexDigits = "0123456789abcdef";

using Digest = std::array<unsigned char, 32U>;

struct FinderFailure final {
    OperationErrorCode code;
    const char* message;
};

struct Cancelled final {};

[[noreturn]] void fail(OperationErrorCode code, const char* message) { throw FinderFailure{code, message}; }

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
    const auto append_byte = [&result](unsigned char value) {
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
            append_byte(first);
            ++offset;
            continue;
        }
        if (unsafe_path_codepoint(codepoint) || codepoint == static_cast<std::uint32_t>('%') ||
            codepoint == static_cast<std::uint32_t>('\\')) {
            for (std::size_t index = 0U; index < width; ++index) {
                append_byte(static_cast<unsigned char>(bytes[offset + index]));
            }
        } else {
            result.append(bytes.data() + offset, width);
        }
        offset += width;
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

[[nodiscard]] std::filesystem::path normalized_root(const std::filesystem::path& root,
                                                    std::stop_token cancellation) {
    if (root.empty()) {
        fail(OperationErrorCode::invalid_input, "A scan root must name a directory.");
    }
    check_cancelled(cancellation);
    std::error_code error;
    const auto absolute = std::filesystem::absolute(root, error);
    if (error) {
        fail(filesystem_error_code(error), "The scan root could not be resolved.");
    }
    const auto normalized = absolute.lexically_normal();
    std::filesystem::path current = normalized.root_path();
    for (const auto& component : normalized.relative_path()) {
        check_cancelled(cancellation);
        current /= component;
        const auto status = std::filesystem::symlink_status(current, error);
        if (error) {
            fail(filesystem_error_code(error), "A scan root path component could not be inspected.");
        }
        if (status.type() == std::filesystem::file_type::not_found) {
            fail(OperationErrorCode::not_found, "The scan root does not exist.");
        }
        if (is_symlink_or_reparse(current, status)) {
            fail(OperationErrorCode::invalid_input, "A scan root cannot contain symlinks or reparse points.");
        }
    }
    const auto status = std::filesystem::symlink_status(normalized, error);
    if (error) {
        fail(filesystem_error_code(error), "The scan root could not be inspected.");
    }
    if (is_symlink_or_reparse(normalized, status)) {
        fail(OperationErrorCode::invalid_input, "A scan root cannot be a symlink or reparse point.");
    }
    if (!std::filesystem::is_directory(status)) {
        fail(OperationErrorCode::invalid_input, "The scan root must be a directory.");
    }
    return normalized;
}

void validate_options(const ExactDuplicateFinderOptions& options) {
    if (options.maximum_depth == 0U || options.maximum_depth > kExactDuplicateFinderHardMaximumDepth ||
        options.maximum_entries == 0U || options.maximum_entries > kExactDuplicateFinderHardMaximumEntries ||
        options.maximum_file_bytes == 0U || options.maximum_file_bytes > kExactDuplicateFinderHardMaximumFileBytes ||
        options.maximum_read_bytes == 0U || options.maximum_read_bytes > kExactDuplicateFinderHardMaximumReadBytes ||
        options.maximum_exact_comparisons == 0U ||
        options.maximum_exact_comparisons > kExactDuplicateFinderHardMaximumComparisons ||
        options.maximum_result_bytes < kMinimumResultBytes ||
        options.maximum_result_bytes > kExactDuplicateFinderHardMaximumResultBytes) {
        fail(OperationErrorCode::invalid_input, "Duplicate finder limits are outside supported ranges.");
    }
}

struct FileRecord {
    std::filesystem::path absolute_path;
    std::string relative_path;
    std::uint64_t size{};
    std::array<std::uint64_t, 7U> version{};
    bool has_version{};
};

struct DirectoryWork {
    std::filesystem::path absolute_path;
    std::string relative_path;
    std::size_t depth{};
};

struct TreeSnapshot {
    std::vector<FileRecord> files;
    std::size_t entries{};
    std::size_t directories{};
    std::size_t symlinks{};
    std::size_t non_regular{};
};

void validate_no_link_components(const std::filesystem::path& path, std::stop_token cancellation) {
    std::filesystem::path current = path.root_path();
    std::error_code error;
    for (const auto& component : path.relative_path()) {
        check_cancelled(cancellation);
        current /= component;
        const auto status = std::filesystem::symlink_status(current, error);
        if (error) {
            fail(filesystem_error_code(error), "A path component changed during scanning.");
        }
        if (is_symlink_or_reparse(current, status)) {
            fail(OperationErrorCode::io_error, "A symlink or reparse point appeared during scanning.");
        }
    }
}

[[nodiscard]] TreeSnapshot collect_tree(const std::filesystem::path& root,
                                        const ExactDuplicateFinderOptions& options,
                                        std::size_t& total_path_bytes,
                                        std::stop_token cancellation) {
    TreeSnapshot tree;
    std::vector<DirectoryWork> pending{{root, {}, 0U}};
    while (!pending.empty()) {
        check_cancelled(cancellation);
        DirectoryWork directory = std::move(pending.back());
        pending.pop_back();
        const auto directory_status = std::filesystem::symlink_status(directory.absolute_path);
        if (is_symlink_or_reparse(directory.absolute_path, directory_status) ||
            !std::filesystem::is_directory(directory_status)) {
            fail(OperationErrorCode::io_error, "A directory changed type during traversal.");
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
            if (tree.entries >= options.maximum_entries) {
                fail(OperationErrorCode::invalid_input, "The directory tree exceeds the configured entry limit.");
            }
            const auto& child_path = iterator->path();
            const std::size_t native_units = child_path.native().size();
            if (native_units > std::numeric_limits<std::size_t>::max() /
                                   sizeof(std::filesystem::path::value_type) ||
                !add_bounded(total_path_bytes, native_units * sizeof(std::filesystem::path::value_type),
                             kMaximumTotalPathBytes)) {
                fail(OperationErrorCode::invalid_input, "Directory paths exceed the supported size limit.");
            }
            ++tree.entries;
            children.push_back(*iterator);
            iterator.increment(error);
            if (error) {
                fail(filesystem_error_code(error), "A directory could not be read completely.");
            }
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
            if (is_symlink_or_reparse(absolute_path, status)) {
                ++tree.symlinks;
                continue;
            }
            if (std::filesystem::is_directory(status)) {
                ++tree.directories;
                const auto child_depth = directory.depth + 1U;
                if (child_depth > options.maximum_depth) {
                    fail(OperationErrorCode::invalid_input, "The directory tree exceeds the configured depth limit.");
                }
                child_directories.push_back(DirectoryWork{absolute_path, relative_path, child_depth});
                continue;
            }
            if (!std::filesystem::is_regular_file(status)) {
                ++tree.non_regular;
                continue;
            }
            const auto file_size = std::filesystem::file_size(absolute_path, error);
            if (error) {
                fail(filesystem_error_code(error), "A regular file's size could not be read.");
            }
            if (file_size > std::numeric_limits<std::uint64_t>::max()) {
                fail(OperationErrorCode::invalid_input, "A file size exceeds the supported range.");
            }
            tree.files.push_back(
                FileRecord{absolute_path, relative_path, static_cast<std::uint64_t>(file_size), {}, false});
        }
        for (auto child = child_directories.rbegin(); child != child_directories.rend(); ++child) {
            pending.push_back(std::move(*child));
        }
    }
    std::sort(tree.files.begin(), tree.files.end(), [](const FileRecord& left, const FileRecord& right) {
        return left.relative_path < right.relative_path;
    });
    return tree;
}

class ReadBudget final {
public:
    explicit ReadBudget(std::uint64_t maximum) : maximum_(maximum) {}

    void ensure_can_charge(std::size_t amount) const {
        if (amount > maximum_ || used_ > maximum_ - static_cast<std::uint64_t>(amount)) {
            fail(OperationErrorCode::invalid_input, "Content reads exceed the configured byte limit.");
        }
    }

    void charge(std::size_t amount) {
        ensure_can_charge(amount);
        used_ += static_cast<std::uint64_t>(amount);
    }

    [[nodiscard]] std::uint64_t used() const noexcept { return used_; }

private:
    std::uint64_t maximum_{};
    std::uint64_t used_{};
};

class FileReader final {
public:
    FileReader(const FileRecord& file, std::stop_token cancellation) : cancellation_(cancellation) {
        check_cancelled(cancellation_);
        validate_no_link_components(file.absolute_path, cancellation_);
#if defined(_WIN32)
        handle_ = CreateFileW(file.absolute_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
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
            fail(OperationErrorCode::io_error, "A file changed type during scanning.");
        }
        const std::uint64_t size = (static_cast<std::uint64_t>(initial_information_.nFileSizeHigh) << 32U) |
                                   static_cast<std::uint64_t>(initial_information_.nFileSizeLow);
        version_ = {static_cast<std::uint64_t>(initial_information_.dwVolumeSerialNumber),
                    (static_cast<std::uint64_t>(initial_information_.nFileIndexHigh) << 32U) |
                        initial_information_.nFileIndexLow,
                    size,
                    (static_cast<std::uint64_t>(initial_information_.ftLastWriteTime.dwHighDateTime) << 32U) |
                        initial_information_.ftLastWriteTime.dwLowDateTime};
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
        descriptor_ = ::open(file.absolute_path.c_str(), flags);
        if (descriptor_ < 0) {
            fail(errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied
                                                   : OperationErrorCode::io_error,
                 "A regular file could not be opened safely.");
        }
        if (::fstat(descriptor_, &initial_information_) != 0 || !S_ISREG(initial_information_.st_mode) ||
            initial_information_.st_size < 0) {
            close();
            fail(OperationErrorCode::io_error, "A file changed type during scanning.");
        }
        const auto size = static_cast<std::uint64_t>(initial_information_.st_size);
        version_ = posix_version(initial_information_);
#endif
        if (size != file.size || (file.has_version && version_ != file.version)) {
            close();
            fail(OperationErrorCode::io_error, "A file changed during duplicate analysis.");
        }
    }

    FileReader(const FileReader&) = delete;
    FileReader& operator=(const FileReader&) = delete;
    ~FileReader() { close(); }

    void read_exact(unsigned char* output, std::size_t amount, ReadBudget& budget) {
        budget.ensure_can_charge(amount);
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
                fail(OperationErrorCode::io_error, "A file changed during duplicate analysis.");
            }
            const auto actual = static_cast<std::size_t>(bytes_read);
#endif
            budget.charge(actual);
            completed += actual;
        }
    }

    [[nodiscard]] const std::array<std::uint64_t, 7U>& version() const noexcept { return version_; }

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
            fail(OperationErrorCode::io_error, "A file changed during duplicate analysis.");
        }
#else
        struct stat current {};
        if (::fstat(descriptor_, &current) != 0 || posix_version(current) != version_ ||
            current.st_mode != initial_information_.st_mode) {
            fail(OperationErrorCode::io_error, "A file changed during duplicate analysis.");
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
    std::array<std::uint64_t, 7U> version_{};
#if defined(_WIN32)
    HANDLE handle_{INVALID_HANDLE_VALUE};
    BY_HANDLE_FILE_INFORMATION initial_information_{};
#else
    int descriptor_{-1};
    struct stat initial_information_ {};
#endif
};

[[nodiscard]] std::string digest_hex(const Digest& digest) {
    std::string output;
    output.reserve(digest.size() * 2U);
    for (const auto byte : digest) {
        output.push_back(kSha256HexDigits[(byte >> 4U) & 0x0fU]);
        output.push_back(kSha256HexDigits[byte & 0x0fU]);
    }
    return output;
}

[[nodiscard]] Digest sha256_file(FileRecord& file, ReadBudget& budget, std::stop_token cancellation) {
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1) {
        fail(OperationErrorCode::internal_error, "SHA-256 could not be initialized.");
    }
    FileReader reader(file, cancellation);
    std::array<unsigned char, kReadChunkBytes> buffer{};
    std::uint64_t remaining = file.size;
    while (remaining > 0U) {
        check_cancelled(cancellation);
        const auto amount = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buffer.size()));
        reader.read_exact(buffer.data(), amount, budget);
        if (EVP_DigestUpdate(context.get(), buffer.data(), amount) != 1) {
            fail(OperationErrorCode::internal_error, "SHA-256 processing failed.");
        }
        remaining -= amount;
    }
    reader.ensure_stable();
    file.version = reader.version();
    file.has_version = true;
    Digest digest{};
    unsigned int digest_size = 0U;
    if (EVP_DigestFinal_ex(context.get(), digest.data(), &digest_size) != 1 || digest_size != digest.size()) {
        fail(OperationErrorCode::internal_error, "SHA-256 finalization failed.");
    }
    return digest;
}

[[nodiscard]] bool files_equal(FileRecord& left, FileRecord& right, ReadBudget& budget,
                               std::stop_token cancellation) {
    if (left.size != right.size) {
        return false;
    }
    FileReader left_reader(left, cancellation);
    FileReader right_reader(right, cancellation);
    std::array<unsigned char, kReadChunkBytes> left_buffer{};
    std::array<unsigned char, kReadChunkBytes> right_buffer{};
    std::uint64_t remaining = left.size;
    while (remaining > 0U) {
        check_cancelled(cancellation);
        const auto amount = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, left_buffer.size()));
        left_reader.read_exact(left_buffer.data(), amount, budget);
        right_reader.read_exact(right_buffer.data(), amount, budget);
        if (std::memcmp(left_buffer.data(), right_buffer.data(), amount) != 0) {
            left_reader.ensure_stable();
            right_reader.ensure_stable();
            return false;
        }
        remaining -= amount;
    }
    left_reader.ensure_stable();
    right_reader.ensure_stable();
    return true;
}

struct DigestKey {
    std::uint64_t size{};
    Digest digest{};
    friend bool operator<(const DigestKey& left, const DigestKey& right) noexcept {
        return left.size != right.size ? left.size < right.size : left.digest < right.digest;
    }
};

[[nodiscard]] std::size_t escaped_json_string_bound(std::size_t utf8_bytes,
                                                    const ExactDuplicateFinderOptions& options) {
    if (utf8_bytes > (options.maximum_result_bytes - std::min(options.maximum_result_bytes, kMinimumResultBytes)) /
                         6U) {
        fail(OperationErrorCode::invalid_input, "The duplicate report exceeds the configured result limit.");
    }
    return utf8_bytes * 6U + 2U;
}

void ensure_result_space(std::size_t current, std::size_t amount, const ExactDuplicateFinderOptions& options) {
    if (amount > options.maximum_result_bytes || current > options.maximum_result_bytes - amount) {
        fail(OperationErrorCode::invalid_input, "The duplicate report exceeds the configured result limit.");
    }
}

[[nodiscard]] ExactDuplicateFinderReport build_report(TreeSnapshot& tree,
                                                      const ExactDuplicateFinderOptions& options,
                                                      std::stop_token cancellation) {
    ExactDuplicateFinderReport report;
    report.directory_entries_visited = tree.entries;
    report.directories_seen = tree.directories;
    report.regular_files_seen = tree.files.size();
    report.excluded_symlink_or_reparse_count = tree.symlinks;
    report.excluded_non_regular_count = tree.non_regular;
    std::size_t logical_result_bytes = kMinimumResultBytes;

    std::map<std::uint64_t, std::vector<std::size_t>> by_size;
    for (std::size_t index = 0U; index < tree.files.size(); ++index) {
        check_cancelled(cancellation);
        by_size[tree.files[index].size].push_back(index);
    }

    ReadBudget budget(options.maximum_read_bytes);
    std::map<DigestKey, std::vector<std::size_t>> by_digest;
    for (const auto& [size, indexes] : by_size) {
        check_cancelled(cancellation);
        if (indexes.size() < 2U) {
            continue;
        }
        if (size > options.maximum_file_bytes) {
            fail(OperationErrorCode::invalid_input, "A same-size candidate file exceeds the configured file limit.");
        }
        for (const auto index : indexes) {
            check_cancelled(cancellation);
            const Digest digest = sha256_file(tree.files[index], budget, cancellation);
            by_digest[DigestKey{size, digest}].push_back(index);
            ++report.candidate_files_hashed;
        }
    }
    report.content_bytes_read = budget.used();

    for (const auto& [key, indexes] : by_digest) {
        check_cancelled(cancellation);
        if (indexes.size() < 2U) {
            continue;
        }
        std::vector<std::vector<std::size_t>> exact_groups;
        exact_groups.reserve(std::min(indexes.size(), static_cast<std::size_t>(16U)));
        for (const auto index : indexes) {
            check_cancelled(cancellation);
            bool matched = false;
            for (auto& group : exact_groups) {
                if (report.exact_comparisons >= options.maximum_exact_comparisons) {
                    fail(OperationErrorCode::invalid_input,
                         "Exact verification exceeds the configured comparison limit.");
                }
                ++report.exact_comparisons;
                if (files_equal(tree.files[group.front()], tree.files[index], budget, cancellation)) {
                    group.push_back(index);
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                exact_groups.push_back({index});
            }
        }

        for (const auto& members : exact_groups) {
            if (members.size() < 2U) {
                continue;
            }
            ExactDuplicateGroupReview group;
            group.sha256 = digest_hex(key.digest);
            group.size_bytes = key.size;
            const std::size_t group_overhead = kExportGroupOverhead + group.sha256.size() + 2U;
            ensure_result_space(logical_result_bytes, group_overhead, options);
            logical_result_bytes += group_overhead;
            group.files.reserve(members.size());
            for (const auto member : members) {
                const auto& file = tree.files[member];
                const std::size_t member_overhead =
                    kExportFileOverhead + escaped_json_string_bound(file.relative_path.size(), options);
                ensure_result_space(logical_result_bytes, member_overhead, options);
                logical_result_bytes += member_overhead;
                group.files.push_back(ExactDuplicateFileReview{file.relative_path, file.size});
            }
            if (members.size() > std::numeric_limits<std::size_t>::max() - report.duplicate_file_count) {
                fail(OperationErrorCode::internal_error, "Duplicate counts exceed the supported range.");
            }
            report.duplicate_file_count += members.size();
            const auto extra_copies = static_cast<std::uint64_t>(members.size() - 1U);
            if (key.size != 0U && extra_copies >
                                      (std::numeric_limits<std::uint64_t>::max() -
                                       report.duplicate_bytes_reclaimable) /
                                          key.size) {
                fail(OperationErrorCode::internal_error, "Duplicate byte totals exceed the supported range.");
            }
            report.duplicate_bytes_reclaimable += key.size * extra_copies;
            report.groups.push_back(std::move(group));
        }
    }
    report.content_bytes_read = budget.used();
    std::sort(report.groups.begin(), report.groups.end(), [](const auto& left, const auto& right) {
        if (left.sha256 != right.sha256) {
            return left.sha256 < right.sha256;
        }
        return left.files.front().relative_path < right.files.front().relative_path;
    });
    report.result_bytes = logical_result_bytes;
    return report;
}

} // namespace

OperationResult<ExactDuplicateFinderReport>
find_exact_duplicates(const std::filesystem::path& root, const ExactDuplicateFinderOptions& options,
                      std::stop_token cancellation) {
    try {
        validate_options(options);
        check_cancelled(cancellation);
        const auto normalized = normalized_root(root, cancellation);
        std::size_t total_path_bytes = 0U;
        auto tree = collect_tree(normalized, options, total_path_bytes, cancellation);
        check_cancelled(cancellation);
        auto report = build_report(tree, options, cancellation);
        check_cancelled(cancellation);
        return report;
    } catch (const Cancelled&) {
        return OperationError{OperationErrorCode::cancelled, "Exact duplicate analysis was cancelled."};
    } catch (const FinderFailure& error) {
        return OperationError{error.code, error.message};
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error, "Insufficient memory for duplicate analysis."};
    } catch (const std::filesystem::filesystem_error& error) {
        return OperationError{filesystem_error_code(error.code()), "A directory tree could not be scanned safely."};
    } catch (const std::exception&) {
        return OperationError{OperationErrorCode::internal_error, "Exact duplicate analysis failed unexpectedly."};
    }
}

} // namespace nudglet::diagnostics
