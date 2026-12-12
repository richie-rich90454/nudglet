// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/drive_preflight.h"
#include "nudglet/diagnostics/filename_portability_resolver.h"
#include "nudglet/utility/utf8.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <limits>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#elif defined(__APPLE__) || defined(__linux__)
#include <cerrno>
#include <fcntl.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#if defined(__APPLE__)
#include <sys/attr.h>
#include <sys/mount.h>
#else
#include <sys/statfs.h>
#endif
#include <sys/types.h>
#include <sys/xattr.h>
#if defined(__APPLE__)
#include <sys/acl.h>
#include <unistd.h>
#elif defined(__linux__)
#include <linux/fs.h>
#include <linux/magic.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif
#endif

namespace nudglet::diagnostics {
namespace {

[[nodiscard]] bool uses_windows_filename_rules(DriveTarget target) noexcept {
    return target == DriveTarget::windows || target == DriveTarget::fat32;
}

[[nodiscard]] std::size_t utf16_code_unit_count(std::string_view text) noexcept {
    std::size_t count = 0;
    for (std::size_t index = 0; index < text.size(); ++index) {
        const auto byte = static_cast<unsigned char>(text[index]);
        if (byte < 0x80U) {
            ++count;
        } else if (byte >= 0xF0U && byte <= 0xF4U && index + 3 < text.size() &&
                   (static_cast<unsigned char>(text[index + 1]) & 0xC0U) == 0x80U &&
                   (static_cast<unsigned char>(text[index + 2]) & 0xC0U) == 0x80U &&
                   (static_cast<unsigned char>(text[index + 3]) & 0xC0U) == 0x80U &&
                   (byte != 0xF0U || static_cast<unsigned char>(text[index + 1]) >= 0x90U) &&
                   (byte != 0xF4U || static_cast<unsigned char>(text[index + 1]) <= 0x8FU)) {
            count += 2;
            index += 3;
        } else if (byte >= 0xE0U && byte <= 0xEFU && index + 2 < text.size() &&
                   (static_cast<unsigned char>(text[index + 1]) & 0xC0U) == 0x80U &&
                   (static_cast<unsigned char>(text[index + 2]) & 0xC0U) == 0x80U &&
                   (byte != 0xE0U || static_cast<unsigned char>(text[index + 1]) >= 0xA0U) &&
                   (byte != 0xEDU || static_cast<unsigned char>(text[index + 1]) <= 0x9FU)) {
            ++count;
            index += 2;
        } else if (byte >= 0xC2U && byte <= 0xDFU && index + 1 < text.size() &&
                   (static_cast<unsigned char>(text[index + 1]) & 0xC0U) == 0x80U) {
            ++count;
            ++index;
        } else {
            // Count malformed bytes conservatively as replacement characters.
            ++count;
        }
    }
    return count;
}

[[nodiscard]] std::size_t path_length(const std::filesystem::path& path, DriveTarget target) {
    const auto text = utility::to_utf8(path.generic_u8string());
    if (target == DriveTarget::windows || target == DriveTarget::fat32) {
        return utf16_code_unit_count(text);
    }
    return text.size();
}

[[nodiscard]] std::string lowercase_ascii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char character) {
        if (character >= 'A' && character <= 'Z') {
            return static_cast<char>(character - 'A' + 'a');
        }
        return static_cast<char>(character);
    });
    return value;
}

[[nodiscard]] bool is_reserved_windows_device_name(std::string name) {
    const auto dot = name.find('.');
    if (dot != std::string::npos) {
        name.resize(dot);
    }
    while (!name.empty() && (name.back() == '.' || name.back() == ' ')) {
        name.pop_back();
    }
    name = lowercase_ascii(std::move(name));

    if (name == "con" || name == "prn" || name == "aux" || name == "nul") {
        return true;
    }
    if (name.size() == 4 && (name.starts_with("com") || name.starts_with("lpt"))) {
        return name[3] >= '1' && name[3] <= '9';
    }
    return false;
}

[[nodiscard]] bool contains_windows_invalid_character(std::string_view name) noexcept {
    return std::any_of(name.begin(), name.end(), [](unsigned char character) {
        return character < 0x20U || character == '<' || character == '>' || character == ':' ||
               character == '"' || character == '|' || character == '?' || character == '*' ||
               character == '\\' || character == '/';
    });
}

[[nodiscard]] std::size_t default_path_limit(DriveTarget target) noexcept {
    switch (target) {
    case DriveTarget::windows:
        return 240;
    case DriveTarget::macos:
        return 1024;
    case DriveTarget::linux:
        return 4096;
    case DriveTarget::fat32:
        return 260;
    }
    return 240;
}

void add_issue(DrivePreflightReport& report, const DrivePreflightOptions& options,
               DrivePreflightIssue issue) {
    if (report.issues.size() < options.max_issues) {
        report.issues.push_back(std::move(issue));
    } else {
        report.issues_truncated = true;
    }
}

[[nodiscard]] std::string relative_path_text(const std::filesystem::path& path) {
    return utility::to_utf8(path.generic_u8string());
}

[[nodiscard]] std::size_t path_depth(const std::filesystem::path& path) {
    return static_cast<std::size_t>(std::distance(path.begin(), path.end()));
}

[[nodiscard]] bool is_reparse_point(const std::filesystem::path& path) noexcept {
#if defined(_WIN32)
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] bool valid_target(DriveTarget target) noexcept {
    switch (target) {
    case DriveTarget::windows:
    case DriveTarget::macos:
    case DriveTarget::linux:
    case DriveTarget::fat32:
        return true;
    }
    return false;
}

[[nodiscard]] bool validate_options(const DrivePreflightOptions& options) noexcept {
    return valid_target(options.target) &&
           (options.destination_path.empty() ||
            options.destination_path.native().size() <= kDrivePreflightMaximumPathBytes) &&
           options.max_component_length != 0U &&
           options.max_component_length <= kDrivePreflightMaximumComponentLength &&
           options.max_path_length <= kDrivePreflightMaximumPathBytes && options.max_issues != 0U &&
           options.max_issues <= kDrivePreflightMaximumIssues &&
           options.max_collision_entries <= kDrivePreflightMaximumCollisionEntries &&
           options.max_entries != 0U && options.max_entries <= kDrivePreflightMaximumEntries &&
           options.max_depth != 0U && options.max_depth <= kDrivePreflightMaximumDepth &&
           options.max_relative_path_bytes != 0U &&
           options.max_relative_path_bytes <= kDrivePreflightMaximumPathBytes &&
           options.max_total_path_bytes != 0U &&
           options.max_total_path_bytes <= kDrivePreflightMaximumTotalPathBytes;
}

[[nodiscard]] bool has_nonportable_posix_permissions(const std::filesystem::path& path,
                                                     std::error_code& ec) {
#if !defined(_WIN32)
    const auto status = std::filesystem::status(path, ec);
    if (ec) return false;
    const auto value = status.permissions();
    constexpr std::array<std::filesystem::perms, 3U> read_bits{
        std::filesystem::perms::owner_read, std::filesystem::perms::group_read,
        std::filesystem::perms::others_read};
    constexpr std::array<std::filesystem::perms, 3U> write_bits{
        std::filesystem::perms::owner_write, std::filesystem::perms::group_write,
        std::filesystem::perms::others_write};
    constexpr std::array<std::filesystem::perms, 3U> execute_bits{
        std::filesystem::perms::owner_exec, std::filesystem::perms::group_exec,
        std::filesystem::perms::others_exec};
    const auto differs = [value](const auto& bits) {
        const bool first = (value & bits[0]) != std::filesystem::perms::none;
        return std::any_of(bits.begin() + 1, bits.end(), [value, first](auto bit) {
            return ((value & bit) != std::filesystem::perms::none) != first;
        });
    };
    return differs(read_bits) || differs(write_bits) || differs(execute_bits) ||
           (value & (std::filesystem::perms::owner_exec | std::filesystem::perms::group_exec |
                     std::filesystem::perms::others_exec)) != std::filesystem::perms::none;
#else
    (void)path;
    ec.clear();
    return false;
#endif
}

