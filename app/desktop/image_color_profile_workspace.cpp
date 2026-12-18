// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "image_color_profile_workspace.h"

#include "nudglet/diagnostics/image_color_profile_doctor.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <limits>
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

#if defined(_WIN32)
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

namespace profiles = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumDesktopRasterBytes = profiles::kImageColorProfileMaximumRasterBytes / 2U;
constexpr std::size_t kFindingsPerPage = 6U;

enum class Action {
    choose_source_profile,
    choose_target_profile,
    choose_embedded_image,
    choose_embedded_output,
    choose_raster,
    inspect,
    convert,
    extract_embedded_profile,
    cancel,
    previous_page,
    next_page
};

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Finding {
    std::string title;
    std::string detail;
};

struct ConversionSummary {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
    std::size_t output_bytes{};
};

using EmbeddedIccSummary = EmbeddedIccExtractionSummary;

struct Completion {
    std::optional<profiles::ImageColorProfileReport> source_report;
    std::optional<profiles::ImageColorProfileReport> target_report;
    std::optional<ConversionSummary> conversion;
    std::optional<EmbeddedIccSummary> embedded_extraction;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return nudglet::OperationError{code, std::move(message)};
}

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    // POSIX does not provide a portable way to distinguish local and mounted remote filesystems.
    (void)path;
    return false;
#endif
}

class InputFile final {
public:
#if defined(_WIN32)
    explicit InputFile(HANDLE handle) : handle_(handle) {}
    ~InputFile() { if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_); }
    InputFile(const InputFile&) = delete;
    InputFile& operator=(const InputFile&) = delete;
    [[nodiscard]] HANDLE get() const noexcept { return handle_; }
private:
    HANDLE handle_{INVALID_HANDLE_VALUE};
#else
    explicit InputFile(int descriptor) : descriptor_(descriptor) {}
    ~InputFile() { if (descriptor_ >= 0) ::close(descriptor_); }
    InputFile(const InputFile&) = delete;
    InputFile& operator=(const InputFile&) = delete;
    [[nodiscard]] int get() const noexcept { return descriptor_; }
private:
    int descriptor_{-1};
#endif
};

[[nodiscard]] std::variant<std::vector<std::uint8_t>, nudglet::OperationError>
read_bounded_local_file(const std::filesystem::path& path, std::size_t maximum_bytes,
                        std::optional<std::size_t> exact_bytes, std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled, "Local profile or raster loading was cancelled.");
    }
    if (is_remote_path(path)) {
        return make_error(nudglet::OperationErrorCode::unsupported,
                          "Windows network locations are not opened by this workspace.");
    }

    std::uint64_t initial_size{};
    std::unique_ptr<InputFile> file;
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        const auto error = code == ERROR_ACCESS_DENIED ? nudglet::OperationErrorCode::permission_denied
            : code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND ? nudglet::OperationErrorCode::not_found
                                                                            : nudglet::OperationErrorCode::io_error;
        return make_error(error, "A selected input could not be opened as a regular local file.");
    }
    file = std::make_unique<InputFile>(handle);
    FILE_ATTRIBUTE_TAG_INFO tag_info{};
    LARGE_INTEGER size{};
    if (GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag_info, sizeof(tag_info)) == 0 ||
        GetFileSizeEx(handle, &size) == 0 ||
        (tag_info.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0U ||
        size.QuadPart < 0) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Choose regular local files, not links, directories, or special files.");
    }
    initial_size = static_cast<std::uint64_t>(size.QuadPart);
#else
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(path.c_str(), flags);
    if (descriptor < 0) {
        const int code = errno;
        const auto error = code == EACCES ? nudglet::OperationErrorCode::permission_denied
            : code == ENOENT ? nudglet::OperationErrorCode::not_found
            : code == ELOOP ? nudglet::OperationErrorCode::invalid_input
                            : nudglet::OperationErrorCode::io_error;
        return make_error(error, "A selected input could not be opened as a regular local file.");
    }
    file = std::make_unique<InputFile>(descriptor);
    struct stat status{};
    if (::fstat(descriptor, &status) != 0 || !S_ISREG(status.st_mode) || status.st_size < 0) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Choose regular local files, not links, directories, or special files.");
    }
    initial_size = static_cast<std::uint64_t>(status.st_size);
#endif

    if (initial_size == 0U) {
        return make_error(nudglet::OperationErrorCode::invalid_input, "The selected input file is empty.");
    }
    if (initial_size > maximum_bytes || initial_size > std::numeric_limits<std::size_t>::max()) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The selected input exceeds this workspace's byte limit.");
    }
    if (exact_bytes && initial_size != *exact_bytes) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The raw RGB24 file size does not match the entered dimensions and row stride.");
    }

    std::vector<std::uint8_t> contents;
    contents.reserve(static_cast<std::size_t>(initial_size));
    std::array<std::uint8_t, kReadChunkBytes> chunk{};
    std::size_t remaining = static_cast<std::size_t>(initial_size);
    while (remaining > 0U) {
        if (cancellation.stop_requested()) {
            return make_error(nudglet::OperationErrorCode::cancelled,
                              "Local profile or raster loading was cancelled.");
        }
        const std::size_t amount = std::min(remaining, chunk.size());
#if defined(_WIN32)
        DWORD received{};
        if (ReadFile(file->get(), chunk.data(), static_cast<DWORD>(amount), &received, nullptr) == 0 ||
            received == 0U) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "The selected input changed or could not be read completely.");
        }
        const auto received_size = static_cast<std::size_t>(received);
#else
        const auto read_count = ::read(file->get(), chunk.data(), amount);
        if (read_count < 0 && errno == EINTR) continue;
        if (read_count <= 0) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "The selected input changed or could not be read completely.");
        }
        const auto received_size = static_cast<std::size_t>(read_count);
#endif
        if (received_size > remaining) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "The selected input changed while it was being read.");
        }
        contents.insert(contents.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(received_size));
        remaining -= received_size;
    }

    std::uint8_t extra{};
#if defined(_WIN32)
    DWORD extra_received{};
    if (ReadFile(file->get(), &extra, 1U, &extra_received, nullptr) == 0) {
        return make_error(nudglet::OperationErrorCode::io_error, "Could not finish reading the selected input.");
    }
    if (extra_received != 0U) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "The selected input grew beyond its bounded size while being read.");
    }
    LARGE_INTEGER final_size{};
    if (GetFileSizeEx(file->get(), &final_size) == 0 || final_size.QuadPart < 0 ||
        static_cast<std::uint64_t>(final_size.QuadPart) != initial_size) {
        return make_error(nudglet::OperationErrorCode::io_error, "The selected input changed size while being read.");
    }
