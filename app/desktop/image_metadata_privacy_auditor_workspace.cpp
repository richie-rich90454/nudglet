// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "image_metadata_privacy_auditor_workspace.h"

#include "nudglet/diagnostics/image_metadata_privacy_auditor.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Progress.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace metadata = nudglet::diagnostics;

constexpr double kPollSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kReadChunkBytes = 1U << 20U;
constexpr std::size_t kFindingsPerPage = 32U;
constexpr std::size_t kMaximumSummaryBytes = 48U << 10U;

enum class Action { choose_file, inspect, clear, prepare_preview, export_copy, cancel, previous_page, next_page };
enum class WorkKind { inspect, prepare_preview, export_copy };
enum class Category : std::size_t { location, device, timestamps, software, authorship, all, count };

struct ActionContext { void* owner{}; Action action{}; };

struct Completion {
    WorkKind kind{WorkKind::inspect};
    bool success{};
    std::string status;
    std::optional<metadata::ImageMetadataPrivacyAuditorReport> report;
    std::optional<std::string> source_bytes;
    std::shared_ptr<const std::vector<std::byte>> preview_bytes;
    std::size_t verified_bytes{};
};

struct CategoryDescriptor {
    Category category;
    std::uint32_t mask;
    const char* label;
};

constexpr std::array<CategoryDescriptor, static_cast<std::size_t>(Category::count)> kCategories{{
    {Category::location, static_cast<std::uint32_t>(metadata::ImagePrivacyCategory::location), "Location / GPS"},
    {Category::device, static_cast<std::uint32_t>(metadata::ImagePrivacyCategory::device_identifier), "Camera / device identifiers"},
    {Category::timestamps, static_cast<std::uint32_t>(metadata::ImagePrivacyCategory::timestamp), "Capture / modification timestamps"},
    {Category::software, static_cast<std::uint32_t>(metadata::ImagePrivacyCategory::editing_software), "Editing software / history"},
    {Category::authorship, static_cast<std::uint32_t>(metadata::ImagePrivacyCategory::comments_and_authorship), "Comments / authorship"},
    {Category::all, 0U, "Remove all supported metadata (broad)"},
}};

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t limit = 2'048U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 31U> hidden{{
        {"\xD8\x9C", "\\u061C"}, {"\xE1\xA0\x8E", "\\u180E"},
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x80\xA8", "\\u2028"}, {"\xE2\x80\xA9", "\\u2029"},
        {"\xE2\x81\xA0", "\\u2060"}, {"\xE2\x81\xA1", "\\u2061"},
        {"\xE2\x81\xA2", "\\u2062"}, {"\xE2\x81\xA3", "\\u2063"},
        {"\xE2\x81\xA4", "\\u2064"}, {"\xE2\x81\xA5", "\\u2065"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xE2\x81\xAA", "\\u206A"}, {"\xE2\x81\xAB", "\\u206B"},
        {"\xE2\x81\xAC", "\\u206C"}, {"\xE2\x81\xAD", "\\u206D"},
        {"\xE2\x81\xAE", "\\u206E"}, {"\xE2\x81\xAF", "\\u206F"},
        {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    std::string output;
    output.reserve(std::min(input.size(), limit));
    std::size_t offset = 0U;
    while (offset < input.size() && output.size() < limit) {
        bool replaced = false;
        bool stop = false;
        for (const auto& [sequence, escaped] : hidden) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                if (escaped.size() > limit - output.size()) { stop = true; break; }
                output.append(escaped);
                offset += sequence.size();
                replaced = true;
                break;
            }
        }
        if (stop) break;
        if (replaced) continue;
        const auto byte = static_cast<unsigned char>(input[offset]);
        if (input[offset] == '\n') {
            output.push_back('\n');
            ++offset;
        } else if (input[offset] == '\r' || byte < 0x20U || byte == 0x7FU) {
            output.push_back(' ');
            ++offset;
        } else if (byte >= 0x80U) {
            std::size_t length{};
            if (byte >= 0xC2U && byte <= 0xDFU) length = 2U;
            else if (byte >= 0xE0U && byte <= 0xEFU) length = 3U;
            else if (byte >= 0xF0U && byte <= 0xF4U) length = 4U;
            bool valid = length != 0U && input.size() - offset >= length;
            for (std::size_t index = 1U; valid && index < length; ++index) {
                valid = (static_cast<unsigned char>(input[offset + index]) & 0xC0U) == 0x80U;
            }
            if (valid && length == 3U) {
                const auto second = static_cast<unsigned char>(input[offset + 1U]);
                valid = !(byte == 0xE0U && second < 0xA0U) && !(byte == 0xEDU && second >= 0xA0U);
            }
            if (valid && length == 4U) {
                const auto second = static_cast<unsigned char>(input[offset + 1U]);
                valid = !(byte == 0xF0U && second < 0x90U) && !(byte == 0xF4U && second >= 0x90U);
            }
            if (valid && output.size() + length <= limit) {
                output.append(input.substr(offset, length));
                offset += length;
            } else {
                if (limit - output.size() < 4U) break;
                constexpr char digits[] = "0123456789ABCDEF";
                output.append("\\x");
                output.push_back(digits[byte >> 4U]);
                output.push_back(digits[byte & 0x0FU]);
                ++offset;
            }
        } else {
            output.push_back(input[offset++]);
        }
    }
    if (offset < input.size() && limit - output.size() >= 3U) output.append("...");
    return output;
}