enum class MetadataPortability { compatible, unsupported, unavailable };

[[nodiscard]] MetadataPortability inspect_extra_metadata(const std::filesystem::path& path,
                                                         DriveTarget target) noexcept {
#if defined(_WIN32)
    if (target == DriveTarget::windows) return MetadataPortability::compatible;
    WIN32_FIND_STREAM_DATA stream{};
    const HANDLE handle = FindFirstStreamW(path.c_str(), FindStreamInfoStandard, &stream, 0U);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        if (code == ERROR_HANDLE_EOF || code == ERROR_INVALID_FUNCTION || code == ERROR_NOT_SUPPORTED) {
            return MetadataPortability::compatible;
        }
        return MetadataPortability::unavailable;
    }
    bool has_named_stream = false;
    do {
        if (std::wstring_view{stream.cStreamName} != L"::$DATA") {
            has_named_stream = true;
            break;
        }
    } while (FindNextStreamW(handle, &stream));
    FindClose(handle);
    return has_named_stream ? MetadataPortability::unsupported : MetadataPortability::compatible;
#elif defined(__APPLE__)
    if (target != DriveTarget::windows && target != DriveTarget::fat32) {
        return MetadataPortability::compatible;
    }
    const auto size = listxattr(path.c_str(), nullptr, 0U, XATTR_NOFOLLOW);
    if (size > 0) return MetadataPortability::unsupported;
    if (size == 0 || errno == ENOTSUP || errno == EOPNOTSUPP) return MetadataPortability::compatible;
    return MetadataPortability::unavailable;
#elif defined(__linux__)
    if (target != DriveTarget::windows && target != DriveTarget::fat32) {
        return MetadataPortability::compatible;
    }
    const auto size = llistxattr(path.c_str(), nullptr, 0U);
    if (size > 0) return MetadataPortability::unsupported;
    if (size == 0 || errno == ENOTSUP || errno == EOPNOTSUPP) return MetadataPortability::compatible;
    return MetadataPortability::unavailable;
#else
    (void)path;
    (void)target;
    return MetadataPortability::unavailable;
#endif
}

[[nodiscard]] bool is_sparse_file(const std::filesystem::path& path, std::error_code& ec) noexcept {
#if defined(_WIN32)
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        ec = std::error_code(static_cast<int>(GetLastError()), std::system_category());
        return false;
    }
    ec.clear();
    return (attributes & FILE_ATTRIBUTE_SPARSE_FILE) != 0U;
#elif defined(__APPLE__) || defined(__linux__)
    struct stat metadata {};
    if (::stat(path.c_str(), &metadata) != 0) {
        ec = std::error_code(errno, std::generic_category());
        return false;
    }
    ec.clear();
    return S_ISREG(metadata.st_mode) && metadata.st_size > 0 &&
           static_cast<std::uintmax_t>(metadata.st_blocks) * 512U <
               static_cast<std::uintmax_t>(metadata.st_size);
#else
    (void)path;
    ec.clear();
    return false;
#endif
}

void add_feature_observation(DriveFilesystemEvidence& evidence, std::string name,
                             DriveFeatureState state, std::string detail) {
    evidence.features.push_back({std::move(name), state, std::move(detail)});
}

void add_limitation_once(DrivePreflightReport& report, std::string limitation) {
    if (std::find(report.limitations.begin(), report.limitations.end(), limitation) ==
        report.limitations.end()) {
        report.limitations.push_back(std::move(limitation));
    }
}

[[nodiscard]] DriveFilesystemEvidence inspect_source_filesystem(const std::filesystem::path& root) {
    DriveFilesystemEvidence evidence;
    add_feature_observation(evidence, "source_case_sensitivity", DriveFeatureState::unknown,
                            "The active case-sensitivity setting is not inferred from filesystem type alone.");
    add_feature_observation(evidence, "destination_volume_features", DriveFeatureState::unknown,
                            "The target profile does not identify a mounted destination volume to inspect.");
#if defined(_WIN32)
    std::array<wchar_t, MAX_PATH> volume_path{};
    if (GetVolumePathNameW(root.c_str(), volume_path.data(), static_cast<DWORD>(volume_path.size())) == 0U) {
        add_feature_observation(evidence, "source_volume_capabilities", DriveFeatureState::unknown,
                                "The source volume capability flags could not be read.");
        return evidence;
    }
    std::array<wchar_t, 64U> filesystem_name{};
    DWORD maximum_component_length = 0U;
    DWORD volume_flags = 0U;
    if (GetVolumeInformationW(volume_path.data(), nullptr, 0U, nullptr, &maximum_component_length,
                              &volume_flags, filesystem_name.data(),
                              static_cast<DWORD>(filesystem_name.size())) == 0U) {
        add_feature_observation(evidence, "source_volume_capabilities", DriveFeatureState::unknown,
                                "The source volume capability flags could not be read.");
        return evidence;
    }
    const int utf8_length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, filesystem_name.data(), -1,
                                                nullptr, 0, nullptr, nullptr);
    if (utf8_length > 1) {
        std::string encoded(static_cast<std::size_t>(utf8_length), '\0');
        (void)WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, filesystem_name.data(), -1,
                                  encoded.data(), utf8_length, nullptr, nullptr);
        encoded.resize(static_cast<std::size_t>(utf8_length - 1));
        evidence.filesystem_type = std::move(encoded);
        evidence.filesystem_type_known = true;
    }
    const auto flag = [&evidence, volume_flags](std::string name, DWORD mask, std::string detail) {
        add_feature_observation(evidence, std::move(name),
                                (volume_flags & mask) != 0U ? DriveFeatureState::present
                                                            : DriveFeatureState::absent,
                                std::move(detail));
    };
    flag("case_sensitive_search_supported", FILE_CASE_SENSITIVE_SEARCH,
         "Reports whether the source volume supports case-sensitive lookup, not whether this directory uses it.");
    flag("case_sensitive_directories_supported", FILE_SUPPORTS_CASE_SENSITIVE_DIRS,
         "Reports whether the source volume supports per-directory case-sensitive settings.");
    flag("case_preserved_names", FILE_CASE_PRESERVED_NAMES,
         "Reports whether the source volume preserves filename letter case.");
    flag("persistent_acls", FILE_PERSISTENT_ACLS,
         "Reports whether the source volume supports persistent access-control lists.");
    flag("named_data_streams", FILE_NAMED_STREAMS, "Reports source-volume support for named data streams.");
    flag("sparse_files", FILE_SUPPORTS_SPARSE_FILES, "Reports source-volume support for sparse files.");
    flag("hard_links", FILE_SUPPORTS_HARD_LINKS, "Reports source-volume support for hard links.");
    flag("reparse_points", FILE_SUPPORTS_REPARSE_POINTS,
         "Reports source-volume support for Windows reparse points.");
    flag("extended_attributes", FILE_SUPPORTS_EXTENDED_ATTRIBUTES,
         "Reports source-volume support for extended attributes.");
    flag("file_compression", FILE_FILE_COMPRESSION,
         "Reports source-volume support for filesystem compression.");
    flag("file_encryption", FILE_SUPPORTS_ENCRYPTION,
         "Reports source-volume support for filesystem encryption.");
    flag("read_only_volume", FILE_READ_ONLY_VOLUME, "Reports whether the source volume is read-only.");
    add_feature_observation(evidence, "maximum_component_units", DriveFeatureState::present,
                            "The source volume reports a maximum component length of " +
                                std::to_string(maximum_component_length) + " UTF-16 units.");
