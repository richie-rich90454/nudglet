// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/drive_preflight.h"

#include <algorithm>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace nudglet::diagnostics {
namespace {

[[nodiscard]] bool uses_windows_filename_rules(DriveTarget target) noexcept {
    return target == DriveTarget::windows || target == DriveTarget::fat32;
}

[[nodiscard]] bool uses_case_insensitive_names(DriveTarget target) noexcept {
    return target != DriveTarget::linux;
}

[[nodiscard]] std::string to_utf8(const std::u8string& value) {
    return {reinterpret_cast<const char*>(value.data()), value.size()};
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
    const auto text = to_utf8(path.generic_u8string());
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

[[nodiscard]] std::string normalized_name(std::string name, DriveTarget target) {
    if (uses_windows_filename_rules(target)) {
        while (!name.empty() && (name.back() == '.' || name.back() == ' ')) {
            name.pop_back();
        }
    }
    if (uses_case_insensitive_names(target)) {
        name = lowercase_ascii(std::move(name));
    }
    return name;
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
    return to_utf8(path.generic_u8string());
}

} // namespace

std::vector<DrivePreflightIssue> validate_filename(const std::filesystem::path& relative_path,
                                                   const DrivePreflightOptions& options) {
    std::vector<DrivePreflightIssue> issues;
    const auto filename = to_utf8(relative_path.filename().u8string());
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
    if (options.max_issues == 0) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The issue limit must be greater than zero."};
    }

    std::error_code filesystem_error;
    const auto root_status = std::filesystem::status(root, filesystem_error);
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
    if (!std::filesystem::is_directory(root_status)) {
        return OperationError{OperationErrorCode::invalid_input, "The input path is not a directory."};
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The directory scan was canceled."};
    }

    DrivePreflightReport report;
    report.target = options.target;
    report.limitations.emplace_back(
        "Unicode normalization and non-ASCII case-fold collisions are not currently checked.");
    if (options.max_collision_entries == 0) {
        report.collision_checks_truncated = true;
        report.limitations.emplace_back("Case-collision checking is disabled by the configured entry limit.");
    }
    if (options.target == DriveTarget::macos) {
        report.limitations.emplace_back("The selected macOS profile is conservative; case sensitivity "
                                        "depends on the destination volume.");
    }

    std::unordered_map<std::string, std::string> first_name_by_collision_key;
    std::filesystem::recursive_directory_iterator iterator(root, filesystem_error);
    const std::filesystem::recursive_directory_iterator end;
    if (filesystem_error) {
        return OperationError{OperationErrorCode::permission_denied,
                              "Could not enumerate the input directory: " + filesystem_error.message()};
    }

    while (iterator != end) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "The directory scan was canceled."};
        }

        const auto entry_path = iterator->path();
        const auto relative_path = entry_path.lexically_relative(root);
        const auto relative_text = relative_path_text(relative_path);
        const auto filename_text = to_utf8(entry_path.filename().u8string());

        const auto symlink = iterator->is_symlink(filesystem_error);
        if (filesystem_error) {
            add_issue(report, options,
                      {relative_text, "entry_metadata_unavailable",
                       "The entry metadata could not be read: " + filesystem_error.message(),
                       IssueSeverity::warning});
            filesystem_error.clear();
        } else if (symlink) {
            if (options.target == DriveTarget::fat32) {
                add_issue(report, options,
                          {relative_text, "symbolic_link_unsupported", "FAT32 does not store symbolic links.",
                           IssueSeverity::error});
            }
        }

        for (auto& issue : validate_filename(relative_path, options)) {
            add_issue(report, options, std::move(issue));
        }

        if (uses_case_insensitive_names(options.target)) {
            const auto parent_text = relative_path_text(relative_path.parent_path());
            const auto collision_key = parent_text + "/" + normalized_name(filename_text, options.target);
            const auto position = first_name_by_collision_key.find(collision_key);
            if (position != first_name_by_collision_key.end() && position->second != filename_text) {
                add_issue(report, options,
                          {relative_text, "case_collision",
                           "This filename collides with '" + position->second +
                               "' on a case-insensitive destination.",
                           IssueSeverity::error});
            } else if (position == first_name_by_collision_key.end() &&
                       first_name_by_collision_key.size() < options.max_collision_entries) {
                first_name_by_collision_key.emplace(collision_key, filename_text);
            } else if (position == first_name_by_collision_key.end() && !report.collision_checks_truncated) {
                report.collision_checks_truncated = true;
                report.limitations.emplace_back(
                    "Case-collision checking stopped after the configured number of distinct paths.");
            }
        }

        if (symlink) {
            // Do not inspect or follow a symbolic link's target.
        } else {
            const bool is_directory = iterator->is_directory(filesystem_error);
            if (filesystem_error) {
                add_issue(report, options,
                          {relative_text, "entry_metadata_unavailable",
                           "The entry type could not be read: " + filesystem_error.message(),
                           IssueSeverity::warning});
                filesystem_error.clear();
            } else if (is_directory) {
                ++report.directories_scanned;
            } else {
                const bool is_regular_file = iterator->is_regular_file(filesystem_error);
                if (filesystem_error) {
                    add_issue(report, options,
                              {relative_text, "entry_metadata_unavailable",
                               "The entry type could not be read: " + filesystem_error.message(),
                               IssueSeverity::warning});
                    filesystem_error.clear();
                } else if (is_regular_file) {
                    ++report.files_scanned;
                    if (options.target == DriveTarget::fat32) {
                        const auto file_size = iterator->file_size(filesystem_error);
                        if (filesystem_error) {
                            add_issue(report, options,
                                      {relative_text, "file_size_unavailable",
                                       "The file size could not be read: " + filesystem_error.message(),
                                       IssueSeverity::warning});
                            filesystem_error.clear();
                        } else if (file_size > options.max_file_size) {
                            add_issue(report, options,
                                      {relative_text, "fat32_file_too_large",
                                       "The file exceeds the selected FAT32 per-file size limit.",
                                       IssueSeverity::error});
                        }
                    }
                }
            }
        }

        iterator.increment(filesystem_error);
        if (filesystem_error) {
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

} // namespace nudglet::diagnostics