#else
    ssize_t extra_count{};
    do {
        extra_count = ::read(file->get(), &extra, 1U);
    } while (extra_count < 0 && errno == EINTR);
    if (extra_count < 0) {
        return make_error(nudglet::OperationErrorCode::io_error, "Could not finish reading the selected input.");
    }
    if (extra_count != 0) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "The selected input grew beyond its bounded size while being read.");
    }
    struct stat final_status{};
    if (::fstat(file->get(), &final_status) != 0 || final_status.st_size < 0 ||
        static_cast<std::uint64_t>(final_status.st_size) != initial_size) {
        return make_error(nudglet::OperationErrorCode::io_error, "The selected input changed size while being read.");
    }
#endif
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled,
                          "Local profile or raster loading was cancelled.");
    }
    return contents;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_local_file(const char* title,
                                                                      const char* filter,
                                                                      std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title(title);
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter(filter);
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local file picker could not be opened.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the supported path-length limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a local file path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path> choose_rgb24_output(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Save converted raw RGB24 as a new file");
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(0);
    chooser.filter("Raw RGB24 output\t*.rgb24\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The output file picker could not be opened.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The output path exceeds the supported path-length limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose an output path with a filename.";
            return std::nullopt;
        }
        if (path.extension().empty()) path += ".rgb24";
        if (is_remote_path(path)) {
            error = "Windows network locations are not used as output destinations.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The output path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path> choose_embedded_icc_output(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Save extracted ICC profile as a new file");
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(0);
    chooser.filter("ICC profile output\t*.icc\nICM profile output\t*.icm");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The ICC output file picker could not be opened.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The ICC output path exceeds the supported path-length limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose an ICC output path with a filename.";
            return std::nullopt;
        }
        if (path.extension().empty()) path += ".icc";
        std::string extension = path.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
            return static_cast<char>(std::tolower(value));
        });
        if (extension != ".icc" && extension != ".icm") {
            error = "Choose a new output with an .icc or .icm extension.";
            return std::nullopt;
        }
        if (is_remote_path(path)) {
            error = "Windows network locations are not used as ICC output destinations.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The ICC output path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] bool write_new_file_verified(const std::filesystem::path& path,
                                           std::span<const std::uint8_t> contents,
                                           std::stop_token cancellation,
                                           std::string& error) {
    if (contents.empty() || path.filename().empty() || is_remote_path(path)) {
        error = "Choose a local destination for non-empty output bytes.";
        return false;
    }
    std::error_code fs_error;
    const auto parent = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
    if (!std::filesystem::is_directory(parent, fs_error) || fs_error) {
        error = "The output folder must already exist and be a directory.";
        return false;
    }
    if (cancellation.stop_requested()) {
        error = "Saving was cancelled before an output file was created.";
        return false;
    }

#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0U, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OPEN_REPARSE_POINT,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        error = code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
            ? "That output already exists. Choose a new filename; existing files are never overwritten."
            : "A new output file could not be created.";
        return false;
    }
    bool success = true;
    std::size_t offset = 0U;
    while (success && offset < contents.size()) {
        if (cancellation.stop_requested()) {
            error = "Saving was cancelled; the incomplete new output will be removed.";
            success = false;
            break;
        }
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(contents.size() - offset, 1U << 20U));
        DWORD written{};
        if (WriteFile(file, contents.data() + offset, amount, &written, nullptr) == 0 || written == 0U) {
            error = "The output bytes could not be written completely.";
            success = false;
        } else {
            offset += static_cast<std::size_t>(written);
        }
    }
    if (success && (cancellation.stop_requested() || FlushFileBuffers(file) == 0)) {
        error = cancellation.stop_requested() ? "Saving was cancelled; the incomplete new output will be removed."
                                              : "The converted RGB24 output could not be flushed to disk.";
        success = false;
    }
    LARGE_INTEGER zero{};
    if (success && SetFilePointerEx(file, zero, nullptr, FILE_BEGIN) == 0) {
        error = "The saved RGB24 output could not be rewound for verification.";
        success = false;
    }
    std::array<std::uint8_t, kReadChunkBytes> readback{};
    std::size_t verified = 0U;
    while (success && verified < contents.size()) {
        if (cancellation.stop_requested()) {
            error = "Read-back verification was cancelled; the new output will be removed.";
            success = false;
            break;
        }
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(readback.size(), contents.size() - verified));
        std::size_t received_total = 0U;
        while (success && received_total < amount) {
            DWORD received{};
            const auto remaining = amount - static_cast<DWORD>(received_total);
            if (ReadFile(file, readback.data() + received_total, remaining, &received, nullptr) == 0 ||
                received == 0U ||
                !std::equal(readback.begin() + static_cast<std::ptrdiff_t>(received_total),
                            readback.begin() + static_cast<std::ptrdiff_t>(received_total + received),
                            contents.begin() + static_cast<std::ptrdiff_t>(verified + received_total))) {
                error = "Output read-back verification did not match the requested bytes.";
                success = false;
            } else {
                received_total += static_cast<std::size_t>(received);
            }
        }
        verified += received_total;
    }
    std::uint8_t trailing{};
    DWORD trailing_count{};
    LARGE_INTEGER final_size{};
    if (success && (ReadFile(file, &trailing, 1U, &trailing_count, nullptr) == 0 || trailing_count != 0U ||
                    GetFileSizeEx(file, &final_size) == 0 || final_size.QuadPart < 0 ||
                    static_cast<std::uint64_t>(final_size.QuadPart) != contents.size() ||
                    cancellation.stop_requested())) {
        error = cancellation.stop_requested() ? "Saving was cancelled; the new output will be removed."
                                              : "Output size verification failed.";
        success = false;
    }
    if (!success) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        if (SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition)) == 0) {
            error.append(" The incomplete output could not be removed; the selected destination may contain partial data.");
        }
    }
    if (CloseHandle(file) == 0 && success) {
        error = "The verified RGB24 output handle could not be closed cleanly.";
        success = false;
        if (DeleteFileW(path.c_str()) == 0) {
            error.append(" The selected destination may contain output that needs manual removal.");
        }
    }
    return success;