#elif defined(__APPLE__) || defined(__linux__)
    struct statfs filesystem_metadata {};
    if (::statfs(root.c_str(), &filesystem_metadata) != 0) {
        add_feature_observation(evidence, "source_filesystem_type", DriveFeatureState::unknown,
                                "The source filesystem type could not be read.");
        add_feature_observation(evidence, "source_read_only", DriveFeatureState::unknown,
                                "The source mount's read-only state could not be read.");
        return evidence;
    }
#if defined(__APPLE__)
    evidence.filesystem_type = filesystem_metadata.f_fstypename;
    evidence.filesystem_type_known = !evidence.filesystem_type.empty();
#else
    const auto type = static_cast<unsigned long>(filesystem_metadata.f_type);
    bool known_type = false;
#ifdef EXT4_SUPER_MAGIC
    if (type == static_cast<unsigned long>(EXT4_SUPER_MAGIC)) {
        evidence.filesystem_type = "ext4";
        known_type = true;
    }
#endif
#ifdef XFS_SUPER_MAGIC
    if (!known_type && type == static_cast<unsigned long>(XFS_SUPER_MAGIC)) {
        evidence.filesystem_type = "xfs";
        known_type = true;
    }
#endif
#ifdef BTRFS_SUPER_MAGIC
    if (!known_type && type == static_cast<unsigned long>(BTRFS_SUPER_MAGIC)) {
        evidence.filesystem_type = "btrfs";
        known_type = true;
    }
#endif
#ifdef TMPFS_MAGIC
    if (!known_type && type == static_cast<unsigned long>(TMPFS_MAGIC)) {
        evidence.filesystem_type = "tmpfs";
        known_type = true;
    }
#endif
#ifdef NFS_SUPER_MAGIC
    if (!known_type && type == static_cast<unsigned long>(NFS_SUPER_MAGIC)) {
        evidence.filesystem_type = "nfs";
        known_type = true;
    }
#endif
#ifdef CIFS_MAGIC_NUMBER
    if (!known_type && type == static_cast<unsigned long>(CIFS_MAGIC_NUMBER)) {
        evidence.filesystem_type = "cifs";
        known_type = true;
    }
#endif
#ifdef OVERLAYFS_SUPER_MAGIC
    if (!known_type && type == static_cast<unsigned long>(OVERLAYFS_SUPER_MAGIC)) {
        evidence.filesystem_type = "overlay";
        known_type = true;
    }
#endif
#ifdef FUSE_SUPER_MAGIC
    if (!known_type && type == static_cast<unsigned long>(FUSE_SUPER_MAGIC)) {
        evidence.filesystem_type = "fuse";
        known_type = true;
    }
#endif
    if (!known_type) evidence.filesystem_type = "other-linux-filesystem";
    evidence.filesystem_type_known = true;
#endif
    struct statvfs mount_metadata {};
    if (::statvfs(root.c_str(), &mount_metadata) == 0) {
        add_feature_observation(evidence, "source_read_only",
                                (mount_metadata.f_flag & ST_RDONLY) != 0U ? DriveFeatureState::present
                                                                         : DriveFeatureState::absent,
                                "Reports whether the source mount is read-only.");
    } else {
        add_feature_observation(evidence, "source_read_only", DriveFeatureState::unknown,
                                "The source mount's read-only state could not be read.");
    }
#else
    add_feature_observation(evidence, "source_filesystem_type", DriveFeatureState::unknown,
                            "This platform does not expose source filesystem capability inspection.");
#endif
    return evidence;
}

[[nodiscard]] std::string linux_filesystem_name(unsigned long type) {
#if defined(__linux__)
#ifdef EXT4_SUPER_MAGIC
    if (type == static_cast<unsigned long>(EXT4_SUPER_MAGIC)) return "ext4";
#endif
#ifdef XFS_SUPER_MAGIC
    if (type == static_cast<unsigned long>(XFS_SUPER_MAGIC)) return "xfs";
#endif
#ifdef BTRFS_SUPER_MAGIC
    if (type == static_cast<unsigned long>(BTRFS_SUPER_MAGIC)) return "btrfs";
#endif
#ifdef TMPFS_MAGIC
    if (type == static_cast<unsigned long>(TMPFS_MAGIC)) return "tmpfs";
#endif
#ifdef NFS_SUPER_MAGIC
    if (type == static_cast<unsigned long>(NFS_SUPER_MAGIC)) return "nfs";
#endif
#ifdef CIFS_MAGIC_NUMBER
    if (type == static_cast<unsigned long>(CIFS_MAGIC_NUMBER)) return "cifs";
#endif
#ifdef OVERLAYFS_SUPER_MAGIC
    if (type == static_cast<unsigned long>(OVERLAYFS_SUPER_MAGIC)) return "overlay";
#endif
#ifdef FUSE_SUPER_MAGIC
    if (type == static_cast<unsigned long>(FUSE_SUPER_MAGIC)) return "fuse";
#endif
#else
    (void)type;
#endif
    return "other-linux-filesystem";
}

#if !defined(_WIN32) && (defined(__APPLE__) || defined(__linux__))
[[nodiscard]] int open_destination_directory_without_symlinks(const std::filesystem::path& path) {
    if (path.empty()) return -1;
    std::error_code error;
    const auto absolute_path = path.is_absolute() ? path : std::filesystem::current_path(error) / path;
    if (error || !absolute_path.is_absolute()) return -1;

    const int directory_flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
    int current = ::open(absolute_path.root_path().c_str(), directory_flags);
    if (current < 0) return -1;
    for (const auto& component : absolute_path.relative_path()) {
        if (component.empty() || component == ".") continue;
        if (component == "..") {
            (void)::close(current);
            return -1;
        }
        const int next = ::openat(current, component.c_str(), directory_flags | O_NOFOLLOW);
        const int saved_error = errno;
        (void)::close(current);
        if (next < 0) {
            errno = saved_error;
            return -1;
        }
        current = next;
    }
    return current;
}
#endif

