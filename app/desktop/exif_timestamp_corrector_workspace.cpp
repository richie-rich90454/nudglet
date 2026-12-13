// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "exif_timestamp_corrector_workspace.h"

#include "nudglet/diagnostics/exif_timestamp_corrector.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <limits>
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

namespace nudglet::desktop {
namespace {

namespace exif = nudglet::diagnostics;

constexpr double kPollSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kReadChunkBytes = 1U << 20U;
constexpr std::size_t kChangesPerPage = 24U;

enum class Action {
    choose_inputs,
    remove_input,
    clear_inputs,
    choose_output,
    preview,
    cancel,
    write_batch,
    undo_selected,
    previous_page,
    next_page,
    select_image,
    select_change,
    options_changed
};

struct ActionContext {
    void* owner{};
    Action action{};
};

struct QueueItem {
    std::filesystem::path path;
};

struct ReadFailure {
    nudglet::OperationErrorCode code{nudglet::OperationErrorCode::io_error};
    std::string message;
    std::size_t observed_bytes{};
};

struct Completion {
    bool failed{};
    std::string failure;
    std::vector<exif::ExifTimestampImageReport> reports;
    std::size_t total_input_bytes{};
};

struct CorrectionSettings {
    exif::ExifTimestampCorrectionOptions options;
};

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

[[nodiscard]] std::string lowercase_ascii(std::string text) {
    for (char& character : text) {
        if (character >= 'A' && character <= 'Z') character = static_cast<char>(character + ('a' - 'A'));
    }
    return text;
}

[[nodiscard]] bool has_supported_image_extension(const std::filesystem::path& path) {
    const auto extension = lowercase_ascii(path_to_utf8(path.extension()));
    return extension == ".jpg" || extension == ".jpeg" || extension == ".tif" ||
        extension == ".tiff" || extension == ".png" || extension == ".webp";
}

[[nodiscard]] std::string image_label(std::size_t index) {
    std::string label{"Image "};
    if (index + 1U < 10U) label.push_back('0');
    if (index + 1U < 100U) label.push_back('0');
    label += std::to_string(index + 1U);
    return label;
}

[[nodiscard]] std::string output_name(std::size_t index, bool undo,
                                      exif::ExifTimestampImageFormat format) {
    std::string name = undo ? "restored-" : "corrected-";
    if (index + 1U < 10U) name.push_back('0');
    if (index + 1U < 100U) name.push_back('0');
    name += std::to_string(index + 1U);
    name += exif::file_extension(format);
    return name;
}

[[nodiscard]] bool is_windows_network_or_unknown_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto& native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path();
    if (root.empty()) return true;
    const auto type = GetDriveTypeW(root.c_str());
    return type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_CDROM && type != DRIVE_RAMDISK;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] bool selected_path_is_ordinary_local_file(const std::filesystem::path& path,
                                                         std::string& error) {
    if (path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
        error = "A selected path exceeds the 16 KiB path limit.";
        return false;
    }
    if (!has_supported_image_extension(path)) {
        error = "Choose a .jpg, .jpeg, .tif, .tiff, .png, or .webp image.";
        return false;
    }
    if (is_windows_network_or_unknown_path(path)) {
        error = "Choose an image on a recognized local Windows drive; network and unclassified drives are not opened.";
        return false;
    }
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        error = "Choose an existing ordinary image file. Symbolic links and special files are not accepted.";
        return false;
    }
    return true;
}

[[nodiscard]] std::variant<std::vector<std::byte>, ReadFailure>
read_bounded_no_follow(const std::filesystem::path& path,
                       std::size_t bytes_already_read,
                       std::stop_token cancellation) {
    const auto remaining = exif::kExifTimestampCorrectorMaximumBatchBytes -
        std::min(bytes_already_read, exif::kExifTimestampCorrectorMaximumBatchBytes);
#if defined(_WIN32)
    if (is_windows_network_or_unknown_path(path)) {
        return ReadFailure{nudglet::OperationErrorCode::permission_denied,
                           "Network and unclassified Windows drives are not opened.", 0U};
    }
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return ReadFailure{nudglet::OperationErrorCode::io_error,
                           "The selected image could not be opened without following its final path component.", 0U};
    }
    auto close_handle = [&handle]() {
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
    };
    FILE_ATTRIBUTE_TAG_INFO attribute_info{};
    LARGE_INTEGER size{};
    const bool metadata_ok = GetFileType(handle) == FILE_TYPE_DISK &&
        GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &attribute_info, sizeof(attribute_info)) != 0 &&
        (attribute_info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0U &&
        GetFileSizeEx(handle, &size) != 0 && size.QuadPart > 0;
    if (!metadata_ok || static_cast<unsigned long long>(size.QuadPart) > exif::kExifTimestampCorrectorMaximumImageBytes) {
        close_handle();
        return ReadFailure{nudglet::OperationErrorCode::invalid_input,
                           "The selected file is not an ordinary nonempty image within the 32 MiB image limit.",
                           size.QuadPart > 0 ? static_cast<std::size_t>(size.QuadPart) : 0U};
    }
    const auto expected = static_cast<std::size_t>(size.QuadPart);
    if (expected > remaining) {
        close_handle();
        return ReadFailure{nudglet::OperationErrorCode::invalid_input,
                           "The selected images exceed the 256 MiB aggregate batch limit.", expected};
    }
    std::vector<std::byte> contents(expected);
    std::size_t cursor{};
    while (cursor < contents.size()) {
        if (cancellation.stop_requested()) {
            close_handle();
            return ReadFailure{nudglet::OperationErrorCode::cancelled,
                               "Preview was cancelled while reading the selected images.", expected};
        }
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(contents.size() - cursor, kReadChunkBytes));
        DWORD read{};
        if (!ReadFile(handle, contents.data() + cursor, amount, &read, nullptr) || read == 0U) {
            close_handle();
            return ReadFailure{nudglet::OperationErrorCode::io_error,
                               "A selected image changed or could not be read completely.", expected};
        }
        cursor += read;
    }
    std::byte extra{};
    DWORD extra_read{};
    const bool complete = ReadFile(handle, &extra, 1U, &extra_read, nullptr) != 0 && extra_read == 0U;
    close_handle();
    if (!complete) {
        return ReadFailure{nudglet::OperationErrorCode::io_error,
                           "A selected image changed size while it was being read.", expected};
    }
    return contents;