[[nodiscard]] std::string safe_single_line(std::string_view input, std::size_t limit = 2'048U) {
    const auto base_limit = limit > 3U ? limit / 2U : limit;
    auto output = safe_display(input, base_limit);
    for (std::size_t offset = 0U; (offset = output.find('\n', offset)) != std::string::npos;) {
        output.replace(offset, 1U, "\\n");
        offset += 2U;
    }
    return output;
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto& native = path.native();
    if (native.rfind(L"\\\\", 0U) == 0U) return true;
    const auto root = path.root_path();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::optional<std::filesystem::path> selected_path(const Fl_Input& input,
                                                                  std::string& error) {
    const char* value = input.value();
    if (value == nullptr || value[0] == '\0') {
        error = "Choose a local JPEG, PNG, classic TIFF (.tif/.tiff), or WebP file first.";
        return std::nullopt;
    }
    if (std::string_view(value).size() > kMaximumPathBytes) {
        error = "The selected path exceeds 16 KiB.";
        return std::nullopt;
    }
    try {
        auto path = path_from_utf8(value);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a file path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path> choose_file(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a local JPEG, PNG, classic TIFF, or WebP image to audit");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("JPEG, PNG, TIFF, and WebP images\t*.{jpg,jpeg,png,tif,tiff,webp}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The native file picker could not be opened.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string selected(filename);
    if (selected.size() > kMaximumPathBytes) {
        error = "The selected path exceeds 16 KiB.";
        return std::nullopt;
    }
    try {
        auto path = path_from_utf8(selected);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a file path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<metadata::PngModificationTime> parse_png_time(const Fl_Input& input) {
    const char* raw = input.value();
    if (raw == nullptr) return std::nullopt;
    const std::string_view text(raw);
    if (text.size() != 19U || text[4] != '-' || text[7] != '-' || text[10] != ' ' ||
        text[13] != ':' || text[16] != ':') return std::nullopt;
    const std::array<std::pair<std::size_t, std::size_t>, 6U> ranges{{
        {0U, 4U}, {5U, 2U}, {8U, 2U}, {11U, 2U}, {14U, 2U}, {17U, 2U}
    }};
    std::array<unsigned int, 6U> values{};
    for (std::size_t index = 0U; index < ranges.size(); ++index) {
        const auto [offset, count] = ranges[index];
        const auto field = text.substr(offset, count);
        const auto result = std::from_chars(field.data(), field.data() + field.size(), values[index]);
        if (result.ec != std::errc{} || result.ptr != field.data() + field.size()) return std::nullopt;
    }
    return metadata::PngModificationTime{
        static_cast<std::uint16_t>(values[0]), static_cast<std::uint8_t>(values[1]),
        static_cast<std::uint8_t>(values[2]), static_cast<std::uint8_t>(values[3]),
        static_cast<std::uint8_t>(values[4]), static_cast<std::uint8_t>(values[5])};
}

[[nodiscard]] std::optional<std::string> read_bounded_file(const std::filesystem::path& path,
                                                            std::stop_token cancellation,
                                                            std::string& error,
                                                            const std::function<void(double)>& progress = {}) {
    constexpr std::size_t maximum_bytes = metadata::kImageMetadataPrivacyAuditorMaximumInputBytes;
    if (cancellation.stop_requested()) { error = "Inspection was cancelled."; return std::nullopt; }
    if (is_remote_path(path)) {
        error = "UNC paths and mapped network drives are rejected. Choose an ordinary local file.";
        return std::nullopt;
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = "The selected image could not be opened as an ordinary local file.";
        return std::nullopt;
    }
    BY_HANDLE_FILE_INFORMATION before{};
    LARGE_INTEGER size{};
    const bool valid = GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &before) != 0 &&
        (before.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
        GetFileSizeEx(file, &size) != 0 && size.QuadPart > 0 &&
        static_cast<std::uint64_t>(size.QuadPart) <= maximum_bytes;
    if (!valid) {
        CloseHandle(file);
        error = "Choose a non-empty ordinary JPEG, PNG, classic TIFF, or WebP file within the 32 MiB input limit; links and folders are rejected.";
        return std::nullopt;
    }
    std::string bytes;
    try { bytes.resize(static_cast<std::size_t>(size.QuadPart)); }
    catch (...) {
        CloseHandle(file);
        error = "There is not enough memory for the bounded image input.";
        return std::nullopt;
    }
    std::size_t offset{};
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            error = "Inspection was cancelled.";
            return std::nullopt;
        }
        const DWORD request = static_cast<DWORD>(std::min(kReadChunkBytes, bytes.size() - offset));
        DWORD count{};
        if (ReadFile(file, bytes.data() + offset, request, &count, nullptr) == 0 || count == 0U) {
            CloseHandle(file);
            error = "The image changed or could not be read completely.";
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(count);
        if (progress) {
            try { progress(0.05 + 0.25 * static_cast<double>(offset) / static_cast<double>(bytes.size())); }
            catch (...) {}
        }
    }
    char trailing{};
    DWORD trailing_count{};
    BY_HANDLE_FILE_INFORMATION after{};
    const bool stable = ReadFile(file, &trailing, 1U, &trailing_count, nullptr) != 0 && trailing_count == 0U &&
        GetFileInformationByHandle(file, &after) != 0 &&
        after.dwVolumeSerialNumber == before.dwVolumeSerialNumber &&
        after.nFileIndexHigh == before.nFileIndexHigh && after.nFileIndexLow == before.nFileIndexLow &&
        after.nFileSizeHigh == before.nFileSizeHigh && after.nFileSizeLow == before.nFileSizeLow &&
        after.ftLastWriteTime.dwHighDateTime == before.ftLastWriteTime.dwHighDateTime &&
        after.ftLastWriteTime.dwLowDateTime == before.ftLastWriteTime.dwLowDateTime;
    CloseHandle(file);
    if (!stable || cancellation.stop_requested()) {
        error = cancellation.stop_requested() ? "Inspection was cancelled." : "The image changed while it was being read.";
        return std::nullopt;
    }
    return bytes;
#else
#ifndef O_NOFOLLOW
    struct stat path_before {};
    if (::lstat(path.c_str(), &path_before) != 0 || !S_ISREG(path_before.st_mode)) {
        error = "The selected image is not an ordinary local file; symbolic links and folders are rejected.";
        return std::nullopt;
    }
#endif
    int flags = O_RDONLY | O_CLOEXEC;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int file = ::open(path.c_str(), flags);
    if (file < 0) {
        error = "The selected image could not be opened as an ordinary local file; symbolic links are rejected.";
        return std::nullopt;
    }
    struct stat before {};
    if (::fstat(file, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size <= 0 ||
        static_cast<std::uint64_t>(before.st_size) > maximum_bytes) {
        ::close(file);
        error = "Choose a non-empty ordinary JPEG, PNG, classic TIFF, or WebP file within the 32 MiB input limit.";
        return std::nullopt;
    }
    std::string bytes;
    try { bytes.resize(static_cast<std::size_t>(before.st_size)); }
    catch (...) {
        ::close(file);
        error = "There is not enough memory for the bounded image input.";
        return std::nullopt;
    }
    std::size_t offset{};
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            ::close(file);
            error = "Inspection was cancelled.";
            return std::nullopt;
        }
        const auto count = ::read(file, bytes.data() + offset, std::min(kReadChunkBytes, bytes.size() - offset));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            ::close(file);
            error = "The image changed or could not be read completely.";
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(count);
        if (progress) {
            try { progress(0.05 + 0.25 * static_cast<double>(offset) / static_cast<double>(bytes.size())); }
            catch (...) {}
        }
    }
    char trailing{};
    ssize_t trailing_count{};
    do { trailing_count = ::read(file, &trailing, 1U); } while (trailing_count < 0 && errno == EINTR);
    struct stat after {};
    bool stable = trailing_count == 0 && ::fstat(file, &after) == 0 && S_ISREG(after.st_mode) &&
        after.st_size == before.st_size && after.st_dev == before.st_dev && after.st_ino == before.st_ino;
#ifndef O_NOFOLLOW
    stable = stable && path_before.st_dev == before.st_dev && path_before.st_ino == before.st_ino;
#endif
#if defined(__APPLE__)
    stable = stable && after.st_mtimespec.tv_sec == before.st_mtimespec.tv_sec &&
        after.st_mtimespec.tv_nsec == before.st_mtimespec.tv_nsec &&
        after.st_ctimespec.tv_sec == before.st_ctimespec.tv_sec &&
        after.st_ctimespec.tv_nsec == before.st_ctimespec.tv_nsec;
#else
    stable = stable && after.st_mtim.tv_sec == before.st_mtim.tv_sec &&
        after.st_mtim.tv_nsec == before.st_mtim.tv_nsec &&
        after.st_ctim.tv_sec == before.st_ctim.tv_sec &&
        after.st_ctim.tv_nsec == before.st_ctim.tv_nsec;
#endif
    ::close(file);
    if (!stable || cancellation.stop_requested()) {
        error = cancellation.stop_requested() ? "Inspection was cancelled." : "The image changed while it was being read.";
        return std::nullopt;
    }
    return bytes;
#endif
}

[[nodiscard]] std::optional<std::filesystem::path> choose_output_path(
    const std::filesystem::path& source, metadata::AuditedImageMetadataFormat format,
    std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Export a new metadata preview image");
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(0);
    const bool png = format == metadata::AuditedImageMetadataFormat::png;
    const bool webp = format == metadata::AuditedImageMetadataFormat::webp;
    const bool tiff = format == metadata::AuditedImageMetadataFormat::tiff;
    chooser.filter(png ? "PNG images\t*.png\nAll files\t*" :
                   webp ? "WebP images\t*.webp\nAll files\t*" :
                   tiff ? "TIFF images\t*.{tif,tiff}\nAll files\t*" :
                           "JPEG images\t*.{jpg,jpeg}\nAll files\t*");
    chooser.preset_file(png ? "metadata-reviewed-copy.png" :
                        webp ? "metadata-reviewed-copy.webp" :
                        tiff ? "metadata-reviewed-copy.tif" : "metadata-reviewed-copy.jpg");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The native save picker could not be opened.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string selected(filename);
    if (selected.size() > kMaximumPathBytes) { error = "The output path exceeds 16 KiB."; return std::nullopt; }
    try {
        const auto output = path_from_utf8(selected);
        if (output.empty() || output.filename().empty()) { error = "Choose an output path with a filename."; return std::nullopt; }
        if (is_remote_path(output)) { error = "UNC paths and mapped network drives are not accepted for export."; return std::nullopt; }
        std::error_code fs_error;
        const auto source_canonical = std::filesystem::weakly_canonical(source, fs_error);
        if (fs_error) { error = "The source path could not be checked for output conflicts."; return std::nullopt; }
        const auto output_canonical = std::filesystem::weakly_canonical(output, fs_error);
        if (fs_error) { error = "The output path could not be checked."; return std::nullopt; }
        if (source_canonical == output_canonical) { error = "Choose a different path. The source image is never replaced."; return std::nullopt; }
        auto extension = output.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
            return static_cast<char>(value >= 'A' && value <= 'Z' ? value + ('a' - 'A') : value);
        });
        const bool valid_extension = png ? extension == ".png" :
                                     webp ? extension == ".webp" :
                                     tiff ? extension == ".tif" || extension == ".tiff" :
                                            extension == ".jpg" || extension == ".jpeg";
        if (!valid_extension) {
            error = png ? "Choose a .png output filename." :
                    webp ? "Choose a .webp output filename." :
                    tiff ? "Choose a .tif or .tiff output filename." : "Choose a .jpg or .jpeg output filename.";
            return std::nullopt;
        }
        if (std::filesystem::exists(output, fs_error) || fs_error) {
            error = fs_error ? "The output location could not be checked." : "That file already exists. Choose a new filename; existing files are never replaced.";
            return std::nullopt;
        }
        const auto parent = output.has_parent_path() ? output.parent_path() : std::filesystem::current_path(fs_error);
        if (fs_error || !std::filesystem::is_directory(parent, fs_error) || fs_error) {
            error = "Choose an output folder that already exists.";
            return std::nullopt;
        }
        return output;
    } catch (const std::exception&) {
        error = "The output path could not be represented safely.";
        return std::nullopt;
    }
}

[[nodiscard]] bool write_all(int descriptor, const std::byte* bytes, std::size_t size,
                             std::stop_token cancellation, std::string& error) {
    std::size_t offset{};
    while (offset < size) {
        if (cancellation.stop_requested()) { error = "Export was cancelled before publication."; return false; }
        const auto request = std::min<std::size_t>(size - offset, 64U << 10U);
#if defined(_WIN32)
        const int written = _write(descriptor, bytes + offset, static_cast<unsigned int>(request));
        if (written <= 0) {
#else
        const auto written = ::write(descriptor, bytes + offset, request);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
#endif
            error = "The preview image could not be fully written.";
            return false;
        }
        offset += static_cast<std::size_t>(written);
    }
    return true;
}

[[nodiscard]] bool publish_new_file(const std::filesystem::path& destination,
                                    std::span<const std::byte> bytes, std::stop_token cancellation,
                                    std::size_t& verified_bytes, std::string& error) {
    static std::atomic<std::uint64_t> sequence{0U};
    const auto parent = destination.has_parent_path() ? destination.parent_path() : std::filesystem::current_path();
    std::filesystem::path temporary;
    int descriptor = -1;
    for (unsigned int attempt = 0U; attempt < 16U; ++attempt) {
        const auto stamp = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        const auto suffix = std::to_string(stamp) + "-" + std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed));
#if defined(_WIN32)
        temporary = parent / (L".nudglet-image-metadata-" + std::wstring(suffix.begin(), suffix.end()) + L".tmp");
        descriptor = _wopen(temporary.c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
        temporary = parent / (".nudglet-image-metadata-" + suffix + ".tmp");
        descriptor = ::open(temporary.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
#endif
        if (descriptor >= 0 || errno != EEXIST) break;
    }
    if (descriptor < 0) { error = "A private temporary output could not be reserved."; return false; }
    bool write_ok = write_all(descriptor, bytes.data(), bytes.size(), cancellation, error);
    if (write_ok) {
#if defined(_WIN32)
        if (_commit(descriptor) != 0) {
#else
        if (::fsync(descriptor) != 0) {
#endif
            write_ok = false;
            error = "The preview image could not be flushed to storage.";
        }
    }
#if defined(_WIN32)
    const int close_result = _close(descriptor);
#else
    const int close_result = ::close(descriptor);
#endif
    if (write_ok && close_result != 0) { write_ok = false; error = "The preview image could not be closed safely."; }
    if (cancellation.stop_requested()) { write_ok = false; error = "Export was cancelled before publication."; }
    if (!write_ok) { std::error_code ignored; std::filesystem::remove(temporary, ignored); return false; }
#if defined(_WIN32)
    if (!MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = GetLastError();
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        error = code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
            ? "That output appeared during export. Existing files are never replaced."
            : "The preview image could not be published to the selected folder.";
        return false;
    }
#else
    if (::link(temporary.c_str(), destination.c_str()) != 0) {
        const int code = errno;
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        error = code == EEXIST ? "That output appeared during export. Existing files are never replaced."
                               : "The preview image could not be published to the selected folder.";
        return false;
    }
    if (::unlink(temporary.c_str()) != 0) error = "The output was published but its temporary link could not be removed.";
#endif
    std::error_code size_error;
    const auto actual_size = std::filesystem::file_size(destination, size_error);
    if (size_error || actual_size != bytes.size()) {
        error = "The new output was published but its byte count could not be confirmed.";
        return true;
    }
    verified_bytes = static_cast<std::size_t>(actual_size);
    if (cancellation.stop_requested()) error = "The new output was published and size-checked before cancellation arrived.";
    return true;
}

[[nodiscard]] std::uint32_t selected_category_mask(
    const std::array<Fl_Check_Button*, static_cast<std::size_t>(Category::count)>& controls) noexcept {
    std::uint32_t mask{};
    for (std::size_t index = 0U; index < controls.size(); ++index) {
        if (controls[index]->value() != 0 && index + 1U < controls.size()) mask |= kCategories[index].mask;
    }
    return mask;
}

[[nodiscard]] std::string category_names(std::uint32_t mask) {
    std::string result;
    for (std::size_t index = 0U; index + 1U < kCategories.size(); ++index) {
        if ((mask & kCategories[index].mask) == 0U) continue;
        if (!result.empty()) result.append(", ");
        result.append(kCategories[index].label);
    }
    if ((mask & static_cast<std::uint32_t>(metadata::ImagePrivacyCategory::opaque_metadata)) != 0U) {
        if (!result.empty()) result.append(", ");
        result.append("Unclassified / technical metadata");
    }
    return result.empty() ? "Unclassified / no category" : result;
}

[[nodiscard]] std::string error_message(const nudglet::OperationError& error) {
    switch (error.code) {
    case nudglet::OperationErrorCode::cancelled: return "The operation was cancelled. No partial report or preview was retained.";
    case nudglet::OperationErrorCode::unsupported: return "Unsupported image format. This auditor supports complete JPEG, PNG, classic TIFF, and WebP containers; BigTIFF metadata is not interpreted.";
    case nudglet::OperationErrorCode::invalid_input: return "The image or metadata framing is malformed or exceeds the parser's structural bounds.";
    case nudglet::OperationErrorCode::permission_denied: return "Permission was denied while reading the selected local image.";
    case nudglet::OperationErrorCode::not_found: return "The selected local image could not be found.";
    case nudglet::OperationErrorCode::io_error: return "The selected image could not be read completely.";
    case nudglet::OperationErrorCode::internal_error: return "The bounded metadata operation could not complete safely.";
    }
    return "The bounded metadata operation could not complete safely.";
}

[[nodiscard]] std::string field_label(metadata::ImageMetadataField field) {
    switch (field) {
    case metadata::ImageMetadataField::gps_coordinates: return "Location coordinates";
    case metadata::ImageMetadataField::camera_serial_number: return "Camera serial number";
    case metadata::ImageMetadataField::device_identifier: return "Device identifier";
    case metadata::ImageMetadataField::capture_timestamp: return "Capture timestamp";
    case metadata::ImageMetadataField::modification_timestamp: return "Modification timestamp";
    case metadata::ImageMetadataField::editing_software: return "Editing software";
    case metadata::ImageMetadataField::embedded_thumbnail: return "Embedded thumbnail";
    case metadata::ImageMetadataField::comments_and_authorship: return "Comments / authorship";
    case metadata::ImageMetadataField::png_modification_time: return "PNG modification time";
    case metadata::ImageMetadataField::opaque_metadata: return "Unclassified metadata";
    }
    return "Unclassified metadata";
}

void make_caption(int x, int y, int width, const char* text) {
    auto* caption = new Fl_Box(x, y, width, 20, text);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(12);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 30, label);
    button->labelsize(11);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

} // namespace

class ImageMetadataPrivacyAuditorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_tabs_(&parent) { build_page(); }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (page_ != nullptr && parent_tabs_ != nullptr) {
            parent_tabs_->remove(page_);
            delete page_;
        }
    }

