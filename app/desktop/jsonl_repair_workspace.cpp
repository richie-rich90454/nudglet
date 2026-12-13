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
#include <sys/types.h>
#include <unistd.h>
#endif

#include "jsonl_repair_workspace.h"

#include "nudglet/diagnostics/jsonl_repair.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <algorithm>
#include <array>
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

namespace jsonl = nudglet::diagnostics;
constexpr double kPollSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 4U << 10U;
constexpr std::size_t kRecordPageSize = 60U;
constexpr std::size_t kDetailDisplayBytes = 24U << 10U;
constexpr std::size_t kPreviewDisplayBytes = 1U << 20U;
constexpr std::size_t kEditorDisplayMaximum = 4U * jsonl::kJsonlRepairMaximumInputBytes;

enum class Action {
    open,
    inspect,
    cancel,
    previous_page,
    next_page,
    selection_changed,
    accept_candidate,
    build_preview,
    copy_preview,
    export_preview,
    source_changed
};

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<jsonl::JsonlRepairReport> report;
    std::optional<nudglet::OperationError> error;
};

struct FileReadResult {
    std::string bytes;
    std::string error;
};

struct FileWriteResult {
    bool succeeded{};
    std::string message;
};

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view text) {
    return std::filesystem::u8path(text.begin(), text.end());
}

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) {
        return true;
    }
    const auto root = path.root_path();
    if (root.empty()) return true;
    const UINT type = GetDriveTypeW(root.c_str());
    return type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_CDROM && type != DRIVE_RAMDISK;
#else
    (void)path;
    // Portable C++ cannot reliably distinguish a network mount from a local POSIX mount.
    return false;
#endif
}

[[nodiscard]] FileReadResult read_bounded_source(const std::filesystem::path& path) {
    FileReadResult result;
    if (path.empty() || path.filename().empty()) {
        result.error = "Choose a path with a filename.";
        return result;
    }
    if (path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
        result.error = "The selected path exceeds the 4 KiB path limit.";
        return result;
    }
    if (is_remote_path(path)) {
        result.error = "Network and unclassified Windows drives are not opened; choose a local drive.";
        return result;
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        result.error = "The selected JSONL file could not be opened for local reading.";
        return result;
    }
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    LARGE_INTEGER size{};
    const bool ordinary = GetFileType(file) == FILE_TYPE_DISK &&
                          GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes,
                                                       sizeof(attributes)) != 0 &&
                          (attributes.FileAttributes &
                           (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0U &&
                          GetFileSizeEx(file, &size) != 0 && size.QuadPart >= 0 &&
                          static_cast<unsigned long long>(size.QuadPart) <= jsonl::kJsonlRepairMaximumInputBytes;
    if (!ordinary) {
        CloseHandle(file);
        result.error = "Choose an ordinary JSONL file no larger than 1 MiB.";
        return result;
    }
    result.bytes.reserve(static_cast<std::size_t>(size.QuadPart));
    std::array<char, 16U << 10U> chunk{};
    for (;;) {
        DWORD count{};
        if (ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &count, nullptr) == 0) {
            CloseHandle(file);
            result.bytes.clear();
            result.error = "The selected JSONL file could not be read completely.";
            return result;
        }
        if (count == 0U) break;
        if (count > jsonl::kJsonlRepairMaximumInputBytes - result.bytes.size()) {
            CloseHandle(file);
            result.bytes.clear();
            result.error = "The JSONL file grew beyond 1 MiB while it was read.";
            return result;
        }
        result.bytes.append(chunk.data(), count);
    }
    CloseHandle(file);
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        result.error = "The selected JSONL file could not be opened without following its final path component.";
        return result;
    }
    struct stat information {};
    if (::fstat(descriptor, &information) != 0 || !S_ISREG(information.st_mode) || information.st_size < 0 ||
        static_cast<std::uintmax_t>(information.st_size) > jsonl::kJsonlRepairMaximumInputBytes) {
        ::close(descriptor);
        result.error = "Choose an ordinary JSONL file no larger than 1 MiB.";
        return result;
    }
    result.bytes.reserve(static_cast<std::size_t>(information.st_size));
    std::array<char, 16U << 10U> chunk{};
    for (;;) {
        const auto count = ::read(descriptor, chunk.data(), chunk.size());
        if (count == 0) break;
        if (count < 0) {
            if (errno == EINTR) continue;
            ::close(descriptor);
            result.bytes.clear();
            result.error = "The selected JSONL file could not be read completely.";
            return result;
        }
        const auto amount = static_cast<std::size_t>(count);
        if (amount > jsonl::kJsonlRepairMaximumInputBytes - result.bytes.size()) {
            ::close(descriptor);
            result.bytes.clear();
            result.error = "The JSONL file grew beyond 1 MiB while it was read.";
            return result;
        }
        result.bytes.append(chunk.data(), amount);
    }
    ::close(descriptor);