#else
    std::error_code absolute_error;
    const auto absolute = std::filesystem::absolute(path, absolute_error).lexically_normal();
    if (absolute_error || absolute.root_path().empty()) {
        return ReadFailure{nudglet::OperationErrorCode::invalid_input,
                           "The selected path could not be resolved as a local file.", 0U};
    }
    int directory = ::open(absolute.root_path().c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY);
    if (directory < 0) {
        return ReadFailure{nudglet::OperationErrorCode::io_error,
                           "The selected image path could not be opened safely.", 0U};
    }
    std::vector<std::filesystem::path> components;
    for (const auto& component : absolute.relative_path()) {
        if (component.empty() || component == ".") continue;
        if (component == "..") {
            ::close(directory);
            return ReadFailure{nudglet::OperationErrorCode::invalid_input,
                               "Parent-directory traversal is not accepted in selected paths.", 0U};
        }
        components.push_back(component);
    }
    if (components.empty()) {
        ::close(directory);
        return ReadFailure{nudglet::OperationErrorCode::invalid_input,
                           "Choose an image file rather than a directory.", 0U};
    }
    for (std::size_t index = 0U; index + 1U < components.size(); ++index) {
        const int child = ::openat(directory, components[index].c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
        if (child < 0) {
            ::close(directory);
            return ReadFailure{nudglet::OperationErrorCode::permission_denied,
                               "A selected image parent directory is unavailable or is a symbolic link.", 0U};
        }
        ::close(directory);
        directory = child;
    }
    const int descriptor = ::openat(directory, components.back().c_str(),
                                     O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    ::close(directory);
    if (descriptor < 0) {
        return ReadFailure{nudglet::OperationErrorCode::permission_denied,
                           "The selected image is unavailable or is a symbolic link.", 0U};
    }
    struct stat before{};
    if (::fstat(descriptor, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size <= 0) {
        ::close(descriptor);
        return ReadFailure{nudglet::OperationErrorCode::invalid_input,
                           "The selected file is not an ordinary nonempty image.", 0U};
    }
    const auto expected = static_cast<std::uint64_t>(before.st_size);
    if (expected > exif::kExifTimestampCorrectorMaximumImageBytes) {
        ::close(descriptor);
        return ReadFailure{nudglet::OperationErrorCode::invalid_input,
                           "The selected image exceeds the 32 MiB image limit.",
                           static_cast<std::size_t>(expected)};
    }
    if (expected > remaining) {
        ::close(descriptor);
        return ReadFailure{nudglet::OperationErrorCode::invalid_input,
                           "The selected images exceed the 256 MiB aggregate batch limit.",
                           static_cast<std::size_t>(expected)};
    }
    std::vector<std::byte> contents(static_cast<std::size_t>(expected));
    std::size_t cursor{};
    while (cursor < contents.size()) {
        if (cancellation.stop_requested()) {
            ::close(descriptor);
            return ReadFailure{nudglet::OperationErrorCode::cancelled,
                               "Preview was cancelled while reading the selected images.", contents.size()};
        }
        const auto amount = std::min(contents.size() - cursor, kReadChunkBytes);
        const auto read = ::read(descriptor, contents.data() + cursor, amount);
        if (read < 0 && errno == EINTR) continue;
        if (read <= 0) {
            ::close(descriptor);
            return ReadFailure{nudglet::OperationErrorCode::io_error,
                               "A selected image changed or could not be read completely.", contents.size()};
        }
        cursor += static_cast<std::size_t>(read);
    }
    std::byte extra{};
    ssize_t extra_read{};
    do {
        extra_read = ::read(descriptor, &extra, 1U);
    } while (extra_read < 0 && errno == EINTR);
    struct stat after{};
    const bool stable = extra_read == 0 && ::fstat(descriptor, &after) == 0 &&
        before.st_dev == after.st_dev && before.st_ino == after.st_ino &&
        before.st_size == after.st_size && before.st_mtime == after.st_mtime;
    ::close(descriptor);
    if (!stable) {
        return ReadFailure{nudglet::OperationErrorCode::io_error,
                           "A selected image changed while it was being read.", contents.size()};
    }
    return contents;
#endif
}

[[nodiscard]] bool parse_integer(const Fl_Input* input, std::int64_t& value) {
    if (input == nullptr) return false;
    const char* raw = input->value();
    if (raw == nullptr) return false;
    const std::string_view text(raw);
    if (text.empty()) return false;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

[[nodiscard]] std::optional<int> parse_optional_offset(const Fl_Input* input, bool& valid) {
    if (input == nullptr) return std::nullopt;
    const char* raw = input->value();
    if (raw == nullptr || raw[0] == '\0') return std::nullopt;
    std::int64_t parsed{};
    valid = parse_integer(input, parsed) && parsed >= -1439 && parsed <= 1439;
    if (!valid) return std::nullopt;
    return static_cast<int>(parsed);
}

[[nodiscard]] std::string safe_error(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return "The selected images or correction settings are outside the supported limits.";
    case nudglet::OperationErrorCode::not_found:
        return "A queued image is no longer available.";
    case nudglet::OperationErrorCode::permission_denied:
        return "A queued image or one of its parent directories could not be opened safely.";
    case nudglet::OperationErrorCode::io_error:
        return "A queued image could not be read or its contents changed during the read.";
    case nudglet::OperationErrorCode::cancelled:
        return "Preview was cancelled. No input was modified and no output was written.";
    case nudglet::OperationErrorCode::unsupported:
        return "The selected file or one of its EXIF timestamp layouts is unsupported.";
    case nudglet::OperationErrorCode::internal_error:
        return "Timestamp preview stopped after an internal processing error.";
    }
    return "Timestamp preview did not complete.";
}

[[nodiscard]] std::string status_label(exif::ExifTimestampImageStatus status) {
    switch (status) {
    case exif::ExifTimestampImageStatus::corrected: return "corrected";
    case exif::ExifTimestampImageStatus::unchanged: return "unchanged";
    case exif::ExifTimestampImageStatus::failed: return "failed";
    case exif::ExifTimestampImageStatus::cancelled: return "cancelled";
    }
    return "unknown";
}

[[nodiscard]] std::string plural(std::size_t count, std::string_view unit) {
    std::string result = std::to_string(count);
    result.push_back(' ');
    result.append(unit);
    if (count != 1U) result.push_back('s');
    return result;
}

[[nodiscard]] std::string byte_size(std::size_t count) {
    return std::to_string(count) + " bytes";
}

[[nodiscard]] std::string offset_text(int minutes) {
    const char sign = minutes < 0 ? '-' : '+';
    const int absolute = minutes < 0 ? -minutes : minutes;
    std::string result{"UTC"};
    result.push_back(sign);
    if (absolute / 60 < 10) result.push_back('0');
    result += std::to_string(absolute / 60);
    result.push_back(':');
    if (absolute % 60 < 10) result.push_back('0');
    result += std::to_string(absolute % 60);
    return result;
}

void make_caption(int x, int y, int width, const char* text) {
    auto* caption = new Fl_Box(x, y, width, 18, text);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(11);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 30, text);
    button->labelsize(11);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

} // namespace

class ExifTimestampCorrectorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs, ExifTimestampCorrectorWorkspaceCallbacks callbacks)
        : parent_tabs_(&parent_tabs), callbacks_(std::move(callbacks)) {
        build_page();
    }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (page_ != nullptr) {
            parent_tabs_->remove(page_);
            delete page_;
        }
    }