#else
    int flags = O_RDWR | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(path.c_str(), flags, 0600);
    if (descriptor < 0) {
        error = errno == EEXIST
            ? "That output already exists. Choose a new filename; existing files are never overwritten."
            : "A new output file could not be created.";
        return false;
    }
    bool success = true;
    std::size_t offset = 0U;
    while (success && offset < contents.size()) {
        if (cancellation.stop_requested()) {
            error = "Saving was cancelled; the incomplete new output will be removed.";
            success = false;
            break;
        }
        const auto amount = std::min<std::size_t>(contents.size() - offset, 1U << 20U);
        const auto written = ::write(descriptor, contents.data() + offset, amount);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            error = "The output bytes could not be written completely.";
            success = false;
        } else {
            offset += static_cast<std::size_t>(written);
        }
    }
    if (success && (cancellation.stop_requested() || ::fsync(descriptor) != 0)) {
        error = cancellation.stop_requested() ? "Saving was cancelled; the incomplete new output will be removed."
                                              : "The converted RGB24 output could not be flushed to disk.";
        success = false;
    }
    if (success && ::lseek(descriptor, 0, SEEK_SET) < 0) {
        error = "The saved RGB24 output could not be rewound for verification.";
        success = false;
    }
    std::array<std::uint8_t, kReadChunkBytes> readback{};
    std::size_t verified = 0U;
    while (success && verified < contents.size()) {
        if (cancellation.stop_requested()) {
            error = "Read-back verification was cancelled; the new output will be removed.";
            success = false;
            break;
        }
        const auto amount = std::min<std::size_t>(readback.size(), contents.size() - verified);
        std::size_t received_total = 0U;
        while (success && received_total < amount) {
            const auto received = ::read(descriptor, readback.data() + received_total, amount - received_total);
            if (received < 0 && errno == EINTR) continue;
            if (received <= 0 ||
                !std::equal(readback.begin() + static_cast<std::ptrdiff_t>(received_total),
                            readback.begin() + static_cast<std::ptrdiff_t>(received_total +
                                static_cast<std::size_t>(received)),
                            contents.begin() + static_cast<std::ptrdiff_t>(verified + received_total))) {
                error = "Output read-back verification did not match the requested bytes.";
                success = false;
            } else {
                received_total += static_cast<std::size_t>(received);
            }
        }
        verified += received_total;
    }
    std::uint8_t trailing{};
    ssize_t trailing_count{};
    do {
        trailing_count = ::read(descriptor, &trailing, 1U);
    } while (trailing_count < 0 && errno == EINTR);
    struct stat final_status{};
    if (success && (trailing_count != 0 || ::fstat(descriptor, &final_status) != 0 || final_status.st_size < 0 ||
                    static_cast<std::uint64_t>(final_status.st_size) != contents.size() ||
                    cancellation.stop_requested())) {
        error = cancellation.stop_requested() ? "Saving was cancelled; the new output will be removed."
                                              : "Output size verification failed.";
        success = false;
    }
    if (::close(descriptor) != 0 && success) {
        error = "The verified RGB24 output handle could not be closed cleanly.";
        success = false;
    }
    if (!success) {
        std::error_code ignored;
        const bool removed = std::filesystem::remove(path, ignored);
        if (!removed && ignored) {
            error.append(" The incomplete output could not be removed; the selected destination may contain partial data.");
        }
    }
    return success;
#endif
}

[[nodiscard]] bool parse_bounded_integer(const Fl_Int_Input* input, std::size_t minimum,
                                         std::size_t maximum, std::size_t& value) {
    if (input == nullptr || input->value() == nullptr || input->value()[0] == '\0') return false;
    const std::string_view text(input->value());
    std::size_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed < minimum || parsed > maximum) {
        return false;
    }
    value = parsed;
    return true;
}

[[nodiscard]] std::optional<profiles::ImageColorSpace> expected_space(const Fl_Choice* choice) {
    if (choice == nullptr) return std::nullopt;
    switch (choice->value()) {
    case 1: return profiles::ImageColorSpace::rgb;
    case 2: return profiles::ImageColorSpace::gray;
    case 3: return profiles::ImageColorSpace::cmyk;
    case 4: return profiles::ImageColorSpace::indexed;
    case 5: return profiles::ImageColorSpace::ycbcr;
    case 6: return profiles::ImageColorSpace::lab;
    case 7: return profiles::ImageColorSpace::other;
    case 8: return profiles::ImageColorSpace::unknown;
    default: return std::nullopt;
    }
}

void make_caption(int x, int y, int width, const char* text) {
    auto* caption = new Fl_Box(x, y, width, 19, text);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(11);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 32, text);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] std::string profile_assignment(const profiles::ImageColorProfileReport& report) {
    if (!report.expected_image_color_space) return "No expected image color space was supplied.";
    if (!report.assignment_mismatch) {
        return "The profile space could not be compared with the selected expectation.";
    }
    return *report.assignment_mismatch ? "The declared profile space differs from the selected expectation."
                                       : "The declared profile space matches the selected expectation.";
}

void append_profile_findings(std::vector<Finding>& findings, std::string_view label,
                             const profiles::ImageColorProfileReport& report) {
    const std::string prefix(label);
    findings.push_back({prefix + ": structure", "The bounded ICC header and tag table were accepted. "
        "This is structural inspection, not complete ICC conformance validation. Profile bytes: " +
        std::to_string(report.profile_bytes) + "."});
    findings.push_back({prefix + ": tags", "Tag records inspected: " + std::to_string(report.profile_tags) +
        ". Optional tag semantics beyond the transform tags used by the built-in RGB path are not fully validated."});
    findings.push_back({prefix + ": profile class", "Declared ICC profile class: " + report.profile_class + "."});
    findings.push_back({prefix + ": data / connection space", "Declared data color space: '" +
        report.data_color_space + "'; connection space: '" + report.connection_space + "'."});
    findings.push_back({prefix + ": rendering intent", "Header rendering-intent value: " +
        std::to_string(report.rendering_intent) + ". Conversion does not apply a selectable rendering intent."});
    findings.push_back({prefix + ": assignment", profile_assignment(report)});
    findings.push_back({prefix + ": RGB transform", report.rgb_matrix_trc_transform_supported
        ? "Supported by the built-in path: ICC v2/v4 RGB matrix/TRC with XYZ PCS and supported curve tags."
        : "Not supported by the built-in RGB matrix/TRC path. " + report.transform_limitation});
}

