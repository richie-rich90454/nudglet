// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif
#include "dependency_sbom_auditor_workspace.h"

#include "nudglet/diagnostics/dependency_sbom_auditor.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

namespace sbom = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kPageSize = 30U;
constexpr std::size_t kMaximumPathBytes = 32U << 10U;
constexpr std::size_t kMaximumRelativePathBytes = 4'096U;

enum class ReportView { findings = 0, components = 1, relationships = 2, licenses = 3 };
enum class Action {
    choose_root,
    add_documents,
    remove_document,
    clear_documents,
    audit,
    cancel,
    clear_workspace,
    view_changed,
    previous_page,
    next_page,
    reveal_paths,
    reveal_values,
    sbom_format_changed,
    choose_sbom_output,
    export_sbom,
    select_report_row,
};

struct ActionContext {
    void* owner{};
    Action action{};
};

using DocumentSpec = dependency_sbom_workspace_detail::SelectedDocument;

struct RunSnapshot {
    std::string project_root;
    std::vector<DocumentSpec> documents;
};

struct Completion {
    enum class Kind { audit, sbom_export } kind{Kind::audit};
    std::optional<sbom::DependencySbomReport> report;
    std::optional<nudglet::OperationError> error;
    std::string message;
};

using FileReadResult = dependency_sbom_workspace_detail::DocumentReadResult;

#if defined(_WIN32)
class ScopedHandle final {
public:
    explicit ScopedHandle(HANDLE value = INVALID_HANDLE_VALUE) noexcept : value_(value) {}
    ~ScopedHandle() { if (value_ != INVALID_HANDLE_VALUE) CloseHandle(value_); }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    [[nodiscard]] HANDLE get() const noexcept { return value_; }
    [[nodiscard]] bool valid() const noexcept { return value_ != INVALID_HANDLE_VALUE; }
private:
    HANDLE value_;
};

[[nodiscard]] std::wstring normalized_windows_path(const std::filesystem::path& path) {
    std::wstring value = path.native();
    if (value.rfind(L"\\\\?\\UNC\\", 0U) == 0U) return {};
    if (value.rfind(L"\\\\?\\", 0U) == 0U) value.erase(0U, 4U);
    if (value.rfind(L"\\\\", 0U) == 0U) return {};
    return value;
}

[[nodiscard]] bool windows_path_is_remote(const std::filesystem::path& path) {
    const auto normalized = normalized_windows_path(path);
    if (normalized.empty()) return true;
    const std::filesystem::path native_path(normalized);
    const auto drive = native_path.root_name().native();
    if (drive.empty()) return true;
    const std::wstring drive_root = drive + L"\\";
    const UINT drive_type = GetDriveTypeW(drive_root.c_str());
    return drive_type != DRIVE_FIXED && drive_type != DRIVE_REMOVABLE &&
           drive_type != DRIVE_CDROM && drive_type != DRIVE_RAMDISK;
}

[[nodiscard]] bool windows_handle_matches_path(HANDLE handle, const std::filesystem::path& expected) {
    std::array<wchar_t, 32'768U> buffer{};
    const DWORD length = GetFinalPathNameByHandleW(handle, buffer.data(),
        static_cast<DWORD>(buffer.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (length == 0U || length >= buffer.size()) return false;
    const std::filesystem::path actual_path(std::wstring(buffer.data(), length));
    const auto actual = normalized_windows_path(actual_path);
    const auto wanted = normalized_windows_path(expected);
    if (actual.empty() || wanted.empty() || windows_path_is_remote(actual_path)) return false;
    return CompareStringOrdinal(actual.c_str(), -1, wanted.c_str(), -1, TRUE) == CSTR_EQUAL;
}
#else
class ScopedFd final {
public:
    explicit ScopedFd(int value = -1) noexcept : value_(value) {}
    ~ScopedFd() { if (value_ >= 0) (void)::close(value_); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    [[nodiscard]] int get() const noexcept { return value_; }
    [[nodiscard]] bool valid() const noexcept { return value_ >= 0; }
    [[nodiscard]] int release() noexcept { const int value = value_; value_ = -1; return value; }
    void reset(int value) noexcept {
        if (value_ >= 0) (void)::close(value_);
        value_ = value;
    }
private:
    int value_;
};

[[nodiscard]] int open_canonical_no_follow(const std::filesystem::path& path) {
#if defined(O_NOFOLLOW) && defined(O_DIRECTORY)
    int close_on_exec = 0;
#ifdef O_CLOEXEC
    close_on_exec = O_CLOEXEC;
#endif
    const int directory_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | close_on_exec;
    ScopedFd directory(::open("/", directory_flags));
    if (!directory.valid() || !path.is_absolute()) return -1;
    std::vector<std::string> components;
    for (const auto& component : path.relative_path()) {
        const auto bytes = component.native();
        if (bytes.empty() || bytes == "." || bytes == "..") return -1;
        components.push_back(bytes);
    }
    if (components.empty()) return -1;
    for (std::size_t index = 0U; index < components.size(); ++index) {
        const bool final_component = index + 1U == components.size();
        int flags = O_RDONLY | O_NOFOLLOW | close_on_exec;
        if (final_component) {
#ifdef O_NONBLOCK
            flags |= O_NONBLOCK;
#endif
        } else {
            flags |= O_DIRECTORY;
        }
        const int next = ::openat(directory.get(), components[index].c_str(), flags);
        if (next < 0) return -1;
        if (final_component) return next;
        directory.reset(next);
    }
    return -1;
#else
    (void)path;
    errno = ENOTSUP;
    return -1;
#endif
}
#endif

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code, std::string message) {
    return nudglet::OperationError{code, std::move(message)};
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(encoded.data()), encoded.size());
}

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t maximum_bytes = 4U << 10U) {
    static constexpr char hex[] = "0123456789ABCDEF";
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 23U> hidden{{
        {"\xD8\x9C", "\\u061C"}, {"\xE2\x80\x8B", "\\u200B"},
        {"\xE2\x80\x8C", "\\u200C"}, {"\xE2\x80\x8D", "\\u200D"},
        {"\xE2\x80\x8E", "\\u200E"}, {"\xE2\x80\x8F", "\\u200F"},
        {"\xE2\x80\xAA", "\\u202A"}, {"\xE2\x80\xAB", "\\u202B"},
        {"\xE2\x80\xAC", "\\u202C"}, {"\xE2\x80\xAD", "\\u202D"},
        {"\xE2\x80\xAE", "\\u202E"}, {"\xE2\x80\xA8", "\\u2028"},
        {"\xE2\x80\xA9", "\\u2029"}, {"\xE2\x81\xA6", "\\u2066"},
        {"\xE2\x81\xA7", "\\u2067"}, {"\xE2\x81\xA8", "\\u2068"},
        {"\xE2\x81\xA9", "\\u2069"}, {"\xE2\x81\xAA", "\\u206A"},
        {"\xE2\x81\xAB", "\\u206B"}, {"\xE2\x81\xAC", "\\u206C"},
        {"\xE2\x81\xAD", "\\u206D"}, {"\xE2\x81\xAE", "\\u206E"},
        {"\xE2\x81\xAF", "\\u206F"},
    }};
    std::string output;
    output.reserve(std::min(input.size(), maximum_bytes));
    std::size_t offset = 0U;
    while (offset < input.size() && output.size() < maximum_bytes) {
        bool escaped = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                output.append(replacement);
                offset += sequence.size();
                escaped = true;
                break;
            }
        }
        if (escaped) continue;
        const auto byte = static_cast<unsigned char>(input[offset]);
        if (byte < 0x20U || byte == 0x7fU) {
            output.append("\\x");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0fU]);
        } else if (input[offset] == '@') {
            output.append("\\x40");
        } else {
            output.push_back(input[offset]);
        }
        ++offset;
    }
    if (offset < input.size()) output.append("…[display truncated]");
    return output;
}

[[nodiscard]] std::string browser_safe(std::string_view input) {
    std::string output;
    output.reserve(input.size());
    for (const char value : input) {
        if (value == '@') output.append("\\x40");
        else output.push_back(value);
    }
    return output;
}

[[nodiscard]] std::string lowercase_ascii(std::string value) {
    for (auto& character : value) {
        if (character >= 'A' && character <= 'Z') character = static_cast<char>(character + ('a' - 'A'));
    }
    return value;
}

[[nodiscard]] std::optional<sbom::DependencySbomFormat> infer_format(const std::filesystem::path& path) {
    const auto name = lowercase_ascii(path_to_utf8(path.filename()));
    if (name == "package.json") return sbom::DependencySbomFormat::npm_package_json;
    if (name == "package-lock.json") return sbom::DependencySbomFormat::npm_package_lock;
    if (name == "cargo.toml") return sbom::DependencySbomFormat::cargo_manifest;
    if (name == "cargo.lock") return sbom::DependencySbomFormat::cargo_lock;
    if (name == "vcpkg.json") return sbom::DependencySbomFormat::vcpkg_manifest;
    return std::nullopt;
}