private:
    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_scheduled_ = false;
        self->poll_completion();
        if (self->busy_) self->schedule_poll();
    }

    void schedule_poll() {
        if (poll_scheduled_) return;
        poll_scheduled_ = true;
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->handle(context->action);
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 18;
        const int full = std::max(120, width - 36);
        const int options_x = left + std::max(245, full / 4) + 16;
        const int options_width = std::max(120, left + full - options_x);
        const int option_gap = 10;
        const int option_width = std::max(76, (options_width - 3 * option_gap) / 4);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "EXIF Timestamp & Timezone Corrector");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 8, full, 42,
            "Preview explicit EXIF clock and timezone corrections for JPEG, TIFF, PNG, and WebP images. Originals stay read-only; saved copies use detected-format extensions after every destination is preflighted.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        choose_inputs_button_ = make_button(left, y + 56, 184, "Choose images and queue...", true);
        remove_input_button_ = make_button(left + 194, y + 56, 134, "Remove selected");
        clear_inputs_button_ = make_button(left + 338, y + 56, 104, "Clear queue");
        queue_count_ = new Fl_Box(left + 452, y + 60, std::max(80, full - 452), 22,
                                  "0 of 256 images queued; paths and filenames stay hidden.");
        queue_count_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        queue_count_->labelsize(10);

        make_caption(left, y + 91, std::max(180, options_x - left - 20), "Queued images (path hidden)");
        queue_browser_ = new Fl_Hold_Browser(left, y + 112, std::max(180, options_x - left - 20), 96);
        queue_browser_->textsize(11);

        make_caption(options_x, y + 78, options_width, "Correction settings — offsets in minutes; all DST adjustments are manual");
        const std::array<const char*, 4U> row1{{"Source offset", "Target offset", "Source DST", "Target DST"}};
        const std::array<const char*, 4U> row2{{"Clock drift sec", "Correction sec", "Date shift days", "—"}};
        std::array<Fl_Input**, 8U> fields{{&source_offset_, &target_offset_, &source_dst_, &target_dst_,
                                          &drift_seconds_, &correction_seconds_, &date_days_, &reserved_input_}};
        for (std::size_t index = 0U; index < 4U; ++index) {
            const int field_x = options_x + static_cast<int>(index) * (option_width + option_gap);
            make_caption(field_x, y + 101, option_width, row1[index]);
            *fields[index] = new Fl_Input(field_x, y + 121, option_width, 26);
            (*fields[index])->textsize(11);
            (*fields[index])->maximum_size(24);
            (*fields[index])->when(FL_WHEN_CHANGED);
            (*fields[index])->callback(action_callback, &contexts_[12U]);
            make_caption(field_x, y + 151, option_width, row2[index]);
            *fields[index + 4U] = new Fl_Input(field_x, y + 171, option_width, 26);
            (*fields[index + 4U])->textsize(11);
            (*fields[index + 4U])->maximum_size(24);
            (*fields[index + 4U])->when(FL_WHEN_CHANGED);
            (*fields[index + 4U])->callback(action_callback, &contexts_[12U]);
        }
        source_dst_->value("0");
        target_dst_->value("0");
        drift_seconds_->value("0");
        correction_seconds_->value("0");
        date_days_->value("0");
        reserved_input_->deactivate();
        source_offset_->tooltip("Optional fallback source UTC offset, used only when a supported EXIF OffsetTime tag is missing. Blank means no fallback.");
        target_offset_->tooltip("Optional requested target UTC offset. Existing corresponding EXIF OffsetTime tags are required.");
        source_dst_->tooltip("Explicit source-side daylight-saving adjustment in minutes; no regional rules are inferred.");
        target_dst_->tooltip("Explicit target-side daylight-saving adjustment in minutes; no regional rules are inferred.");
        drift_seconds_->tooltip("A positive clock-drift value means the camera ran fast and is subtracted.");
        correction_seconds_->tooltip("Signed elapsed-time correction applied after camera drift.");
        date_days_->tooltip("Signed date correction in 24-hour days applied after seconds corrections.");

        make_caption(left, y + 214, full, "Explicit output destination (the folder path remains hidden)");
        choose_output_button_ = make_button(left, y + 235, 160, "Choose output folder...", false);
        output_status_ = new Fl_Box(left + 171, y + 239, std::max(120, full - 171), 22,
                                    "No output folder selected.");
        output_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        output_status_->labelsize(10);

        preview_button_ = make_button(left, y + 267, 132, "Preview corrections", true);
        cancel_button_ = make_button(left + 142, y + 267, 86, "Cancel");
        cancel_button_->deactivate();
        write_button_ = make_button(left + 238, y + 267, 146, "Write corrected batch", true);
        write_button_->deactivate();
        undo_button_ = make_button(left + 394, y + 267, 190, "Undo selected to new copy");
        undo_button_->deactivate();
        const int disclosure_x = left + 596;
        auto* disclosure = new Fl_Box(disclosure_x, y + 264, std::max(100, left + full - disclosure_x), 38,
            "JPEG/TIFF EXIF, PNG eXIf, and WebP EXIF date tags only. XMP/GPS-only dates and missing offsets are unsupported; timezone rules are never inferred.");
        disclosure->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        disclosure->labelsize(9);

        status_ = new Fl_Box(left, y + 307, full, 23, "Queue supported images, set explicit corrections, then preview.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);
        summary_ = new Fl_Multiline_Output(left, y + 332, full, 58,
            "No images have been read. Preview computes source and corrected SHA-256 hashes and verifies that bytes outside supported EXIF date/offset fields are preserved. No inputs are changed.");
        summary_->readonly(true);
        summary_->textsize(10);
        summary_->color(fl_rgb_color(248U, 249U, 250U));

        make_caption(left, y + 395, full, "Per-image results and reversible EXIF change records");
        const int footer_y = y + height - 43;
        const int records_y = y + 416;
        const int records_height = std::max(80, footer_y - records_y - 6);
        const int results_width = std::max(190, std::min(280, full / 3));
        contexts_[10U] = ActionContext{this, Action::select_image};
        contexts_[11U] = ActionContext{this, Action::select_change};
        results_browser_ = new Fl_Hold_Browser(left, records_y, results_width, records_height);
        results_browser_->textsize(10);
        results_browser_->callback(action_callback, &contexts_[10U]);
        const int change_x = left + results_width + 12;
        const int change_width = std::max(100, full - results_width - 12);
        const int detail_height = std::max(52, records_height / 3);
        const int record_list_height = std::max(56, records_height - detail_height - 40);
        change_browser_ = new Fl_Hold_Browser(change_x, records_y, change_width, record_list_height);
        change_browser_->textsize(10);
        change_browser_->callback(action_callback, &contexts_[11U]);
        change_detail_ = new Fl_Multiline_Output(change_x, records_y + record_list_height + 4,
                                                  change_width, detail_height,
            "Select a result and a change record to inspect the tag values, source/target offsets, hash integrity, and undo availability.");
        change_detail_->readonly(true);
        change_detail_->textsize(10);
        change_detail_->color(fl_rgb_color(248U, 249U, 250U));

        previous_button_ = make_button(change_x, footer_y + 2, 92, "Previous changes");
        page_label_ = new Fl_Box(change_x + 100, footer_y + 3, 132, 22, "Page 0 of 0");
        page_label_->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
        page_label_->labelsize(10);
        next_button_ = make_button(change_x + 240, footer_y + 2, 92, "Next changes");
        previous_button_->deactivate();
        next_button_->deactivate();

        contexts_[12U] = ActionContext{this, Action::options_changed};
        bind(choose_inputs_button_, Action::choose_inputs, 0U);
        bind(remove_input_button_, Action::remove_input, 1U);
        bind(clear_inputs_button_, Action::clear_inputs, 2U);
        bind(choose_output_button_, Action::choose_output, 3U);
        bind(preview_button_, Action::preview, 4U);
        bind(cancel_button_, Action::cancel, 5U);
        bind(write_button_, Action::write_batch, 6U);
        bind(undo_button_, Action::undo_selected, 7U);
        bind(previous_button_, Action::previous_page, 8U);
        bind(next_button_, Action::next_page, 9U);

        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string_view text) {
        const std::string bounded(text.substr(0U, 512U));
        status_->copy_label(bounded.c_str());
    }

    void handle(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_inputs: choose_inputs(); break;
        case Action::remove_input: remove_selected_input(); break;
        case Action::clear_inputs: clear_inputs(); break;
        case Action::choose_output: choose_output_directory(); break;
        case Action::preview: start_preview(); break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. Queued originals remain unchanged; no output is written during preview.");
            }
            break;
        case Action::write_batch: write_corrected_batch(); break;
        case Action::undo_selected: undo_selected_report(); break;
        case Action::previous_page:
            if (page_index_ > 0U) { --page_index_; render_changes(); }
            break;
        case Action::next_page:
            if (page_index_ + 1U < page_count()) { ++page_index_; render_changes(); }
            break;
        case Action::select_image: render_selected_image(); break;
        case Action::select_change: render_selected_change(); break;
        case Action::options_changed:
            invalidate_preview("Correction settings changed. Preview again before writing or undoing.");
            break;
        }
    }

    void choose_inputs() {
        std::vector<std::filesystem::path> pending;
        if (callbacks_.choose_images) {
            try {
                auto selection = callbacks_.choose_images();
                if (!selection) return;
                pending = std::move(*selection);
            } catch (const std::exception&) {
                set_status("The local image selection could not be represented safely.");
                return;
            } catch (...) {
                set_status("The local image selection could not be represented safely.");
                return;
            }
        } else {
            Fl_Native_File_Chooser chooser;
            chooser.title("Choose local JPEG, TIFF, PNG, or WebP images to add to the correction queue");
            chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
            chooser.filter("Supported images\t*.{jpg,jpeg,tif,tiff,png,webp,JPG,JPEG,TIF,TIFF,PNG,WEBP}\nAll files\t*");
            chooser.options(Fl_Native_File_Chooser::USE_FILTER_EXT);
            if (chooser.show() != 0) {
                if (chooser.errmsg() != nullptr) set_status("The local image file chooser could not be opened.");
                return;
            }
            const auto selected_count = std::max(0, chooser.count());
            if (selected_count == 0) return;
            pending.reserve(static_cast<std::size_t>(selected_count));
            for (int index = 0; index < selected_count; ++index) {
                const char* raw = chooser.filename(index);
                if (raw == nullptr) {
                    set_status("The file picker returned an incomplete selection; no files were added.");
                    return;
                }
                try {
                    pending.push_back(path_from_utf8(raw));
                } catch (const std::exception&) {
                    set_status("No files were added because a selected path could not be represented safely.");
                    return;
                }
            }
        }
        if (pending.empty()) return;
        const auto remaining = exif::kExifTimestampCorrectorMaximumBatchItems - queue_.size();
        if (pending.size() > remaining) {
            set_status("Those files were not added: the queue limit is 256 images, including existing items.");
            return;
        }
        try {
            for (const auto& path : pending) {
                std::string error;
                if (!selected_path_is_ordinary_local_file(path, error)) {
                    set_status("No files were added. " + error);
                    return;
                }
            }
        } catch (const std::exception&) {
            set_status("No files were added because a selected path could not be represented safely.");
            return;
        }
        for (auto& path : pending) queue_.push_back(QueueItem{std::move(path)});
        invalidate_preview("Queue changed. Run a fresh preview before writing outputs.");
        render_queue();
        set_status("Selected images were added to the explicit queue. File names and paths remain hidden.");
    }

    void remove_selected_input() {
        const int selected = queue_browser_->value();
        if (selected <= 0 || static_cast<std::size_t>(selected) > queue_.size()) {
            set_status("Select a queued image to remove.");
            return;
        }
        queue_.erase(queue_.begin() + (selected - 1));
        invalidate_preview("Queue changed. Run a fresh preview before writing outputs.");
        render_queue();
        set_status("Selected queue item removed. Remaining file names and paths stay hidden.");
    }

    void clear_inputs() {
        if (queue_.empty()) return;
        queue_.clear();
        invalidate_preview("Queue cleared. No source images were modified.");
        render_queue();
        set_status("The image queue is empty. No source images were modified.");
    }

    void render_queue() {
        queue_browser_->clear();
        for (std::size_t index = 0U; index < queue_.size(); ++index) {
            const auto label = image_label(index) + " — queued";
            queue_browser_->add(label.c_str());
        }
        queue_count_->copy_label((std::to_string(queue_.size()) + " of 256 images queued; paths and filenames stay hidden.").c_str());
    }

    void choose_output_directory() {
        std::optional<std::filesystem::path> selection;
        if (callbacks_.choose_output_directory) {
            try {
                selection = callbacks_.choose_output_directory();
            } catch (const std::exception&) {
                set_status("The selected output folder could not be represented safely.");
                return;
            } catch (...) {
                set_status("The selected output folder could not be represented safely.");
                return;
            }
        } else {
            Fl_Native_File_Chooser chooser;
            chooser.title("Choose an existing local output folder");
            chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
            if (chooser.show() != 0) {
                if (chooser.errmsg() != nullptr) set_status("The local output-folder chooser could not be opened.");
                return;
            }
            if (chooser.filename() == nullptr) return;
            try {
                selection = path_from_utf8(chooser.filename());
            } catch (const std::exception&) {
                set_status("The selected output folder could not be represented safely.");
                return;
            }
        }
        if (!selection) return;
        try {
            auto directory = std::move(*selection);
            if (is_windows_network_or_unknown_path(directory)) {
                set_status("Choose a recognized local Windows drive. Network or unclassified output drives are not accepted.");
                return;
            }
            std::error_code error;
            const auto status = std::filesystem::symlink_status(directory, error);
            if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_directory(status)) {
                set_status("Choose an existing ordinary output folder; symbolic links are not accepted.");
                return;
            }
            const auto canonical = std::filesystem::canonical(directory, error);
            if (error || canonical.empty()) {
                set_status("The selected output folder could not be resolved safely.");
                return;
            }
            output_directory_ = canonical;
            output_status_->copy_label("Output folder selected (path hidden). New copies use deterministic names and detected-format extensions.");
            set_status("Explicit output folder selected. Existing files will never be replaced.");
        } catch (const std::exception&) {
            set_status("The selected output folder could not be represented safely.");
        }
    }

    [[nodiscard]] std::optional<CorrectionSettings> read_settings() const {
        CorrectionSettings settings;
        bool valid = true;
        settings.options.source_timezone_offset_minutes = parse_optional_offset(source_offset_, valid);
        if (!valid) return std::nullopt;
        settings.options.target_timezone_offset_minutes = parse_optional_offset(target_offset_, valid);
        if (!valid) return std::nullopt;
        std::int64_t source_dst{};
        std::int64_t target_dst{};
        if (!parse_integer(source_dst_, source_dst) || source_dst < -1439 || source_dst > 1439 ||
            !parse_integer(target_dst_, target_dst) || target_dst < -1439 || target_dst > 1439 ||
            !parse_integer(drift_seconds_, settings.options.camera_clock_drift_seconds) ||
            !parse_integer(correction_seconds_, settings.options.correction_seconds) ||
            !parse_integer(date_days_, settings.options.date_correction_days)) return std::nullopt;
        settings.options.source_daylight_saving_adjustment_minutes = static_cast<int>(source_dst);
        settings.options.target_daylight_saving_adjustment_minutes = static_cast<int>(target_dst);
        return settings;
    }

    void invalidate_preview(std::string_view message) {
        completion_reports_.clear();
        total_input_bytes_ = 0U;
        selected_report_ = 0U;
        page_index_ = 0U;
        results_browser_->clear();
        change_browser_->clear();
        change_detail_->value("No current preview. Queue and correction changes require a fresh preview.");
        summary_->value("No current preview. Queued original files remain untouched.");
        write_button_->deactivate();
        undo_button_->deactivate();
        previous_button_->deactivate();
        next_button_->deactivate();
        set_status(message);
    }

    void start_preview() {
        if (queue_.empty()) {
            set_status("Queue at least one supported local image before previewing.");
            return;
        }
        const auto settings = read_settings();
        if (!settings) {
            set_status("Enter whole-number offsets between −1439 and 1439 minutes and valid signed whole numbers for seconds and days.");
            return;
        }
        std::vector<std::filesystem::path> paths;
        paths.reserve(queue_.size());
        for (const auto& item : queue_) paths.push_back(item.path);
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(result_mutex_);
            pending_completion_.reset();
        }
        set_busy(true);
        summary_->value("Opening queued images locally with bounded no-follow reads, then previewing explicit EXIF corrections. No file is modified or written.");
        results_browser_->clear();
        change_browser_->clear();
        change_detail_->value("Preview is in progress. Cancel is available; no source or output file is modified.");
        set_status("Reading the selected image batch and calculating reversible timestamp changes...");
        schedule_poll();
        try {
            auto before_preview_work = callbacks_.before_preview_work;
            worker_ = std::jthread([this, paths = std::move(paths), options = settings->options, token,
                                    before_preview_work = std::move(before_preview_work)](std::stop_token thread_stop) {
                Completion completion;
                try {
                    if (before_preview_work) before_preview_work(thread_stop);
                    completion.reports.resize(paths.size());
                    std::vector<exif::ExifTimestampImageInput> inputs;
                    std::vector<std::size_t> indices;
                    inputs.reserve(paths.size());
                    indices.reserve(paths.size());
                    bool cancelled = false;
                    for (std::size_t index = 0U; index < paths.size(); ++index) {
                        auto& placeholder = completion.reports[index];
                        placeholder.id = std::to_string(index + 1U);
                        if (thread_stop.stop_requested() || token.stop_requested() || cancelled) {
                            placeholder.status = exif::ExifTimestampImageStatus::cancelled;
                            placeholder.error = "Preview was cancelled before this image was read.";
                            cancelled = true;
                            continue;
                        }
                        auto loaded = read_bounded_no_follow(paths[index], completion.total_input_bytes, token);
                        if (auto* read_failure = std::get_if<ReadFailure>(&loaded)) {
                            placeholder.status = read_failure->code == nudglet::OperationErrorCode::cancelled
                                ? exif::ExifTimestampImageStatus::cancelled : exif::ExifTimestampImageStatus::failed;
                            placeholder.error = read_failure->message;
                            placeholder.input_bytes = read_failure->observed_bytes;
                            if (placeholder.status == exif::ExifTimestampImageStatus::cancelled) cancelled = true;
                            continue;
                        }
                        auto bytes = std::get<std::vector<std::byte>>(std::move(loaded));
                        completion.total_input_bytes += bytes.size();
                        placeholder.input_bytes = bytes.size();
                        indices.push_back(index);
                        inputs.push_back({placeholder.id, std::move(bytes)});
                    }
                    if (!inputs.empty()) {
                        auto corrected = exif::correct_exif_timestamps_batch(inputs, options, token);
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&corrected)) {
                            completion.failed = true;
                            completion.failure = safe_error(failure->code);
                            completion.reports.clear();
                        } else {
                            const auto& batch = std::get<exif::ExifTimestampBatchReport>(corrected);
                            for (std::size_t index = 0U; index < batch.images.size() && index < indices.size(); ++index)
                                completion.reports[indices[index]] = batch.images[index];
                        }
                    }
                    if (thread_stop.stop_requested() || token.stop_requested()) {
                        for (auto& report : completion.reports) {
                            if (report.status == exif::ExifTimestampImageStatus::corrected ||
                                report.status == exif::ExifTimestampImageStatus::unchanged) {
                                report = exif::ExifTimestampImageReport{};
                                report.status = exif::ExifTimestampImageStatus::cancelled;
                                report.error = "Preview was cancelled; this result was not retained.";
                            }
                        }
                    }
                } catch (const std::exception&) {
                    completion.failed = true;
                    completion.failure = "Preview stopped after an internal processing error. No input was modified.";
                } catch (...) {
                    completion.failed = true;
                    completion.failure = "Preview stopped after an internal processing error. No input was modified.";
                }
                std::lock_guard lock(result_mutex_);
                pending_completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            if (poll_scheduled_) {
                Fl::remove_timeout(poll_callback, this);
                poll_scheduled_ = false;
            }
            set_status("The local preview worker could not be started. No files were changed.");
            summary_->value("No preview was produced; source files remain untouched.");
        }
    }

    void set_busy(bool busy) {
        busy_ = busy;
        choose_inputs_button_->deactivate();
        remove_input_button_->deactivate();
        clear_inputs_button_->deactivate();
        choose_output_button_->deactivate();
        preview_button_->deactivate();
        write_button_->deactivate();
        undo_button_->deactivate();
        source_offset_->deactivate();
        target_offset_->deactivate();
        source_dst_->deactivate();
        target_dst_->deactivate();
        drift_seconds_->deactivate();
        correction_seconds_->deactivate();
        date_days_->deactivate();
        if (busy) {
            cancel_button_->activate();
            return;
        }
        choose_inputs_button_->activate();
        remove_input_button_->activate();
        clear_inputs_button_->activate();
        choose_output_button_->activate();
        preview_button_->activate();
        source_offset_->activate();
        target_offset_->activate();
        source_dst_->activate();
        target_dst_->activate();
        drift_seconds_->activate();
        correction_seconds_->activate();
        date_days_->activate();
        cancel_button_->deactivate();
        refresh_write_actions();
    }

    void poll_completion() {
        std::optional<Completion> completion;
        {
            std::lock_guard lock(result_mutex_);
            if (pending_completion_) {
                completion = std::move(pending_completion_);
                pending_completion_.reset();
            }
        }
        if (!completion) return;
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completion->failed) {
            completion_reports_.clear();
            results_browser_->clear();
            change_browser_->clear();
            change_detail_->value("No result was retained. Input images remain unchanged.");
            summary_->value(completion->failure.c_str());
            set_status(completion->failure);
            return;
        }
        completion_reports_ = std::move(completion->reports);
        total_input_bytes_ = completion->total_input_bytes;
        selected_report_ = 0U;
        page_index_ = 0U;
        render_results();
        std::size_t corrected{};
        std::size_t unchanged{};
        std::size_t failed{};
        std::size_t cancelled{};
        for (const auto& report : completion_reports_) {
            switch (report.status) {
            case exif::ExifTimestampImageStatus::corrected: ++corrected; break;
            case exif::ExifTimestampImageStatus::unchanged: ++unchanged; break;
            case exif::ExifTimestampImageStatus::failed: ++failed; break;
            case exif::ExifTimestampImageStatus::cancelled: ++cancelled; break;
            }
        }
        set_status("Preview completed: " + std::to_string(corrected) + " corrected, " +
                   std::to_string(unchanged) + " unchanged, " + std::to_string(failed) + " failed, " +
                   std::to_string(cancelled) + " cancelled. Original images remain unchanged.");
        if (completion_reports_.empty()) {
            summary_->value("No per-image results were produced. No files were written.");
            return;
        }
        render_selected_image();
        refresh_write_actions();
    }

    void render_results() {
        results_browser_->clear();
        for (std::size_t index = 0U; index < completion_reports_.size(); ++index) {
            const auto& report = completion_reports_[index];
            const auto label = image_label(index) + " — " + status_label(report.status) + " — " +
                std::string(exif::to_string(report.format)) + " — " +
                plural(report.changed_timestamp_count, "change");
            results_browser_->add(label.c_str());
        }
        if (!completion_reports_.empty()) results_browser_->value(1);
        render_changes();
    }

    [[nodiscard]] std::size_t page_count() const {
        if (selected_report_ >= completion_reports_.size()) return 0U;
        const auto count = completion_reports_[selected_report_].changes.size();
        return count == 0U ? 0U : (count + kChangesPerPage - 1U) / kChangesPerPage;
    }

    void render_selected_image() {
        const int selected = results_browser_->value();
        if (selected <= 0 || static_cast<std::size_t>(selected) > completion_reports_.size()) return;
        selected_report_ = static_cast<std::size_t>(selected - 1);
        page_index_ = 0U;
        render_changes();
        update_summary();
        refresh_write_actions();
    }

    void render_changes() {
        change_browser_->clear();
        if (selected_report_ >= completion_reports_.size()) {
            page_label_->copy_label("Page 0 of 0");
            previous_button_->deactivate();
            next_button_->deactivate();
            return;
        }
        const auto& report = completion_reports_[selected_report_];
        const auto count = page_count();
        if (count == 0U) {
            page_index_ = 0U;
            page_label_->copy_label("Page 0 of 0");
            change_detail_->value(report.error.empty()
                ? "No timestamp changes were found for this image. No output copy is needed."
                : report.error.c_str());
            previous_button_->deactivate();
            next_button_->deactivate();
            return;
        }
        page_index_ = std::min(page_index_, count - 1U);
        const std::size_t first = page_index_ * kChangesPerPage;
        const std::size_t last = std::min(report.changes.size(), first + kChangesPerPage);
        for (std::size_t index = first; index < last; ++index) {
            const auto& change = report.changes[index];
            const auto label = std::string(change.field) + ": " + change.before_timestamp + " → " + change.after_timestamp;
            change_browser_->add(label.c_str());
        }
        change_browser_->value(1);
        page_label_->copy_label(("Page " + std::to_string(page_index_ + 1U) + " of " + std::to_string(count)).c_str());
        previous_button_->activate();
        if (page_index_ == 0U) previous_button_->deactivate();
        next_button_->activate();
        if (page_index_ + 1U >= count) next_button_->deactivate();
        render_selected_change();
    }

    void render_selected_change() {
        if (selected_report_ >= completion_reports_.size()) return;
        const auto& report = completion_reports_[selected_report_];
        const int selected = change_browser_->value();
        const auto count = page_count();
        if (selected <= 0 || count == 0U) return;
        const auto change_index = page_index_ * kChangesPerPage + static_cast<std::size_t>(selected - 1);
        if (change_index >= report.changes.size()) return;
        const auto& change = report.changes[change_index];
        std::string detail;
        detail.reserve(1'024U);
        detail.append("Tag: ").append(change.field).append("\nBefore: ").append(change.before_timestamp)
            .append("\nAfter: ").append(change.after_timestamp)
            .append("\nSource offset: ").append(offset_text(change.source_offset_minutes))
            .append("; target offset: ").append(offset_text(change.target_offset_minutes));
        if (change.before_offset && change.after_offset)
            detail.append("\nStored EXIF offset: ").append(*change.before_offset).append(" → ").append(*change.after_offset);
        detail.append("\nByte positions: timestamp ").append(std::to_string(change.timestamp_byte_offset));
        if (change.offset_byte_offset) detail.append(", offset ").append(std::to_string(*change.offset_byte_offset));
        detail.append("\nReversible only while corrected bytes match corrected SHA-256 and recorded values; undo writes a separate new copy.");
        change_detail_->value(detail.c_str());
    }

    void update_summary() {
        if (selected_report_ >= completion_reports_.size()) return;
        const auto& report = completion_reports_[selected_report_];
        std::string text = image_label(selected_report_) + " — " + status_label(report.status) + ".\n";
        text.append("Input: ").append(byte_size(report.input_bytes)).append("; output: ")
            .append(byte_size(report.output_bytes)).append("; ")
            .append(plural(report.changed_timestamp_count, "timestamp record" )).append("; detected format: ")
            .append(exif::to_string(report.format)).append(".\n");
        text.append("Source SHA-256: ").append(report.source_sha256.empty() ? "unavailable" : report.source_sha256)
            .append("\nCorrected SHA-256: ").append(report.corrected_sha256.empty() ? "unavailable" : report.corrected_sha256)
            .append("\nOther bytes preserved: ").append(report.unrelated_bytes_preserved ? "yes" : "not verified")
            .append("; corrected EXIF values reparsed: ").append(report.corrected_values_verified ? "yes" : "not verified");
        if (!report.error.empty()) text.append("\nResult: ").append(report.error);
        text.append("\nBatch bytes read: ").append(byte_size(total_input_bytes_)).append(" of 268435456 maximum. No source image is modified.");
        summary_->value(text.c_str());
    }

    void refresh_write_actions() {
        write_button_->deactivate();
        undo_button_->deactivate();
        if (busy_ || !output_directory_ || completion_reports_.empty()) return;
        bool any_corrected = false;
        for (const auto& report : completion_reports_)
            any_corrected = any_corrected || report.status == exif::ExifTimestampImageStatus::corrected;
        if (any_corrected) write_button_->activate();
        if (selected_report_ < completion_reports_.size() &&
            completion_reports_[selected_report_].status == exif::ExifTimestampImageStatus::corrected)
            undo_button_->activate();
    }

    [[nodiscard]] bool preflight_destinations(const std::vector<std::size_t>& indices,
                                               bool undo,
                                               std::vector<std::filesystem::path>& destinations,
                                               std::string& error) const {
        destinations.clear();
        if (!output_directory_) {
            error = "Choose an explicit output folder before writing any copies.";
            return false;
        }
        if (indices.empty()) {
            error = "No corrected images require output copies.";
            return false;
        }
        std::error_code ec;
        const auto folder_status = std::filesystem::symlink_status(*output_directory_, ec);
        if (ec || std::filesystem::is_symlink(folder_status) || !std::filesystem::is_directory(folder_status)) {
            error = "The selected output folder is unavailable or is a symbolic link.";
            return false;
        }
        const auto canonical_folder = std::filesystem::canonical(*output_directory_, ec);
        if (ec || canonical_folder != *output_directory_) {
            error = "The selected output folder changed after selection.";
            return false;
        }
        std::vector<std::string> normalized_names;
        destinations.reserve(indices.size());
        normalized_names.reserve(indices.size());
        for (const auto index : indices) {
            if (index >= completion_reports_.size() ||
                completion_reports_[index].status != exif::ExifTimestampImageStatus::corrected) {
                error = "A requested output has no complete reversible correction preview.";
                return false;
            }
            if (completion_reports_[index].format == exif::ExifTimestampImageFormat::unknown) {
                error = "A corrected image has no supported detected container format for a safe output name.";
                return false;
            }
            const auto destination = canonical_folder /
                output_name(index, undo, completion_reports_[index].format);
            auto key = path_to_utf8(destination.lexically_normal());
#if defined(_WIN32)
            key = lowercase_ascii(std::move(key));
#endif
            if (std::find(normalized_names.begin(), normalized_names.end(), key) != normalized_names.end()) {
                error = "Two selected images resolve to the same deterministic output name.";
                return false;
            }
            normalized_names.push_back(std::move(key));
            const auto status = std::filesystem::symlink_status(destination, ec);
            if (ec == std::errc::no_such_file_or_directory) ec.clear();
            if (ec || status.type() != std::filesystem::file_type::not_found) {
                error = "At least one deterministic output name is already occupied; no batch outputs were written.";
                return false;
            }
            for (const auto& source : queue_) {
                const auto source_absolute = std::filesystem::absolute(source.path, ec).lexically_normal();
                if (ec) {
                    error = "A queued input path could not be resolved for the no-overwrite preflight.";
                    return false;
                }
                auto source_key = path_to_utf8(source_absolute);
#if defined(_WIN32)
                source_key = lowercase_ascii(std::move(source_key));
#endif
                if (source_key == key) {
                    error = "An output name would collide with a queued input; no files were written.";
                    return false;
                }
            }
            destinations.push_back(destination);
        }
        return true;
    }

    void write_corrected_batch() {
        std::vector<std::size_t> indices;
        for (std::size_t index = 0U; index < completion_reports_.size(); ++index)
            if (completion_reports_[index].status == exif::ExifTimestampImageStatus::corrected) indices.push_back(index);
        std::vector<std::filesystem::path> destinations;
        std::string error;
        if (!preflight_destinations(indices, false, destinations, error)) {
            set_status(error);
            return;
        }
        std::size_t written{};
        for (std::size_t index = 0U; index < indices.size(); ++index) {
            const auto result = exif::write_exif_timestamp_output_no_overwrite(
                completion_reports_[indices[index]], destinations[index]);
            if (const auto* failure = std::get_if<nudglet::OperationError>(&result)) {
                set_status("Batch writing stopped after " + std::to_string(written) +
                    " confirmed output(s). A later destination may be incomplete or unverified; queued originals remain unchanged. " +
                    safe_error(failure->code));
                return;
            }
            if (!std::get<bool>(result)) {
                set_status("Batch writing stopped after " + std::to_string(written) +
                    " confirmed output(s). The current destination could not be verified; original images remain unchanged.");
                return;
            }
            ++written;
        }
        set_status("Created and read-back verified " + std::to_string(written) +
            " new corrected image copy/copies. Existing files and all queued originals were left untouched.");
    }

    void undo_selected_report() {
        if (selected_report_ >= completion_reports_.size()) return;
        std::vector<std::size_t> indices{selected_report_};
        std::vector<std::filesystem::path> destinations;
        std::string error;
        if (!preflight_destinations(indices, true, destinations, error)) {
            set_status(error);
            return;
        }
        const auto& report = completion_reports_[selected_report_];
        const auto restored = exif::reverse_exif_timestamp_changes(report, report.corrected_bytes);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&restored)) {
            set_status("Undo was refused because the corrected bytes or reversible records did not match: " +
                       safe_error(failure->code));
            return;
        }
        auto undo_report = report;
        undo_report.source_sha256 = report.corrected_sha256;
        undo_report.corrected_sha256 = report.source_sha256;
        undo_report.corrected_bytes = std::get<std::vector<std::byte>>(restored);
        undo_report.input_bytes = undo_report.corrected_bytes.size();
        undo_report.output_bytes = undo_report.corrected_bytes.size();
        for (auto& change : undo_report.changes) {
            std::swap(change.before_timestamp, change.after_timestamp);
            std::swap(change.before_offset, change.after_offset);
            std::swap(change.source_offset_minutes, change.target_offset_minutes);
        }
        const auto written = exif::write_exif_timestamp_output_no_overwrite(undo_report, destinations.front());
        if (const auto* failure = std::get_if<nudglet::OperationError>(&written)) {
            set_status("Undo copy was not confirmed: " + safe_error(failure->code) +
                       " The original and corrected input files were not edited.");
            return;
        }
        if (!std::get<bool>(written)) {
            set_status("Undo copy was not verified. Both input images remain unchanged.");
            return;
        }
        set_status("Reversal was hash-checked and written as a separate read-back-verified restored image copy. Inputs remain unchanged.");
    }

    Fl_Tabs* parent_tabs_{};
    ExifTimestampCorrectorWorkspaceCallbacks callbacks_;
    Fl_Group* page_{};
    Fl_Button* choose_inputs_button_{};
    Fl_Button* remove_input_button_{};
    Fl_Button* clear_inputs_button_{};
    Fl_Button* choose_output_button_{};
    Fl_Button* preview_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* write_button_{};
    Fl_Button* undo_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Box* queue_count_{};
    Fl_Box* output_status_{};
    Fl_Box* status_{};
    Fl_Box* page_label_{};
    Fl_Input* source_offset_{};
    Fl_Input* target_offset_{};
    Fl_Input* source_dst_{};
    Fl_Input* target_dst_{};
    Fl_Input* drift_seconds_{};
    Fl_Input* correction_seconds_{};
    Fl_Input* date_days_{};
    Fl_Input* reserved_input_{};
    Fl_Hold_Browser* queue_browser_{};
    Fl_Hold_Browser* results_browser_{};
    Fl_Hold_Browser* change_browser_{};
    Fl_Multiline_Output* summary_{};
    Fl_Multiline_Output* change_detail_{};
    std::array<ActionContext, 13U> contexts_{};
    std::vector<QueueItem> queue_;
    std::optional<std::filesystem::path> output_directory_;
    std::vector<exif::ExifTimestampImageReport> completion_reports_;
    std::size_t total_input_bytes_{};
    std::size_t selected_report_{};
    std::size_t page_index_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> pending_completion_;
    bool busy_{};
    bool poll_scheduled_{};
};

ExifTimestampCorrectorWorkspace::ExifTimestampCorrectorWorkspace(
    Fl_Tabs& parent_tabs,
    ExifTimestampCorrectorWorkspaceCallbacks callbacks)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(callbacks))) {}

ExifTimestampCorrectorWorkspace::~ExifTimestampCorrectorWorkspace() = default;

} // namespace nudglet::desktop