[[nodiscard]] DriveFilesystemEvidence inspect_destination_filesystem(const std::filesystem::path& path) {
    DriveFilesystemEvidence evidence;
    add_feature_observation(evidence, "destination_volume", DriveFeatureState::unknown,
                            "The selected path could not be safely opened as an existing directory.");
    add_feature_observation(evidence, "destination_read_only", DriveFeatureState::unknown,
                            "Destination mount writability could not be determined.");
    add_feature_observation(evidence, "destination_maximum_component_length", DriveFeatureState::unknown,
                            "The destination filesystem did not provide a component-length limit.");
#if defined(_WIN32)
    add_feature_observation(evidence,
                            std::string(kDrivePreflightDestinationActiveCaseSensitiveDirectory),
                            DriveFeatureState::unknown,
                            "Windows FileCaseSensitiveInfo has not produced an active case-mode result for this directory.");
#else
    add_feature_observation(evidence,
                            std::string(kDrivePreflightDestinationActiveCaseSensitiveDirectory),
                            DriveFeatureState::unknown,
                            "This platform does not expose Windows FileCaseSensitiveInfo semantics for the selected directory.");
#endif

#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                nullptr);
    if (handle == INVALID_HANDLE_VALUE) return evidence;

    FILE_ATTRIBUTE_TAG_INFO attribute_info{};
    if (GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &attribute_info,
                                     sizeof(attribute_info)) == 0 ||
        (attribute_info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0U ||
        (attribute_info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U) {
        CloseHandle(handle);
        return evidence;
    }
    evidence.features[0].state = DriveFeatureState::present;
    evidence.features[0].detail = "The explicitly selected existing directory was opened without following a final reparse point.";

    const DWORD final_path_length = GetFinalPathNameByHandleW(handle, nullptr, 0U, FILE_NAME_NORMALIZED);
    if (final_path_length == 0U || final_path_length > 32768U) {
        CloseHandle(handle);
        return evidence;
    }
    std::wstring final_path(static_cast<std::size_t>(final_path_length) + 1U, L'\0');
    const DWORD final_path_written = GetFinalPathNameByHandleW(handle, final_path.data(),
                                                               static_cast<DWORD>(final_path.size()),
                                                               FILE_NAME_NORMALIZED);
    if (final_path_written == 0U || final_path_written >= final_path.size()) {
        CloseHandle(handle);
        return evidence;
    }
    final_path.resize(final_path_written);

    std::array<wchar_t, 32768U> volume_path{};
    if (GetVolumePathNameW(final_path.c_str(), volume_path.data(),
                           static_cast<DWORD>(volume_path.size())) != 0U) {
        std::array<wchar_t, 64U> filesystem_name{};
        DWORD maximum_component_length = 0U;
        DWORD volume_flags = 0U;
        if (GetVolumeInformationW(volume_path.data(), nullptr, 0U, nullptr, &maximum_component_length,
                                  &volume_flags, filesystem_name.data(),
                                  static_cast<DWORD>(filesystem_name.size())) != 0U) {
            const int utf8_length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
                                                        filesystem_name.data(), -1, nullptr, 0,
                                                        nullptr, nullptr);
            if (utf8_length > 1) {
                std::string encoded(static_cast<std::size_t>(utf8_length), '\0');
                if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, filesystem_name.data(), -1,
                                        encoded.data(), utf8_length, nullptr, nullptr) > 0) {
                    encoded.resize(static_cast<std::size_t>(utf8_length - 1));
                    evidence.filesystem_type = std::move(encoded);
                    evidence.filesystem_type_known = true;
                }
            }
            evidence.features[1].state = (volume_flags & FILE_READ_ONLY_VOLUME) != 0U
                                             ? DriveFeatureState::present : DriveFeatureState::absent;
            evidence.features[1].detail = "Reports the read-only flag for the selected destination volume.";
            evidence.features[2].state = DriveFeatureState::present;
            evidence.features[2].detail = "The destination volume reports a maximum component length of " +
                                          std::to_string(maximum_component_length) + " UTF-16 units.";
            const auto flag = [&evidence, volume_flags](std::string name, DWORD mask, std::string detail) {
                add_feature_observation(evidence, std::move(name),
                                        (volume_flags & mask) != 0U ? DriveFeatureState::present
                                                                    : DriveFeatureState::absent,
                                        std::move(detail));
            };
            flag("destination_case_sensitive_search_supported", FILE_CASE_SENSITIVE_SEARCH,
                 "Reports whether the destination volume supports case-sensitive lookup.");
            flag("destination_case_sensitive_directories_supported", FILE_SUPPORTS_CASE_SENSITIVE_DIRS,
                 "Reports whether the destination volume supports per-directory case-sensitive mode.");
            flag("destination_case_preserved_names", FILE_CASE_PRESERVED_NAMES,
                 "Reports whether the destination volume preserves filename letter case.");
            flag("destination_persistent_acls", FILE_PERSISTENT_ACLS,
                 "Reports whether the destination volume supports persistent access-control lists.");
            flag("destination_named_data_streams", FILE_NAMED_STREAMS,
                 "Reports whether the destination volume supports named data streams.");
            flag("destination_sparse_files", FILE_SUPPORTS_SPARSE_FILES,
                 "Reports whether the destination volume supports sparse files.");
            flag("destination_hard_links", FILE_SUPPORTS_HARD_LINKS,
                 "Reports whether the destination volume supports hard links.");
            flag("destination_reparse_points", FILE_SUPPORTS_REPARSE_POINTS,
                 "Reports whether the destination volume supports reparse points.");
            flag("destination_extended_attributes", FILE_SUPPORTS_EXTENDED_ATTRIBUTES,
                 "Reports whether the destination volume supports extended attributes.");
            flag("destination_file_compression", FILE_FILE_COMPRESSION,
                 "Reports whether the destination volume supports filesystem compression.");
            flag("destination_file_encryption", FILE_SUPPORTS_ENCRYPTION,
                 "Reports whether the destination volume supports filesystem encryption.");
        }
    }

    struct CaseSensitiveInfo {
        ULONG flags;
    } case_info{};
    constexpr auto file_case_sensitive_info_class = static_cast<FILE_INFO_BY_HANDLE_CLASS>(23);
    const auto case_sensitive_feature = std::find_if(
        evidence.features.begin(), evidence.features.end(), [](const auto& feature) {
            return feature.name == kDrivePreflightDestinationActiveCaseSensitiveDirectory;
        });
    if (GetFileInformationByHandleEx(handle, file_case_sensitive_info_class, &case_info,
                                     sizeof(case_info)) != 0) {
        if (case_sensitive_feature != evidence.features.end()) {
            case_sensitive_feature->state = (case_info.flags & 0x00000001UL) != 0U
                                                ? DriveFeatureState::present : DriveFeatureState::absent;
            case_sensitive_feature->detail = "Windows FileCaseSensitiveInfo reported the selected destination directory's active case-sensitive mode from its open handle.";
        }
    } else if (case_sensitive_feature != evidence.features.end()) {
        const DWORD error = GetLastError();
        const bool unsupported = error == ERROR_INVALID_FUNCTION || error == ERROR_NOT_SUPPORTED ||
                                 error == ERROR_CALL_NOT_IMPLEMENTED || error == ERROR_INVALID_PARAMETER;
        case_sensitive_feature->state = unsupported ? DriveFeatureState::unsupported
                                                    : DriveFeatureState::unknown;
        case_sensitive_feature->detail = unsupported
            ? "Windows FileCaseSensitiveInfo is unavailable or unsupported for the selected directory handle."
            : "Windows FileCaseSensitiveInfo could not determine the selected directory's active case mode.";
    }
    CloseHandle(handle);
#elif defined(__APPLE__) || defined(__linux__)
    const int descriptor = open_destination_directory_without_symlinks(path);
    if (descriptor < 0) return evidence;
    struct stat directory_metadata {};
    if (::fstat(descriptor, &directory_metadata) != 0 || !S_ISDIR(directory_metadata.st_mode)) {
        (void)::close(descriptor);
        return evidence;
    }
    evidence.features[0].state = DriveFeatureState::present;
    evidence.features[0].detail = "The selected existing directory was opened one component at a time without following symbolic links.";

    struct statfs filesystem_metadata {};
    if (::fstatfs(descriptor, &filesystem_metadata) == 0) {
#if defined(__APPLE__)
        std::size_t name_length = 0U;
        while (name_length < sizeof(filesystem_metadata.f_fstypename) &&
               filesystem_metadata.f_fstypename[name_length] != '\0') ++name_length;
        evidence.filesystem_type.assign(filesystem_metadata.f_fstypename, name_length);
        evidence.filesystem_type_known = !evidence.filesystem_type.empty();
#else
        evidence.filesystem_type = linux_filesystem_name(static_cast<unsigned long>(filesystem_metadata.f_type));
        evidence.filesystem_type_known = true;
#endif
    }

    struct statvfs volume_metadata {};
    if (::fstatvfs(descriptor, &volume_metadata) == 0) {
        evidence.features[1].state = (volume_metadata.f_flag & ST_RDONLY) != 0U
                                         ? DriveFeatureState::present : DriveFeatureState::absent;
        evidence.features[1].detail = "Reports whether the selected destination mount is read-only.";
#if defined(__APPLE__)
        const auto maximum_component_length = volume_metadata.f_namemax;
#else
        const auto maximum_component_length = filesystem_metadata.f_namelen;
#endif
        if (maximum_component_length > 0U) {
            evidence.features[2].state = DriveFeatureState::present;
            evidence.features[2].detail = "The destination filesystem reports a maximum component length of " +
                                          std::to_string(maximum_component_length) + " bytes.";
        }
    }