[[nodiscard]] bool valid_utf8(std::string_view text) noexcept {
    for (std::size_t index = 0U; index < text.size();) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7fU) {
            ++index;
            continue;
        }
        std::size_t length = 0U;
        std::uint32_t code_point = 0U;
        if (first >= 0xc2U && first <= 0xdfU) {
            length = 2U;
            code_point = static_cast<std::uint32_t>(first & 0x1fU);
        } else if (first >= 0xe0U && first <= 0xefU) {
            length = 3U;
            code_point = static_cast<std::uint32_t>(first & 0x0fU);
        } else if (first >= 0xf0U && first <= 0xf4U) {
            length = 4U;
            code_point = static_cast<std::uint32_t>(first & 0x07U);
        } else {
            return false;
        }
        if (length > text.size() - index) return false;
        for (std::size_t offset = 1U; offset < length; ++offset) {
            const auto continuation = static_cast<unsigned char>(text[index + offset]);
            if ((continuation & 0xc0U) != 0x80U) return false;
            code_point = (code_point << 6U) | static_cast<std::uint32_t>(continuation & 0x3fU);
        }
        if ((length == 2U && code_point < 0x80U) || (length == 3U && code_point < 0x800U) ||
            (length == 4U && code_point < 0x10000U) || code_point > 0x10ffffU ||
            (code_point >= 0xd800U && code_point <= 0xdfffU)) {
            return false;
        }
        index += length;
    }
    return true;
}

[[nodiscard]] bool safe_relative_path(std::string_view path) noexcept {
    if (path.empty() || path.size() > kMaximumRelativePathBytes || !valid_utf8(path) || path.front() == '/' ||
        path.find('\\') != std::string_view::npos ||
        (path.size() >= 2U && ((path[0] >= 'A' && path[0] <= 'Z') ||
         (path[0] >= 'a' && path[0] <= 'z')) && path[1] == ':') ||
        path.find('\0') != std::string_view::npos) {
        return false;
    }
    std::size_t segment_start = 0U;
    for (std::size_t index = 0U; index <= path.size(); ++index) {
        if (index == path.size() || path[index] == '/') {
            if (path.substr(segment_start, index - segment_start) == "..") return false;
            segment_start = index + 1U;
        } else {
            const auto byte = static_cast<unsigned char>(path[index]);
            if (byte < 0x20U || byte == 0x7fU) return false;
        }
    }
    return true;
}

[[nodiscard]] std::optional<std::filesystem::path> canonical_within_root(
    const std::filesystem::path& root, const std::filesystem::path& candidate,
    std::filesystem::path& relative, std::string& error_text) {
    std::error_code filesystem_error;
    const auto direct_status = std::filesystem::symlink_status(candidate, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(direct_status) ||
        !std::filesystem::is_regular_file(direct_status)) {
        error_text = "Select a regular file; symlink inputs are not accepted.";
        return std::nullopt;
    }
    const auto canonical_root = std::filesystem::canonical(root, filesystem_error);
    if (filesystem_error || !std::filesystem::is_directory(canonical_root)) {
        error_text = "The selected project root is not available.";
        return std::nullopt;
    }
    const auto canonical_file = std::filesystem::canonical(candidate, filesystem_error);
    if (filesystem_error || !std::filesystem::is_regular_file(canonical_file)) {
        error_text = "The selected dependency document is not an available regular file.";
        return std::nullopt;
    }
    relative = canonical_file.lexically_relative(canonical_root);
    if (relative.empty() || relative.is_absolute()) {
        error_text = "The selected dependency document could not be made project-relative.";
        return std::nullopt;
    }
    for (const auto& segment : relative) {
        if (segment == "..") {
            error_text = "Select dependency documents inside the chosen project directory.";
            return std::nullopt;
        }
    }
    if (!safe_relative_path(path_to_utf8(relative))) {
        error_text = "The selected document has an unsupported or unsafe project-relative path.";
        return std::nullopt;
    }
    return canonical_file;
}

