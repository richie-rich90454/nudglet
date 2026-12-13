// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/file_folder_content_diff.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
#include <map>
#include <new>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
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

constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kHashCancellationStride = 4'096U;
constexpr std::size_t kHardMaximumPathBytes = 32U << 10U;
constexpr std::size_t kHardMaximumTotalPathBytes = 64U << 20U;

struct DiffFailure final {
    OperationErrorCode code;
    const char* message;
};

struct Cancelled final {};

[[noreturn]] void fail(OperationErrorCode code, const char* message) { throw DiffFailure{code, message}; }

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
    const auto attributes = GetFileAttributesW(path.c_str());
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

[[nodiscard]] std::string percent_escape_path(std::string_view bytes) {
    static constexpr char kHexDigits[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(bytes.size());
    const auto append_escape = [&result](unsigned char value) {
        result.push_back('%');
        result.push_back(kHexDigits[value >> 4U]);
        result.push_back(kHexDigits[value & 0x0FU]);
    };

    std::size_t index = 0U;
    while (index < bytes.size()) {
        const auto first = static_cast<unsigned char>(bytes[index]);
        if (first < 0x80U) {
            if (first < 0x20U || first == 0x7fU || first == static_cast<unsigned char>('%') ||
                first == static_cast<unsigned char>('\\')) {
                append_escape(first);
            } else {
                result.push_back(static_cast<char>(first));
            }
            ++index;
            continue;
        }

        std::size_t width = 0U;
        unsigned char minimum_second = 0x80U;
        unsigned char maximum_second = 0xbfU;
        if (first >= 0xc2U && first <= 0xdfU) {
            width = 2U;
        } else if (first == 0xe0U) {
            width = 3U;
            minimum_second = 0xa0U;
        } else if ((first >= 0xe1U && first <= 0xecU) || (first >= 0xeeU && first <= 0xefU)) {
            width = 3U;
        } else if (first == 0xedU) {
            width = 3U;
            maximum_second = 0x9fU;
        } else if (first == 0xf0U) {
            width = 4U;
            minimum_second = 0x90U;
        } else if (first >= 0xf1U && first <= 0xf3U) {
            width = 4U;
        } else if (first == 0xf4U) {
            width = 4U;
            maximum_second = 0x8fU;
        }

        bool valid = width != 0U && width <= bytes.size() - index;
        if (valid) {
            const auto second = static_cast<unsigned char>(bytes[index + 1U]);
            valid = second >= minimum_second && second <= maximum_second;
            for (std::size_t offset = 2U; valid && offset < width; ++offset) {
                valid = (static_cast<unsigned char>(bytes[index + offset]) & 0xc0U) == 0x80U;
            }
        }
        if (valid) {
            result.append(bytes.data() + index, width);
            index += width;
        } else {
            append_escape(first);
            ++index;
        }
    }
    return result;
}

[[nodiscard]] std::string path_text(const std::filesystem::path& path) {
    const auto encoded = path.generic_u8string();
    return percent_escape_path(std::string_view(reinterpret_cast<const char*>(encoded.data()), encoded.size()));
}

[[nodiscard]] bool add_bounded(std::size_t& total, std::size_t amount, std::size_t limit) noexcept {
    if (amount > limit || total > limit - amount) {
        return false;
    }
    total += amount;
    return true;
}

[[nodiscard]] std::filesystem::path normalized_root(const std::filesystem::path& root,
                                                    std::stop_token cancellation) {
    if (root.empty()) {
        fail(OperationErrorCode::invalid_input, "Both comparison roots must name directories.");
    }
    check_cancelled(cancellation);
    std::error_code error;
    const auto absolute = std::filesystem::absolute(root, error);
    if (error) {
        fail(filesystem_error_code(error), "A comparison root could not be resolved.");
    }
    const auto normalized = absolute.lexically_normal();

    std::filesystem::path current = normalized.root_path();
    for (const auto& component : normalized.relative_path()) {
        check_cancelled(cancellation);
        current /= component;
        const auto status = std::filesystem::symlink_status(current, error);
        if (error) {
            fail(filesystem_error_code(error), "A comparison root path component could not be inspected.");
        }
        if (status.type() == std::filesystem::file_type::not_found) {
            fail(OperationErrorCode::not_found, "A comparison root does not exist.");
        }
        if (is_symlink_or_reparse(current, status)) {
            fail(OperationErrorCode::invalid_input, "Comparison roots cannot contain symlinks or reparse points.");
        }
    }

    const auto root_status = std::filesystem::symlink_status(normalized, error);
    if (error) {
        fail(filesystem_error_code(error), "A comparison root could not be inspected.");
    }
    if (is_symlink_or_reparse(normalized, root_status)) {
        fail(OperationErrorCode::invalid_input, "Comparison roots cannot be symlinks or reparse points.");
    }
    if (!std::filesystem::is_directory(root_status)) {
        fail(OperationErrorCode::invalid_input, "Both comparison roots must be directories.");
    }
    return normalized;
}

void validate_options(const FileFolderDiffOptions& options) {
    if (options.maximum_depth == 0U || options.maximum_depth > kFileFolderDiffHardMaximumDepth ||
        options.maximum_entries_per_tree == 0U ||
        options.maximum_entries_per_tree > kFileFolderDiffHardMaximumEntriesPerTree ||
        options.maximum_file_bytes == 0U || options.maximum_file_bytes > kFileFolderDiffHardMaximumFileBytes ||
        options.maximum_total_bytes == 0U || options.maximum_total_bytes > kFileFolderDiffHardMaximumTotalBytes ||
        options.maximum_rename_candidate_comparisons == 0U ||
        options.maximum_rename_candidate_comparisons > kFileFolderDiffHardMaximumRenameComparisons ||
        options.maximum_result_bytes < sizeof(FileFolderDiffReport) ||
        options.maximum_result_bytes > kFileFolderDiffHardMaximumResultBytes) {
        fail(OperationErrorCode::invalid_input, "File and folder diff limits are outside supported ranges.");
    }
}

struct EntryRecord {
    std::string relative_path;
    std::filesystem::path absolute_path;
    FileFolderDiffEntryType type{FileFolderDiffEntryType::other};
    std::uintmax_t size{};
    std::filesystem::file_time_type last_write_time{};
    std::filesystem::perms permissions{std::filesystem::perms::unknown};
    std::optional<std::filesystem::path> link_target;
};

struct TreeSnapshot {
    std::map<std::string, EntryRecord, std::less<>> entries;
    std::size_t files{};
    std::size_t directories{};
    std::size_t symbolic_links{};
};

struct DirectoryWork {
    std::filesystem::path absolute_path;
    std::string relative_path;
    std::size_t depth{};
};

void validate_no_link_components(const std::filesystem::path& path, std::stop_token cancellation) {
    std::filesystem::path current = path.root_path();
    for (const auto& component : path.relative_path()) {
        check_cancelled(cancellation);
        current /= component;
        std::error_code error;
        const auto status = std::filesystem::symlink_status(current, error);
        if (error) {
            fail(filesystem_error_code(error), "A path component changed during comparison.");
        }
        if (is_symlink_or_reparse(current, status)) {
            fail(OperationErrorCode::io_error, "A symlink or reparse point appeared during comparison.");
        }
    }
}

[[nodiscard]] TreeSnapshot collect_tree(const std::filesystem::path& root, const FileFolderDiffOptions& options,
                                        std::size_t& total_path_bytes, std::stop_token cancellation) {
    TreeSnapshot tree;
    std::vector<DirectoryWork> pending;
    pending.push_back(DirectoryWork{root, {}, 0U});
    std::size_t seen_entries = 0U;

    while (!pending.empty()) {
        check_cancelled(cancellation);
        DirectoryWork directory = std::move(pending.back());
        pending.pop_back();
        std::error_code error;
        const auto directory_status = std::filesystem::symlink_status(directory.absolute_path, error);
        if (error) {
            fail(filesystem_error_code(error), "A comparison directory changed during traversal.");
        }
        if (is_symlink_or_reparse(directory.absolute_path, directory_status) ||
            !std::filesystem::is_directory(directory_status)) {
            fail(OperationErrorCode::io_error, "A comparison directory changed type during traversal.");
        }
        std::filesystem::directory_iterator iterator(directory.absolute_path,
                                                     std::filesystem::directory_options::none, error);
        if (error) {
            fail(filesystem_error_code(error), "A comparison directory could not be enumerated.");
        }

        std::vector<std::filesystem::directory_entry> children;
        const std::filesystem::directory_iterator end;
        while (iterator != end) {
            check_cancelled(cancellation);
            if (seen_entries >= options.maximum_entries_per_tree) {
                fail(OperationErrorCode::invalid_input, "A directory tree exceeds the configured entry limit.");
            }
            const auto child_path = iterator->path();
            const std::size_t native_units = child_path.native().size();
            if (native_units > std::numeric_limits<std::size_t>::max() /
                                   sizeof(std::filesystem::path::value_type) ||
                !add_bounded(total_path_bytes,
                             native_units * sizeof(std::filesystem::path::value_type),
                             kHardMaximumTotalPathBytes)) {
                fail(OperationErrorCode::invalid_input, "Directory paths exceed the supported size limit.");
            }
            ++seen_entries;
            children.push_back(*iterator);
            iterator.increment(error);
            if (error) {
                fail(filesystem_error_code(error), "A comparison directory could not be read completely.");
            }
        }
        std::sort(children.begin(), children.end(), [](const auto& left, const auto& right) {
            const auto left_name = path_text(left.path().filename());
            const auto right_name = path_text(right.path().filename());
            if (left_name != right_name) {
                return left_name < right_name;
            }
            return left.path().native() < right.path().native();
        });

        std::vector<DirectoryWork> child_directories;
        child_directories.reserve(children.size());
        for (const auto& child : children) {
            check_cancelled(cancellation);
            const auto absolute_path = child.path();
            const std::string name = path_text(absolute_path.filename());
            if (name.empty() || name == "." || name == "..") {
                fail(OperationErrorCode::io_error, "A directory entry has an invalid relative name.");
            }
            std::string relative_path = directory.relative_path;
            if (!relative_path.empty()) {
                relative_path.push_back('/');
            }
            relative_path += name;
            if (relative_path.size() > kHardMaximumPathBytes ||
                !add_bounded(total_path_bytes, relative_path.size() + 1U, kHardMaximumTotalPathBytes)) {
                fail(OperationErrorCode::invalid_input, "Directory paths exceed the supported size limit.");
            }

            const auto status = child.symlink_status(error);
            if (error) {
                fail(filesystem_error_code(error), "A directory entry could not be inspected.");
            }
            EntryRecord record;
            record.relative_path = relative_path;
            record.absolute_path = absolute_path;
            if (is_symlink_or_reparse(absolute_path, status)) {
                record.type = FileFolderDiffEntryType::symbolic_link;
                record.link_target = std::filesystem::read_symlink(absolute_path, error);
                if (error) {
                    fail(filesystem_error_code(error), "A symbolic link target could not be inspected.");
                }
                ++tree.symbolic_links;
            } else if (std::filesystem::is_directory(status)) {
                record.type = FileFolderDiffEntryType::directory;
                record.permissions = status.permissions();
                record.last_write_time = std::filesystem::last_write_time(absolute_path, error);
                if (error) {
                    fail(filesystem_error_code(error), "Directory metadata could not be inspected.");
                }
                ++tree.directories;
                const std::size_t child_depth = directory.depth + 1U;
                if (child_depth > options.maximum_depth) {
                    fail(OperationErrorCode::invalid_input, "A directory tree exceeds the configured depth limit.");
                }
                child_directories.push_back(DirectoryWork{absolute_path, relative_path, child_depth});
            } else if (std::filesystem::is_regular_file(status)) {
                record.type = FileFolderDiffEntryType::file;
                record.permissions = status.permissions();
                record.size = std::filesystem::file_size(absolute_path, error);
                if (error) {
                    fail(filesystem_error_code(error), "File size could not be inspected.");
                }
                record.last_write_time = std::filesystem::last_write_time(absolute_path, error);
                if (error) {
                    fail(filesystem_error_code(error), "File metadata could not be inspected.");
                }
                ++tree.files;
            } else {
                record.type = FileFolderDiffEntryType::other;
            }

            const auto [unused, inserted] = tree.entries.emplace(relative_path, std::move(record));
            (void)unused;
            if (!inserted) {
                fail(OperationErrorCode::io_error, "Directory paths are not unique after normalization.");
            }
        }
        for (auto iterator = child_directories.rbegin(); iterator != child_directories.rend(); ++iterator) {
            pending.push_back(std::move(*iterator));
        }
    }
    return tree;
}

class ByteBudget final {
public:
    explicit ByteBudget(std::size_t maximum) : maximum_(maximum) {}

    void charge(std::size_t amount) {
        if (!add_bounded(used_, amount, maximum_)) {
            fail(OperationErrorCode::invalid_input, "Content reads exceed the configured byte limit.");
        }
    }

    [[nodiscard]] std::size_t used() const noexcept { return used_; }

    void ensure_can_charge(std::size_t amount) const {
        if (amount > maximum_ || used_ > maximum_ - amount) {
            fail(OperationErrorCode::invalid_input, "Content reads exceed the configured byte limit.");
        }
    }

private:
    std::size_t maximum_{};
    std::size_t used_{};
};

class FileReader final {
public:
    FileReader(const EntryRecord& entry, std::stop_token cancellation) : cancellation_(cancellation) {
        check_cancelled(cancellation_);
        validate_no_link_components(entry.absolute_path, cancellation_);
#if defined(_WIN32)
        handle_ = CreateFileW(entry.absolute_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN,
                              nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            fail(error == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied : OperationErrorCode::io_error,
                 "A regular file could not be opened safely.");
        }
        if (GetFileInformationByHandle(handle_, &initial_information_) == 0 ||
            (initial_information_.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) !=
                0U) {
            close();
            fail(OperationErrorCode::io_error, "A file changed type during comparison.");
        }
        const std::uint64_t size = (static_cast<std::uint64_t>(initial_information_.nFileSizeHigh) << 32U) |
                                   static_cast<std::uint64_t>(initial_information_.nFileSizeLow);
#else
        int flags = O_RDONLY;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
        descriptor_ = ::open(entry.absolute_path.c_str(), flags);
        if (descriptor_ < 0) {
            fail(errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied
                                                   : OperationErrorCode::io_error,
                 "A regular file could not be opened safely.");
        }
        if (::fstat(descriptor_, &initial_information_) != 0 || !S_ISREG(initial_information_.st_mode)) {
            close();
            fail(OperationErrorCode::io_error, "A file changed type during comparison.");
        }
        if (initial_information_.st_size < 0) {
            close();
            fail(OperationErrorCode::io_error, "A file has an invalid size.");
        }
        const auto size = static_cast<std::uint64_t>(initial_information_.st_size);
#endif
        if (size != entry.size) {
            close();
            fail(OperationErrorCode::io_error, "A file changed during comparison.");
        }
    }

    FileReader(const FileReader&) = delete;
    FileReader& operator=(const FileReader&) = delete;

    ~FileReader() { close(); }

    void read_exact(char* output, std::size_t amount, ByteBudget& budget) {
        std::size_t completed = 0U;
        while (completed < amount) {
            check_cancelled(cancellation_);
            const std::size_t request = std::min(amount - completed, kReadChunkBytes);
            budget.ensure_can_charge(request);
#if defined(_WIN32)
            DWORD bytes_read = 0U;
            const BOOL succeeded = ReadFile(handle_, output + completed, static_cast<DWORD>(request), &bytes_read,
                                             nullptr);
            if (succeeded == 0 || bytes_read == 0U) {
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
                fail(OperationErrorCode::io_error, "A file changed during comparison.");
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
            fail(OperationErrorCode::io_error, "A file changed during comparison.");
        }
#else
        struct stat current {};
        if (::fstat(descriptor_, &current) != 0 || current.st_dev != initial_information_.st_dev ||
            current.st_ino != initial_information_.st_ino || current.st_size != initial_information_.st_size ||
            current.st_mode != initial_information_.st_mode || current.st_mtime != initial_information_.st_mtime ||
            current.st_ctime != initial_information_.st_ctime) {
            fail(OperationErrorCode::io_error, "A file changed during comparison.");
        }
#if defined(__APPLE__)
        if (current.st_mtimespec.tv_nsec != initial_information_.st_mtimespec.tv_nsec ||
            current.st_ctimespec.tv_nsec != initial_information_.st_ctimespec.tv_nsec) {
            fail(OperationErrorCode::io_error, "A file changed during comparison.");
        }
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
        if (current.st_mtim.tv_nsec != initial_information_.st_mtim.tv_nsec ||
            current.st_ctim.tv_nsec != initial_information_.st_ctim.tv_nsec) {
            fail(OperationErrorCode::io_error, "A file changed during comparison.");
        }
#endif
#endif
    }

private:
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
#if defined(_WIN32)
    HANDLE handle_{INVALID_HANDLE_VALUE};
    BY_HANDLE_FILE_INFORMATION initial_information_{};
#else
    int descriptor_{-1};
    struct stat initial_information_ {};
#endif
};

struct Fingerprint {
    std::uint64_t first{14'695'981'039'346'656'037ULL};
    std::uint64_t second{0x9e3779b97f4a7c15ULL};

    void update(std::string_view bytes, std::stop_token cancellation) {
        for (std::size_t index = 0U; index < bytes.size(); ++index) {
            if ((index & (kHashCancellationStride - 1U)) == 0U) {
                check_cancelled(cancellation);
            }
            const auto value = static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[index]));
            first = (first ^ value) * 1'099'511'628'211ULL;
            second ^= value + 0x9e3779b97f4a7c15ULL + (second << 6U) + (second >> 2U);
            second = std::rotl(second, 17) * 0xbf58476d1ce4e5b9ULL;
        }
    }

    friend bool operator<(const Fingerprint& left, const Fingerprint& right) noexcept {
        return std::tie(left.first, left.second) < std::tie(right.first, right.second);
    }
};