#if defined(__APPLE__)
    struct attrlist attributes{};
    attributes.bitmapcount = ATTR_BIT_MAP_COUNT;
    attributes.volattr = ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES;
    struct VolumeCapabilityBuffer {
        std::uint32_t length;
        vol_capabilities_attr_t capabilities;
    } capability_buffer{};
    const auto add_volume_capability = [&evidence, &capability_buffer](std::string name,
                                                                       std::uint32_t feature,
                                                                       std::string detail) {
        const auto format_index = static_cast<std::size_t>(VOL_CAPABILITIES_FORMAT);
        const bool known = (capability_buffer.capabilities.valid[format_index] & feature) != 0U;
        const bool present = (capability_buffer.capabilities.capabilities[format_index] & feature) != 0U;
        add_feature_observation(evidence, std::move(name),
                                known ? (present ? DriveFeatureState::present : DriveFeatureState::absent)
                                      : DriveFeatureState::unknown,
                                std::move(detail));
    };
    if (::fgetattrlist(descriptor, &attributes, &capability_buffer, sizeof(capability_buffer), 0U) == 0 &&
        capability_buffer.length >= sizeof(capability_buffer)) {
        add_volume_capability("destination_volume_case_sensitive", VOL_CAP_FMT_CASE_SENSITIVE,
                              "Reports the selected destination volume's case-sensitive naming behavior.");
        add_volume_capability("destination_case_preserving_names", VOL_CAP_FMT_CASE_PRESERVING,
                              "Reports whether the selected destination volume preserves filename case.");
        add_volume_capability("destination_symbolic_links", VOL_CAP_FMT_SYMBOLICLINKS,
                              "Reports whether the selected destination volume supports symbolic links.");
        add_volume_capability("destination_hard_links", VOL_CAP_FMT_HARDLINKS,
                              "Reports whether the selected destination volume supports hard links.");
        add_volume_capability("destination_sparse_files", VOL_CAP_FMT_SPARSE_FILES,
                              "Reports whether the selected destination volume supports sparse files.");
    } else {
        add_feature_observation(evidence, "destination_volume_case_sensitive", DriveFeatureState::unknown,
                                "The selected volume does not expose a reliable case-sensitivity capability result.");
        add_feature_observation(evidence, "destination_case_preserving_names", DriveFeatureState::unknown,
                                "The selected volume does not expose a reliable case-preservation capability result.");
        add_feature_observation(evidence, "destination_symbolic_links", DriveFeatureState::unknown,
                                "The selected volume does not expose a reliable symbolic-link capability result.");
        add_feature_observation(evidence, "destination_hard_links", DriveFeatureState::unknown,
                                "The selected volume does not expose a reliable hard-link capability result.");
        add_feature_observation(evidence, "destination_sparse_files", DriveFeatureState::unknown,
                                "The selected volume does not expose a reliable sparse-file capability result.");
    }
#elif defined(__linux__)
#if defined(FS_IOC_GETFLAGS) && defined(FS_CASEFOLD_FL)
    int directory_flags = 0;
    if (::ioctl(descriptor, FS_IOC_GETFLAGS, &directory_flags) == 0) {
        add_feature_observation(evidence, "destination_casefold_directory",
                                (static_cast<unsigned int>(directory_flags) & FS_CASEFOLD_FL) != 0U
                                    ? DriveFeatureState::present : DriveFeatureState::absent,
                                "Reports the Linux case-fold directory flag; an absent flag does not establish the filesystem's general case behavior.");
    } else {
        add_feature_observation(evidence, "destination_casefold_directory", DriveFeatureState::unknown,
                                "The selected directory's Linux case-fold flag could not be queried.");
    }
#else
    add_feature_observation(evidence, "destination_casefold_directory", DriveFeatureState::unknown,
                            "This Linux build lacks the filesystem interface needed to query a directory case-fold flag.");
#endif
#endif
    (void)::close(descriptor);
#endif
    return evidence;
}

struct AclInspection {
    DriveFeatureState state = DriveFeatureState::unknown;
};

[[nodiscard]] AclInspection inspect_acl(const std::filesystem::path& path) noexcept {
#if defined(_WIN32)
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    const DWORD result = GetNamedSecurityInfoW(const_cast<LPWSTR>(path.c_str()), SE_FILE_OBJECT,
                                               DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl,
                                               nullptr, &descriptor);
    if (result != ERROR_SUCCESS) {
        return {result == ERROR_NOT_SUPPORTED ? DriveFeatureState::unsupported : DriveFeatureState::unknown};
    }
    BOOL dacl_present = FALSE;
    BOOL dacl_defaulted = FALSE;
    if (GetSecurityDescriptorDacl(descriptor, &dacl_present, &dacl, &dacl_defaulted) == 0) {
        if (descriptor != nullptr) LocalFree(descriptor);
        return {DriveFeatureState::unknown};
    }
    (void)dacl_defaulted;
    if (dacl_present == FALSE || dacl == nullptr) {
        if (descriptor != nullptr) LocalFree(descriptor);
        return {dacl_present == FALSE ? DriveFeatureState::absent : DriveFeatureState::present};
    }
    ACL_SIZE_INFORMATION size_information{};
    if (GetAclInformation(dacl, &size_information, sizeof(size_information), AclSizeInformation) == 0 ||
        size_information.AceCount > 4096U) {
        if (descriptor != nullptr) LocalFree(descriptor);
        return {DriveFeatureState::unknown};
    }
    if (descriptor != nullptr) LocalFree(descriptor);
    return {size_information.AceCount == 0U ? DriveFeatureState::absent : DriveFeatureState::present};
#elif defined(__APPLE__)
    errno = 0;
    acl_t acl = acl_get_file(path.c_str(), ACL_TYPE_EXTENDED);
    if (acl == nullptr) {
        if (errno == ENOTSUP || errno == EOPNOTSUPP) return {DriveFeatureState::unsupported};
        return {DriveFeatureState::unknown};
    }
    std::size_t entries = 0U;
    acl_entry_t entry{};
    int status = acl_get_entry(acl, ACL_FIRST_ENTRY, &entry);
    while (status == 1 && entries <= 4096U) {
        ++entries;
        status = acl_get_entry(acl, ACL_NEXT_ENTRY, &entry);
    }
    acl_free(acl);
    if (status < 0 || entries > 4096U) return {DriveFeatureState::unknown};
    return {entries == 0U ? DriveFeatureState::absent : DriveFeatureState::present};
#elif defined(__linux__)
    bool found_acl = false;
    const auto inspect_attribute = [&path, &found_acl](const char* name) {
        errno = 0;
        const auto size = lgetxattr(path.c_str(), name, nullptr, 0U);
        if (size > 0) {
            found_acl = true;
            return DriveFeatureState::present;
        }
        if (size == 0 || errno == ENODATA) return DriveFeatureState::absent;
        if (errno == ENOTSUP || errno == EOPNOTSUPP) return DriveFeatureState::unsupported;
        return DriveFeatureState::unknown;
    };
    const auto access = inspect_attribute("system.posix_acl_access");
    const auto defaults = inspect_attribute("system.posix_acl_default");
    if (access == DriveFeatureState::unknown || defaults == DriveFeatureState::unknown)
        return {DriveFeatureState::unknown};
    if (access == DriveFeatureState::unsupported || defaults == DriveFeatureState::unsupported)
        return {DriveFeatureState::unsupported};
    return {found_acl ? DriveFeatureState::present : DriveFeatureState::absent};
#else
    (void)path;
    return {DriveFeatureState::unsupported};
#endif
}