#endif
    return result;
}

[[nodiscard]] std::string escaped_source_view(std::string_view bytes) {
    static constexpr char digits[] = "0123456789ABCDEF";
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 16U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA0", "\\u2060"}, {"\xE2\x81\xA6", "\\u2066"},
        {"\xE2\x81\xA7", "\\u2067"}, {"\xE2\x81\xA8", "\\u2068"},
        {"\xE2\x81\xA9", "\\u2069"}, {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    std::string output;
    output.reserve(std::min(kEditorDisplayMaximum, bytes.size()));
    for (std::size_t index = 0U; index < bytes.size();) {
        bool hidden_replacement = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (bytes.size() - index >= sequence.size() && bytes.substr(index, sequence.size()) == sequence) {
                output.append(replacement);
                index += sequence.size();
                hidden_replacement = true;
                break;
            }
        }
        if (hidden_replacement) continue;
        const auto first = static_cast<unsigned char>(bytes[index]);
        std::size_t width = 0U;
        if (first <= 0x7FU) {
            width = 1U;
        } else if (first >= 0xC2U && first <= 0xDFU) {
            width = 2U;
        } else if (first >= 0xE0U && first <= 0xEFU) {
            width = 3U;
        } else if (first >= 0xF0U && first <= 0xF4U) {
            width = 4U;
        }
        bool valid = width != 0U && width <= bytes.size() - index;
        if (valid && width > 1U) {
            for (std::size_t continuation = 1U; continuation < width; ++continuation) {
                const auto value = static_cast<unsigned char>(bytes[index + continuation]);
                if (value < 0x80U || value > 0xBFU) valid = false;
            }
            const auto second = static_cast<unsigned char>(bytes[index + 1U]);
            if ((first == 0xE0U && second < 0xA0U) || (first == 0xEDU && second > 0x9FU) ||
                (first == 0xF0U && second < 0x90U) || (first == 0xF4U && second > 0x8FU)) {
                valid = false;
            }
        }
        if (valid && width == 1U &&
            (first == 0U || (first < 0x20U && first != '\n' && first != '\r' && first != '\t') ||
             first == 0x7FU)) {
            valid = false;
        }
        if (valid) {
            output.append(bytes.substr(index, width));
            index += width;
        } else {
            output.append("\\x");
            output.push_back(digits[(first >> 4U) & 0x0FU]);
            output.push_back(digits[first & 0x0FU]);
            ++index;
        }
    }
    return output;
}

[[nodiscard]] std::string path_key(const std::filesystem::path& path) {
    std::error_code error;
    auto absolute = std::filesystem::absolute(path, error);
    if (error) absolute = path;
    auto key = path_to_utf8(absolute.lexically_normal());
#if defined(_WIN32)
    for (auto& character : key) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte >= 'A' && byte <= 'Z') character = static_cast<char>(byte - 'A' + 'a');
    }
#endif
    return key;
}