[[nodiscard]] Fingerprint fingerprint_file(const EntryRecord& entry, ByteBudget& budget,
                                           std::stop_token cancellation) {
    FileReader reader(entry, cancellation);
    Fingerprint fingerprint;
    std::array<char, kReadChunkBytes> buffer{};
    std::uintmax_t remaining = entry.size;
    while (remaining != 0U) {
        check_cancelled(cancellation);
        const auto amount = static_cast<std::size_t>(std::min<std::uintmax_t>(remaining, buffer.size()));
        reader.read_exact(buffer.data(), amount, budget);
        fingerprint.update(std::string_view(buffer.data(), amount), cancellation);
        remaining -= amount;
    }
    reader.ensure_stable();
    return fingerprint;
}

[[nodiscard]] bool files_equal(const EntryRecord& left, const EntryRecord& right, ByteBudget& budget,
                               std::stop_token cancellation) {
    if (left.size != right.size) {
        return false;
    }
    FileReader left_reader(left, cancellation);
    FileReader right_reader(right, cancellation);
    std::array<char, kReadChunkBytes> left_buffer{};
    std::array<char, kReadChunkBytes> right_buffer{};
    std::uintmax_t remaining = left.size;
    while (remaining != 0U) {
        check_cancelled(cancellation);
        const auto amount = static_cast<std::size_t>(std::min<std::uintmax_t>(remaining, left_buffer.size()));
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

void ensure_readable_size(const EntryRecord& entry, const FileFolderDiffOptions& options) {
    if (entry.size > options.maximum_file_bytes || entry.size > std::numeric_limits<std::size_t>::max()) {
        fail(OperationErrorCode::invalid_input, "A file that must be compared exceeds the configured size limit.");
    }
}

[[nodiscard]] std::vector<FileFolderDiffMetadataField> metadata_changes(const EntryRecord& left,
                                                                        const EntryRecord& right) {
    std::vector<FileFolderDiffMetadataField> changes;
    if (left.type != right.type) {
        changes.push_back(FileFolderDiffMetadataField::entry_type);
        return changes;
    }
    if (left.type == FileFolderDiffEntryType::file) {
        if (left.size != right.size) {
            changes.push_back(FileFolderDiffMetadataField::size);
        }
        if (left.last_write_time != right.last_write_time) {
            changes.push_back(FileFolderDiffMetadataField::last_write_time);
        }
        if (left.permissions != right.permissions) {
            changes.push_back(FileFolderDiffMetadataField::permissions);
        }
    } else if (left.type == FileFolderDiffEntryType::directory) {
        if (left.last_write_time != right.last_write_time) {
            changes.push_back(FileFolderDiffMetadataField::last_write_time);
        }
        if (left.permissions != right.permissions) {
            changes.push_back(FileFolderDiffMetadataField::permissions);
        }
    } else if (left.type == FileFolderDiffEntryType::symbolic_link && left.link_target != right.link_target) {
        changes.push_back(FileFolderDiffMetadataField::link_target);
    }
    return changes;
}

[[nodiscard]] FileFolderDiffChange make_change(FileFolderDiffKind kind, const EntryRecord& left,
                                               const EntryRecord& right, bool contents_changed) {
    FileFolderDiffChange change;
    change.kind = kind;
    change.entry_type = right.type;
    change.path = right.relative_path;
    if (kind == FileFolderDiffKind::renamed) {
        change.previous_path = left.relative_path;
    }
    if (left.type != right.type) {
        change.previous_entry_type = left.type;
    }
    change.contents_changed = contents_changed;
    change.metadata_changes = metadata_changes(left, right);
    return change;
}

void append_change(FileFolderDiffReport& report, FileFolderDiffChange change,
                   const FileFolderDiffOptions& options, std::size_t& logical_bytes) {
    std::size_t next_bytes = logical_bytes;
    if (!add_bounded(next_bytes, sizeof(FileFolderDiffChange), options.maximum_result_bytes) ||
        !add_bounded(next_bytes, change.path.size() + 1U, options.maximum_result_bytes) ||
        (change.previous_path.has_value() &&
         !add_bounded(next_bytes, change.previous_path->size() + 1U, options.maximum_result_bytes)) ||
        change.metadata_changes.size() > options.maximum_result_bytes / sizeof(FileFolderDiffMetadataField) ||
        !add_bounded(next_bytes, change.metadata_changes.size() * sizeof(FileFolderDiffMetadataField),
                     options.maximum_result_bytes)) {
        fail(OperationErrorCode::invalid_input, "The file and folder diff exceeds the configured result limit.");
    }
    logical_bytes = next_bytes;
    report.changes.push_back(std::move(change));
}

void append_added_removed(FileFolderDiffReport& report, const TreeSnapshot& left, const TreeSnapshot& right,
                          const std::set<std::string, std::less<>>& renamed_left,
                          const std::set<std::string, std::less<>>& renamed_right,
                          const FileFolderDiffOptions& options, std::size_t& logical_bytes,
                          std::stop_token cancellation) {
    for (const auto& [path, entry] : left.entries) {
        check_cancelled(cancellation);
        if (!right.entries.contains(path) && !renamed_left.contains(path)) {
            FileFolderDiffChange change;
            change.kind = FileFolderDiffKind::removed;
            change.entry_type = entry.type;
            change.path = path;
            append_change(report, std::move(change), options, logical_bytes);
        }
    }
    for (const auto& [path, entry] : right.entries) {
        check_cancelled(cancellation);
        if (!left.entries.contains(path) && !renamed_right.contains(path)) {
            FileFolderDiffChange change;
            change.kind = FileFolderDiffKind::added;
            change.entry_type = entry.type;
            change.path = path;
            append_change(report, std::move(change), options, logical_bytes);
        }
    }
}

[[nodiscard]] bool change_less(const FileFolderDiffChange& left, const FileFolderDiffChange& right) {
    if (left.path != right.path) {
        return left.path < right.path;
    }
    if (left.previous_path != right.previous_path) {
        return left.previous_path < right.previous_path;
    }
    return static_cast<int>(left.kind) < static_cast<int>(right.kind);
}

void finalize_report(FileFolderDiffReport& report, const FileFolderDiffOptions& options) {
    std::sort(report.changes.begin(), report.changes.end(), change_less);
    std::size_t logical_bytes = sizeof(FileFolderDiffReport);
    if (report.changes.size() > options.maximum_result_bytes / sizeof(FileFolderDiffChange) ||
        !add_bounded(logical_bytes, report.changes.size() * sizeof(FileFolderDiffChange),
                     options.maximum_result_bytes)) {
        fail(OperationErrorCode::invalid_input, "The file and folder diff exceeds the configured result limit.");
    }
    for (const auto& change : report.changes) {
        switch (change.kind) {
        case FileFolderDiffKind::added: ++report.added_count; break;
        case FileFolderDiffKind::removed: ++report.removed_count; break;
        case FileFolderDiffKind::changed: ++report.changed_count; break;
        case FileFolderDiffKind::renamed: ++report.renamed_count; break;
        }
        if (!add_bounded(logical_bytes, change.path.size() + 1U, options.maximum_result_bytes) ||
            (change.previous_path.has_value() &&
             !add_bounded(logical_bytes, change.previous_path->size() + 1U, options.maximum_result_bytes)) ||
            change.metadata_changes.size() > options.maximum_result_bytes / sizeof(FileFolderDiffMetadataField) ||
            !add_bounded(logical_bytes, change.metadata_changes.size() * sizeof(FileFolderDiffMetadataField),
                         options.maximum_result_bytes)) {
            fail(OperationErrorCode::invalid_input, "The file and folder diff exceeds the configured result limit.");
        }
    }
    report.result_bytes = logical_bytes;
}

[[nodiscard]] FileFolderDiffReport compare_trees(const TreeSnapshot& left, const TreeSnapshot& right,
                                                 const FileFolderDiffOptions& options,
                                                 std::stop_token cancellation) {
    FileFolderDiffReport report;
    report.left_entry_count = left.entries.size();
    report.right_entry_count = right.entries.size();
    report.left_file_count = left.files;
    report.right_file_count = right.files;
    report.left_directory_count = left.directories;
    report.right_directory_count = right.directories;
    report.left_symbolic_link_count = left.symbolic_links;
    report.right_symbolic_link_count = right.symbolic_links;
    report.changes.reserve(std::min(left.entries.size() + right.entries.size(),
                                    options.maximum_result_bytes / sizeof(FileFolderDiffChange)));
    std::size_t logical_result_bytes = sizeof(FileFolderDiffReport);

    ByteBudget byte_budget(options.maximum_total_bytes);
    std::size_t rename_candidate_comparisons = 0U;
    for (const auto& [path, left_entry] : left.entries) {
        check_cancelled(cancellation);
        const auto right_it = right.entries.find(path);
        if (right_it == right.entries.end()) {
            continue;
        }
        const auto& right_entry = right_it->second;
        bool content_changed = left_entry.type != right_entry.type;
        if (left_entry.type == FileFolderDiffEntryType::file && right_entry.type == FileFolderDiffEntryType::file) {
            content_changed = left_entry.size != right_entry.size;
            if (!content_changed) {
                ensure_readable_size(left_entry, options);
                ensure_readable_size(right_entry, options);
                content_changed = !files_equal(left_entry, right_entry, byte_budget, cancellation);
            }
        }
        auto metadata = metadata_changes(left_entry, right_entry);
        if (content_changed || !metadata.empty()) {
            auto change = make_change(FileFolderDiffKind::changed, left_entry, right_entry, content_changed);
            change.metadata_changes = std::move(metadata);
            append_change(report, std::move(change), options, logical_result_bytes);
        }
    }

    // Exact-content file renames are matched after common paths are compared. Fingerprints are
    // temporary indexes only; every fingerprint match is verified against the source bytes.
    std::map<std::uintmax_t, std::vector<const EntryRecord*>> removed_by_size;
    std::map<std::uintmax_t, std::vector<const EntryRecord*>> added_by_size;
    for (const auto& [path, entry] : left.entries) {
        check_cancelled(cancellation);
        if (entry.type == FileFolderDiffEntryType::file && !right.entries.contains(path)) {
            removed_by_size[entry.size].push_back(&entry);
        }
    }
    for (const auto& [path, entry] : right.entries) {
        check_cancelled(cancellation);
        if (entry.type == FileFolderDiffEntryType::file && !left.entries.contains(path)) {
            added_by_size[entry.size].push_back(&entry);
        }
    }

    std::set<std::string, std::less<>> renamed_left;
    std::set<std::string, std::less<>> renamed_right;
    for (const auto& [size, removed] : removed_by_size) {
        check_cancelled(cancellation);
        const auto added_it = added_by_size.find(size);
        if (added_it == added_by_size.end()) {
            continue;
        }
        if (size > options.maximum_file_bytes || size > std::numeric_limits<std::size_t>::max()) {
            fail(OperationErrorCode::invalid_input,
                 "A possible renamed file exceeds the configured per-file size limit.");
        }

        std::map<Fingerprint, std::vector<const EntryRecord*>> removed_by_fingerprint;
        std::map<Fingerprint, std::vector<const EntryRecord*>> added_by_fingerprint;
        for (const auto* entry : removed) {
            check_cancelled(cancellation);
            removed_by_fingerprint[fingerprint_file(*entry, byte_budget, cancellation)].push_back(entry);
        }
        for (const auto* entry : added_it->second) {
            check_cancelled(cancellation);
            added_by_fingerprint[fingerprint_file(*entry, byte_budget, cancellation)].push_back(entry);
        }
        for (const auto& [fingerprint, old_candidates] : removed_by_fingerprint) {
            check_cancelled(cancellation);
            const auto new_candidates_it = added_by_fingerprint.find(fingerprint);
            if (new_candidates_it == added_by_fingerprint.end()) {
                continue;
            }
            std::vector<bool> matched_new(new_candidates_it->second.size(), false);
            for (const auto* old_entry : old_candidates) {
                check_cancelled(cancellation);
                std::size_t first_unmatched = 0U;
                while (first_unmatched < matched_new.size() && matched_new[first_unmatched]) {
                    ++first_unmatched;
                }
                bool matched_old = false;
                const auto try_candidate = [&](std::size_t candidate) {
                    if (rename_candidate_comparisons >= options.maximum_rename_candidate_comparisons) {
                        fail(OperationErrorCode::invalid_input,
                             "Rename analysis exceeds the configured candidate comparison limit.");
                    }
                    ++rename_candidate_comparisons;
                    const auto* new_entry = new_candidates_it->second[candidate];
                    if (!files_equal(*old_entry, *new_entry, byte_budget, cancellation)) {
                        return false;
                    }
                    matched_new[candidate] = true;
                    renamed_left.insert(old_entry->relative_path);
                    renamed_right.insert(new_entry->relative_path);
                    append_change(report,
                                  make_change(FileFolderDiffKind::renamed, *old_entry, *new_entry, false), options,
                                  logical_result_bytes);
                    return true;
                };
                if (first_unmatched < matched_new.size() && try_candidate(first_unmatched)) {
                    matched_old = true;
                }
                if (matched_old) {
                    continue;
                }
                for (std::size_t candidate = 0U; candidate < new_candidates_it->second.size(); ++candidate) {
                    if (matched_new[candidate]) {
                        continue;
                    }
                    if (candidate == first_unmatched) {
                        continue;
                    }
                    if (try_candidate(candidate)) {
                        matched_old = true;
                        break;
                    }
                }
            }
        }
    }

    append_added_removed(report, left, right, renamed_left, renamed_right, options, logical_result_bytes,
                         cancellation);
    report.content_bytes_read = byte_budget.used();
    report.rename_candidate_comparisons = rename_candidate_comparisons;
    finalize_report(report, options);
    return report;
}

} // namespace

OperationResult<FileFolderDiffReport> compare_file_folder_trees(const std::filesystem::path& left_root,
                                                                 const std::filesystem::path& right_root,
                                                                 const FileFolderDiffOptions& options,
                                                                 std::stop_token cancellation) {
    try {
        validate_options(options);
        check_cancelled(cancellation);
        const auto normalized_left = normalized_root(left_root, cancellation);
        const auto normalized_right = normalized_root(right_root, cancellation);
        std::size_t total_path_bytes = 0U;
        const auto left = collect_tree(normalized_left, options, total_path_bytes, cancellation);
        const auto right = collect_tree(normalized_right, options, total_path_bytes, cancellation);
        check_cancelled(cancellation);
        return compare_trees(left, right, options, cancellation);
    } catch (const Cancelled&) {
        return OperationError{OperationErrorCode::cancelled, "File and folder comparison was cancelled."};
    } catch (const DiffFailure& error) {
        return OperationError{error.code, error.message};
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error, "Insufficient memory for file and folder comparison."};
    } catch (const std::exception&) {
        return OperationError{OperationErrorCode::internal_error, "File and folder comparison failed unexpectedly."};
    }
}

std::string_view to_string(FileFolderDiffKind kind) noexcept {
    switch (kind) {
    case FileFolderDiffKind::added: return "added";
    case FileFolderDiffKind::removed: return "removed";
    case FileFolderDiffKind::changed: return "changed";
    case FileFolderDiffKind::renamed: return "renamed";
    }
    return "unknown";
}

std::string_view to_string(FileFolderDiffEntryType type) noexcept {
    switch (type) {
    case FileFolderDiffEntryType::file: return "file";
    case FileFolderDiffEntryType::directory: return "directory";
    case FileFolderDiffEntryType::symbolic_link: return "symbolic_link";
    case FileFolderDiffEntryType::other: return "other";
    }
    return "unknown";
}

std::string_view to_string(FileFolderDiffMetadataField field) noexcept {
    switch (field) {
    case FileFolderDiffMetadataField::entry_type: return "entry_type";
    case FileFolderDiffMetadataField::size: return "size";
    case FileFolderDiffMetadataField::last_write_time: return "last_write_time";
    case FileFolderDiffMetadataField::permissions: return "permissions";
    case FileFolderDiffMetadataField::link_target: return "link_target";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