void add_acl_portability_findings(const std::filesystem::path& path, const std::string& relative_path,
                                  const DrivePreflightOptions& options, DrivePreflightReport& report) {
    const auto acl = inspect_acl(path);
    if (acl.state == DriveFeatureState::unknown) {
        report.scan_incomplete = true;
        const std::string limitation =
            "At least one entry's access-control list could not be inspected; ACL portability is unknown for that entry.";
        if (std::find(report.limitations.begin(), report.limitations.end(), limitation) == report.limitations.end()) {
            add_limitation_once(report, limitation);
            add_issue(report, options,
                      {relative_path, "acl_status_unavailable",
                       "The entry's access-control list could not be inspected; ACL portability is unknown.",
                       IssueSeverity::warning});
        }
        return;
    }
    if (acl.state == DriveFeatureState::unsupported) {
        report.scan_incomplete = true;
        const std::string limitation =
            "The current platform or source filesystem does not expose ACL inspection for at least one entry.";
        if (std::find(report.limitations.begin(), report.limitations.end(), limitation) == report.limitations.end()) {
            add_limitation_once(report, limitation);
            add_issue(report, options,
                      {relative_path, "acl_inspection_unsupported",
                       "ACL inspection is unsupported for this entry; ACL portability is unknown.",
                       IssueSeverity::warning});
        }
        return;
    }
    if (acl.state != DriveFeatureState::present) return;
#if defined(_WIN32)
    if (options.target != DriveTarget::windows) {
        add_issue(report, options,
                  {relative_path, "windows_acl_not_preserved",
                   "Windows access-control entries may not be preserved by the selected destination profile; principal identities and rule contents were not read.",
                   IssueSeverity::warning});
    }
#else
    const bool known_mismatch = options.target == DriveTarget::windows || options.target == DriveTarget::fat32;
    add_issue(report, options,
              {relative_path, known_mismatch ? "acl_not_preserved" : "acl_preservation_unknown",
               known_mismatch
                   ? "The source has an extended POSIX access-control list that the selected destination profile may not preserve; principal identities and rule contents were not read."
                   : "The source has an extended POSIX access-control list, but the target volume and copy tool's ACL behavior are not known; principal identities and rule contents were not read.",
               IssueSeverity::warning});
#endif
}

void add_native_feature_findings(const std::filesystem::path& path, const std::string& relative_path,
                                 const DrivePreflightOptions& options, DrivePreflightReport& report) {
#if defined(_WIN32)
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD error = GetLastError();
        if (error != ERROR_INVALID_FUNCTION && error != ERROR_NOT_SUPPORTED) {
            report.scan_incomplete = true;
            add_issue(report, options,
                      {relative_path, "filesystem_feature_status_unavailable",
                       "Filesystem compression or encryption attributes could not be inspected.",
                       IssueSeverity::warning});
        }
        return;
    }
    if ((attributes & FILE_ATTRIBUTE_COMPRESSED) != 0U && options.target != DriveTarget::windows) {
        add_issue(report, options,
                  {relative_path, "file_compression_not_preserved",
                   "The source file uses Windows filesystem compression that the selected destination may not preserve.",
                   IssueSeverity::warning});
    }
    if ((attributes & FILE_ATTRIBUTE_ENCRYPTED) != 0U && options.target != DriveTarget::windows) {
        add_issue(report, options,
                  {relative_path, "file_encryption_not_preserved",
                   "The source file uses Windows filesystem encryption that the selected destination may not preserve.",
                   IssueSeverity::warning});
    }
#elif defined(__APPLE__)
    struct stat metadata {};
    if (::lstat(path.c_str(), &metadata) != 0) {
        report.scan_incomplete = true;
        add_issue(report, options,
                  {relative_path, "filesystem_feature_status_unavailable",
                   "Native filesystem flags could not be inspected; feature portability is unknown.",
                   IssueSeverity::warning});
        return;
    }
#ifdef UF_COMPRESSED
    if ((metadata.st_flags & UF_COMPRESSED) != 0U && options.target != DriveTarget::macos) {
        add_issue(report, options,
                  {relative_path, "file_compression_not_preserved",
                   "The source uses a macOS filesystem compression flag that the selected destination may not preserve.",
                   IssueSeverity::warning});
    }
#endif
#if defined(UF_IMMUTABLE) || defined(SF_IMMUTABLE) || defined(UF_APPEND) || defined(SF_APPEND)
    unsigned long portability_flags = 0UL;
#ifdef UF_IMMUTABLE
    portability_flags |= UF_IMMUTABLE;
#endif
#ifdef SF_IMMUTABLE
    portability_flags |= SF_IMMUTABLE;
#endif
#ifdef UF_APPEND
    portability_flags |= UF_APPEND;
#endif
#ifdef SF_APPEND
    portability_flags |= SF_APPEND;
#endif
    if ((static_cast<unsigned long>(metadata.st_flags) & portability_flags) != 0UL &&
        options.target != DriveTarget::macos) {
        add_issue(report, options,
                  {relative_path, "immutable_or_append_flag_not_preserved",
                   "The source has macOS immutable or append-only flags that the selected destination may not preserve.",
                   IssueSeverity::warning});
    }
#endif
#elif defined(__linux__)
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (descriptor < 0) {
        if (errno != EOPNOTSUPP && errno != ENOTSUP && errno != ENOENT && errno != ELOOP) {
            report.scan_incomplete = true;
            add_issue(report, options,
                      {relative_path, "filesystem_feature_status_unavailable",
                       "Native filesystem flags could not be inspected; feature portability is unknown.",
                       IssueSeverity::warning});
        }
        return;
    }
    long flags = 0L;
    const int ioctl_result = ::ioctl(descriptor, FS_IOC_GETFLAGS, &flags);
    const int ioctl_error = errno;
    (void)::close(descriptor);
    if (ioctl_result != 0) {
        if (ioctl_error != EOPNOTSUPP && ioctl_error != ENOTTY && ioctl_error != ENOSYS) {
            report.scan_incomplete = true;
            add_issue(report, options,
                      {relative_path, "filesystem_feature_status_unavailable",
                       "Native filesystem flags could not be inspected; feature portability is unknown.",
                       IssueSeverity::warning});
        }
        return;
    }
    bool has_nonportable_flag = false;
#ifdef FS_COMPR_FL
    has_nonportable_flag = has_nonportable_flag || (flags & FS_COMPR_FL) != 0L;
#endif
#ifdef FS_ENCRYPT_FL
    has_nonportable_flag = has_nonportable_flag || (flags & FS_ENCRYPT_FL) != 0L;
#endif
#ifdef FS_IMMUTABLE_FL
    has_nonportable_flag = has_nonportable_flag || (flags & FS_IMMUTABLE_FL) != 0L;
#endif
#ifdef FS_APPEND_FL
    has_nonportable_flag = has_nonportable_flag || (flags & FS_APPEND_FL) != 0L;
#endif
    if (has_nonportable_flag) {
        add_issue(report, options,
                  {relative_path, "linux_filesystem_flags_not_preserved",
                   "The source uses Linux compression, encryption, immutable, or append-only filesystem flags that the destination may not preserve.",
                   IssueSeverity::warning});
    }
#else
    (void)path;
    (void)relative_path;
    (void)options;
    (void)report;
#endif
}

} // namespace