[[nodiscard]] std::string report_summary(const profiles::ImageColorProfileReport& report,
                                         std::string_view label) {
    std::string result(label);
    result.append(" profile: ");
    result.append(report.profile_class);
    result.append(" | ");
    result.append(report.data_color_space);
    result.append(" → ");
    result.append(report.connection_space);
    result.append(" | ");
    result.append(report.rgb_matrix_trc_transform_supported ? "built-in RGB transform supported" :
                  "built-in RGB transform unsupported");
    result.push_back('\n');
    result.append(profile_assignment(report));
    if (!report.transform_limitation.empty()) {
        result.push_back('\n');
        result.append(report.transform_limitation);
    }
    return result;
}

} // namespace

OperationResult<EmbeddedIccExtractionSummary> extract_embedded_icc_profile_to_new_file(
    const std::filesystem::path& image_path, const std::filesystem::path& output_path,
    std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return make_error(OperationErrorCode::cancelled, "Embedded ICC extraction was cancelled before input loading.");
    }
    if (image_path.empty() || image_path.filename().empty() || is_remote_path(image_path)) {
        return make_error(OperationErrorCode::invalid_input,
                          "Choose a local JPEG, PNG, WebP, or classic TIFF image file.");
    }
    if (output_path.empty() || output_path.filename().empty() || is_remote_path(output_path)) {
        return make_error(OperationErrorCode::invalid_input,
                          "Choose a local new .icc or .icm profile destination.");
    }
    try {
        std::string extension = output_path.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
            return static_cast<char>(std::tolower(value));
        });
        if (extension != ".icc" && extension != ".icm") {
            return make_error(OperationErrorCode::invalid_input,
                              "The new profile destination must end in .icc or .icm.");
        }
        auto image_result = read_bounded_local_file(image_path,
            profiles::kImageColorProfileMaximumContainerBytes, std::nullopt, cancellation);
        if (const auto* error = std::get_if<OperationError>(&image_result)) return *error;

        auto& image_bytes = std::get<std::vector<std::uint8_t>>(image_result);
        auto extraction = profiles::extract_image_embedded_icc_profile(image_bytes, {}, cancellation);
        if (const auto* error = std::get_if<OperationError>(&extraction)) return *error;
        auto extracted = std::move(std::get<std::optional<profiles::ImageEmbeddedIccProfile>>(extraction));
        if (!extracted) return EmbeddedIccExtractionSummary{};

        auto report = profiles::inspect_image_color_profile(extracted->profile);
        if (const auto* error = std::get_if<OperationError>(&report)) return *error;
        if (cancellation.stop_requested()) {
            return make_error(OperationErrorCode::cancelled,
                              "Embedded ICC extraction was cancelled before profile publication.");
        }

        std::string write_error;
        if (!write_new_file_verified(output_path, extracted->profile, cancellation, write_error)) {
            return make_error(cancellation.stop_requested() ? OperationErrorCode::cancelled
                                                              : OperationErrorCode::io_error,
                              std::move(write_error));
        }
        const auto& validated = std::get<profiles::ImageColorProfileReport>(report);
        return EmbeddedIccExtractionSummary{extracted->container, extracted->profile.size(),
                                             validated.profile_class, true};
    } catch (const std::exception&) {
        return make_error(OperationErrorCode::internal_error,
                          "Embedded ICC extraction stopped after an internal processing error.");
    } catch (...) {
        return make_error(OperationErrorCode::internal_error,
                          "Embedded ICC extraction stopped after an internal processing error.");
    }
}

class ImageColorProfileWorkspace::Impl final {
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
        parent_tabs_->remove(page_);
        delete page_;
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