[[nodiscard]] FileReadResult read_local_document(const DocumentSpec& document,
                                                  std::string_view root_path,
                                                  std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return FileReadResult{std::nullopt, make_error(nudglet::OperationErrorCode::cancelled,
            "Dependency analysis was cancelled while reading local files.")};
    }
    if (document.absolute_path.empty() || document.absolute_path.size() > kMaximumPathBytes ||
        !safe_relative_path(document.relative_path)) {
        return FileReadResult{std::nullopt, make_error(nudglet::OperationErrorCode::invalid_input,
            "A dependency document path is invalid or exceeds the supported bound.")};
    }
    try {
        const auto root = std::filesystem::u8path(std::string(root_path));
        const auto candidate = std::filesystem::u8path(document.absolute_path);
        std::filesystem::path relative;
        std::string path_error;
        const auto canonical_file = canonical_within_root(root, candidate, relative, path_error);
        if (!canonical_file.has_value() || path_to_utf8(relative) != document.relative_path) {
            return FileReadResult{std::nullopt, make_error(nudglet::OperationErrorCode::invalid_input,
                path_error.empty() ? "A selected document moved outside the project root." : path_error)};
        }
        std::size_t opened_size = 0U;
#if defined(_WIN32)
        if (windows_path_is_remote(*canonical_file)) {
            return FileReadResult{std::nullopt, make_error(nudglet::OperationErrorCode::invalid_input,
                "Detected network and UNC dependency documents are not accepted. Choose a local file.")};
        }
        ScopedHandle input(CreateFileW(canonical_file->native().c_str(), GENERIC_READ, FILE_SHARE_READ,
            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (!input.valid()) {
            return FileReadResult{std::nullopt, make_error(nudglet::OperationErrorCode::io_error,
                "A selected dependency document could not be opened for reading.")};
        }
        FILE_ATTRIBUTE_TAG_INFO attributes{};
        FILE_STANDARD_INFO standard{};
        if (GetFileType(input.get()) != FILE_TYPE_DISK ||
            !GetFileInformationByHandleEx(input.get(), FileAttributeTagInfo, &attributes, sizeof(attributes)) ||
            (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0U ||
            !GetFileInformationByHandleEx(input.get(), FileStandardInfo, &standard, sizeof(standard)) ||
            standard.Directory || standard.EndOfFile.QuadPart < 0 ||
            static_cast<unsigned long long>(standard.EndOfFile.QuadPart) > sbom::kDependencySbomMaximumDocumentBytes ||
            !windows_handle_matches_path(input.get(), *canonical_file)) {
            return FileReadResult{std::nullopt, make_error(nudglet::OperationErrorCode::invalid_input,
                "The dependency document changed after selection or is not a safe local regular file.")};
        }
        opened_size = static_cast<std::size_t>(standard.EndOfFile.QuadPart);
#else
        struct stat expected_status{};
        if (::stat(canonical_file->c_str(), &expected_status) != 0 || !S_ISREG(expected_status.st_mode)) {
            return FileReadResult{std::nullopt, make_error(nudglet::OperationErrorCode::invalid_input,
                "A selected dependency document must be a regular file.")};
        }
        ScopedFd input(open_canonical_no_follow(*canonical_file));
        if (!input.valid()) {
            return FileReadResult{std::nullopt, make_error(nudglet::OperationErrorCode::io_error,
                "A selected dependency document could not be opened without following symbolic links.")};
        }
        struct stat opened_status{};
        if (::fstat(input.get(), &opened_status) != 0 || !S_ISREG(opened_status.st_mode) ||
            expected_status.st_dev != opened_status.st_dev || expected_status.st_ino != opened_status.st_ino ||
            opened_status.st_size < 0 ||
            static_cast<unsigned long long>(opened_status.st_size) > sbom::kDependencySbomMaximumDocumentBytes) {
            return FileReadResult{std::nullopt, make_error(nudglet::OperationErrorCode::invalid_input,
                "The dependency document changed after selection or is not a regular file.")};
        }
        opened_size = static_cast<std::size_t>(opened_status.st_size);
#endif
        if (opened_size > sbom::kDependencySbomMaximumDocumentBytes) {
            return FileReadResult{std::nullopt, make_error(nudglet::OperationErrorCode::invalid_input,
                "Each dependency document is limited to 1 MiB.")};
        }
        std::string contents;
        contents.reserve(opened_size);
        std::array<char, 16U * 1024U> buffer{};
        for (;;) {
            if (cancellation.stop_requested()) {
                return FileReadResult{std::nullopt, make_error(nudglet::OperationErrorCode::cancelled,
                    "Dependency analysis was cancelled while reading local files.")};
            }
#if defined(_WIN32)
            DWORD count = 0U;
            if (!ReadFile(input.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr)) {
                return FileReadResult{std::nullopt, make_error(nudglet::OperationErrorCode::io_error,
                    "A selected dependency document could not be read completely.")};
            }
            if (count == 0U) break;
            const auto bytes = static_cast<std::size_t>(count);
#else
            const auto count = ::read(input.get(), buffer.data(), buffer.size());
            if (count < 0) {
                if (errno == EINTR) continue;
                return FileReadResult{std::nullopt, make_error(nudglet::OperationErrorCode::io_error,
                    "A selected dependency document could not be read completely.")};
            }
            if (count == 0) break;
            const auto bytes = static_cast<std::size_t>(count);
#endif
            if (bytes > sbom::kDependencySbomMaximumDocumentBytes - contents.size()) {
                return FileReadResult{std::nullopt, make_error(nudglet::OperationErrorCode::invalid_input,
                    "A dependency document grew beyond the 1 MiB limit while being read.")};
            }
            contents.append(buffer.data(), bytes);
        }
        if (contents.size() != opened_size) {
            return FileReadResult{std::nullopt, make_error(nudglet::OperationErrorCode::io_error,
                "A selected dependency document changed size while it was being read.")};
        }
        return FileReadResult{std::move(contents), std::nullopt};
    } catch (const std::exception&) {
        return FileReadResult{std::nullopt, make_error(nudglet::OperationErrorCode::io_error,
            "A selected dependency document path could not be read.")};
    }
}

using SbomFileWriteResult = dependency_sbom_workspace_detail::FileWriteResult;

[[nodiscard]] std::optional<std::string> current_utc_timestamp() noexcept {
    const auto now = std::chrono::system_clock::now();
    const auto seconds = std::chrono::time_point_cast<std::chrono::seconds>(now);
    const std::time_t value = std::chrono::system_clock::to_time_t(seconds);
    std::tm utc{};
#if defined(_WIN32)
    if (gmtime_s(&utc, &value) != 0) return std::nullopt;
#else
    if (gmtime_r(&value, &utc) == nullptr) return std::nullopt;
#endif
    std::array<char, 21U> buffer{};
    if (std::strftime(buffer.data(), buffer.size(), "%Y-%m-%dT%H:%M:%SZ", &utc) != 20U) {
        return std::nullopt;
    }
    return std::string(buffer.data(), 20U);
}

#if !defined(_WIN32)
[[nodiscard]] int open_local_directory_no_follow(const std::filesystem::path& path) {
#if defined(O_NOFOLLOW) && defined(O_DIRECTORY) && defined(O_CLOEXEC)
    if (!path.is_absolute()) return -1;
    ScopedFd directory(::open("/", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!directory.valid()) return -1;
    for (const auto& component : path.relative_path()) {
        const auto name = component.native();
        if (name.empty() || name == "." || name == "..") return -1;
        const int next = ::openat(directory.get(), name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0) return -1;
        directory.reset(next);
    }
    return directory.get() < 0 ? -1 : directory.release();
#else
    (void)path;
    errno = ENOTSUP;
    return -1;
#endif
}
#endif

[[nodiscard]] SbomFileWriteResult write_new_verified_sbom(
    const std::filesystem::path& requested_path, std::string_view contents, std::stop_token cancellation) {
    if (contents.empty() || contents.size() > sbom::kDependencySbomMaximumResultBytes) {
        return {false, false, "The generated SBOM exceeded the 8 MiB output limit; no file was written."};
    }
    if (cancellation.stop_requested()) {
        return {false, true, "SBOM export was cancelled before file creation."};
    }
    try {
        if (!requested_path.is_absolute() || requested_path.filename().empty() ||
            requested_path.filename() == "." || requested_path.filename() == "..") {
            return {false, false, "Choose an absolute local output file name."};
        }
        std::error_code filesystem_error;
        const auto parent = std::filesystem::canonical(requested_path.parent_path(), filesystem_error);
        if (filesystem_error || parent.empty() || !std::filesystem::is_directory(parent)) {
            return {false, false, "The selected output folder is unavailable or is not a local directory."};
        }
        const auto destination = parent / requested_path.filename();
        const auto destination_text = path_to_utf8(destination);
        if (destination_text.empty() || destination_text.size() > kMaximumPathBytes ||
            !valid_utf8(destination_text)) {
            return {false, false, "The SBOM output path exceeds the supported path limit."};
        }
#if defined(_WIN32)
        if (windows_path_is_remote(parent) || windows_path_is_remote(destination)) {
            return {false, false, "Network, UNC, and unknown Windows output locations are not accepted."};
        }
        HANDLE file = CreateFileW(destination.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0U, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            return {false, false, error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS
                ? "That output file already exists. Choose a new name; existing files are never replaced."
                : "The SBOM file could not be created in the selected local folder."};
        }
        bool success = true;
        std::size_t offset = 0U;
        while (success && offset < contents.size()) {
            if (cancellation.stop_requested()) { success = false; break; }
            const auto count = std::min<std::size_t>(contents.size() - offset, 64U << 10U);
            DWORD written = 0U;
            if (!WriteFile(file, contents.data() + offset, static_cast<DWORD>(count), &written, nullptr) ||
                written == 0U) {
                success = false;
                break;
            }
            offset += written;
        }
        if (success && !FlushFileBuffers(file)) success = false;
        LARGE_INTEGER beginning{};
        if (success && !SetFilePointerEx(file, beginning, nullptr, FILE_BEGIN)) success = false;
        offset = 0U;
        while (success && offset < contents.size()) {
            if (cancellation.stop_requested()) { success = false; break; }
            const auto count = std::min<std::size_t>(contents.size() - offset, 64U << 10U);
            std::array<char, 64U << 10U> buffer{};
            DWORD read = 0U;
            if (!ReadFile(file, buffer.data(), static_cast<DWORD>(count), &read, nullptr) || read == 0U ||
                read > count || std::string_view(buffer.data(), read) != contents.substr(offset, read)) {
                success = false;
                break;
            }
            offset += read;
        }
        if (success) {
            char extra{};
            DWORD read = 0U;
            if (!ReadFile(file, &extra, 1U, &read, nullptr) || read != 0U) success = false;
        }
        const bool was_cancelled = cancellation.stop_requested();
        if (!success || was_cancelled) {
            FILE_DISPOSITION_INFO disposition{};
            disposition.DeleteFile = TRUE;
            const bool removed = SetFileInformationByHandle(file, FileDispositionInfo, &disposition,
                sizeof(disposition)) != 0;
            CloseHandle(file);
            if (was_cancelled) {
                return {false, true, removed
                    ? "SBOM export was cancelled; its incomplete output file was removed."
                    : "SBOM export was cancelled, but its incomplete output file could not be removed."};
            }
            return {false, false, removed
                ? "SBOM write or readback verification failed; the incomplete file was removed."
                : "SBOM write or readback verification failed; incomplete-file cleanup also failed."};
        }
        CloseHandle(file);
        return {true, false, "SBOM created as a new file and verified by exact byte-for-byte readback."};
#else
        const int directory = open_local_directory_no_follow(parent);
        if (directory < 0) {
            return {false, false, "The SBOM output folder could not be opened without following symbolic links."};
        }
        const auto filename = destination.filename().native();
        const int file = ::openat(directory, filename.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (file < 0) {
            const int error = errno;
            ::close(directory);
            return {false, false, error == EEXIST
                ? "That output file already exists. Choose a new name; existing files are never replaced."
                : "The SBOM file could not be created in the selected local folder."};
        }
        struct stat created_status{};
        bool success = ::fstat(file, &created_status) == 0 && S_ISREG(created_status.st_mode);
        std::size_t offset = 0U;
        while (success && offset < contents.size()) {
            if (cancellation.stop_requested()) { success = false; break; }
            const auto count = std::min<std::size_t>(contents.size() - offset, 64U << 10U);
            const auto written = ::write(file, contents.data() + offset, count);
            if (written < 0) {
                if (errno == EINTR) continue;
                success = false;
                break;
            }
            if (written == 0) { success = false; break; }
            offset += static_cast<std::size_t>(written);
        }
        if (success && ::fsync(file) != 0) success = false;
        if (success && ::lseek(file, 0, SEEK_SET) < 0) success = false;
        offset = 0U;
        while (success && offset < contents.size()) {
            if (cancellation.stop_requested()) { success = false; break; }
            std::array<char, 64U << 10U> buffer{};
            const auto count = std::min<std::size_t>(contents.size() - offset, buffer.size());
            const auto read = ::read(file, buffer.data(), count);
            if (read < 0) {
                if (errno == EINTR) continue;
                success = false;
                break;
            }
            if (read == 0 || static_cast<std::size_t>(read) > count ||
                std::string_view(buffer.data(), static_cast<std::size_t>(read)) !=
                    contents.substr(offset, static_cast<std::size_t>(read))) {
                success = false;
                break;
            }
            offset += static_cast<std::size_t>(read);
        }
        if (success) {
            char extra{};
            const auto read = ::read(file, &extra, 1U);
            if (read != 0) success = false;
        }
        const bool was_cancelled = cancellation.stop_requested();
        if (::close(file) != 0) success = false;
        if (success && !was_cancelled && ::fsync(directory) != 0) success = false;
        if (!success || was_cancelled) {
            struct stat current_status{};
            const bool same_created_file = ::fstatat(directory, filename.c_str(), &current_status,
                AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(current_status.st_mode) &&
                current_status.st_dev == created_status.st_dev && current_status.st_ino == created_status.st_ino;
            const bool removed = same_created_file && ::unlinkat(directory, filename.c_str(), 0) == 0;
            (void)::fsync(directory);
            ::close(directory);
            if (was_cancelled) {
                return {false, true, removed
                    ? "SBOM export was cancelled; its incomplete output file was removed."
                    : "SBOM export was cancelled, but its incomplete output file could not be removed."};
            }
            return {false, false, removed
                ? "SBOM write or readback verification failed; the incomplete file was removed."
                : "SBOM write or readback verification failed; incomplete-file cleanup also failed."};
        }
        ::close(directory);
        return {true, false, "SBOM created as a new file and verified by exact byte-for-byte readback."};
#endif
    } catch (const std::exception&) {
        return {false, false, "The selected SBOM output path could not be used safely."};
    }
}

[[nodiscard]] std::string plural(std::size_t count, std::string_view word) {
    std::string output = std::to_string(count);
    output.push_back(' ');
    output.append(word);
    if (count != 1U) output.push_back('s');
    return output;
}

void make_caption(int x, int y, int width, const char* label) {
    auto* caption = new Fl_Box(x, y, width, 20, label);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(11);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 30, label);
    button->labelsize(11);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] Fl_Multiline_Input* make_readonly_text(int x, int y, int width, int height) {
    auto* input = new Fl_Multiline_Input(x, y, width, height);
    input->readonly(1);
    input->textsize(11);
    input->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
    return input;
}

} // namespace

namespace dependency_sbom_workspace_detail {

AuditResult audit_selected_documents(std::string_view project_root,
                                     std::span<const SelectedDocument> documents,
                                     std::stop_token cancellation,
                                     std::stop_token worker_cancellation,
                                     const DocumentReader& reader) {
    AuditResult result;
    const auto was_cancelled = [&] {
        return cancellation.stop_requested() || worker_cancellation.stop_requested();
    };
    try {
        if (was_cancelled()) {
            result.error = make_error(nudglet::OperationErrorCode::cancelled,
                "Dependency inventory inspection was cancelled.");
            return result;
        }

        std::vector<std::string> contents;
        contents.reserve(documents.size());
        std::size_t total_bytes = 0U;
        for (const auto& document : documents) {
            if (was_cancelled()) {
                result.error = make_error(nudglet::OperationErrorCode::cancelled,
                    "Dependency analysis was cancelled while reading local files.");
                break;
            }
            auto loaded = reader
                ? reader(document, project_root, cancellation)
                : read_local_document(document, project_root, cancellation);
            if (loaded.error.has_value()) {
                result.error = std::move(loaded.error);
                break;
            }
            if (!loaded.contents.has_value()) {
                result.error = make_error(nudglet::OperationErrorCode::internal_error,
                    "A selected dependency document reader returned no contents.");
                break;
            }
            if (loaded.contents->size() > sbom::kDependencySbomMaximumTotalInputBytes - total_bytes) {
                result.error = make_error(nudglet::OperationErrorCode::invalid_input,
                    "Selected dependency documents exceed the 16 MiB total input limit.");
                break;
            }
            total_bytes += loaded.contents->size();
            contents.push_back(std::move(*loaded.contents));
        }

        if (!result.error.has_value() && !was_cancelled()) {
            std::vector<sbom::DependencySbomDocument> inputs;
            inputs.reserve(documents.size());
            for (std::size_t index = 0U; index < documents.size(); ++index) {
                inputs.push_back(sbom::DependencySbomDocument{
                    documents[index].relative_path, documents[index].format, contents[index]});
            }
            sbom::DependencySbomOptions options;
            auto audited = sbom::audit_dependency_sbom(inputs, options, cancellation);
            if (const auto* error = std::get_if<nudglet::OperationError>(&audited)) {
                result.error = *error;
            } else {
                result.report = std::get<sbom::DependencySbomReport>(std::move(audited));
            }
        }
    } catch (const std::exception&) {
        result.error = make_error(nudglet::OperationErrorCode::internal_error,
            "Dependency analysis stopped after an internal processing error.");
    } catch (...) {
        result.error = make_error(nudglet::OperationErrorCode::internal_error,
            "Dependency analysis stopped after an internal processing error.");
    }

    if (was_cancelled()) {
        result.report.reset();
        result.error = make_error(nudglet::OperationErrorCode::cancelled,
            "Dependency analysis was cancelled. Partial results were discarded.");
    }
    return result;
}

OperationResult<std::string> serialize_selected_sbom(const sbom::DependencySbomReport& report,
                                                      SbomFormat format,
                                                      std::string_view spdx_created_utc) {
    if (format == SbomFormat::cyclonedx_json) return sbom::generate_cyclonedx_json(report);
    if (spdx_created_utc.empty()) {
        const auto timestamp = current_utc_timestamp();
        if (!timestamp.has_value()) {
            return make_error(nudglet::OperationErrorCode::internal_error,
                "The current UTC system-clock time could not be obtained.");
        }
        return sbom::generate_spdx_json(report, *timestamp);
    }
    return sbom::generate_spdx_json(report, spdx_created_utc);
}

FileWriteResult create_new_verified_sbom(const std::filesystem::path& path,
                                         std::string_view contents,
                                         std::stop_token cancellation) {
    return write_new_verified_sbom(path, contents, cancellation);
}

bool can_start_sbom_export(bool busy, bool has_report, bool has_output_path) noexcept {
    return !busy && has_report && has_output_path;
}

std::string component_value_for_display(const sbom::DependencySbomComponent& component,
                                        bool reveal_values) {
    if (!reveal_values) return "[package value hidden]";
    std::string value = safe_display(component.name, 240U);
    if (component.version.has_value()) value.append("@").append(safe_display(*component.version, 120U));
    else if (component.version_constraint.has_value()) {
        value.append(" ").append(safe_display(*component.version_constraint, 120U));
    }
    return value;
}

std::string source_detail_for_display(std::string_view source_file,
                                      std::string_view source_locator,
                                      bool reveal_paths) {
    if (!reveal_paths) return "Source path and locator: hidden";
    std::string output = "Source file: ";
    output.append(safe_display(source_file, 1'024U)).append("\nSource locator: ")
        .append(safe_display(source_locator, 1'024U));
    return output;
}

} // namespace dependency_sbom_workspace_detail

class DependencySbomAuditorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) {
        build_page();
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (page_ != nullptr) {
            if (page_->parent() != nullptr) page_->parent()->remove(page_);
            delete page_;
            page_ = nullptr;
        }
    }

private:
    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_completion();
        Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->handle_action(context->action);
        }
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void set_status(std::string_view message) {
        if (status_ != nullptr) status_->copy_label(std::string(message).c_str());
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 16;
        const int full = std::max(120, width - 32);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Dependency SBOM Auditor");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 9, full, 38,
            "Audit explicitly selected npm, Cargo, and vcpkg dependency documents locally. No network, package manager, shell command, database, or source-file write is used.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        make_caption(left, y + 49, 300, "Project root for relative source paths");
        project_root_input_ = new Fl_Input(left, y + 70, full - 172, 28);
        project_root_input_->readonly(1);
        project_root_input_->textsize(11);
        choose_root_button_ = make_button(left + full - 162, y + 69, 162, "Choose project folder...");

        const int row_y = y + 106;
        add_documents_button_ = make_button(left, row_y, 185, "Add dependency files...", true);
        remove_document_button_ = make_button(left + 195, row_y, 150, "Remove selected file");
        clear_documents_button_ = make_button(left + 355, row_y, 142, "Clear file list");
        selected_count_ = new Fl_Box(left + 510, row_y, std::max(80, full - 510), 30,
                                     "No dependency files selected.");
        selected_count_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        selected_count_->labelsize(11);

        files_ = new Fl_Hold_Browser(left, y + 142, full, 112);
        files_->textsize(11);

        reveal_paths_ = new Fl_Check_Button(left, y + 259, std::max(200, full / 2 - 8), 22,
            "Reveal project paths and source locators");
        reveal_paths_->value(0);
        reveal_values_ = new Fl_Check_Button(left + full / 2, y + 259, full - full / 2, 22,
            "Reveal package names, versions, PURLs, and license expressions");
        reveal_values_->value(0);

        audit_button_ = make_button(left, y + 289, 145, "Audit selected files", true);
        cancel_button_ = make_button(left + 155, y + 289, 112, "Cancel operation");
        clear_button_ = make_button(left + 277, y + 289, 185, "Clear inputs and report");
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 472, y + 289, std::max(100, full - 472), 34,
            "Select a project folder and dependency documents to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        const int views_y = y + 333;
        const int views_height = std::max(190, height - 343);
        views_ = new Fl_Tabs(left, views_y, full, views_height);
        views_->begin();
        report_page_ = new Fl_Group(left, views_y + 24, full, views_height - 24, "Inventory & findings");
        report_page_->begin();
        summary_ = make_readonly_text(left + 10, views_y + 31, full - 20, 54);
        summary_->value("No audit report yet. Package values and source paths remain hidden in the workspace until revealed.");
        make_caption(left + 10, views_y + 88, 72, "Show");
        report_view_ = new Fl_Choice(left + 66, views_y + 86, 210, 25);
        report_view_->add("Findings");
        report_view_->add("Components");
        report_view_->add("Relationships");
        report_view_->add("License inventory");
        report_view_->value(0);
        page_status_ = new Fl_Box(left + 288, views_y + 86, std::max(100, full - 298), 28,
                                  "No rows to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_status_->labelsize(11);
        rows_ = new Fl_Hold_Browser(left + 10, views_y + 117, full - 20,
                                    std::max(60, views_height - 267));
        rows_->textsize(11);
        previous_page_ = make_button(left + 10, views_y + views_height - 145, 106, "Previous page");
        next_page_ = make_button(left + 124, views_y + views_height - 145, 106, "Next page");
        detail_ = make_readonly_text(left + 10, views_y + views_height - 108, full - 20, 98);
        detail_->value("Select a row to review its finding, component, relationship, or license inventory details.");
        report_page_->end();

        scope_page_ = new Fl_Group(left, views_y + 24, full, views_height - 24, "Coverage & safeguards");
        scope_page_->begin();
        auto* scope = make_readonly_text(left + 10, views_y + 32, full - 20, std::max(140, views_height - 52));
        scope->value(
            "Input scope: this workspace reads only files you explicitly select from the chosen project root. It does not recurse through directories or search for other manifests. Files must remain inside the project root; symbolic links are rejected. It reads source text without modifying it and does not start package managers, inspect a registry, access the network, or execute project code.\n\n"
            "Recognized document names and formats: package.json and package-lock.json (npm lockfile versions 1–3), Cargo.toml and Cargo.lock, and vcpkg.json. The extension/name selects the parser profile. Other formats and differently named files are not supported by this workspace. Multiple nested project manifests can be selected when they use these names.\n\n"
            "The core combines manifest declarations with lockfile versions and dependency edges where available. It reports unresolved relationships and licenses instead of guessing. License expressions are included only when recognized as supported SPDX syntax and identifiers. Potential compatibility findings use a small disclosed heuristic rule set and require human review; they are not legal advice.\n\n"
            "Hard bounds: 1,000 documents; 1 MiB per file; 16 MiB total input; 200,000 JSON/TOML nodes; nesting depth 128; 100,000 components; 200,000 relationships; 20,000 findings; and 8 MiB of bounded report data. Cancellation discards partial results. Results are paged. Paths, locators, package names, versions, PURLs, and license expressions are hidden until their separate disclosure controls are selected. Optional SPDX and CycloneDX JSON exports are explicitly selected and written as new local files with exact byte-for-byte readback verification.");
        scope_page_->end();

        export_page_ = new Fl_Group(left, views_y + 24, full, views_height - 24, "Generate SBOM");
        export_page_->begin();
        make_caption(left + 10, views_y + 38, 170, "SBOM format");
        sbom_format_ = new Fl_Choice(left + 10, views_y + 61, 250, 27);
        sbom_format_->add("SPDX JSON 2.3");
        sbom_format_->add("CycloneDX JSON 1.5");
        sbom_format_->value(0);
        sbom_format_->tooltip("Choose the SBOM serialization format explicitly. SPDX includes a current UTC creation timestamp; CycloneDX omits its optional timestamp.");
        format_note_ = make_readonly_text(left + 10, views_y + 98, full - 20, 88);
        format_note_->value("SPDX embeds the actual current UTC system-clock time captured when export begins. The timestamp is required by the core SPDX serializer and makes the output time-specific.");
        make_caption(left + 10, views_y + 194, 170, "New output file");
        sbom_output_path_ = new Fl_Input(left + 10, views_y + 216, std::max(100, full - 186), 28);
        sbom_output_path_->readonly(1);
        sbom_output_path_->textsize(11);
        choose_sbom_output_button_ = make_button(left + full - 166, views_y + 215, 156, "Choose output file…");
        export_sbom_button_ = make_button(left + 10, views_y + 255, 160, "Export SBOM…", true);
        export_sbom_button_->deactivate();
        export_status_ = new Fl_Box(left + 181, views_y + 253, std::max(100, full - 191), 40,
            "Run an audit, choose a format, and select a new local output file.");
        export_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        export_status_->labelsize(11);
        auto* export_safeguards = make_readonly_text(left + 10, views_y + 301, full - 20,
            std::max(70, views_height - 340));
        export_safeguards->value(
            "The serializer uses the existing bounded audit report. Output is limited to 8 MiB, created exclusively, and never replaces an existing file. The workspace flushes and reads the new file back to verify every byte. If a write, verification, or cancellation step fails, the incomplete file is removed when possible. The export contains the report's package, version, relationship, PURL, license, and source-reference data regardless of the separate on-screen disclosure controls.");
        export_page_->end();
        views_->end();
        page_->end();
        parent_tabs_->end();

        bind(choose_root_button_, Action::choose_root, 0U);
        bind(add_documents_button_, Action::add_documents, 1U);
        bind(remove_document_button_, Action::remove_document, 2U);
        bind(clear_documents_button_, Action::clear_documents, 3U);
        bind(audit_button_, Action::audit, 4U);
        bind(cancel_button_, Action::cancel, 5U);
        bind(clear_button_, Action::clear_workspace, 6U);
        bind(report_view_, Action::view_changed, 7U);
        bind(previous_page_, Action::previous_page, 8U);
        bind(next_page_, Action::next_page, 9U);
        bind(reveal_paths_, Action::reveal_paths, 10U);
        bind(reveal_values_, Action::reveal_values, 11U);
        bind(sbom_format_, Action::sbom_format_changed, 12U);
        bind(choose_sbom_output_button_, Action::choose_sbom_output, 13U);
        bind(export_sbom_button_, Action::export_sbom, 14U);
        rows_->callback(action_callback, &contexts_[15]);
        contexts_[15] = ActionContext{this, Action::select_report_row};
        update_file_list();
        update_page_controls();
        update_export_controls();
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_root:
            choose_project_root();
            break;
        case Action::add_documents:
            add_documents();
            break;
        case Action::remove_document:
            remove_selected_document();
            break;
        case Action::clear_documents:
            if (!busy_) {
                documents_.clear();
                update_file_list();
                invalidate_stale_report();
                set_status("The selected document list was cleared. Source files were not changed.");
            }
            break;
        case Action::audit:
            start_audit();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The current audit or SBOM output step is stopping; partial audit results are discarded and incomplete export files are removed when possible.");
                if (export_active_ && export_status_ != nullptr && worker_.joinable()) {
                    export_status_->copy_label("Cancellation requested. A partially written SBOM will be removed when possible.");
                }
            }
            break;
        case Action::clear_workspace:
            clear_workspace();
            break;
        case Action::view_changed:
            page_index_ = 0U;
            render_page();
            break;
        case Action::previous_page:
            if (!busy_ && page_index_ > 0U) {
                --page_index_;
                render_page();
            }
            break;
        case Action::next_page:
            if (!busy_ && page_index_ + 1U < page_count()) {
                ++page_index_;
                render_page();
            }
            break;
        case Action::reveal_paths:
        case Action::reveal_values:
            if (!busy_) {
                update_file_list();
                if (report_) summary_->value(build_summary().c_str());
                render_page();
            }
            break;
        case Action::sbom_format_changed:
            update_format_note();
            break;
        case Action::choose_sbom_output:
            choose_sbom_output();
            break;
        case Action::export_sbom:
            start_sbom_export();
            break;
        case Action::select_report_row:
            show_selected_row();
            break;
        }
    }

    void choose_project_root() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose the project root for selected dependency files");
        chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
        chooser.options(0);
        if (!project_root_path_.empty()) chooser.directory(project_root_path_.c_str());
        const int result = chooser.show();
        if (result != 0 || chooser.filename() == nullptr) return;
        try {
            const auto selected = std::filesystem::u8path(chooser.filename());
            std::error_code filesystem_error;
            const auto canonical = std::filesystem::canonical(selected, filesystem_error);
            if (filesystem_error || !std::filesystem::is_directory(canonical)) {
                set_status("Choose an available local project directory.");
                return;
            }
            const auto path = path_to_utf8(canonical);
            if (path.size() > kMaximumPathBytes) {
                set_status("The selected project path exceeds the supported path length.");
                return;
            }
            if (path != project_root_path_) {
                documents_.clear();
                report_.reset();
                rows_->clear();
                page_index_ = 0U;
                summary_->value("Project root changed. Add dependency files and run a new audit.");
                detail_->value("The previous report was cleared because the project root changed.");
                export_status_->copy_label("The project root changed. Run a new audit before exporting an SBOM.");
                update_export_controls();
            }
            project_root_path_ = path;
            update_root_display();
            update_file_list();
            update_page_controls();
            set_status("Project root selected. Only files you add explicitly will be read.");
        } catch (const std::exception&) {
            set_status("The selected project directory path could not be interpreted.");
        }
    }

    void add_documents() {
        if (busy_) return;
        if (project_root_path_.empty()) {
            set_status("Choose a project root before adding dependency files.");
            return;
        }
        Fl_Native_File_Chooser chooser;
        chooser.title("Select dependency documents inside the chosen project root");
        chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
        chooser.options(0);
        chooser.directory(project_root_path_.c_str());
        chooser.filter("Supported dependency documents\t*.{json,toml,lock}\nAll files\t*");
        const int result = chooser.show();
        if (result != 0) {
            if (result < 0) set_status("The local file picker could not open.");
            return;
        }
        const int selected_count = chooser.count();
        if (selected_count <= 0) return;
        if (static_cast<std::size_t>(selected_count) > sbom::kDependencySbomMaximumDocuments - documents_.size()) {
            set_status("The selected batch would exceed the 1,000-document limit.");
            return;
        }
        std::size_t added = 0U;
        std::size_t skipped = 0U;
        for (int index = 0; index < selected_count; ++index) {
            const char* raw = chooser.filename(index);
            if (raw == nullptr) {
                ++skipped;
                continue;
            }
            try {
                const auto candidate = std::filesystem::u8path(raw);
                const auto format = infer_format(candidate);
                if (!format.has_value()) {
                    ++skipped;
                    continue;
                }
                const auto root = std::filesystem::u8path(project_root_path_);
                std::filesystem::path relative;
                std::string path_error;
                const auto canonical = canonical_within_root(root, candidate, relative, path_error);
                if (!canonical.has_value()) {
                    ++skipped;
                    continue;
                }
                std::error_code filesystem_error;
                const auto size = std::filesystem::file_size(*canonical, filesystem_error);
                if (filesystem_error || size > sbom::kDependencySbomMaximumDocumentBytes) {
                    ++skipped;
                    continue;
                }
                DocumentSpec spec{path_to_utf8(*canonical), path_to_utf8(relative), *format};
                const bool duplicate = std::any_of(documents_.begin(), documents_.end(), [&spec](const auto& existing) {
                    return existing.relative_path == spec.relative_path && existing.format == spec.format;
                });
                if (duplicate) {
                    ++skipped;
                    continue;
                }
                documents_.push_back(std::move(spec));
                ++added;
            } catch (const std::exception&) {
                ++skipped;
            }
        }
        update_file_list();
        invalidate_stale_report();
        std::string status = "Added ";
        status.append(std::to_string(added)).append(" supported document(s).");
        if (skipped != 0U) {
            status.append(" Skipped ").append(std::to_string(skipped))
                .append(" unsupported, duplicate, outside-root, invalid, or oversized selection(s).");
        }
        set_status(status);
    }

    void remove_selected_document() {
        if (busy_) return;
        const int row = files_->value();
        if (row < 1 || static_cast<std::size_t>(row) > documents_.size()) {
            set_status("Select a dependency document row to remove it from the review list.");
            return;
        }
        documents_.erase(documents_.begin() + (row - 1));
        update_file_list();
        invalidate_stale_report();
        set_status("The selected document was removed from the review list; its source file was not changed.");
    }

    void update_root_display() {
        if (project_root_path_.empty()) {
            project_root_input_->value("No project root selected");
        } else if (reveal_paths_->value() != 0) {
            project_root_input_->value(safe_display(project_root_path_, kMaximumPathBytes).c_str());
        } else {
            project_root_input_->value("Project root selected (path hidden)");
        }
    }

    void update_file_list() {
        if (files_ == nullptr) return;
        files_->clear();
        for (std::size_t index = 0U; index < documents_.size(); ++index) {
            const auto& document = documents_[index];
            std::string label = "Document ";
            label.append(std::to_string(index + 1U)).append(" | ")
                .append(sbom::to_string(document.format)).append(" | ");
            if (reveal_paths_ != nullptr && reveal_paths_->value() != 0) {
                label.append(safe_display(document.relative_path, 320U));
            } else {
                label.append("project-relative path hidden");
            }
            files_->add(browser_safe(label).c_str());
        }
        if (selected_count_ != nullptr) {
            selected_count_->copy_label((plural(documents_.size(), "document") + " selected").c_str());
        }
        update_root_display();
    }

    [[nodiscard]] bool spdx_selected() const noexcept {
        return sbom_format_ == nullptr || sbom_format_->value() == 0;
    }

    void update_format_note() {
        if (format_note_ == nullptr || sbom_format_ == nullptr) return;
        format_note_->value(spdx_selected()
            ? "SPDX embeds the actual current UTC system-clock time captured when export begins. The timestamp is required by the core SPDX serializer and makes the output time-specific."
            : "CycloneDX JSON output omits its optional timestamp and remains deterministic for the same audit report. The source references included in the SBOM are present even while hidden in the on-screen review.");
    }

    void update_export_controls() {
        if (export_sbom_button_ == nullptr) return;
        if (!dependency_sbom_workspace_detail::can_start_sbom_export(
                busy_, report_.has_value(), !sbom_output_path_text_.empty())) {
            export_sbom_button_->deactivate();
        }
        else export_sbom_button_->activate();
        if (busy_) {
            if (sbom_format_ != nullptr) sbom_format_->deactivate();
            if (choose_sbom_output_button_ != nullptr) choose_sbom_output_button_->deactivate();
        } else {
            if (sbom_format_ != nullptr) sbom_format_->activate();
            if (choose_sbom_output_button_ != nullptr) choose_sbom_output_button_->activate();
        }
    }

    void choose_sbom_output() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose a new local SBOM output file");
        chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
        chooser.options(0);
        if (spdx_selected()) {
            chooser.filter("SPDX JSON files\t*.spdx.json\nJSON files\t*.json\nAll files\t*");
            chooser.preset_file("dependency-sbom.spdx.json");
        } else {
            chooser.filter("CycloneDX JSON files\t*.cdx.json\nJSON files\t*.json\nAll files\t*");
            chooser.preset_file("dependency-sbom.cdx.json");
        }
        if (!sbom_output_path_text_.empty()) {
            try {
                const auto previous = std::filesystem::u8path(sbom_output_path_text_);
                if (!previous.parent_path().empty()) {
                    const auto previous_directory = path_to_utf8(previous.parent_path());
                    chooser.directory(previous_directory.c_str());
                }
                const auto previous_filename = path_to_utf8(previous.filename());
                chooser.preset_file(previous_filename.c_str());
            } catch (const std::exception&) {
                // Keep the format-specific default when the old path cannot be decoded.
            }
        }
        const int result = chooser.show();
        if (result != 0 || chooser.filename() == nullptr) return;
        try {
            const auto selected = std::filesystem::u8path(chooser.filename());
            if (!selected.is_absolute() || selected.filename().empty() || selected.filename() == "." ||
                selected.filename() == "..") {
                set_status("Choose an absolute local output file name.");
                return;
            }
            std::error_code filesystem_error;
            const auto parent = std::filesystem::canonical(selected.parent_path(), filesystem_error);
            if (filesystem_error || parent.empty() || !std::filesystem::is_directory(parent)) {
                set_status("The selected output folder is unavailable or is not a local directory.");
                return;
            }
#if defined(_WIN32)
            if (windows_path_is_remote(parent)) {
                set_status("Network, UNC, and unknown Windows output folders are not accepted.");
                return;
            }
#endif
            const auto destination = parent / selected.filename();
            const auto path_text = path_to_utf8(destination);
            if (path_text.empty() || path_text.size() > kMaximumPathBytes || !valid_utf8(path_text)) {
                set_status("The selected SBOM output path exceeds the supported path limit.");
                return;
            }
            sbom_output_path_text_ = path_text;
            sbom_output_path_->value(safe_display(sbom_output_path_text_, kMaximumPathBytes).c_str());
            export_status_->copy_label(report_
                ? "Ready to create a new SBOM file. Existing files will be refused, never replaced."
                : "Output path selected. Run an audit before exporting; existing files will be refused.");
            update_export_controls();
            set_status("The SBOM output file was selected. Export will create it exclusively and verify its bytes.");
        } catch (const std::exception&) {
            set_status("The selected SBOM output path could not be interpreted safely.");
        }
    }

    void start_sbom_export() {
        if (busy_) return;
        if (!report_) {
            set_status("Run a dependency audit before exporting an SBOM.");
            return;
        }
        if (sbom_output_path_text_.empty()) {
            set_status("Choose a new local output file before exporting the SBOM.");
            return;
        }
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        // The report remains immutable while busy; retaining its address avoids a potentially large deep copy.
        const auto* report_snapshot = &*report_;
        const auto destination_text = sbom_output_path_text_;
        const auto selected_format = spdx_selected()
            ? dependency_sbom_workspace_detail::SbomFormat::spdx_json
            : dependency_sbom_workspace_detail::SbomFormat::cyclonedx_json;
        const bool use_spdx = selected_format == dependency_sbom_workspace_detail::SbomFormat::spdx_json;
        export_active_ = true;
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        Completion pending;
        pending.kind = Completion::Kind::sbom_export;
        set_status(use_spdx
            ? "Generating SPDX JSON with the current UTC clock time, then creating and verifying a new local file."
            : "Generating deterministic CycloneDX JSON, then creating and verifying a new local file.");
        export_status_->copy_label("SBOM generation and exclusive output writing are in progress. Cancellation removes incomplete output when possible.");
        set_busy(true);
        try {
            worker_ = std::jthread([this, report_snapshot, destination_text, selected_format, token,
                                    pending = std::move(pending)](std::stop_token thread_stop) mutable {
                auto completion = std::move(pending);
                try {
                    if (thread_stop.stop_requested() || token.stop_requested()) {
                        completion.message = "SBOM export was cancelled before generation; no output file was created.";
                    } else {
                        auto generated = dependency_sbom_workspace_detail::serialize_selected_sbom(
                            *report_snapshot, selected_format);
                        if (const auto* operation_error = std::get_if<nudglet::OperationError>(&generated)) {
                            completion.message = operation_error->code == nudglet::OperationErrorCode::internal_error
                                ? "The current UTC time or SBOM serializer was unavailable; no output file was created."
                                : "The bounded report could not be serialized as the selected SBOM format; no output file was created.";
                        } else if (thread_stop.stop_requested() || token.stop_requested()) {
                            completion.message = "SBOM export was cancelled during generation; no output file was created.";
                        } else {
                            const auto& contents = std::get<std::string>(generated);
                            auto written = dependency_sbom_workspace_detail::create_new_verified_sbom(
                                std::filesystem::u8path(destination_text), contents, token);
                            completion.message = std::move(written.message);
                        }
                    }
                } catch (const std::exception&) {
                    completion.message = "SBOM export stopped after a local processing or file-output error.";
                } catch (...) {
                    completion.message = "SBOM export stopped after an unexpected local error.";
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            export_active_ = false;
            set_busy(false);
            const std::string message = "The SBOM export worker could not be started; no output file was created.";
            export_status_->copy_label(message.c_str());
            set_status(message);
        }
    }

    void start_audit() {
        if (busy_) return;
        if (project_root_path_.empty()) {
            set_status("Choose a project root before starting the dependency audit.");
            return;
        }
        if (documents_.empty()) {
            set_status("Add at least one supported dependency document before starting the audit.");
            return;
        }
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        export_active_ = false;
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        report_.reset();
        rows_->clear();
        page_index_ = 0U;
        summary_->value("Reading explicitly selected files and building a bounded local dependency inventory.");
        detail_->value("No partial report is shown while file reading or analysis is active.");
        export_status_->copy_label("Waiting for the new audit report before SBOM export is available.");
        views_->value(report_page_);
        set_status("The selected files are being read and audited. Source files remain unchanged.");
        set_busy(true);
        RunSnapshot snapshot{project_root_path_, documents_};
        try {
            worker_ = std::jthread([this, snapshot = std::move(snapshot), token](std::stop_token thread_stop) mutable {
                Completion completion;
                auto audit = dependency_sbom_workspace_detail::audit_selected_documents(
                    snapshot.project_root, snapshot.documents, token, thread_stop);
                completion.report = std::move(audit.report);
                completion.error = std::move(audit.error);
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local audit worker could not be started.");
        }
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy_) {
            choose_root_button_->deactivate();
            add_documents_button_->deactivate();
            remove_document_button_->deactivate();
            clear_documents_button_->deactivate();
            audit_button_->deactivate();
            cancel_button_->activate();
            clear_button_->deactivate();
            files_->deactivate();
            reveal_paths_->deactivate();
            reveal_values_->deactivate();
            report_view_->deactivate();
            rows_->deactivate();
            previous_page_->deactivate();
            next_page_->deactivate();
            if (sbom_format_ != nullptr) sbom_format_->deactivate();
            if (choose_sbom_output_button_ != nullptr) choose_sbom_output_button_->deactivate();
            if (export_sbom_button_ != nullptr) export_sbom_button_->deactivate();
        } else {
            choose_root_button_->activate();
            add_documents_button_->activate();
            remove_document_button_->activate();
            clear_documents_button_->activate();
            audit_button_->activate();
            cancel_button_->deactivate();
            clear_button_->activate();
            files_->activate();
            reveal_paths_->activate();
            reveal_values_->activate();
            report_view_->activate();
            rows_->activate();
            previous_page_->activate();
            next_page_->activate();
            update_page_controls();
            update_export_controls();
        }
    }

    void poll_completion() {
        std::optional<Completion> completion;
        {
            std::lock_guard lock(result_mutex_);
            if (completion_.has_value()) {
                completion = std::move(completion_);
                completion_.reset();
            }
        }
        if (!completion) return;
        if (worker_.joinable()) worker_.join();
        export_active_ = false;
        set_busy(false);
        if (completion->kind == Completion::Kind::sbom_export) {
            const auto message = completion->message.empty()
                ? std::string("SBOM export finished without a status message.")
                : std::move(completion->message);
            export_status_->copy_label(message.c_str());
            set_status(message);
            return;
        }
        if (completion->error.has_value()) {
            show_error(*completion->error);
            return;
        }
        if (!completion->report.has_value()) {
            set_status("The dependency audit finished without a report.");
            return;
        }
        report_ = std::move(*completion->report);
        page_index_ = 0U;
        export_status_->copy_label("Audit complete. Choose a new local output file to enable SBOM export.");
        summary_->value(build_summary().c_str());
        views_->value(report_page_);
        render_page();
        const auto warnings = std::count_if(report_->findings.begin(), report_->findings.end(), [](const auto& finding) {
            return finding.severity == sbom::DependencySbomFindingSeverity::warning;
        });
        set_status(warnings == 0U
            ? "Audit complete. Review the inventory and license results below."
            : "Audit complete with findings that need review. Check unresolved dependencies, licenses, and parser warnings.");
        update_export_controls();
    }

    void show_error(const nudglet::OperationError& operation_error) {
        switch (operation_error.code) {
        case nudglet::OperationErrorCode::cancelled:
            set_status("The audit was cancelled. Partial results were discarded.");
            summary_->value("No partial report is retained after cancellation.");
            break;
        case nudglet::OperationErrorCode::invalid_input:
            set_status("The selected inputs exceeded a documented limit or failed path and format checks.");
            summary_->value("No report was produced. Review file sizes, selected formats, document count, and project-relative paths.");
            break;
        case nudglet::OperationErrorCode::io_error:
            set_status("A selected local file could not be read. Source files were not modified.");
            summary_->value("No report was produced because a selected local dependency document could not be read.");
            break;
        case nudglet::OperationErrorCode::permission_denied:
        case nudglet::OperationErrorCode::not_found:
        case nudglet::OperationErrorCode::unsupported:
        case nudglet::OperationErrorCode::internal_error:
            set_status("The dependency audit could not produce a report.");
            summary_->value("No report was produced.");
            break;
        }
        report_.reset();
        rows_->clear();
        page_index_ = 0U;
        export_status_->copy_label("No current audit report is available to export.");
        update_page_controls();
        update_export_controls();
    }

    [[nodiscard]] ReportView current_view() const noexcept {
        return static_cast<ReportView>(std::clamp(report_view_->value(), 0, 3));
    }

    [[nodiscard]] std::size_t row_count() const noexcept {
        if (!report_) return 0U;
        switch (current_view()) {
        case ReportView::findings: return report_->findings.size();
        case ReportView::components: return report_->components.size();
        case ReportView::relationships: return report_->relationships.size();
        case ReportView::licenses: return report_->license_inventory.size();
        }
        return 0U;
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        const auto count = row_count();
        return count == 0U ? 0U : (count + kPageSize - 1U) / kPageSize;
    }

    [[nodiscard]] std::string component_name(const sbom::DependencySbomComponent& component) const {
        return dependency_sbom_workspace_detail::component_value_for_display(
            component, reveal_values_->value() != 0);
    }

    [[nodiscard]] std::string row_label(std::size_t index) const {
        std::string label = "#" + std::to_string(index + 1U) + " | ";
        switch (current_view()) {
        case ReportView::findings: {
            const auto& finding = report_->findings[index];
            label.append(sbom::to_string(finding.severity)).append(" | ")
                .append(sbom::to_string(finding.kind));
            if (reveal_values_->value() != 0 && !finding.component_id.empty()) {
                label.append(" | component ").append(safe_display(finding.component_id, 100U));
            }
            if (reveal_paths_->value() != 0 && !finding.source_file.empty()) {
                label.append(" | ").append(safe_display(finding.source_file, 160U));
            }
            break;
        }
        case ReportView::components: {
            const auto& component = report_->components[index];
            label.append(safe_display(component.ecosystem, 80U)).append(" | ")
                .append(sbom::to_string(component.scope)).append(" | ")
                .append(sbom::to_string(component.resolution)).append(" | ")
                .append(sbom::to_string(component.license_status));
            if (reveal_values_->value() != 0) label.append(" | ").append(component_name(component));
            if (reveal_paths_->value() != 0 && !component.source_file.empty()) {
                label.append(" | ").append(safe_display(component.source_file, 160U));
            }
            break;
        }
        case ReportView::relationships: {
            const auto& relationship = report_->relationships[index];
            label.append(relationship.resolved ? "resolved" : "unresolved");
            if (reveal_values_->value() != 0) {
                label.append(" | ").append(safe_display(relationship.from_id, 80U))
                    .append(" → ").append(safe_display(relationship.to_id, 100U));
            }
            if (reveal_paths_->value() != 0 && !relationship.source_file.empty()) {
                label.append(" | ").append(safe_display(relationship.source_file, 160U));
            }
            break;
        }
        case ReportView::licenses: {
            const auto& license = report_->license_inventory[index];
            label.append(plural(license.component_count, "component"));
            if (reveal_values_->value() != 0) label.append(" | ").append(safe_display(license.expression, 180U));
            else label.append(" | SPDX expression hidden");
            break;
        }
        }
        return browser_safe(safe_display(label, 480U));
    }

    [[nodiscard]] std::string path_detail(std::string_view source_file, std::string_view locator) const {
        return dependency_sbom_workspace_detail::source_detail_for_display(
            source_file, locator, reveal_paths_->value() != 0);
    }

    [[nodiscard]] std::string row_detail(std::size_t index) const {
        std::string detail;
        switch (current_view()) {
        case ReportView::findings: {
            const auto& finding = report_->findings[index];
            detail.append("Finding ").append(std::to_string(index + 1U)).append(" of ")
                .append(std::to_string(report_->findings.size())).append("\nKind: ")
                .append(sbom::to_string(finding.kind)).append("\nSeverity: ")
                .append(sbom::to_string(finding.severity)).append("\nImpact: ")
                .append(safe_display(finding.message, 1'200U)).append("\n")
                .append(path_detail(finding.source_file, finding.source_locator));
            if (reveal_values_->value() != 0) {
                detail.append("\nComponent reference: ").append(safe_display(finding.component_id, 160U))
                    .append("\nRelated component reference: ").append(safe_display(finding.related_component_id, 160U));
            } else {
                detail.append("\nPackage references: hidden");
            }
            break;
        }
        case ReportView::components: {
            const auto& component = report_->components[index];
            detail.append("Component ").append(std::to_string(index + 1U)).append(" of ")
                .append(std::to_string(report_->components.size())).append("\nEcosystem: ")
                .append(safe_display(component.ecosystem)).append("\nResolution: ")
                .append(sbom::to_string(component.resolution)).append("\nScope: ")
                .append(sbom::to_string(component.scope)).append("\nUsage: ")
                .append(sbom::to_string(component.usage)).append("\nLicense status: ")
                .append(sbom::to_string(component.license_status));
            if (reveal_values_->value() != 0) {
                detail.append("\nName and version: ").append(component_name(component))
                    .append("\nPackage URL: ").append(component.purl.has_value()
                        ? safe_display(*component.purl, 1'000U) : "unavailable")
                    .append("\nLicense expression: ").append(component.license_expression.has_value()
                        ? safe_display(*component.license_expression, 400U) : "unresolved");
            } else {
                detail.append("\nPackage name, version, PURL, and license expression: hidden");
            }
            detail.append("\n").append(path_detail(component.source_file, component.source_locator));
            break;
        }
        case ReportView::relationships: {
            const auto& relationship = report_->relationships[index];
            detail.append("Relationship ").append(std::to_string(index + 1U)).append(" of ")
                .append(std::to_string(report_->relationships.size())).append("\nResolution: ")
                .append(relationship.resolved ? "resolved" : "unresolved");
            if (reveal_values_->value() != 0) {
                detail.append("\nFrom component reference: ").append(safe_display(relationship.from_id, 300U))
                    .append("\nTo component reference: ").append(safe_display(relationship.to_id, 300U));
            } else {
                detail.append("\nComponent references: hidden");
            }
            detail.append("\n").append(path_detail(relationship.source_file, relationship.source_locator));
            break;
        }
        case ReportView::licenses: {
            const auto& license = report_->license_inventory[index];
            detail.append("License inventory entry ").append(std::to_string(index + 1U)).append(" of ")
                .append(std::to_string(report_->license_inventory.size())).append("\nAffected components: ")
                .append(std::to_string(license.component_count)).append("\nSPDX expression: ")
                .append(reveal_values_->value() != 0 ? safe_display(license.expression, 1'000U) : "hidden");
            break;
        }
        }
        return detail;
    }

    [[nodiscard]] std::string build_summary() const {
        if (!report_) return "No audit report is available.";
        std::string summary = plural(report_->documents_inspected, "document");
        summary.append(" inspected, ").append(std::to_string(report_->input_bytes)).append(" input bytes; ")
            .append(plural(report_->components.size(), "component")).append(", ")
            .append(plural(report_->relationships.size(), "relationship")).append(", ")
            .append(plural(report_->findings.size(), "finding")).append(". ")
            .append(plural(report_->unresolved_license_count, "unresolved license"))
            .append("; ").append(plural(report_->potential_compatibility_conflict_count,
                                         "potential license compatibility prompt"));
        if (report_->components_truncated) summary.append("; component list truncated");
        if (report_->relationships_truncated) summary.append("; relationships truncated");
        if (report_->findings_truncated) summary.append("; findings truncated");
        if (report_->result_truncated) summary.append("; result data truncated at the configured bound");
        summary.append(". Project license status: ").append(sbom::to_string(report_->project_license_status));
        if (reveal_values_->value() != 0) {
            summary.append("; project: ").append(safe_display(report_->project_name, 180U));
            if (report_->project_version.has_value()) summary.append("@").append(safe_display(*report_->project_version, 80U));
            summary.append("; project license: ").append(report_->project_license_expression.has_value()
                ? safe_display(*report_->project_license_expression, 180U) : "unresolved");
        } else {
            summary.append(". Project and package values are hidden.");
        }
        if (reveal_paths_->value() != 0 && report_->project_license_source_file.has_value()) {
            summary.append(" License source: ").append(safe_display(*report_->project_license_source_file, 200U));
            if (report_->project_license_source_locator.has_value()) {
                summary.append(safe_display(*report_->project_license_source_locator, 200U));
            }
        }
        return summary;
    }

    void render_page() {
        rows_->clear();
        if (!report_) {
            page_status_->copy_label("No rows to review.");
            update_page_controls();
            return;
        }
        const auto count = row_count();
        const auto pages = page_count();
        if (pages == 0U) {
            page_status_->copy_label("No entries in this view.");
            detail_->value("This report has no entries in the selected view.");
            update_page_controls();
            return;
        }
        const auto first = page_index_ * kPageSize;
        const auto last = std::min(count, first + kPageSize);
        for (auto index = first; index < last; ++index) {
            const auto label = row_label(index);
            rows_->add(label.c_str());
        }
        page_status_->copy_label(("Page " + std::to_string(page_index_ + 1U) + " of " +
            std::to_string(pages) + " · " + std::to_string(count) + " rows").c_str());
        if (rows_->size() > 0) {
            rows_->value(1);
            detail_->value(row_detail(first).c_str());
        }
        update_page_controls();
    }

    void update_page_controls() {
        if (previous_page_ == nullptr || next_page_ == nullptr) return;
        if (!busy_ && page_index_ > 0U && page_index_ < page_count()) previous_page_->activate();
        else previous_page_->deactivate();
        if (!busy_ && page_index_ + 1U < page_count()) next_page_->activate();
        else next_page_->deactivate();
    }

    void show_selected_row() {
        if (busy_ || !report_) return;
        const int selected = rows_->value();
        if (selected < 1) return;
        const auto index = page_index_ * kPageSize + static_cast<std::size_t>(selected - 1);
        if (index >= row_count()) return;
        detail_->value(row_detail(index).c_str());
    }

    void invalidate_stale_report() {
        if (busy_ || !report_) return;
        report_.reset();
        rows_->clear();
        summary_->value("The selected input list changed. Run a new audit to produce a current report.");
        detail_->value("The previous report was cleared because its selected documents changed.");
        export_status_->copy_label("The audit inputs changed. Run the audit again before exporting this report.");
        page_index_ = 0U;
        update_page_controls();
        update_export_controls();
    }

    void clear_workspace() {
        if (busy_) return;
        documents_.clear();
        project_root_path_.clear();
        report_.reset();
        sbom_output_path_text_.clear();
        sbom_output_path_->value("");
        files_->clear();
        rows_->clear();
        update_root_display();
        update_file_list();
        summary_->value("No audit report yet. Package values and source paths remain hidden in the workspace until revealed.");
        detail_->value("Select a row to review its finding, component, relationship, or license inventory details.");
        reveal_paths_->value(0);
        reveal_values_->value(0);
        page_index_ = 0U;
        views_->value(scope_page_);
        export_status_->copy_label("Run an audit, choose a format, and select a new local output file.");
        set_status("The project root, selected input list, and in-workspace report were cleared. Source files were not changed.");
        update_file_list();
        update_page_controls();
        update_export_controls();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Input* project_root_input_{};
    Fl_Button* choose_root_button_{};
    Fl_Button* add_documents_button_{};
    Fl_Button* remove_document_button_{};
    Fl_Button* clear_documents_button_{};
    Fl_Box* selected_count_{};
    Fl_Hold_Browser* files_{};
    Fl_Check_Button* reveal_paths_{};
    Fl_Check_Button* reveal_values_{};
    Fl_Button* audit_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_button_{};
    Fl_Box* status_{};
    Fl_Tabs* views_{};
    Fl_Group* report_page_{};
    Fl_Group* scope_page_{};
    Fl_Group* export_page_{};
    Fl_Multiline_Input* summary_{};
    Fl_Choice* report_view_{};
    Fl_Box* page_status_{};
    Fl_Hold_Browser* rows_{};
    Fl_Button* previous_page_{};
    Fl_Button* next_page_{};
    Fl_Multiline_Input* detail_{};
    Fl_Choice* sbom_format_{};
    Fl_Multiline_Input* format_note_{};
    Fl_Input* sbom_output_path_{};
    Fl_Button* choose_sbom_output_button_{};
    Fl_Button* export_sbom_button_{};
    Fl_Box* export_status_{};
    std::array<ActionContext, 16U> contexts_{};
    std::string project_root_path_;
    std::string sbom_output_path_text_;
    std::vector<DocumentSpec> documents_;
    std::optional<sbom::DependencySbomReport> report_;
    std::size_t page_index_{};
    bool busy_{};
    bool export_active_{};
    std::stop_source cancellation_;
    std::jthread worker_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
};

DependencySbomAuditorWorkspace::DependencySbomAuditorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

DependencySbomAuditorWorkspace::~DependencySbomAuditorWorkspace() = default;

} // namespace nudglet::desktop