std::vector<DrivePreflightIssue> validate_filename(const std::filesystem::path& relative_path,
                                                   const DrivePreflightOptions& options) {
    std::vector<DrivePreflightIssue> issues;
    const auto filename = utility::to_utf8(relative_path.filename().u8string());
    const auto full_path_length = path_length(relative_path, options.target);
    const auto max_path_length =
        options.max_path_length == 0 ? default_path_limit(options.target) : options.max_path_length;

    if (full_path_length > max_path_length) {
        issues.push_back({relative_path_text(relative_path), "path_too_long",
                          "The relative path is longer than the selected target limit.",
                          IssueSeverity::error});
    }

    const auto component_length =
        options.target == DriveTarget::windows || options.target == DriveTarget::fat32
            ? utf16_code_unit_count(filename)
            : filename.size();
    if (component_length > options.max_component_length) {
        issues.push_back({relative_path_text(relative_path), "filename_too_long",
                          "The filename component is longer than the selected target limit.",
                          IssueSeverity::error});
    }

    if (uses_windows_filename_rules(options.target)) {
        if (is_reserved_windows_device_name(filename)) {
            issues.push_back({relative_path_text(relative_path), "reserved_windows_name",
                              "The filename uses a reserved Windows device name.", IssueSeverity::error});
        }
        if (contains_windows_invalid_character(filename)) {
            issues.push_back({relative_path_text(relative_path), "invalid_windows_character",
                              "The filename contains a character that Windows does not allow.",
                              IssueSeverity::error});
        }
        if (!filename.empty() && (filename.back() == '.' || filename.back() == ' ')) {
            issues.push_back({relative_path_text(relative_path), "trailing_dot_or_space",
                              "Windows removes trailing periods and spaces from filenames.",
                              IssueSeverity::error});
        }
    }
    return issues;
}