private:
    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->perform(context->action);
        }
    }

    static void path_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->clear_results();
        self->set_status("Selected path changed. Inspect it to create a fresh metadata report.");
    }

    static void selection_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->invalidate_preview();
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        std::optional<Completion> completed;
        double fraction{};
        std::string stage;
        {
            std::lock_guard lock(self->mutex_);
            if (self->completion_.has_value()) {
                completed = std::move(self->completion_);
                self->completion_.reset();
            }
            fraction = std::clamp(self->progress_fraction_, 0.0, 1.0);
            stage = self->progress_stage_;
        }
        self->progress_->value(static_cast<float>(fraction * 100.0));
        if (self->busy_ && !self->cancellation_requested_ && !stage.empty()) self->set_status(stage);
        if (completed.has_value()) {
            if (self->worker_.joinable()) self->worker_.join();
            self->set_busy(false);
            self->apply_completion(std::move(*completed));
        }
        if (self->busy_) Fl::repeat_timeout(kPollSeconds, poll_callback, self);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 16;
        const int full = std::max(140, width - 32);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Image Metadata & Privacy Auditor");
        page_->begin();

        auto* title = new Fl_Box(left, y + 7, full, 28, "Image Metadata & Privacy Auditor");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_HELVETICA_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 36, full, 54,
            "Audit local JPEG, PNG, classic TIFF (.tif/.tiff), or WebP metadata (32 MiB maximum). BigTIFF metadata is treated as opaque and left unchanged. TIFF layouts that cannot be safely interpreted are reported as incomplete and left unchanged. The parser returns fixed field labels and byte ranges, not decoded metadata values; findings never display values. Selected image bytes are held in memory for preview/export until cleared. Inspection is read-only. Export creates a new no-overwrite file. Pixels are not decoded. Windows network paths are rejected; POSIX network mounts may not be distinguishable from local paths.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(11);

        path_input_ = new Fl_Input(left + 82, y + 96, std::max(100, full - 198), 27, "Image file");
        path_input_->align(FL_ALIGN_LEFT);
        path_input_->maximum_size(static_cast<int>(kMaximumPathBytes));
        choose_button_ = make_button(left + full - 108, y + 95, 108, "Choose…");
        path_input_->callback(path_changed_callback, this);

        inspect_button_ = make_button(left, y + 130, 118, "Inspect", true);
        cancel_button_ = make_button(left + 126, y + 130, 86, "Cancel");
        clear_button_ = make_button(left + 220, y + 130, 90, "Clear report");
        cancel_button_->deactivate();

        make_caption(left, y + 164, full, "Select metadata categories for the in-memory preview");
        const int category_width = std::max(150, (full - 20) / 3);
        for (std::size_t index = 0U; index < categories_.size(); ++index) {
            const int column = static_cast<int>(index % 3U);
            const int row = static_cast<int>(index / 3U);
            auto* control = new Fl_Check_Button(left + column * (category_width + 8), y + 185 + row * 24,
                                                category_width, 23, kCategories[index].label);
            control->labelsize(10);
            control->callback(selection_changed_callback, this);
            categories_[index] = control;
        }

        correction_ = new Fl_Check_Button(left, y + 260, 222, 24, "Correct PNG modification time");
        correction_->labelsize(10);
        correction_->callback(selection_changed_callback, this);
        png_time_ = new Fl_Input(left + 232, y + 260, 190, 24, "YYYY-MM-DD HH:MM:SS");
        png_time_->maximum_size(19);
        png_time_->callback(selection_changed_callback, this);
        auto* time_note = new Fl_Box(left + 432, y + 260, std::max(100, full - 432), 24,
            "PNG tIME only; UTC");
        time_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        time_note->labelsize(10);

        auto* caution = new Fl_Box(left, y + 287, full, 40,
            "Removal works on complete JPEG segments, PNG chunks, classic TIFF metadata entries, or WebP RIFF chunks. BigTIFF and TIFF layouts that cannot be safely interpreted are left unchanged. One selected category can remove unrelated fields or provenance credentials (including C2PA) in the same block. “All supported” is broad; removing ICC or resolution data can change display or reported physical size.");
        caution->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        caution->labelsize(10);

        preview_button_ = make_button(left, y + 331, 182, "Prepare removal preview", true);
        export_button_ = make_button(left + 190, y + 331, 130, "Export new copy");
        preview_button_->deactivate();
        export_button_->deactivate();
        progress_ = new Fl_Progress(left + 330, y + 336, std::max(100, full - 330), 16);
        progress_->minimum(0.0F);
        progress_->maximum(100.0F);
        progress_->value(0.0F);
        status_ = new Fl_Box(left, y + 359, full, 31, "Choose a local JPEG, PNG, classic TIFF, or WebP file, then inspect it.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(10);

        summary_ = new Fl_Multiline_Output(left, y + 392, full, 91, "Audit summary");
        summary_->align(FL_ALIGN_TOP_LEFT);
        summary_->value("No image has been inspected. No file will be changed by inspection or preview.");

        make_caption(left, y + 488, full, "Metadata block review — no metadata values are shown");
        const int pager_y = y + height - 128;
        const int findings_height = std::max(36, pager_y - (y + 510) - 8);
        findings_ = new Fl_Hold_Browser(left, y + 510, full, findings_height);
        findings_->textsize(10);
        findings_->callback(finding_callback, this);

        previous_button_ = make_button(left, y + height - 128, 104, "Previous");
        page_label_ = new Fl_Box(left + 112, y + height - 128, 260, 28, "No report loaded");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_button_ = make_button(left + 380, y + height - 128, 104, "Next");
        previous_button_->deactivate();
        next_button_->deactivate();
        detail_ = new Fl_Multiline_Output(left, y + height - 94, full, 82, "Selected metadata block");
        detail_->align(FL_ALIGN_TOP_LEFT);
        detail_->value("The parser reports fixed labels, possible categories, and byte ranges only.");

        bind(choose_button_, Action::choose_file, 0U);
        bind(inspect_button_, Action::inspect, 1U);
        bind(clear_button_, Action::clear, 2U);
        bind(preview_button_, Action::prepare_preview, 3U);
        bind(export_button_, Action::export_copy, 4U);
        bind(cancel_button_, Action::cancel, 5U);
        bind(previous_button_, Action::previous_page, 6U);
        bind(next_button_, Action::next_page, 7U);

        page_->end();
        parent_tabs_->end();
        set_busy(false);
        clear_results();
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void set_status(std::string_view text) {
        const auto safe = safe_display(text, 1'000U);
        status_->copy_label(safe.c_str());
    }

    void set_busy(bool value) {
        busy_ = value;
        if (!value) cancellation_requested_ = false;
        for (auto* widget : {static_cast<Fl_Widget*>(choose_button_), static_cast<Fl_Widget*>(path_input_),
                             static_cast<Fl_Widget*>(inspect_button_), static_cast<Fl_Widget*>(clear_button_),
                             static_cast<Fl_Widget*>(correction_), static_cast<Fl_Widget*>(png_time_),
                             static_cast<Fl_Widget*>(previous_button_), static_cast<Fl_Widget*>(next_button_),
                             static_cast<Fl_Widget*>(findings_)}) {
            if (widget == nullptr) continue;
            if (value) widget->deactivate(); else widget->activate();
        }
        for (auto* control : categories_) {
            if (value) control->deactivate(); else control->activate();
        }
        if (value) {
            preview_button_->deactivate();
            export_button_->deactivate();
        } else {
            if (inspection_report_ && source_bytes_) preview_button_->activate();
            else preview_button_->deactivate();
            if (preview_report_ && preview_bytes_) export_button_->activate();
            else export_button_->deactivate();
        }
        if (value) cancel_button_->activate(); else cancel_button_->deactivate();
        if (!value) update_navigation();
    }

    void clear_results() {
        inspection_report_.reset();
        preview_report_.reset();
        source_bytes_.reset();
        preview_bytes_.reset();
        selected_source_path_.reset();
        page_index_ = 0U;
        findings_->clear();
        summary_->value("No image has been inspected. No file will be changed by inspection or preview.");
        detail_->value("The parser reports fixed labels, possible categories, and byte ranges only.");
        progress_->value(0.0F);
        preview_button_->deactivate();
        export_button_->deactivate();
        update_navigation();
    }

    void invalidate_preview() {
        if (!preview_report_) return;
        preview_report_.reset();
        preview_bytes_.reset();
        page_index_ = 0U;
        export_button_->deactivate();
        if (inspection_report_) summary_->value(inspection_summary(*inspection_report_).c_str());
        render_findings();
        set_status("Preview options changed. Prepare a new preview before exporting.");
    }

    void choose_source() {
        if (busy_) return;
        std::string error;
        const auto path = choose_file(error);
        if (!error.empty()) { set_status(error); return; }
        if (!path) return;
        const auto text = path_to_utf8(*path);
        path_input_->value(text.c_str());
        clear_results();
        set_status("Selected image path. The file has not been read or changed.");
    }

    void inspect_source() {
        if (busy_) return;
        std::string path_error;
        const auto path = selected_path(*path_input_, path_error);
        if (!path) { set_status(path_error); return; }
        clear_results();
        selected_source_path_ = *path;
        summary_->value("Reading the selected image locally, then scanning bounded JPEG/PNG/TIFF/WebP metadata. No change is being applied.");
        set_status("Inspection is running locally. The source image will not be changed.");
        launch(WorkKind::inspect, [this, path = *path](std::stop_token cancellation) {
            Completion completion;
            completion.kind = WorkKind::inspect;
            publish_progress(0.05, "Reading selected image locally");
            std::string read_error;
            auto bytes = read_bounded_file(path, cancellation, read_error, [this](double fraction) {
                publish_progress(fraction, "Reading selected image locally");
            });
            if (!bytes) {
                completion.status = std::move(read_error);
                return completion;
            }
            if (cancellation.stop_requested()) {
                completion.status = "Inspection was cancelled. No partial report was retained.";
                return completion;
            }
            publish_progress(0.35, "Scanning image metadata locally");
            const auto input = std::as_bytes(std::span<const char>(bytes->data(), bytes->size()));
            auto result = metadata::audit_image_metadata_privacy(input, {}, cancellation);
            if (cancellation.stop_requested()) {
                completion.status = "Inspection was cancelled. No partial report was retained.";
                return completion;
            }
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                completion.status = error_message(*error);
                return completion;
            }
            auto report = std::get<metadata::ImageMetadataPrivacyAuditorReport>(std::move(result));
            std::vector<std::byte>().swap(report.preview_bytes_data);
            completion.report = std::move(report);
            completion.source_bytes = std::move(*bytes);
            completion.success = true;
            completion.status = "Inspection complete. The source image was not changed.";
            publish_progress(1.0, "Metadata inspection finished");
            return completion;
        });
    }

    [[nodiscard]] std::optional<metadata::ImageMetadataPrivacyAuditorOptions> preview_options() {
        if (!inspection_report_) return std::nullopt;
        const auto selected = selected_category_mask(categories_);
        metadata::ImageMetadataPrivacyAuditorOptions options;
        options.removal.location = (selected & static_cast<std::uint32_t>(metadata::ImagePrivacyCategory::location)) != 0U;
        options.removal.device_identifiers = (selected & static_cast<std::uint32_t>(metadata::ImagePrivacyCategory::device_identifier)) != 0U;
        options.removal.timestamps = (selected & static_cast<std::uint32_t>(metadata::ImagePrivacyCategory::timestamp)) != 0U;
        options.removal.editing_software = (selected & static_cast<std::uint32_t>(metadata::ImagePrivacyCategory::editing_software)) != 0U;
        options.removal.comments_and_authorship = (selected & static_cast<std::uint32_t>(metadata::ImagePrivacyCategory::comments_and_authorship)) != 0U;
        options.removal.all_supported_metadata = categories_[static_cast<std::size_t>(Category::all)]->value() != 0;
        if (correction_->value() != 0) {
            if (inspection_report_->format != metadata::AuditedImageMetadataFormat::png) {
                set_status("PNG modification-time correction is available only for PNG. Uncheck it to preview this image.");
                return std::nullopt;
            }
            const auto parsed = parse_png_time(*png_time_);
            if (!parsed) {
                set_status("Enter the PNG tIME in UTC as YYYY-MM-DD HH:MM:SS using decimal values.");
                return std::nullopt;
            }
            options.correct_png_modification_time = true;
            options.png_modification_time = *parsed;
        }
        return options;
    }

    void prepare_preview() {
        if (busy_ || !inspection_report_ || !source_bytes_) {
            set_status("Inspect a JPEG, PNG, classic TIFF, or WebP before preparing a removal preview.");
            return;
        }
        const auto options = preview_options();
        if (!options) return;
        if (categories_[static_cast<std::size_t>(Category::all)]->value() == 0 &&
            !options->removal.location && !options->removal.device_identifiers &&
            !options->removal.timestamps && !options->removal.editing_software &&
            !options->removal.comments_and_authorship && !options->correct_png_modification_time) {
            set_status("Choose at least one removal category or enable PNG modification-time correction.");
            return;
        }
        const auto source = source_bytes_;
        preview_report_.reset();
        preview_bytes_.reset();
        export_button_->deactivate();
        page_index_ = 0U;
        summary_->value("Preparing an in-memory preview from the exact bytes that were inspected. No file will be written.");
        set_status("Preparing the selected metadata preview locally.");
        launch(WorkKind::prepare_preview, [this, source, options = *options](std::stop_token cancellation) {
            Completion completion;
            completion.kind = WorkKind::prepare_preview;
            publish_progress(0.1, "Preparing in-memory metadata preview");
            const auto bytes = std::as_bytes(std::span<const char>(source->data(), source->size()));
            auto result = metadata::audit_image_metadata_privacy(bytes, options, cancellation);
            if (cancellation.stop_requested()) {
                completion.status = "Preview was cancelled. No partial preview was retained.";
                return completion;
            }
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                completion.status = error_message(*error);
                return completion;
            }
            auto report = std::get<metadata::ImageMetadataPrivacyAuditorReport>(std::move(result));
            completion.preview_bytes = std::make_shared<const std::vector<std::byte>>(
                std::move(report.preview_bytes_data));
            completion.report = std::move(report);
            completion.success = true;
            completion.status = "Preview ready in memory. Nothing has been written.";
            publish_progress(1.0, "In-memory preview finished");
            return completion;
        });
    }

    void export_new_copy() {
        if (busy_ || !preview_report_ || !preview_bytes_) return;
        std::string error;
        const auto source = selected_path(*path_input_, error);
        if (!source) { set_status(error); return; }
        const auto destination = choose_output_path(*source, preview_report_->format, error);
        if (!error.empty()) { set_status(error); return; }
        if (!destination) return;
        const auto bytes = preview_bytes_;
        set_status("Creating a new image with exclusive no-overwrite output.");
        launch(WorkKind::export_copy, [this, destination = *destination, bytes](std::stop_token cancellation) {
            Completion completion;
            completion.kind = WorkKind::export_copy;
            publish_progress(0.15, "Writing a new output image");
            std::string publish_error;
            std::size_t written{};
            const bool published = publish_new_file(destination, *bytes, cancellation, written, publish_error);
            if (!published) {
                completion.status = publish_error.empty() ? "The new output could not be published; existing files were preserved." : std::move(publish_error);
                return completion;
            }
            completion.success = true;
            publish_progress(0.75, "Checking the new output locally");
            std::string read_error;
            const auto saved = read_bounded_file(destination, {}, read_error);
            const std::string_view expected(reinterpret_cast<const char*>(bytes->data()), bytes->size());
            if (!saved || std::string_view(*saved) != expected) {
                completion.status = "A new output file was created, but exact read-back verification could not be confirmed. The source is unchanged.";
                return completion;
            }
            completion.verified_bytes = saved->size();
            completion.status = "Created and read-back verified a new output image (" +
                std::to_string(saved->size()) + " bytes). The source image is unchanged.";
            if (publish_error == "The output was published but its temporary link could not be removed.") {
                completion.status.append(" A temporary link could not be removed from the output folder.");
            } else if (publish_error == "The new output was published and size-checked before cancellation was requested.") {
                completion.status.append(" Cancellation arrived after publication, so the new file was completed and verified.");
            }
            publish_progress(1.0, "New output verified");
            return completion;
        });
    }

    template <typename Work>
    void launch(WorkKind kind, Work work) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
            progress_fraction_ = 0.0;
            progress_stage_ = "Starting local operation";
        }
        cancellation_requested_ = false;
        set_busy(true);
        try {
            worker_ = std::jthread([this, work = std::move(work), kind](std::stop_token cancellation) mutable {
                Completion completed;
                try {
                    completed = work(cancellation);
                } catch (const std::exception&) {
                    completed.kind = kind;
                    completed.success = false;
                    completed.status = "The metadata operation stopped after an internal processing error.";
                } catch (...) {
                    completed.kind = kind;
                    completed.success = false;
                    completed.status = "The metadata operation stopped after an internal processing error.";
                }
                if (cancellation.stop_requested() && completed.kind != WorkKind::export_copy) {
                    completed.success = false;
                    completed.report.reset();
                    completed.source_bytes.reset();
                    completed.preview_bytes.reset();
                    completed.status = completed.kind == WorkKind::inspect
                        ? "Inspection was cancelled. No partial report was retained."
                        : "Preview was cancelled. No partial preview was retained.";
                }
                std::lock_guard lock(mutex_);
                completion_ = std::move(completed);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local operation worker could not be started.");
            return;
        }
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void publish_progress(double fraction, std::string_view stage) {
        std::lock_guard lock(mutex_);
        progress_fraction_ = std::clamp(fraction, 0.0, 1.0);
        progress_stage_ = safe_single_line(stage, 256U);
    }

    [[nodiscard]] const metadata::ImageMetadataPrivacyAuditorReport* visible_report() const noexcept {
        if (preview_report_) return &*preview_report_;
        if (inspection_report_) return &*inspection_report_;
        return nullptr;
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        const auto* report = visible_report();
        if (report == nullptr || report->findings.empty()) return 0U;
        return (report->findings.size() + kFindingsPerPage - 1U) / kFindingsPerPage;
    }

    void update_navigation() {
        const auto pages = page_count();
        if (busy_ || pages == 0U) {
            previous_button_->deactivate();
            next_button_->deactivate();
            page_label_->copy_label(visible_report() == nullptr ? "No report loaded" : "No metadata findings reported");
            return;
        }
        previous_button_->activate();
        next_button_->activate();
        if (page_index_ == 0U) previous_button_->deactivate();
        if (page_index_ + 1U >= pages) next_button_->deactivate();
        const auto* report = visible_report();
        const auto first = page_index_ * kFindingsPerPage + 1U;
        const auto last = std::min(report->findings.size(), first + kFindingsPerPage - 1U);
        const auto label = "Showing blocks " + std::to_string(first) + "–" + std::to_string(last) +
            " of " + std::to_string(report->findings.size());
        page_label_->copy_label(label.c_str());
    }

    [[nodiscard]] std::string finding_label(std::size_t index) const {
        const auto* report = visible_report();
        if (report == nullptr || index >= report->findings.size()) return {};
        const auto& finding = report->findings[index];
        std::string label = "#" + std::to_string(index + 1U) + "  ";
        if (!preview_report_) {
            label.append("[detected] ");
        } else if (finding.removed) {
            label.append("[removed] ");
        } else if (finding.selected_for_removal) {
            label.append("[selected but retained] ");
        } else {
            label.append("[retained] ");
        }
        label.append(field_label(finding.field)).append(" | ")
            .append(safe_single_line(finding.source, 180U))
            .append(" | ").append(category_names(finding.possible_category_mask));
        return safe_single_line(label, 600U);
    }

    void render_findings() {
        findings_->clear();
        const auto* report = visible_report();
        if (report == nullptr) {
            detail_->value("No metadata values, file bytes, or parser-provided text are displayed.");
            update_navigation();
            return;
        }
        const auto first = page_index_ * kFindingsPerPage;
        const auto last = std::min(report->findings.size(), first + kFindingsPerPage);
        for (std::size_t index = first; index < last; ++index) {
            const auto label = finding_label(index);
            findings_->add(label.c_str());
        }
        findings_->value(0);
        if (report->findings.empty()) {
            detail_->value("No recognized metadata blocks were found. This does not prove the image pixels or embedded content contain no personal information.");
        } else {
            detail_->value("Select a finding to review its fixed field label, source block, possible categories, byte range, and preview disposition. Metadata values are not returned by the parser.");
        }
        update_navigation();
    }

    static void finding_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->show_selected_finding();
    }

    void show_selected_finding() {
        const auto* report = visible_report();
        const int selected = findings_->value();
        if (report == nullptr || selected <= 0) return;
        const auto index = page_index_ * kFindingsPerPage + static_cast<std::size_t>(selected - 1);
        if (index >= report->findings.size()) return;
        const auto& finding = report->findings[index];
        std::string text = "Finding #" + std::to_string(index + 1U) + "\nField: ";
        text.append(field_label(finding.field)).append("\nSource block: ")
            .append(safe_single_line(finding.source, 512U));
        text.append("\nByte offset: ").append(std::to_string(finding.byte_offset));
        text.append("\nByte count: ").append(std::to_string(finding.byte_count));
        text.append("\nPossible categories: ").append(category_names(finding.possible_category_mask));
        text.append("\nRemovable as a whole block: ").append(finding.removable ? "yes" : "no");
        if (preview_report_) {
            text.append("\nSelected for removal: ").append(finding.selected_for_removal ? "yes" : "no");
            text.append("\nRemoved in preview: ").append(finding.removed ? "yes" : "no");
        } else {
            text.append("\nPreview disposition: no changes applied");
        }
        text.append("\n\nThe parser never returns metadata values. A whole block may contain fields beyond its displayed category.");
        if (text.size() > 4'000U) text.resize(4'000U);
        detail_->value(text.c_str());
    }

    [[nodiscard]] std::string inspection_summary(const metadata::ImageMetadataPrivacyAuditorReport& report) const {
        std::string text = "Format: ";
        text.append(metadata::to_string(report.format));
        text.append(" | Source: ").append(source_name());
        text.append("\nInput size: ").append(std::to_string(report.input_bytes));
        text.append(" bytes | metadata blocks/findings: ").append(std::to_string(report.findings.size()));
        text.append("\nGPS/location items: ").append(std::to_string(report.gps_item_count));
        text.append(" | device identifiers: ").append(std::to_string(report.device_identifier_item_count));
        text.append(" | timestamps: ").append(std::to_string(report.timestamp_item_count));
        text.append("\nSoftware: ").append(std::to_string(report.editing_software_item_count));
        text.append(" | comments/authorship: ").append(std::to_string(report.comment_item_count));
        text.append(" | thumbnails: ").append(std::to_string(report.embedded_thumbnail_count));
        text.append(" | opaque blocks: ").append(std::to_string(report.opaque_metadata_block_count));
        text.append("\nMetadata scan: ").append(report.metadata_scan_complete ? "complete within supported scope" : "limited or incomplete");
        text.append("\nNo removals have been applied. Metadata values are not exposed; embedded thumbnail pixels and MakerNotes are not decoded.");
        text.append("\nThis privacy audit does not validate provenance credentials or authenticity signatures.");
        append_limitations(text, report);
        return safe_display(text, kMaximumSummaryBytes);
    }

    [[nodiscard]] std::string preview_summary(const metadata::ImageMetadataPrivacyAuditorReport& report) const {
        std::string text = "Format: ";
        text.append(metadata::to_string(report.format));
        text.append(" | Source: ").append(source_name());
        text.append("\nInput: ").append(std::to_string(report.input_bytes)).append(" bytes | preview: ")
            .append(std::to_string(report.preview_bytes)).append(" bytes");
        text.append("\nSelected removals fully applied: ").append(report.selected_removals_fully_applied ? "yes" : "no");
        text.append(" | PNG time correction applied: ").append(report.correction_applied ? "yes" : "no");
        text.append("\nPotentially sensitive supported metadata remains: ").append(report.potentially_sensitive_metadata_remains ? "yes" : "no");
        text.append("\nImage payload bytes preserved: ").append(report.image_payload_bytes_preserved ? "yes" : "no");
        text.append(" | may remove unselected fields in a block: ").append(report.block_level_removal_may_remove_unselected_metadata ? "yes" : "no");
        if (report.retained_unknown_metadata_may_contain_private_data) {
            text.append("\nRetained unclassified metadata may contain private information.");
        }
        text.append("\nProvenance credentials and authenticity signatures are not validated; removing a metadata block may remove C2PA data.");
        text.append("\nPreview remains in memory. Nothing has been written; Export creates a new file only.");
        append_limitations(text, report);
        return safe_display(text, kMaximumSummaryBytes);
    }

    static void append_limitations(std::string& text, const metadata::ImageMetadataPrivacyAuditorReport& report) {
        if (report.limitations.empty()) return;
        text.append("\n\nScope and limitations:");
        for (const auto limitation : report.limitations) {
            if (text.size() + limitation.size() + 4U > kMaximumSummaryBytes - 128U) {
                text.append("\n• Additional limitation details omitted to keep this report bounded.");
                break;
            }
            text.append("\n• ").append(safe_single_line(limitation, 1'000U));
        }
    }

    [[nodiscard]] std::string source_name() const {
        return selected_source_path_ ? "[selected local image]" : "[selected image]";
    }

    void apply_completion(Completion completion) {
        if (completion.kind == WorkKind::inspect) {
            if (!completion.success || !completion.report || !completion.source_bytes) {
                clear_results();
                summary_->value("No complete metadata report is available.");
                set_status(completion.status.empty() ? "Inspection did not produce a complete report." : completion.status);
                return;
            }
            inspection_report_ = std::move(completion.report);
            source_bytes_ = std::make_shared<const std::string>(std::move(*completion.source_bytes));
            preview_report_.reset();
            preview_bytes_.reset();
            page_index_ = 0U;
            summary_->value(inspection_summary(*inspection_report_).c_str());
            preview_button_->activate();
            export_button_->deactivate();
            render_findings();
            set_status(completion.status);
            return;
        }
        if (completion.kind == WorkKind::prepare_preview) {
            if (!completion.success || !completion.report || !completion.preview_bytes) {
                preview_report_.reset();
                preview_bytes_.reset();
                export_button_->deactivate();
                if (inspection_report_) summary_->value(inspection_summary(*inspection_report_).c_str());
                render_findings();
                set_status(completion.status.empty() ? "No complete preview was produced." : completion.status);
                return;
            }
            preview_report_ = std::move(completion.report);
            preview_bytes_ = std::move(completion.preview_bytes);
            page_index_ = 0U;
            summary_->value(preview_summary(*preview_report_).c_str());
            export_button_->activate();
            render_findings();
            set_status(completion.status);
            return;
        }
        set_status(completion.status.empty() ? "Export did not complete." : completion.status);
        if (completion.success && completion.verified_bytes != 0U) {
            set_status(completion.status);
            progress_->value(100.0F);
        }
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_file: choose_source(); break;
        case Action::inspect: inspect_source(); break;
        case Action::clear:
            clear_results();
            set_status("The report, preview, and cached image bytes were released from this workspace. The source file was not changed.");
            break;
        case Action::prepare_preview: prepare_preview(); break;
        case Action::export_copy: export_new_copy(); break;
        case Action::cancel:
            if (busy_ && worker_.joinable()) {
                worker_.request_stop();
                cancellation_requested_ = true;
                cancel_button_->deactivate();
                set_status("Cancellation requested. The bounded operation is stopping at a safe point.");
            }
            break;
        case Action::previous_page:
            if (page_index_ > 0U) { --page_index_; render_findings(); }
            break;
        case Action::next_page:
            if (page_index_ + 1U < page_count()) { ++page_index_; render_findings(); }
            break;
        }
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Input* path_input_{};
    Fl_Input* png_time_{};
    Fl_Check_Button* correction_{};
    std::array<Fl_Check_Button*, static_cast<std::size_t>(Category::count)> categories_{};
    Fl_Button* choose_button_{};
    Fl_Button* inspect_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* preview_button_{};
    Fl_Button* export_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Hold_Browser* findings_{};
    Fl_Multiline_Output* summary_{};
    Fl_Multiline_Output* detail_{};
    Fl_Progress* progress_{};
    Fl_Box* status_{};
    Fl_Box* page_label_{};
    std::array<ActionContext, 8U> contexts_{};
    std::optional<std::filesystem::path> selected_source_path_;
    std::shared_ptr<const std::string> source_bytes_;
    std::optional<metadata::ImageMetadataPrivacyAuditorReport> inspection_report_;
    std::optional<metadata::ImageMetadataPrivacyAuditorReport> preview_report_;
    std::shared_ptr<const std::vector<std::byte>> preview_bytes_;
    std::size_t page_index_{};
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    double progress_fraction_{};
    std::string progress_stage_;
    bool cancellation_requested_{};
    bool busy_{};
};

ImageMetadataPrivacyAuditorWorkspace::ImageMetadataPrivacyAuditorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

ImageMetadataPrivacyAuditorWorkspace::~ImageMetadataPrivacyAuditorWorkspace() = default;

} // namespace nudglet::desktop