[[nodiscard]] FileWriteResult write_new_preview(const std::filesystem::path& destination,
                                                std::string_view bytes,
                                                const std::filesystem::path& source_path) {
    if (destination.empty() || destination.filename().empty()) {
        return {false, "Choose a destination with a filename."};
    }
    if (path_to_utf8(destination).size() > kMaximumPathBytes) {
        return {false, "The destination path exceeds the 4 KiB path limit."};
    }
    if (bytes.size() > jsonl::kJsonlRepairMaximumInputBytes) {
        return {false, "The repaired preview exceeds the 1 MiB output limit."};
    }
    if (is_remote_path(destination)) {
        return {false, "Network and unclassified Windows drives are not used for export."};
    }
    if (!source_path.empty() && path_key(destination) == path_key(source_path)) {
        return {false, "The destination matches the opened source path. Choose a different new filename."};
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(destination.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        return {false, error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS
                           ? "That file already exists. The source is never overwritten."
                           : "A new preview file could not be created on the selected local drive."};
    }
    std::size_t offset = 0U;
    bool succeeded = true;
    while (offset < bytes.size()) {
        const auto request = static_cast<DWORD>(
            std::min(bytes.size() - offset, static_cast<std::size_t>(std::numeric_limits<DWORD>::max())));
        DWORD written{};
        if (WriteFile(file, bytes.data() + offset, request, &written, nullptr) == 0 || written == 0U) {
            succeeded = false;
            break;
        }
        offset += written;
    }
    if (succeeded && FlushFileBuffers(file) == 0) succeeded = false;
    CloseHandle(file);
    if (!succeeded) {
        return {false, "Writing failed; a partial new preview file may remain. The source was not changed."};
    }
#else
    const int descriptor = ::open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                                  S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        return {false, errno == EEXIST ? "That file already exists. The source is never overwritten."
                                       : "A new preview file could not be created on the selected local path."};
    }
    std::size_t offset = 0U;
    bool succeeded = true;
    while (offset < bytes.size()) {
        const auto amount = ::write(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (amount < 0) {
            if (errno == EINTR) continue;
            succeeded = false;
            break;
        }
        if (amount == 0) {
            succeeded = false;
            break;
        }
        offset += static_cast<std::size_t>(amount);
    }
    if (succeeded && ::fsync(descriptor) != 0) succeeded = false;
    if (::close(descriptor) != 0) succeeded = false;
    if (!succeeded) {
        return {false, "Writing failed; a partial new preview file may remain. The source was not changed."};
    }
#endif
    return {true, "The selected repaired preview was saved to a new file. Existing files and the source were preserved."};
}

[[nodiscard]] std::optional<std::filesystem::path> choose_path(bool output, std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title(output ? "Save repaired JSONL preview as a new file" : "Open a local JSONL / NDJSON file");
    chooser.type(output ? Fl_Native_File_Chooser::BROWSE_SAVE_FILE : Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter(output ? "JSON Lines files\t*.{jsonl,ndjson}\nAll files\t*"
                          : "JSON Lines files\t*.{jsonl,ndjson,json}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local file picker could not open.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the 4 KiB path limit.";
        return std::nullopt;
    }
    try {
        auto path = path_from_utf8(selected_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

} // namespace

class JsonlRepairWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (page_ != nullptr) {
            if (page_->parent() != nullptr) page_->parent()->remove(page_);
            delete page_;
        }
    }

private:
    static void callback(Fl_Widget*, void* raw) {
        auto* context = static_cast<ActionContext*>(raw);
        static_cast<Impl*>(context->owner)->perform(context->action);
    }

    static void poll_callback(void* raw) { static_cast<Impl*>(raw)->poll(); }

    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 14;
        const int full = std::max(180, width - 28);

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "JSONL / NDJSON Repair");
        page_->begin();

        auto* title = new Fl_Box(left, y + 6, full, 28, "JSONL / NDJSON Repair");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 34, full, 40,
            "Inspect each physical line independently. Valid records can be retained; conservative single-delimiter candidates require your explicit selection. Missing fields and record contents are never invented. The preview is escaped for display; copy and save preserve exact output bytes.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        open_ = add_button(left, y + 78, 132, "Open local file…", Action::open);
        inspect_ = add_button(left + 140, y + 78, 124, "Inspect records", Action::inspect, true);
        cancel_ = add_button(left + 272, y + 78, 82, "Cancel", Action::cancel);
        cancel_->deactivate();
        source_ = new Fl_Multiline_Input(left, y + 126, full, 144, "Editable JSONL source");
        source_->align(FL_ALIGN_TOP_LEFT);
        source_->maximum_size(static_cast<int>(kEditorDisplayMaximum));
        source_->when(FL_WHEN_CHANGED);
        bind(source_, Action::source_changed);

        status_ = new Fl_Box(left, y + 274, full, 26, "Enter JSONL text or open a local JSONL / NDJSON file.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_ = new Fl_Multiline_Input(left, y + 302, full, 52, "Record and coverage summary");
        summary_->align(FL_ALIGN_TOP_LEFT);
        summary_->readonly(1);

        const int list_width = std::max(180, full * 42 / 100);
        records_ = new Fl_Browser(left, y + 366, list_width, std::max(70, height - 566), "Records");
        records_->textsize(11);
        bind(records_, Action::selection_changed);
        record_detail_ = new Fl_Multiline_Input(left + list_width + 10, y + 366,
            std::max(160, full - list_width - 10), std::max(90, height - 600), "Selected record and line findings");
        record_detail_->align(FL_ALIGN_TOP_LEFT);
        record_detail_->readonly(1);
        use_candidate_ = new Fl_Check_Button(left + list_width + 10, y + height - 192,
            std::max(160, full - list_width - 10), 26, "Use this conservative candidate in the preview");
        use_candidate_->value(0);
        use_candidate_->deactivate();
        bind(use_candidate_, Action::accept_candidate);

        previous_ = add_button(left, y + height - 192, 92, "Previous", Action::previous_page);
        page_label_ = new Fl_Box(left + 100, y + height - 192, std::max(100, list_width - 200), 26,
                                 "No records loaded");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_ = add_button(left + list_width - 92, y + height - 192, 92, "Next", Action::next_page);

        build_preview_ = add_button(left + list_width + 10, y + height - 158, 160,
                                    "Build repaired preview", Action::build_preview, true);
        preview_ = new Fl_Multiline_Input(left + list_width + 10, y + height - 126,
            std::max(160, full - list_width - 10), 76, "Repaired preview (escaped display)");
        preview_->align(FL_ALIGN_TOP_LEFT);
        preview_->readonly(1);
        copy_ = add_button(left, y + height - 42, 154, "Copy repaired preview", Action::copy_preview);
        export_ = add_button(left + 164, y + height - 42, 166, "Save as new file…", Action::export_preview);
        copy_->deactivate();
        export_->deactivate();
        build_preview_->deactivate();
        previous_->deactivate();
        next_->deactivate();

        page_->end();
        parent_->end();
    }

    void bind(Fl_Widget* widget, Action action) {
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        widget->callback(callback, context.get());
        contexts_.push_back(std::move(context));
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 28, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        bind(button, action);
        return button;
    }

    void set_status(std::string_view text) {
        const auto label = "Status: " + escaped_source_view(text);
        status_->copy_label(label.c_str());
    }

    void clear_analysis() {
        report_.reset();
        accepted_candidates_.clear();
        page_index_ = 0U;
        selected_record_.reset();
        preview_bytes_.clear();
        preview_built_ = false;
        records_->clear();
        summary_->value("");
        record_detail_->value("");
        preview_->value("No repaired preview has been built.");
        use_candidate_->value(0);
        use_candidate_->deactivate();
        build_preview_->deactivate();
        copy_->deactivate();
        export_->deactivate();
        previous_->deactivate();
        next_->deactivate();
        page_label_->copy_label("No records loaded");
    }

    void open_file() {
        std::string error;
        const auto selected = choose_path(false, error);
        if (!error.empty()) set_status(error);
        if (!selected) return;
        clear_analysis();
        auto loaded = read_bounded_source(*selected);
        if (!loaded.error.empty()) {
            set_status(loaded.error);
            return;
        }
        loaded_source_bytes_ = std::move(loaded.bytes);
        loaded_source_path_ = *selected;
        const auto display = escaped_source_view(*loaded_source_bytes_);
        source_escaped_ = display != *loaded_source_bytes_;
        loading_source_ = true;
        source_->value(display.c_str());
        loading_source_ = false;
        if (source_escaped_) {
            set_status("Source opened locally. Invalid bytes, controls, and invisible direction marks are escaped for display; inspection uses the exact original bytes until you edit the field.");
        } else {
            set_status("Source opened locally. Original bytes are retained for inspection; the file is never modified.");
        }
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy) {
            source_->deactivate();
            open_->deactivate();
            inspect_->deactivate();
            cancel_->activate();
        } else {
            source_->activate();
            open_->activate();
            inspect_->activate();
            cancel_->deactivate();
        }
    }

    void start_inspection() {
        if (busy_) return;
        std::string source = loaded_source_bytes_.has_value() ? *loaded_source_bytes_ :
                                                               std::string(source_->value() == nullptr ? "" : source_->value());
        if (source.size() > jsonl::kJsonlRepairMaximumInputBytes) {
            set_status("JSONL source exceeds the 1 MiB byte limit; shorten it before inspection.");
            return;
        }
        clear_analysis();
        set_busy(true);
        set_status("Inspecting each line independently. The source is preserved and no data is transmitted.");
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
        }
        worker_ = std::jthread([this, source = std::move(source)](std::stop_token token) {
            Completion completed;
            try {
                auto result = jsonl::repair_jsonl(source, token);
                if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                    completed.error = *error;
                } else {
                    completed.report = std::get<jsonl::JsonlRepairReport>(std::move(result));
                }
            } catch (const std::exception&) {
                completed.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "JSONL inspection stopped after a processing error."};
            } catch (...) {
                completed.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "JSONL inspection stopped after an unknown processing error."};
            }
            {
                std::lock_guard lock(mutex_);
                completion_ = std::move(completed);
            }
        });
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void poll() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(mutex_);
            if (completion_) {
                completed = std::move(completion_);
                completion_.reset();
            }
        }
        if (!completed) {
            Fl::repeat_timeout(kPollSeconds, poll_callback, this);
            return;
        }
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completed->error) {
            set_status(completed->error->message);
            return;
        }
        if (!completed->report) {
            set_status("The JSONL analyzer returned no report.");
            return;
        }
        report_ = std::move(completed->report);
        accepted_candidates_.assign(report_->records.size(), false);
        render_summary();
        render_records_page();
        if (report_->parsing_skipped) {
            set_status("Parsing was skipped for this unsupported wide encoding. Original bytes remain in the source field representation.");
        } else {
            if (report_->valid_record_count > 0U || report_->candidate_count > 0U) build_preview_->activate();
            set_status("Inspection complete. Review line findings and explicitly choose any safe candidates before building a preview.");
        }
    }

    void render_summary() {
        if (!report_) return;
        std::string summary = "Records: ";
        summary.append(std::to_string(report_->records.size())).append("  |  Valid: ")
            .append(std::to_string(report_->valid_record_count)).append("  |  Needs review: ")
            .append(std::to_string(report_->invalid_record_count)).append("  |  Safe candidates: ")
            .append(std::to_string(report_->candidate_count)).append("  |  Findings: ")
            .append(std::to_string(report_->findings.size()));
        if (report_->findings_truncated) summary.append(" (finding cap reached)");
        if (report_->candidates_truncated) summary.append(" (candidate preview cap reached)");
        summary.append("\nCoverage limits: 1 MiB source, 256 KiB per line, 100,000 records, 20,000 findings, 10,000 candidate previews / 1 MiB candidate bytes, and 256 JSON nesting levels.");
        summary.append(" The first valid record establishes only a top-level type and object-key-set reference; this is not full schema inference.");
#if !defined(_WIN32)
        summary.append(" POSIX network mounts cannot be reliably identified; choose local paths.");
#endif
        for (const auto& finding : report_->findings) {
            if (finding.line_number != 0U) continue;
            summary.append("\n[").append(jsonl::to_string(finding.severity)).append("] ")
                .append(jsonl::to_string(finding.kind)).append(" at byte ")
                .append(std::to_string(finding.byte_offset)).append(": ")
                .append(finding.explanation);
            if (summary.size() > kDetailDisplayBytes) {
                summary.resize(kDetailDisplayBytes);
                summary.append("\n[Source-level finding details shortened at the display limit.]");
                break;
            }
        }
        summary_->value(summary.c_str());
    }

    void render_records_page() {
        records_->clear();
        record_detail_->value("");
        selected_record_.reset();
        use_candidate_->value(0);
        use_candidate_->deactivate();
        if (!report_) return;
        const auto count = report_->records.size();
        const auto pages = count == 0U ? 0U : (count + kRecordPageSize - 1U) / kRecordPageSize;
        const auto begin = page_index_ * kRecordPageSize;
        const auto end = std::min(count, begin + kRecordPageSize);
        for (std::size_t index = begin; index < end; ++index) {
            const auto& record = report_->records[index];
            std::string line = "Line ";
            line.append(std::to_string(record.line_number)).append("  [")
                .append(jsonl::to_string(record.state)).append("]");
            if (record.candidate_text.has_value()) line.append("  • candidate");
            if (accepted_candidates_[index]) line.append("  • selected");
            records_->add(line.c_str());
        }
        const auto label = pages == 0U ? "No records loaded" :
            "Page " + std::to_string(page_index_ + 1U) + " of " + std::to_string(pages) +
            " — " + std::to_string(count) + " records";
        page_label_->copy_label(label.c_str());
        if (pages == 0U || page_index_ == 0U) previous_->deactivate();
        else previous_->activate();
        if (pages == 0U || page_index_ + 1U >= pages) next_->deactivate();
        else next_->activate();
    }

    void show_selected_record() {
        if (!report_ || records_->value() <= 0) {
            selected_record_.reset();
            record_detail_->value("");
            use_candidate_->value(0);
            use_candidate_->deactivate();
            return;
        }
        const auto index = page_index_ * kRecordPageSize + static_cast<std::size_t>(records_->value() - 1);
        if (index >= report_->records.size()) return;
        selected_record_ = index;
        const auto& record = report_->records[index];
        std::string detail = "Line ";
        detail.append(std::to_string(record.line_number)).append(": ")
            .append(jsonl::to_string(record.state));
        detail.append("\nSource byte range: ").append(std::to_string(record.byte_offset)).append("..")
            .append(std::to_string(record.byte_offset + record.byte_length));
        detail.append("\nOriginal line: ").append(escaped_source_view(record.original_text));
        if (record.candidate_text) {
            detail.append("\nCandidate: ").append(escaped_source_view(*record.candidate_text));
            detail.append("\nCandidate rationale: ").append(record.candidate_reason);
        }
        for (const auto& finding : report_->findings) {
            if (finding.line_number != record.line_number) continue;
            detail.append("\n[").append(jsonl::to_string(finding.severity)).append("] ")
                .append(jsonl::to_string(finding.kind)).append(" at byte ")
                .append(std::to_string(finding.byte_offset));
            if (finding.byte_offset >= record.byte_offset) {
                detail.append(" (line byte column ")
                    .append(std::to_string(finding.byte_offset - record.byte_offset + 1U)).append(")");
            }
            if (finding.byte_length != 0U) detail.append(" (length ").append(std::to_string(finding.byte_length)).append(")");
            detail.append(": ").append(finding.explanation);
            if (detail.size() >= kDetailDisplayBytes) {
                detail.resize(kDetailDisplayBytes);
                detail.append("\n[Selected-record details shortened at the display limit.]");
                break;
            }
        }
        record_detail_->value(detail.c_str());
        if (record.candidate_text.has_value()) {
            use_candidate_->activate();
            use_candidate_->value(accepted_candidates_[index] ? 1 : 0);
        } else {
            use_candidate_->value(0);
            use_candidate_->deactivate();
        }
    }

    void toggle_candidate() {
        if (!report_ || !selected_record_) return;
        const auto index = *selected_record_;
        if (index >= report_->records.size() || !report_->records[index].candidate_text.has_value()) return;
        accepted_candidates_[index] = use_candidate_->value() != 0;
        render_records_page();
        const auto page_offset = index - page_index_ * kRecordPageSize;
        records_->select(static_cast<int>(page_offset + 1U));
        show_selected_record();
        preview_built_ = false;
        preview_bytes_.clear();
        preview_->value("Candidate selection changed. Build a new repaired preview to review the result.");
        copy_->deactivate();
        export_->deactivate();
        set_status("Candidate selection changed. No repair has been applied to the source.");
    }

    void build_preview() {
        if (!report_ || report_->parsing_skipped) {
            set_status("A repaired preview cannot be built because parsing was skipped.");
            return;
        }
        std::string output;
        output.reserve(report_->input_bytes);
        std::size_t retained_valid = 0U;
        std::size_t selected_candidates = 0U;
        std::size_t omitted_records = 0U;
        for (std::size_t index = 0U; index < report_->records.size(); ++index) {
            const auto& record = report_->records[index];
            if (record.state == jsonl::JsonlRecordState::valid) {
                output.append(record.original_text);
                ++retained_valid;
            } else if (accepted_candidates_[index] && record.candidate_text.has_value()) {
                output.append(*record.candidate_text);
                ++selected_candidates;
            } else {
                ++omitted_records;
            }
            if (output.size() > jsonl::kJsonlRepairMaximumInputBytes) {
                set_status("The reviewed preview exceeded the 1 MiB output limit and was discarded.");
                preview_bytes_.clear();
                preview_built_ = false;
                copy_->deactivate();
                export_->deactivate();
                return;
            }
        }
        if (retained_valid == 0U && selected_candidates == 0U) {
            preview_bytes_.clear();
            preview_built_ = false;
            copy_->deactivate();
            export_->deactivate();
            preview_->value("No valid records or selected candidates are available for this preview.");
            set_status("Nothing was emitted. Select a safe candidate or load a source with valid records.");
            return;
        }
        preview_bytes_ = std::move(output);
        preview_built_ = true;
        std::string display = escaped_source_view(preview_bytes_.substr(0U, kPreviewDisplayBytes));
        if (preview_bytes_.size() > kPreviewDisplayBytes) {
            display.append("\n\n[Preview display shortened; copy and export use the complete bounded output.]");
        }
        preview_->value(display.c_str());
        copy_->activate();
        export_->activate();
        std::string status = "Review preview built from ";
        status.append(std::to_string(retained_valid)).append(" valid record(s) and ")
            .append(std::to_string(selected_candidates)).append(" explicitly selected candidate(s); ")
            .append(std::to_string(omitted_records)).append(" invalid or empty record(s) were omitted.");
        set_status(status);
    }

    void copy_preview() {
        if (!preview_built_) {
            set_status("Build a repaired preview before copying output.");
            return;
        }
        if (preview_bytes_.size() > jsonl::kJsonlRepairMaximumInputBytes ||
            preview_bytes_.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            set_status("The repaired preview exceeds the safe clipboard size limit.");
            return;
        }
        Fl::copy(preview_bytes_.data(), static_cast<int>(preview_bytes_.size()), 1);
        set_status("The complete reviewed preview was copied. The source remains unchanged.");
    }

    void export_preview() {
        if (!preview_built_) {
            set_status("Build a repaired preview before exporting output.");
            return;
        }
        std::string error;
        const auto destination = choose_path(true, error);
        if (!error.empty()) set_status(error);
        if (!destination) return;
        const auto written = write_new_preview(*destination, preview_bytes_, loaded_source_path_);
        set_status(written.message);
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::open:
            open_file();
            break;
        case Action::inspect:
            start_inspection();
            break;
        case Action::cancel:
            if (worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested; waiting for the bounded JSONL scan to stop.");
            }
            break;
        case Action::previous_page:
            if (page_index_ > 0U) --page_index_;
            render_records_page();
            break;
        case Action::next_page:
            if (report_ && (page_index_ + 1U) * kRecordPageSize < report_->records.size()) ++page_index_;
            render_records_page();
            break;
        case Action::selection_changed:
            show_selected_record();
            break;
        case Action::accept_candidate:
            toggle_candidate();
            break;
        case Action::build_preview:
            build_preview();
            break;
        case Action::copy_preview:
            copy_preview();
            break;
        case Action::export_preview:
            export_preview();
            break;
        case Action::source_changed:
            if (loading_source_) break;
            loaded_source_bytes_.reset();
            source_escaped_ = false;
            loaded_source_path_.clear();
            clear_analysis();
            set_status("Source changed. Inspect again to refresh record findings and candidates.");
            break;
        }
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Multiline_Input* source_{};
    Fl_Multiline_Input* summary_{};
    Fl_Multiline_Input* record_detail_{};
    Fl_Multiline_Input* preview_{};
    Fl_Browser* records_{};
    Fl_Box* status_{};
    Fl_Box* page_label_{};
    Fl_Check_Button* use_candidate_{};
    Fl_Button* open_{};
    Fl_Button* inspect_{};
    Fl_Button* cancel_{};
    Fl_Button* previous_{};
    Fl_Button* next_{};
    Fl_Button* build_preview_{};
    Fl_Button* copy_{};
    Fl_Button* export_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
    std::filesystem::path loaded_source_path_;
    std::optional<std::string> loaded_source_bytes_;
    std::optional<jsonl::JsonlRepairReport> report_;
    std::vector<bool> accepted_candidates_;
    std::optional<std::size_t> selected_record_;
    std::string preview_bytes_;
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    std::size_t page_index_{};
    bool source_escaped_{};
    bool loading_source_{};
    bool preview_built_{};
    bool busy_{};
};

JsonlRepairWorkspace::JsonlRepairWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

JsonlRepairWorkspace::~JsonlRepairWorkspace() = default;

} // namespace nudglet::desktop