OperationResult<DrivePreflightReport> preflight_directory(const std::filesystem::path& root,
                                                          const DrivePreflightOptions& options,
                                                          std::stop_token cancellation) {
    if (!validate_options(options)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The target profile or a configured scan limit is invalid."};
    }

    std::error_code filesystem_error;
    const auto root_status = std::filesystem::symlink_status(root, filesystem_error);
    if (filesystem_error) {
        if (filesystem_error == std::errc::no_such_file_or_directory) {
            return OperationError{OperationErrorCode::not_found, "The input directory does not exist."};
        }
        const auto code = filesystem_error == std::errc::permission_denied
                              ? OperationErrorCode::permission_denied
                              : OperationErrorCode::io_error;
        return OperationError{code, "Could not inspect the input directory: " + filesystem_error.message()};
    }
    if (!std::filesystem::exists(root_status)) {
        return OperationError{OperationErrorCode::not_found, "The input directory does not exist."};
    }
    if (!std::filesystem::is_directory(root_status) || std::filesystem::is_symlink(root_status) ||
        is_reparse_point(root)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The input path must be a directory and cannot be a symbolic link or reparse point."};
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The directory scan was canceled."};
    }

    DrivePreflightReport report;
    report.target = options.target;
    report.source_filesystem = inspect_source_filesystem(root);
    report.destination_path_selected = !options.destination_path.empty();
    if (report.destination_path_selected) {
        report.destination_filesystem = inspect_destination_filesystem(options.destination_path);
        if (!report.destination_filesystem.filesystem_type_known) {
            report.scan_incomplete = true;
            add_limitation_once(report,
                                "The selected destination directory could not be safely identified as a mounted filesystem; destination volume features remain unknown.");
        }
        if (std::any_of(report.destination_filesystem.features.begin(),
                        report.destination_filesystem.features.end(), [](const auto& feature) {
                            return feature.name == kDrivePreflightDestinationActiveCaseSensitiveDirectory &&
                                   (feature.state == DriveFeatureState::unknown ||
                                    feature.state == DriveFeatureState::unsupported);
                        })) {
            report.scan_incomplete = true;
            add_limitation_once(report,
                                "The active case-sensitivity behavior of the selected destination directory could not be determined through the available platform interface.");
        }
    } else {
        add_feature_observation(report.destination_filesystem, "destination_volume", DriveFeatureState::unknown,
                                "No destination directory was selected; only the target operating-system profile can be checked.");
        add_limitation_once(report,
                            "No actual destination directory was selected, so mounted-volume features could not be inspected.");
    }
    if (!report.source_filesystem.filesystem_type_known) {
        add_limitation_once(report,
                            "The source filesystem type or volume capabilities could not be fully identified.");
    }
    if (options.max_collision_entries == 0) {
        report.collision_checks_truncated = true;
        report.limitations.emplace_back("Unicode normalization and case-fold collision checking is disabled by the configured entry limit.");
    }
    if (options.target == DriveTarget::macos) {
        report.limitations.emplace_back("The selected macOS profile is conservative; case sensitivity "
                                        "depends on the destination volume.");
    }

    struct CollisionOwner {
        std::string original_name;
        std::string normalized_name;
    };
    std::unordered_map<std::string, CollisionOwner> first_name_by_collision_key;
    std::filesystem::recursive_directory_iterator iterator(root, std::filesystem::directory_options::none,
                                                          filesystem_error);
    const std::filesystem::recursive_directory_iterator end;
    if (filesystem_error) {
        const auto code = filesystem_error == std::errc::permission_denied
                              ? OperationErrorCode::permission_denied
                              : OperationErrorCode::io_error;
        return OperationError{code, "Could not enumerate the input directory."};
    }

    std::size_t total_path_bytes = 0U;

    while (iterator != end) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "The directory scan was canceled."};
        }

        const auto entry_path = iterator->path();
        const auto relative_path = entry_path.lexically_relative(root);
        const auto relative_text = relative_path_text(relative_path);
        const auto filename_text = utility::to_utf8(entry_path.filename().u8string());
        if (relative_path.empty()) {
            report.scan_incomplete = true;
            add_issue(report, options,
                      {relative_text, "invalid_relative_path",
                       "The entry could not be represented relative to the selected directory.",
                       IssueSeverity::warning});
            break;
        }
        if (report.entries_scanned >= options.max_entries) {
            report.scan_incomplete = true;
            add_issue(report, options,
                      {relative_text, "entry_limit_reached",
                       "The configured entry limit was reached before the directory scan completed.",
                       IssueSeverity::warning});
            break;
        }
        const auto entry_path_bytes = relative_text.size();
        if (path_depth(relative_path) > options.max_depth ||
            entry_path_bytes > options.max_relative_path_bytes) {
            report.scan_incomplete = true;
            iterator.disable_recursion_pending();
            add_issue(report, options,
                      {relative_text, path_depth(relative_path) > options.max_depth ? "depth_limit_reached"
                                                                                   : "path_byte_limit_reached",
                       "The configured depth or relative-path byte limit was reached before the directory scan completed.",
                       IssueSeverity::warning});
            break;
        }
        if (entry_path_bytes > options.max_total_path_bytes -
                                   std::min(options.max_total_path_bytes, total_path_bytes)) {
            report.scan_incomplete = true;
            add_issue(report, options,
                      {relative_text, "total_path_byte_limit_reached",
                       "The configured aggregate path-byte limit was reached before the directory scan completed.",
                       IssueSeverity::warning});
            break;
        }
        total_path_bytes += entry_path_bytes;
        ++report.entries_scanned;

        const auto status = iterator->symlink_status(filesystem_error);
        const bool entry_status_available = !filesystem_error;
        const bool is_symbolic_link = entry_status_available && std::filesystem::is_symlink(status);
        const bool reparse_point = entry_status_available && is_reparse_point(entry_path);
        const bool symlink = is_symbolic_link || reparse_point;
        if (filesystem_error) {
            report.scan_incomplete = true;
            iterator.disable_recursion_pending();
            add_issue(report, options,
                      {relative_text, "entry_metadata_unavailable",
                       "The entry metadata could not be read; this directory scan is incomplete.",
                       IssueSeverity::warning});
            filesystem_error.clear();
        } else if (symlink) {
            if (options.target == DriveTarget::fat32) {
                add_issue(report, options,
                          {relative_text, "symbolic_link_unsupported", "FAT32 does not store symbolic links.",
                           IssueSeverity::error});
            } else if (reparse_point && !is_symbolic_link && options.target != DriveTarget::windows) {
                add_issue(report, options,
                          {relative_text, "reparse_point_not_portable",
                           "This Windows reparse point is not a portable symbolic link and may not retain its behavior.",
                           IssueSeverity::warning});
            }
        }

        for (auto& issue : validate_filename(relative_path, options)) {
            add_issue(report, options, std::move(issue));
        }

        if (options.max_collision_entries != 0U) {
            const auto parent_text = relative_path_text(relative_path.parent_path());
            const auto keys_result = filename_collision_keys(filename_text, options.target);
            if (const auto* key_error = std::get_if<OperationError>(&keys_result)) {
                (void)key_error;
                add_issue(report, options,
                          {relative_text, "collision_key_unavailable",
                           "A Unicode collision key could not be computed for this filename.",
                           IssueSeverity::warning});
            } else {
                const auto& keys = std::get<FilenameCollisionKeys>(keys_result);
                const auto collision_key = parent_text + "/" + keys.target_comparison_key;
                const auto position = first_name_by_collision_key.find(collision_key);
                if (position != first_name_by_collision_key.end() &&
                    position->second.original_name != filename_text) {
                    const bool normalization_collision =
                        position->second.normalized_name == keys.normalized_nfc;
                    const auto code = normalization_collision ? "unicode_normalization_collision"
                                                              : "case_or_name_alias_collision";
                    const auto explanation = normalization_collision
                        ? "This filename collides after Unicode NFC normalization with '" +
                              position->second.original_name + "'."
                        : "This filename collides after the target's Unicode case-fold or name-alias rules with '" +
                              position->second.original_name + "'.";
                    add_issue(report, options,
                              {relative_text, code, explanation, IssueSeverity::error});
                } else if (position == first_name_by_collision_key.end() &&
                           first_name_by_collision_key.size() < options.max_collision_entries) {
                    first_name_by_collision_key.emplace(
                        collision_key, CollisionOwner{filename_text, keys.normalized_nfc});
                } else if (position == first_name_by_collision_key.end() && !report.collision_checks_truncated) {
                    report.collision_checks_truncated = true;
                    report.limitations.emplace_back(
                        "Unicode normalization and case-fold collision checking stopped after the configured number of distinct paths.");
                }
            }
        }

        if (symlink) {
            // Do not inspect or follow a symbolic link's target.
        } else if (entry_status_available) {
            const bool is_directory = iterator->is_directory(filesystem_error);
            if (filesystem_error) {
                report.scan_incomplete = true;
                add_issue(report, options,
                          {relative_text, "entry_metadata_unavailable",
                           "The entry type could not be read; this directory scan is incomplete.",
                           IssueSeverity::warning});
                filesystem_error.clear();
            } else if (is_directory) {
                ++report.directories_scanned;
            } else {
                const bool is_regular_file = iterator->is_regular_file(filesystem_error);
                if (filesystem_error) {
                    report.scan_incomplete = true;
                    add_issue(report, options,
                              {relative_text, "entry_metadata_unavailable",
                               "The entry type could not be read; this directory scan is incomplete.",
                               IssueSeverity::warning});
                    filesystem_error.clear();
                } else if (is_regular_file) {
                    ++report.files_scanned;
                    if (options.target == DriveTarget::fat32) {
                        const auto file_size = iterator->file_size(filesystem_error);
                        if (filesystem_error) {
                            report.scan_incomplete = true;
                            add_issue(report, options,
                                      {relative_text, "file_size_unavailable",
                                       "The file size could not be read; this directory scan is incomplete.",
                                       IssueSeverity::warning});
                            filesystem_error.clear();
                        } else if (file_size > options.max_file_size) {
                            add_issue(report, options,
                                      {relative_text, "fat32_file_too_large",
                                       "The file exceeds the selected FAT32 per-file size limit.",
                                       IssueSeverity::error});
                        }
                        const auto hard_links = std::filesystem::hard_link_count(entry_path, filesystem_error);
                        if (filesystem_error) {
                            report.scan_incomplete = true;
                            add_issue(report, options,
                                      {relative_text, "hard_link_count_unavailable",
                                       "The file's link count could not be inspected; this metadata check is incomplete.",
                                       IssueSeverity::warning});
                            filesystem_error.clear();
                        } else if (hard_links > 1U) {
                            add_issue(report, options,
                                      {relative_text, "hard_links_not_preserved",
                                       "FAT32 cannot preserve this file's hard-link relationships.",
                                       IssueSeverity::warning});
                        }
                        const bool sparse = is_sparse_file(entry_path, filesystem_error);
                        if (filesystem_error) {
                            report.scan_incomplete = true;
                            add_issue(report, options,
                                      {relative_text, "sparse_status_unavailable",
                                       "Sparse-file status could not be inspected; this metadata check is incomplete.",
                                       IssueSeverity::warning});
                            filesystem_error.clear();
                        } else if (sparse) {
                            add_issue(report, options,
                                      {relative_text, "sparse_allocation_not_preserved",
                                       "FAT32 does not preserve sparse-file allocation semantics.",
                                       IssueSeverity::warning});
                        }
                    }
                }
            }
            if (!filesystem_error &&
                (options.target == DriveTarget::windows || options.target == DriveTarget::fat32) &&
                has_nonportable_posix_permissions(entry_path, filesystem_error)) {
                add_issue(report, options,
                          {relative_text, "permissions_not_preserved",
                           "The selected destination profile may not preserve the source's POSIX permission distinctions.",
                           IssueSeverity::warning});
            }
            if (filesystem_error) {
                report.scan_incomplete = true;
                add_issue(report, options,
                          {relative_text, "metadata_check_unavailable",
                           "Some filesystem metadata could not be inspected; the scan may be incomplete.",
                           IssueSeverity::warning});
                filesystem_error.clear();
            }
            const auto extra_metadata = inspect_extra_metadata(entry_path, options.target);
            if (extra_metadata == MetadataPortability::unsupported) {
                add_issue(report, options,
                          {relative_text, "extended_metadata_not_preserved",
                           "The destination profile may not preserve all source extended attributes or named data streams.",
                           IssueSeverity::warning});
            } else if (extra_metadata == MetadataPortability::unavailable) {
                report.scan_incomplete = true;
                add_issue(report, options,
                          {relative_text, "extended_metadata_check_unavailable",
                           "Extended metadata could not be fully inspected; this compatibility check is incomplete.",
                           IssueSeverity::warning});
            }
            if (std::filesystem::is_directory(status) || std::filesystem::is_regular_file(status)) {
                add_acl_portability_findings(entry_path, relative_text, options, report);
                add_native_feature_findings(entry_path, relative_text, options, report);
            }
        }

        iterator.increment(filesystem_error);
        if (filesystem_error) {
            report.scan_incomplete = true;
            add_issue(report, options,
                      {relative_text, "directory_enumeration_error",
                       "The directory scan could not continue: " + filesystem_error.message(),
                       IssueSeverity::warning});
            break;
        }
    }

    return report;
}

std::string to_string(DriveTarget target) {
    switch (target) {
    case DriveTarget::windows:
        return "windows";
    case DriveTarget::macos:
        return "macos";
    case DriveTarget::linux:
        return "linux";
    case DriveTarget::fat32:
        return "fat32";
    }
    return "unknown";
}

std::string to_string(IssueSeverity severity) {
    switch (severity) {
    case IssueSeverity::warning:
        return "warning";
    case IssueSeverity::error:
        return "error";
    }
    return "warning";
}

std::string to_string(DriveFeatureState state) {
    switch (state) {
    case DriveFeatureState::present:
        return "present";
    case DriveFeatureState::absent:
        return "absent";
    case DriveFeatureState::unknown:
        return "unknown";
    case DriveFeatureState::unsupported:
        return "unsupported";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