    static void finding_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->render_selected_finding();
    }

    void bind(Fl_Widget* widget, Action action, std::size_t index) {
        contexts_[index] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[index]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 22;
        const int full = std::max(120, width - 44);
        const int half = std::max(100, (full - 18) / 2);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Image Color Profile");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 22, full, 49,
            "Inspect ICC/ICM profiles, extract embedded profiles from JPEG, PNG, WebP, and classic TIFF, or convert an explicitly described raw RGB24 buffer. Extraction never decodes pixels or changes the source; it saves a verified new .icc/.icm file without overwriting. Windows network locations are rejected; POSIX network mounts may be indistinguishable from local files.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(13);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        source_button_ = make_button(left, y + 76, half, "Choose source profile", true);
        target_button_ = make_button(left + half + 18, y + 76, half, "Choose target profile");
        source_status_ = new Fl_Box(left, y + 109, half, 20, "Source: no file selected");
        target_status_ = new Fl_Box(left + half + 18, y + 109, half, 20, "Target: no file selected");
        source_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        target_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        source_status_->labelsize(11);
        target_status_->labelsize(11);

        make_caption(left, y + 133, 190, "Expected source image space");
        source_expected_ = new Fl_Choice(left + 198, y + 130, 150, 28);
        source_expected_->add("No expectation");
        source_expected_->add("RGB");
        source_expected_->add("Gray");
        source_expected_->add("CMYK");
        source_expected_->add("Indexed");
        source_expected_->add("YCbCr");
        source_expected_->add("Lab");
        source_expected_->add("Other");
        source_expected_->add("Unknown");
        source_expected_->value(0);
        make_caption(left + 368, y + 133, 190, "Expected target image space");
        target_expected_ = new Fl_Choice(left + 566, y + 130, 150, 28);
        target_expected_->add("No expectation");
        target_expected_->add("RGB");
        target_expected_->add("Gray");
        target_expected_->add("CMYK");
        target_expected_->add("Indexed");
        target_expected_->add("YCbCr");
        target_expected_->add("Lab");
        target_expected_->add("Other");
        target_expected_->add("Unknown");
        target_expected_->value(0);

        embedded_image_button_ = make_button(left, y + 166, half, "Choose JPEG / PNG / WebP / TIFF image");
        embedded_output_button_ = make_button(left + half + 18, y + 166, half, "Choose new .icc / .icm output");
        embedded_image_status_ = new Fl_Box(left, y + 199, half, 19, "Image: no file selected");
        embedded_output_status_ = new Fl_Box(left + half + 18, y + 199, half, 19, "Profile output: no destination selected");
        embedded_image_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        embedded_output_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        embedded_image_status_->labelsize(10);
        embedded_output_status_->labelsize(10);
        extract_button_ = make_button(left, y + 222, 212, "Extract embedded ICC profile", true);
        auto* extraction_note = new Fl_Box(left + 224, y + 222, std::max(120, full - 224), 31,
            "Supported containers are parsed with byte and cancellation limits. The extracted profile must pass bounded ICC structural inspection before export.");
        extraction_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        extraction_note->labelsize(10);

        raster_button_ = make_button(left, y + 258, 185, "Choose raw RGB24 file");
        raster_status_ = new Fl_Box(left + 194, y + 261, std::max(120, full - 194), 20,
                                    "Raw raster: no file selected");
        raster_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        raster_status_->labelsize(11);
        make_caption(left, y + 292, 82, "Width px");
        width_input_ = new Fl_Int_Input(left + 82, y + 290, 94, 26);
        width_input_->value("1");
        width_input_->maximum_size(8);
        make_caption(left + 190, y + 292, 90, "Height px");
        height_input_ = new Fl_Int_Input(left + 280, y + 290, 94, 26);
        height_input_->value("1");
        height_input_->maximum_size(8);
        make_caption(left + 388, y + 292, 124, "Row stride bytes");
        stride_input_ = new Fl_Int_Input(left + 512, y + 290, 126, 26);
        stride_input_->value("3");
        stride_input_->maximum_size(12);
        auto* raster_note = new Fl_Box(left + 650, y + 290, std::max(100, full - 650), 27,
            "RGB byte order; no alpha");
        raster_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        raster_note->labelsize(10);

        inspect_button_ = make_button(left, y + 326, 176, "Inspect selected profiles", true);
        convert_button_ = make_button(left + 186, y + 326, 166, "Convert RGB24 buffer");
        cancel_button_ = make_button(left + 362, y + 326, 100, "Cancel");
        cancel_button_->deactivate();
        auto* privacy_note = new Fl_Box(left + 474, y + 326, std::max(120, full - 474), 30,
            "Selected inputs remain unchanged. Conversion writes a new RGB24 file only after you choose its destination; existing files are never overwritten.");
        privacy_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        privacy_note->labelsize(10);

        status_ = new Fl_Box(left, y + 362, full, 26, "Choose a profile or supported image container to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);
        summary_ = new Fl_Multiline_Output(left, y + 390, full, 78,
            "No profile has been inspected or extracted. ICC color-space expectations are caller-supplied hints, not inferred from pixels.");
        summary_->textsize(11);
        summary_->readonly(true);
        summary_->color(fl_rgb_color(248U, 249U, 250U));

        make_caption(left, y + 474, full, "Bounded findings");
        const int findings_y = y + 496;
        const int findings_height = std::max(60, height - 604);
        const int browser_width = std::max(200, full * 2 / 5);
        findings_ = new Fl_Browser(left, findings_y, browser_width, findings_height);
        findings_->type(FL_HOLD_BROWSER);
        findings_->callback(finding_callback, this);
        detail_ = new Fl_Multiline_Output(left + browser_width + 12, findings_y,
            std::max(100, full - browser_width - 12), findings_height,
            "Profile findings appear here. Unsupported transforms and incomplete validation are identified explicitly.");
        detail_->textsize(11);
        detail_->readonly(true);
        detail_->color(fl_rgb_color(248U, 249U, 250U));

        previous_button_ = make_button(left, y + height - 74, 102, "Previous");
        page_status_ = new Fl_Box(left + 110, y + height - 71, std::max(120, full - 322), 25,
                                  "No findings to review");
        page_status_->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
        next_button_ = make_button(left + full - 102, y + height - 74, 102, "Next");
        previous_button_->deactivate();
        next_button_->deactivate();

        bind(source_button_, Action::choose_source_profile, 0U);
        bind(target_button_, Action::choose_target_profile, 1U);
        bind(embedded_image_button_, Action::choose_embedded_image, 2U);
        bind(embedded_output_button_, Action::choose_embedded_output, 3U);
        bind(raster_button_, Action::choose_raster, 4U);
        bind(inspect_button_, Action::inspect, 5U);
        bind(convert_button_, Action::convert, 6U);
        bind(extract_button_, Action::extract_embedded_profile, 7U);
        bind(cancel_button_, Action::cancel, 8U);
        bind(previous_button_, Action::previous_page, 9U);
        bind(next_button_, Action::next_page, 10U);

        page_->end();
        parent_tabs_->end();
        page_->resizable(findings_);
        page_->init_sizes();
    }

    void set_status(std::string_view text) {
        const std::string safe(text);
        status_->copy_label(safe.c_str());
    }

    void set_busy(bool busy) {
        busy_ = busy;
        const auto set_active = [busy](Fl_Widget* widget) {
            if (busy) widget->deactivate();
            else widget->activate();
        };
        set_active(source_button_);
        set_active(target_button_);
        set_active(embedded_image_button_);
        set_active(embedded_output_button_);
        set_active(extract_button_);
        set_active(raster_button_);
        set_active(inspect_button_);
        set_active(convert_button_);
        if (busy) cancel_button_->activate();
        else cancel_button_->deactivate();
        source_expected_->activate();
        target_expected_->activate();
        width_input_->activate();
        height_input_->activate();
        stride_input_->activate();
        update_page_controls();
    }

    void choose_profile(bool source) {
        std::string error;
        const auto chosen = choose_local_file(source ? "Choose a source ICC/ICM profile"
                                                     : "Choose a target ICC/ICM profile",
            "ICC and ICM profiles\t*.{icc,icm,ICC,ICM}\nAll files\t*", error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!chosen) return;
        if (source) {
            source_path_ = *chosen;
            source_status_->copy_label("Source: selected (path hidden)");
        } else {
            target_path_ = *chosen;
            target_status_->copy_label("Target: selected (path hidden)");
        }
        set_status("The selected profile will be opened read-only when analysis starts.");
    }

    void choose_raster() {
        std::string error;
        const auto chosen = choose_local_file("Choose raw RGB24 bytes (no container or alpha)",
                                               "Raw RGB files\t*.{rgb,rgb24,raw}\nAll files\t*", error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!chosen) return;
        raster_path_ = *chosen;
        raster_status_->copy_label("Raw raster: selected (path hidden)");
        set_status("The raw file is interpreted only as RGB24 using the dimensions and row stride below.");
    }

    void choose_embedded_image() {
        std::string error;
        const auto chosen = choose_local_file("Choose a JPEG, PNG, WebP, or classic TIFF image",
            "Images supported for ICC extraction\t*.{jpg,jpeg,png,webp,tif,tiff,JPG,JPEG,PNG,WEBP,TIF,TIFF}\nAll files\t*",
            error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!chosen) return;
        if (is_remote_path(*chosen)) {
            set_status("Choose an image from a local path; Windows network locations are not opened.");
            return;
        }
        embedded_image_path_ = *chosen;
        embedded_image_status_->copy_label("Image: selected (path hidden)");
        set_status("The image will be opened read-only and parsed within the 256 MiB container limit.");
    }

    void choose_embedded_output() {
        std::string error;
        const auto chosen = choose_embedded_icc_output(error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!chosen) return;
        embedded_output_path_ = *chosen;
        embedded_output_status_->copy_label("Profile output: new .icc/.icm destination selected");
        set_status("The destination will be created exclusively; existing files are never overwritten.");
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_source_profile: choose_profile(true); break;
        case Action::choose_target_profile: choose_profile(false); break;
        case Action::choose_embedded_image: choose_embedded_image(); break;
        case Action::choose_embedded_output: choose_embedded_output(); break;
        case Action::choose_raster: choose_raster(); break;
        case Action::inspect: start_analysis(false); break;
        case Action::convert: start_analysis(true); break;
        case Action::extract_embedded_profile: start_embedded_extraction(); break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. Inputs remain unchanged; no partial result will be shown.");
            }
            break;
        case Action::previous_page:
            if (!busy_ && page_index_ > 0U) {
                --page_index_;
                render_findings();
            }
            break;
        case Action::next_page:
            if (!busy_ && (page_index_ + 1U) * kFindingsPerPage < findings_data_.size()) {
                ++page_index_;
                render_findings();
            }
            break;
        }
    }

    void start_embedded_extraction() {
        if (busy_) return;
        if (!embedded_image_path_) {
            set_status("Choose a JPEG, PNG, WebP, or classic TIFF image first.");
            return;
        }
        if (!embedded_output_path_) {
            set_status("Choose a new .icc or .icm destination first.");
            return;
        }

        const auto image_path = *embedded_image_path_;
        const auto output_path = *embedded_output_path_;
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        findings_data_.clear();
        findings_->clear();
        page_index_ = 0U;
        summary_->value("Reading the selected image as bounded container bytes. No image decoder is invoked and the source remains unchanged.");
        detail_->value("Embedded ICC extraction is in progress. No output is created unless a valid profile is found.");
        set_busy(true);
        set_status("Reading the selected image, inspecting its embedded ICC profile, and preparing exclusive verified output...");

        try {
            worker_ = std::jthread([this, image_path, output_path, token](std::stop_token thread_stop) {
                Completion completion;
                if (thread_stop.stop_requested() || token.stop_requested()) {
                    completion.error = make_error(OperationErrorCode::cancelled,
                        "Embedded ICC extraction was cancelled before processing began.");
                } else {
                    auto extracted = extract_embedded_icc_profile_to_new_file(image_path, output_path, token);
                    if (const auto* error = std::get_if<OperationError>(&extracted)) {
                        completion.error = *error;
                    } else {
                        completion.embedded_extraction = std::get<EmbeddedIccSummary>(std::move(extracted));
                    }
                }
                if ((thread_stop.stop_requested() || token.stop_requested()) && !completion.error &&
                    (!completion.embedded_extraction || !completion.embedded_extraction->profile_exported)) {
                    completion.embedded_extraction.reset();
                    completion.error = make_error(OperationErrorCode::cancelled,
                        "Embedded ICC extraction was cancelled before a complete result was available.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local extraction worker could not be started.");
            detail_->value("No result was produced because the local worker could not be started.");
        }
    }

    void start_analysis(bool convert) {
        if (busy_) return;
        if (!source_path_) {
            set_status("Choose a source ICC/ICM profile first.");
            return;
        }
        if (convert && (!target_path_ || !raster_path_)) {
            set_status("RGB24 conversion requires explicit source and target profiles plus a raw RGB24 file.");
            return;
        }

        std::size_t width{};
        std::size_t height{};
        std::size_t row_stride{};
        std::size_t raster_bytes{};
        if (convert) {
            if (!parse_bounded_integer(width_input_, 1U, profiles::kImageColorProfileMaximumDimension, width) ||
                !parse_bounded_integer(height_input_, 1U, profiles::kImageColorProfileMaximumDimension, height) ||
                !parse_bounded_integer(stride_input_, 3U,
                    profiles::kImageColorProfileMaximumProfileBytes * 4U, row_stride)) {
                set_status("Enter positive dimensions up to 16,384 px and a valid bounded row stride.");
                return;
            }
            if (width > profiles::kImageColorProfileMaximumPixels / height) {
                set_status("The selected raster exceeds the 16 million pixel limit.");
                return;
            }
            if (width > std::numeric_limits<std::size_t>::max() / 3U || row_stride < width * 3U ||
                height > kMaximumDesktopRasterBytes / row_stride) {
                set_status("The row stride or exact raw file size exceeds this workspace's 128 MiB input limit.");
                return;
            }
            raster_bytes = row_stride * height;
        }

        std::optional<std::filesystem::path> output_path;
        if (convert) {
            std::string error;
            output_path = choose_rgb24_output(error);
            if (!error.empty()) {
                set_status(error);
                return;
            }
            if (!output_path) return;
        }

        const auto source_path = *source_path_;
        const auto target_path = target_path_;
        const auto raster_path = raster_path_;
        const auto source_expectation = expected_space(source_expected_);
        const auto target_expectation = expected_space(target_expected_);
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        findings_data_.clear();
        findings_->clear();
        page_index_ = 0U;
        summary_->value("Reading the selected inputs. No image decoder or container profile extraction is used.");
        detail_->value("Analysis is in progress. No source file is modified.");
        set_busy(true);
        set_status(convert ? "Reading bounded inputs, converting RGB24, and writing a new verified output..."
                           : "Reading and inspecting selected standalone ICC/ICM profiles...");

        try {
            worker_ = std::jthread([this, source_path, target_path, raster_path, output_path, source_expectation,
                                    target_expectation, convert, width, height, row_stride, raster_bytes,
                                    token](std::stop_token thread_stop) {
                Completion completion;
                std::optional<std::vector<std::uint8_t>> target_profile_bytes;
                try {
                    auto source_bytes_result = read_bounded_local_file(source_path,
                        profiles::kImageColorProfileMaximumProfileBytes, std::nullopt, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&source_bytes_result)) {
                        completion.error = *error;
                    } else if (thread_stop.stop_requested() || token.stop_requested()) {
                        completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                      "Profile analysis was cancelled.");
                    } else {
                        auto& source_bytes = std::get<std::vector<std::uint8_t>>(source_bytes_result);
                        auto inspected_source = profiles::inspect_image_color_profile(source_bytes, source_expectation);
                        if (const auto* error = std::get_if<nudglet::OperationError>(&inspected_source)) {
                            completion.error = *error;
                        } else {
                            completion.source_report = std::get<profiles::ImageColorProfileReport>(
                                std::move(inspected_source));
                        }
                    }

                    if (!completion.error && target_path && !thread_stop.stop_requested() && !token.stop_requested()) {
                        auto target_bytes_result = read_bounded_local_file(*target_path,
                            profiles::kImageColorProfileMaximumProfileBytes, std::nullopt, token);
                        if (const auto* error = std::get_if<nudglet::OperationError>(&target_bytes_result)) {
                            completion.error = *error;
                        } else {
                            target_profile_bytes.emplace(std::move(
                                std::get<std::vector<std::uint8_t>>(target_bytes_result)));
                            auto inspected_target = profiles::inspect_image_color_profile(*target_profile_bytes,
                                                                                           target_expectation);
                            if (const auto* error = std::get_if<nudglet::OperationError>(&inspected_target)) {
                                completion.error = *error;
                            } else {
                                completion.target_report = std::get<profiles::ImageColorProfileReport>(
                                    std::move(inspected_target));
                            }
                        }
                    }

                    if (!completion.error && convert) {
                        if (thread_stop.stop_requested() || token.stop_requested()) {
                            completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                          "RGB24 conversion was cancelled.");
                        } else {
                            auto raster_bytes_result = read_bounded_local_file(*raster_path,
                                kMaximumDesktopRasterBytes, raster_bytes, token);
                            if (const auto* error = std::get_if<nudglet::OperationError>(&raster_bytes_result)) {
                                completion.error = *error;
                            } else if (thread_stop.stop_requested() || token.stop_requested()) {
                                completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                              "RGB24 conversion was cancelled.");
                            } else {
                                auto& source_bytes = std::get<std::vector<std::uint8_t>>(source_bytes_result);
                                if (!target_profile_bytes) {
                                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                        "The selected target profile was not retained for conversion.");
                                } else {
                                    auto& raw_bytes = std::get<std::vector<std::uint8_t>>(raster_bytes_result);
                                    profiles::ImageColorProfileRgbView image{
                                        static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
                                        row_stride, std::span<const std::uint8_t>(raw_bytes)};
                                    auto converted = profiles::convert_image_color_profile_rgb(
                                        image, source_bytes, *target_profile_bytes, {}, token);
                                    if (const auto* error = std::get_if<nudglet::OperationError>(&converted)) {
                                        completion.error = *error;
                                    } else {
                                        const auto& result = std::get<profiles::ImageColorProfileRgbResult>(converted);
                                        if (!output_path || thread_stop.stop_requested() || token.stop_requested()) {
                                            completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                                          "RGB24 output saving was cancelled.");
                                        } else {
                                            std::string write_error;
                                            if (!write_new_file_verified(*output_path, result.rgb24, token, write_error)) {
                                                completion.error = make_error(
                                                    token.stop_requested() ? nudglet::OperationErrorCode::cancelled
                                                                          : nudglet::OperationErrorCode::io_error,
                                                    std::move(write_error));
                                            } else {
                                                completion.conversion = ConversionSummary{
                                                    result.width, result.height, result.row_stride,
                                                    result.rgb24.size()};
                                            }
                                        }
                                    }
                                }
                            }
                            if (completion.error) {
                                completion.conversion.reset();
                            }
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Profile analysis stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Profile analysis stopped after an internal processing error.");
                }

                const bool complete_result = completion.source_report.has_value() &&
                    (!target_path || completion.target_report.has_value()) && (!convert || completion.conversion.has_value());
                if ((thread_stop.stop_requested() || token.stop_requested()) && !complete_result) {
                    completion = Completion{};
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                        "Analysis was cancelled before a complete result was available. No partial report is shown.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local analysis worker could not be started.");
            detail_->value("No result was produced because the local worker could not be started.");
        }
    }

    void poll_completion() {
        std::optional<Completion> completion;
        {
            std::lock_guard lock(result_mutex_);
            if (completion_) {
                completion = std::move(completion_);
                completion_.reset();
            }
        }
        if (!completion) return;
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completion->error) {
            set_status(completion->error->message);
            summary_->value("No complete result was produced. Input files remain unchanged. The selected file names and paths are not displayed.");
            findings_data_.push_back({"Analysis did not complete", completion->error->message});
            page_index_ = 0U;
            render_findings();
            return;
        }

        findings_data_.clear();
        std::string summary_text;
        if (completion->source_report) {
            append_profile_findings(findings_data_, "Source", *completion->source_report);
            summary_text.append(report_summary(*completion->source_report, "Source"));
        }
        if (completion->target_report) {
            append_profile_findings(findings_data_, "Target", *completion->target_report);
            if (!summary_text.empty()) summary_text.append("\n\n");
            summary_text.append(report_summary(*completion->target_report, "Target"));
        }
        if (completion->embedded_extraction) {
            const auto& extraction = *completion->embedded_extraction;
            if (!extraction.profile_exported) {
                findings_data_.push_back({"No embedded ICC profile found",
                    "The selected file was a supported JPEG, PNG, WebP, or classic TIFF container, but it contained no embedded ICC profile. No output file was created; the image remains unchanged."});
                summary_text.append("The selected supported image container has no embedded ICC profile. No output file was created and the source remains unchanged.");
            } else {
                const std::string container = extraction.container == profiles::ImageEmbeddedIccContainer::jpeg ? "JPEG" :
                    extraction.container == profiles::ImageEmbeddedIccContainer::png ? "PNG" :
                    extraction.container == profiles::ImageEmbeddedIccContainer::webp ? "WebP" : "classic TIFF";
                findings_data_.push_back({"Embedded ICC profile extracted",
                    "A structurally valid " + extraction.profile_class + " ICC profile of " +
                    std::to_string(extraction.profile_bytes) + " bytes was extracted from the selected " + container +
                    " container. The new .icc/.icm output was created exclusively and read back byte-for-byte. "
                    "The source image was not decoded or changed; output path and source path remain hidden."});
                summary_text.append("Embedded ICC extraction completed from ");
                summary_text.append(container);
                summary_text.append(". Profile class: ");
                summary_text.append(extraction.profile_class);
                summary_text.append(" | ");
                summary_text.append(std::to_string(extraction.profile_bytes));
                summary_text.append(" bytes | New .icc/.icm output verified byte-for-byte.");
            }
        }
        if (completion->source_report && completion->target_report) {
            const auto& source = *completion->source_report;
            const auto& target = *completion->target_report;
            const bool same_data_space = source.data_color_space == target.data_color_space;
            findings_data_.push_back({"Profile-pair overview", std::string("Declared data-space signatures ") +
                (same_data_space ? "match." : "differ.") +
                " Signature comparison does not establish that profiles are equivalent or interchangeable."});
            findings_data_.push_back({"Profile-pair conversion eligibility",
                source.rgb_matrix_trc_transform_supported && target.rgb_matrix_trc_transform_supported
                    ? "Both profiles report support for the built-in RGB matrix/TRC path. A conversion still requires explicit raw RGB24 input and is clipped to the output range."
                    : "The built-in conversion requires both profiles to be supported RGB matrix/TRC profiles with XYZ PCS."});
        }
        if (completion->conversion) {
            const auto& conversion = *completion->conversion;
            findings_data_.push_back({"RGB24 conversion complete",
                "Converted " + std::to_string(conversion.width) + " × " + std::to_string(conversion.height) +
                " raw RGB24 pixels (row stride " + std::to_string(conversion.row_stride) +
                ", output " + std::to_string(conversion.output_bytes) +
                " bytes). The new raw RGB24 file was written and read back byte-for-byte. The selected source files were not changed."});
            summary_text.append("\n\nRGB24 conversion completed. A new output file was created and verified; its path remains hidden.");
        }
        if (summary_text.empty()) summary_text = "No profile report was returned.";
        summary_->value(summary_text.c_str());
        page_index_ = 0U;
        if (completion->embedded_extraction) {
            set_status(completion->embedded_extraction->profile_exported
                ? "Embedded ICC profile extraction completed. The new output was verified; the image remains unchanged."
                : "No embedded ICC profile was found. No output file was created.");
        } else {
            set_status(completion->conversion ? "Inspection and RGB24 conversion completed. New output was verified."
                                              : "Profile inspection completed. No files were modified.");
        }
        render_findings();
    }

    void render_findings() {
        findings_->clear();
        if (findings_data_.empty()) {
            page_status_->copy_label("No findings to review");
            detail_->value("Select an explicit standalone ICC/ICM profile to inspect.");
            update_page_controls();
            return;
        }
        const std::size_t first = page_index_ * kFindingsPerPage;
        const std::size_t end = std::min(findings_data_.size(), first + kFindingsPerPage);
        for (std::size_t index = first; index < end; ++index) {
            findings_->add(findings_data_[index].title.c_str());
        }
        findings_->value(1);
        render_selected_finding();
        update_page_controls();
    }

    void render_selected_finding() {
        const int selected = findings_->value();
        if (selected <= 0) {
            detail_->value("Select a finding to view its explanation.");
            return;
        }
        const std::size_t index = page_index_ * kFindingsPerPage + static_cast<std::size_t>(selected - 1);
        if (index >= findings_data_.size()) {
            detail_->value("The selected finding is no longer available.");
            return;
        }
        detail_->value(findings_data_[index].detail.c_str());
    }

    void update_page_controls() {
        if (findings_data_.empty()) {
            previous_button_->deactivate();
            next_button_->deactivate();
            page_status_->copy_label("No findings to review");
            return;
        }
        const std::size_t pages = (findings_data_.size() + kFindingsPerPage - 1U) / kFindingsPerPage;
        const std::string label = "Page " + std::to_string(page_index_ + 1U) + " of " +
            std::to_string(pages) + " | " + std::to_string(findings_data_.size()) + " bounded finding(s)";
        page_status_->copy_label(label.c_str());
        if (busy_ || page_index_ == 0U) previous_button_->deactivate();
        else previous_button_->activate();
        if (busy_ || page_index_ + 1U >= pages) next_button_->deactivate();
        else next_button_->activate();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* source_button_{};
    Fl_Button* target_button_{};
    Fl_Button* embedded_image_button_{};
    Fl_Button* embedded_output_button_{};
    Fl_Button* raster_button_{};
    Fl_Button* inspect_button_{};
    Fl_Button* convert_button_{};
    Fl_Button* extract_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Choice* source_expected_{};
    Fl_Choice* target_expected_{};
    Fl_Int_Input* width_input_{};
    Fl_Int_Input* height_input_{};
    Fl_Int_Input* stride_input_{};
    Fl_Box* source_status_{};
    Fl_Box* target_status_{};
    Fl_Box* embedded_image_status_{};
    Fl_Box* embedded_output_status_{};
    Fl_Box* raster_status_{};
    Fl_Box* status_{};
    Fl_Box* page_status_{};
    Fl_Multiline_Output* summary_{};
    Fl_Browser* findings_{};
    Fl_Multiline_Output* detail_{};
    std::array<ActionContext, 11U> contexts_{};
    std::optional<std::filesystem::path> source_path_;
    std::optional<std::filesystem::path> target_path_;
    std::optional<std::filesystem::path> embedded_image_path_;
    std::optional<std::filesystem::path> embedded_output_path_;
    std::optional<std::filesystem::path> raster_path_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    std::vector<Finding> findings_data_;
    std::size_t page_index_{};
    bool busy_{};
};

ImageColorProfileWorkspace::ImageColorProfileWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

ImageColorProfileWorkspace::~ImageColorProfileWorkspace() = default;

} // namespace nudglet::desktop
