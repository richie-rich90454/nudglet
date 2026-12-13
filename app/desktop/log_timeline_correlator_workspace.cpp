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

#include "log_timeline_correlator_workspace.h"

#include "nudglet/diagnostics/log_timeline_correlator.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

namespace timeline = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kEventPageSize = 60U;
constexpr std::size_t kOccurrencePageSize = 40U;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::int64_t kMaximumClockOffsetMilliseconds = timeline::kLogTimelineMaximumClockOffsetMilliseconds;

enum class Action {
    add_files,
    remove_file,
    apply_offset,
    analyze,
    cancel,
    clear,
    input_changed,
    previous_events,
    next_events,
    previous_occurrences,
    next_occurrences,
    event_selected,
};

struct ActionContext {
    void* owner{};
    Action action{};
};

struct SelectedFile {
    std::filesystem::path path;
    std::int64_t clock_offset_milliseconds{};
};

struct LoadedSource {
    std::string name;
    std::string text;
    std::int64_t clock_offset_milliseconds{};
};

struct Completion {
    std::optional<timeline::LogTimelineReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code, std::string message) {
    return nudglet::OperationError{code, std::move(message)};
}

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t maximum_bytes = 2'048U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 17U> hidden{{
        {"\xD8\x9C", "\\u061C"}, {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"}, {"\xE2\x80\x8F", "\\u200F"},
        {"\xE2\x80\xAA", "\\u202A"}, {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"}, {"\xE2\x80\xA8", "\\u2028"},
        {"\xE2\x80\xA9", "\\u2029"}, {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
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
        if (byte < 0x20U || byte == 0x7fU) output.push_back(' ');
        else if (input[offset] == '@') output.append("\\x40");
        else output.push_back(input[offset]);
        ++offset;
    }
    if (offset < input.size()) output.append("...");
    return output;
}

[[nodiscard]] std::optional<std::int64_t> parse_integer(std::string_view value) noexcept {
    if (value.empty()) return std::nullopt;
    std::int64_t parsed{};
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (error != std::errc{} || end != value.data() + value.size()) return std::nullopt;
    return parsed;
}

[[nodiscard]] std::string format_timestamp(std::int64_t unix_milliseconds) {
    using namespace std::chrono;
    const sys_time<std::chrono::milliseconds> instant{std::chrono::milliseconds{unix_milliseconds}};
    const auto day = floor<days>(instant);
    const year_month_day date{day};
    auto time_of_day = instant - day;
    const auto hour = duration_cast<hours>(time_of_day);
    time_of_day -= hour;
    const auto minute = duration_cast<minutes>(time_of_day);
    time_of_day -= minute;
    const auto second = duration_cast<seconds>(time_of_day);
    time_of_day -= second;
    const auto subsecond = duration_cast<std::chrono::milliseconds>(time_of_day).count();
    std::ostringstream output;
    output << std::setfill('0') << std::setw(4) << static_cast<int>(date.year()) << '-'
           << std::setw(2) << static_cast<unsigned>(date.month()) << '-'
           << std::setw(2) << static_cast<unsigned>(date.day()) << 'T'
           << std::setw(2) << hour.count() << ':' << std::setw(2) << minute.count() << ':'
           << std::setw(2) << second.count() << '.' << std::setw(3) << subsecond << 'Z';
    return output.str();
}

#if defined(_WIN32)
class FileHandle final {
public:
    explicit FileHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~FileHandle() { if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_); }
    FileHandle(const FileHandle&) = delete;
    FileHandle& operator=(const FileHandle&) = delete;
    [[nodiscard]] HANDLE get() const noexcept { return handle_; }
private:
    HANDLE handle_;
};
#else
class FileDescriptor final {
public:
    explicit FileDescriptor(int descriptor) noexcept : descriptor_(descriptor) {}
    ~FileDescriptor() { if (descriptor_ >= 0) ::close(descriptor_); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    [[nodiscard]] int get() const noexcept { return descriptor_; }
private:
    int descriptor_;
};
#endif

[[nodiscard]] nudglet::OperationResult<std::string>
read_bounded_local_file(const std::filesystem::path& path, std::size_t maximum_bytes, std::stop_token cancellation) {
    if (cancellation.stop_requested()) return make_error(nudglet::OperationErrorCode::cancelled, "File reading was cancelled.");
    std::string bytes;
    bytes.reserve(std::min(maximum_bytes, kReadChunkBytes));
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/'))
        return make_error(nudglet::OperationErrorCode::unsupported, "Network and UNC paths are not accepted.");
    const auto root = path.root_path().native();
    if (root.empty() || GetDriveTypeW(root.c_str()) == DRIVE_REMOTE)
        return make_error(nudglet::OperationErrorCode::unsupported, "Remote-drive paths are not accepted.");
    FileHandle handle(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (handle.get() == INVALID_HANDLE_VALUE)
        return make_error(nudglet::OperationErrorCode::io_error, "A selected source could not be opened.");
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(handle.get()) != FILE_TYPE_DISK || !GetFileInformationByHandle(handle.get(), &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0U)
        return make_error(nudglet::OperationErrorCode::unsupported, "Selected sources must be regular files, not directories or reparse points.");
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle.get(), &size) || size.QuadPart < 0 ||
        static_cast<unsigned long long>(size.QuadPart) > static_cast<unsigned long long>(maximum_bytes))
        return make_error(nudglet::OperationErrorCode::invalid_input, "A selected file exceeds the remaining input limit.");
    std::array<char, kReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) return make_error(nudglet::OperationErrorCode::cancelled, "File reading was cancelled.");
        const auto remaining = maximum_bytes - std::min(maximum_bytes, bytes.size());
        const auto requested = std::min(chunk.size(), remaining == chunk.size() ? chunk.size() : remaining + 1U);
        DWORD count{};
        if (!ReadFile(handle.get(), chunk.data(), static_cast<DWORD>(requested), &count, nullptr))
            return make_error(nudglet::OperationErrorCode::io_error, "A selected source could not be read.");
        if (count == 0U) break;
        if (static_cast<std::size_t>(count) > remaining)
            return make_error(nudglet::OperationErrorCode::invalid_input, "A selected file grew beyond the input limit while reading.");
        bytes.append(chunk.data(), static_cast<std::size_t>(count));
    }
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) return make_error(nudglet::OperationErrorCode::io_error, "A selected source could not be opened without following links.");
    FileDescriptor file(descriptor);
    struct stat metadata {};
    if (::fstat(file.get(), &metadata) != 0 || !S_ISREG(metadata.st_mode))
        return make_error(nudglet::OperationErrorCode::unsupported, "Selected sources must be regular files.");
    if (metadata.st_size < 0 || static_cast<std::uintmax_t>(metadata.st_size) > maximum_bytes)
        return make_error(nudglet::OperationErrorCode::invalid_input, "A selected file exceeds the remaining input limit.");
    std::array<char, kReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) return make_error(nudglet::OperationErrorCode::cancelled, "File reading was cancelled.");
        const auto remaining = maximum_bytes - std::min(maximum_bytes, bytes.size());
        const auto requested = std::min(chunk.size(), remaining == chunk.size() ? chunk.size() : remaining + 1U);
        const auto count = ::read(file.get(), chunk.data(), requested);
        if (count < 0) {
            if (errno == EINTR) continue;
            return make_error(nudglet::OperationErrorCode::io_error, "A selected source could not be read.");
        }
        if (count == 0) break;
        const auto amount = static_cast<std::size_t>(count);
        if (amount > remaining) return make_error(nudglet::OperationErrorCode::invalid_input, "A selected file grew beyond the input limit while reading.");
        bytes.append(chunk.data(), amount);
    }
#endif
    return bytes;
}

} // namespace

class LogTimelineCorrelatorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent, LogTimelineCorrelatorWorkspaceCallbacks callbacks)
        : parent_(&parent), callbacks_(std::move(callbacks)) { build_ui(); }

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

    void add_callback(Fl_Widget& widget, Action action) {
        auto context = std::make_unique<ActionContext>();
        context->owner = this;
        context->action = action;
        widget.callback(callback, context.get());
        contexts_.push_back(std::move(context));
    }

    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 14;
        const int full = std::max(180, width - 28);
        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Log Timeline Correlator");
        page_->begin();

        auto* title = new Fl_Box(left, y + 8, full, 28, "Log Timeline Correlator");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 36, full, 42,
            "Combine selected logs using timestamp prefixes and per-source clock corrections. Message text stays hidden unless you opt in; POSIX network mounts may appear local.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        add_files_button_ = new Fl_Button(left, y + 82, 125, 26, "Add log files...");
        remove_file_button_ = new Fl_Button(left + 134, y + 82, 125, 26, "Remove selected");
        add_callback(*add_files_button_, Action::add_files);
        add_callback(*remove_file_button_, Action::remove_file);
        files_ = new Fl_Browser(left, y + 112, full, 72);
        files_->type(FL_HOLD_BROWSER);

        clock_offset_ = new Fl_Input(left + 136, y + 190, 190, 25, "Selected source clock offset (ms)");
        clock_offset_->align(FL_ALIGN_LEFT);
        clock_offset_->value("0");
        apply_offset_button_ = new Fl_Button(left + 334, y + 190, 110, 25, "Apply offset");
        add_callback(*apply_offset_button_, Action::apply_offset);

        auto* paste_label = new Fl_Box(left, y + 220, full, 20,
            "Optional pasted log text (counted toward the same 64 MiB total input limit)");
        paste_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        paste_text_ = new Fl_Multiline_Input(left, y + 240, full, 76);
        paste_text_->maximum_size(static_cast<int>(timeline::kLogTimelineMaximumInputBytes));
        paste_text_->when(FL_WHEN_CHANGED);
        add_callback(*paste_text_, Action::input_changed);

        include_messages_ = new Fl_Check_Button(left, y + 320, 360, 24,
            "Include raw log messages in results (may expose secrets)");
        include_messages_->when(FL_WHEN_CHANGED);
        add_callback(*include_messages_, Action::input_changed);
        default_timezone_ = new Fl_Input(left + 365, y + 320, 120, 24, "Default UTC offset min");
        default_timezone_->align(FL_ALIGN_LEFT);
        default_timezone_->value("0");
        default_timezone_->when(FL_WHEN_CHANGED);
        add_callback(*default_timezone_, Action::input_changed);
        syslog_year_ = new Fl_Input(left + 505, y + 320, 90, 24, "Syslog year");
        syslog_year_->align(FL_ALIGN_LEFT);
        syslog_year_->value("2000");
        syslog_year_->when(FL_WHEN_CHANGED);
        add_callback(*syslog_year_, Action::input_changed);

        analyze_button_ = new Fl_Button(left, y + 352, 108, 28, "Correlate logs");
        cancel_button_ = new Fl_Button(left + 116, y + 352, 86, 28, "Cancel");
        clear_button_ = new Fl_Button(left + 210, y + 352, 74, 28, "Clear");
        cancel_button_->deactivate();
        add_callback(*analyze_button_, Action::analyze);
        add_callback(*cancel_button_, Action::cancel);
        add_callback(*clear_button_, Action::clear);
        status_ = new Fl_Box(left + 294, y + 352, std::max(120, full - 294), 28, "Ready. No files are changed.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);

        events_ = new Fl_Browser(left, y + 386, full, 154, "Timeline events (UTC)");
        events_->align(FL_ALIGN_LEFT);
        events_->when(FL_WHEN_CHANGED);
        add_callback(*events_, Action::event_selected);
        previous_events_button_ = new Fl_Button(left, y + 544, 90, 25, "Previous page");
        next_events_button_ = new Fl_Button(left + 96, y + 544, 90, 25, "Next page");
        event_page_label_ = new Fl_Box(left + 194, y + 544, 140, 25, "Page 1");
        event_page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        add_callback(*previous_events_button_, Action::previous_events);
        add_callback(*next_events_button_, Action::next_events);

        occurrences_ = new Fl_Browser(left, y + 576, full, std::max(65, height - 584), "Selected event occurrences");
        occurrences_->align(FL_ALIGN_LEFT);
        previous_occurrences_button_ = new Fl_Button(left + 350, y + 544, 90, 25, "Prev details");
        next_occurrences_button_ = new Fl_Button(left + 446, y + 544, 90, 25, "Next details");
        occurrence_page_label_ = new Fl_Box(left + 542, y + 544, std::max(80, full - 542), 25, "");
        occurrence_page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        add_callback(*previous_occurrences_button_, Action::previous_occurrences);
        add_callback(*next_occurrences_button_, Action::next_occurrences);

        page_->end();
        parent_->end();
        refresh_source_browser();
        refresh_event_page();
        refresh_occurrence_page();
        update_controls();
    }

    void perform(Action action) {
        switch (action) {
        case Action::add_files: choose_files(); break;
        case Action::remove_file: remove_selected_file(); break;
        case Action::apply_offset: apply_clock_offset(); break;
        case Action::analyze: start_analysis(); break;
        case Action::cancel: cancel_analysis(); break;
        case Action::clear: clear_all(); break;
        case Action::input_changed: invalidate_results(); break;
        case Action::previous_events:
            if (event_page_ > 0U) { --event_page_; selected_event_.reset(); occurrence_page_ = 0U; refresh_event_page(); refresh_occurrence_page(); }
            break;
        case Action::next_events:
            if (report_ && (event_page_ + 1U) * kEventPageSize < report_->events.size()) {
                ++event_page_;
                selected_event_.reset();
                occurrence_page_ = 0U;
                refresh_event_page();
                refresh_occurrence_page();
            }
            break;
        case Action::previous_occurrences: if (occurrence_page_ > 0U) { --occurrence_page_; refresh_occurrence_page(); } break;
        case Action::next_occurrences: next_occurrence_page(); break;
        case Action::event_selected: select_event(); break;
        }
        update_controls();
    }

    void choose_files() {
        std::vector<std::filesystem::path> selected_paths;
        if (callbacks_.choose_files) {
            std::string error;
            try {
                auto selected = callbacks_.choose_files(
                    timeline::kLogTimelineMaximumSources - files_to_read_.size(), error);
                if (!selected) {
                    if (!error.empty()) set_status(error);
                    return;
                }
                selected_paths = std::move(*selected);
            } catch (...) {
                set_status("The file selection could not be completed.");
                return;
            }
        } else {
            Fl_Native_File_Chooser chooser;
            chooser.title("Select local log files");
            chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
            chooser.filter("Log and text files\t*.{log,txt,out,err}");
            const int result = chooser.show();
            if (result == 1) return;
            if (result < 0) { set_status("The file chooser could not open."); return; }
            const auto count = chooser.count();
            if (count < 0) {
                set_status("The file chooser returned an invalid selection.");
                return;
            }
            selected_paths.reserve(static_cast<std::size_t>(count));
            for (int index = 0; index < count; ++index) {
                const char* selected = chooser.filename(index);
                if (selected != nullptr && *selected != '\0')
                    selected_paths.push_back(std::filesystem::u8path(selected));
            }
        }
        if (selected_paths.size() > timeline::kLogTimelineMaximumSources - files_to_read_.size()) {
            set_status("The selection exceeds the maximum source count.");
            return;
        }
        for (const auto& path : selected_paths) {
            if (path.empty()) continue;
            if (std::any_of(files_to_read_.begin(), files_to_read_.end(), [&path](const SelectedFile& item) { return item.path == path; }))
                continue;
            files_to_read_.push_back(SelectedFile{path, 0});
        }
        invalidate_results();
        refresh_source_browser();
        set_status("Selected paths are retained only for this session; full paths are not included in reports.");
    }

    void remove_selected_file() {
        const int row = files_->value();
        if (row <= 0 || static_cast<std::size_t>(row) > files_to_read_.size()) return;
        files_to_read_.erase(files_to_read_.begin() + static_cast<std::ptrdiff_t>(row - 1));
        invalidate_results();
        refresh_source_browser();
    }

    void apply_clock_offset() {
        const int row = files_->value();
        if (row <= 0 || static_cast<std::size_t>(row) > files_to_read_.size()) {
            set_status("Select a file source before applying a clock correction.");
            return;
        }
        const auto parsed = parse_integer(clock_offset_->value());
        if (!parsed || *parsed < -kMaximumClockOffsetMilliseconds || *parsed > kMaximumClockOffsetMilliseconds) {
            set_status("Clock corrections must be whole milliseconds within the supported one-year bound.");
            return;
        }
        files_to_read_[static_cast<std::size_t>(row - 1)].clock_offset_milliseconds = *parsed;
        invalidate_results();
        refresh_source_browser();
        files_->value(row);
        set_status("Clock correction updated. Re-run analysis to rebuild the timeline.");
    }

    void start_analysis() {
        if (operation_active_) return;
        const std::string pasted = paste_text_->value();
        if (files_to_read_.empty() && pasted.empty()) {
            set_status("Select one or more local log files or paste log text first.");
            return;
        }
        const auto timezone = parse_integer(default_timezone_->value());
        const auto year = parse_integer(syslog_year_->value());
        if (!timezone || *timezone < -840 || *timezone > 840 || !year || *year < 1601 || *year > 9999) {
            set_status("Use a UTC offset from -840 to 840 minutes and a syslog year from 1601 to 9999.");
            return;
        }
        if (files_to_read_.size() + (pasted.empty() ? 0U : 1U) > timeline::kLogTimelineMaximumSources) {
            set_status("The selected files and pasted text exceed the source limit.");
            return;
        }
        invalidate_results();
        event_page_ = 0U;
        occurrence_page_ = 0U;
        selected_event_.reset();
        operation_active_ = true;
        analyze_button_->deactivate();
        cancel_button_->activate();
        set_source_controls_active(false);
        set_status("Reading selected inputs and correlating timestamped events...");
        completion_pending_ = false;
        completion_ = {};
        const auto file_snapshot = files_to_read_;
        const bool include_messages = include_messages_->value() != 0;
        const auto timezone_minutes = static_cast<int>(*timezone);
        const auto syslog_year = static_cast<int>(*year);
        const auto paste_offset = paste_clock_offset_milliseconds_;
        const auto read_local_file = callbacks_.read_local_file;
        if (worker_.joinable()) worker_.join();
        worker_ = std::jthread([this, file_snapshot, pasted = std::move(pasted), include_messages,
                                timezone_minutes, syslog_year, paste_offset, read_local_file]
                               (std::stop_token cancellation) mutable {
            Completion completion;
            try {
                std::vector<LoadedSource> loaded;
                loaded.reserve(file_snapshot.size() + (pasted.empty() ? 0U : 1U));
                std::size_t total_bytes = pasted.size();
                if (total_bytes > timeline::kLogTimelineMaximumInputBytes) {
                    completion.error = make_error(nudglet::OperationErrorCode::invalid_input, "Pasted text exceeds the total input limit.");
                } else {
                    if (!pasted.empty()) loaded.push_back(LoadedSource{"Pasted text", std::move(pasted), paste_offset});
                    for (std::size_t index = 0U; index < file_snapshot.size() && !completion.error; ++index) {
                        if (cancellation.stop_requested()) {
                            completion.error = make_error(nudglet::OperationErrorCode::cancelled, "Timeline analysis was cancelled.");
                            break;
                        }
                        const auto remaining = timeline::kLogTimelineMaximumInputBytes - total_bytes;
                        auto read_result = read_local_file
                            ? read_local_file(file_snapshot[index].path, remaining, cancellation)
                            : read_bounded_local_file(file_snapshot[index].path, remaining, cancellation);
                        if (cancellation.stop_requested()) {
                            completion.error = make_error(nudglet::OperationErrorCode::cancelled, "Timeline analysis was cancelled.");
                            break;
                        }
                        if (const auto* error = std::get_if<nudglet::OperationError>(&read_result)) {
                            completion.error = *error;
                            break;
                        }
                        auto bytes = std::get<std::string>(std::move(read_result));
                        if (bytes.size() > remaining) {
                            completion.error = make_error(nudglet::OperationErrorCode::invalid_input,
                                                          "A selected file exceeds the remaining input limit.");
                            break;
                        }
                        total_bytes += bytes.size();
                        loaded.push_back(LoadedSource{"Source " + std::to_string(index + 1U), std::move(bytes),
                                                      file_snapshot[index].clock_offset_milliseconds});
                    }
                }
                if (!completion.error && !cancellation.stop_requested()) {
                    std::vector<timeline::LogTimelineSourceView> views;
                    views.reserve(loaded.size());
                    for (const auto& source : loaded)
                        views.push_back(timeline::LogTimelineSourceView{source.name, source.text, source.clock_offset_milliseconds});
                    timeline::LogTimelineOptions options;
                    options.include_message_content = include_messages;
                    options.default_timezone_offset_minutes = timezone_minutes;
                    options.syslog_default_year = syslog_year;
                    auto result = timeline::correlate_log_timeline(views, options, cancellation);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&result)) completion.error = *error;
                    else completion.report = std::get<timeline::LogTimelineReport>(std::move(result));
                } else if (cancellation.stop_requested()) {
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled, "Timeline analysis was cancelled.");
                }
            } catch (const std::exception&) {
                completion.error = make_error(nudglet::OperationErrorCode::internal_error, "Timeline analysis failed unexpectedly.");
            } catch (...) {
                completion.error = make_error(nudglet::OperationErrorCode::internal_error, "Timeline analysis failed unexpectedly.");
            }
            {
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(completion);
                completion_pending_ = true;
            }
            Fl::awake(poll_callback, this);
        });
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    void poll() {
        Completion completion;
        bool ready = false;
        {
            std::lock_guard lock(completion_mutex_);
            if (completion_pending_) {
                completion = std::move(completion_);
                completion_pending_ = false;
                ready = true;
            }
        }
        if (!ready) {
            if (operation_active_) Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, this);
            return;
        }
        if (worker_.joinable()) worker_.join();
        operation_active_ = false;
        analyze_button_->activate();
        cancel_button_->deactivate();
        set_source_controls_active(true);
        if (completion.report) {
            report_ = std::move(completion.report);
            const auto& report = *report_;
            std::ostringstream summary;
            summary << "Finished " << report.source_count << " source(s); " << report.events.size() << " events, "
                    << report.timestamped_occurrence_count << " timestamped occurrence(s), "
                    << report.missing_timestamp_occurrence_count << " without timestamps, "
                    << report.duplicate_occurrence_count << " duplicates.";
            if (report.oversized_line_count != 0U) summary << " " << report.oversized_line_count << " oversized line(s) skipped.";
            if (report.events_truncated || report.result_truncated) summary << " Result is truncated; coverage is incomplete.";
            set_status(summary.str());
            refresh_event_page();
            refresh_occurrence_page();
        } else {
            report_.reset();
            const auto message = completion.error ? completion.error->message : "Timeline analysis returned no result.";
            set_status(message);
            refresh_event_page();
            refresh_occurrence_page();
        }
        update_controls();
    }

    void cancel_analysis() {
        if (!operation_active_ || !worker_.joinable()) return;
        worker_.request_stop();
        cancel_button_->deactivate();
        set_status("Cancellation requested; waiting for the bounded operation to stop...");
    }

    void clear_all() {
        if (operation_active_) return;
        files_to_read_.clear();
        paste_text_->value("");
        include_messages_->value(0);
        default_timezone_->value("0");
        syslog_year_->value("2000");
        clock_offset_->value("0");
        paste_clock_offset_milliseconds_ = 0;
        report_.reset();
        selected_event_.reset();
        event_page_ = 0U;
        occurrence_page_ = 0U;
        refresh_source_browser();
        refresh_event_page();
        refresh_occurrence_page();
        set_status("Inputs and results cleared from this workspace.");
        update_controls();
    }

    void invalidate_results() {
        report_.reset();
        selected_event_.reset();
        event_page_ = 0U;
        occurrence_page_ = 0U;
        refresh_event_page();
        refresh_occurrence_page();
        if (!operation_active_) set_status("Inputs changed. Run analysis to create a fresh timeline.");
    }

    void refresh_source_browser() {
        files_->clear();
        for (std::size_t index = 0U; index < files_to_read_.size(); ++index) {
            const auto offset = files_to_read_[index].clock_offset_milliseconds;
            std::ostringstream label;
            label << "Source " << index + 1U << " (selected file, clock correction "
                  << (offset >= 0 ? "+" : "") << offset << " ms)";
            files_->add(label.str().c_str());
        }
        if (!files_to_read_.empty()) files_->value(1);
    }

    void refresh_event_page() {
        events_->clear();
        if (!report_) {
            event_page_label_->copy_label("Page 1");
            return;
        }
        const std::size_t begin = event_page_ * kEventPageSize;
        const std::size_t end = std::min(report_->events.size(), begin + kEventPageSize);
        for (std::size_t index = begin; index < end; ++index) {
            const auto& event = report_->events[index];
            std::ostringstream label;
            if (event.normalized_timestamp_unix_milliseconds)
                label << format_timestamp(*event.normalized_timestamp_unix_milliseconds);
            else label << "No timestamp";
            label << "  |  " << event.occurrences.size() << " source occurrence(s)";
            if (event.duplicate_count != 0U) label << "  |  " << event.duplicate_count << " duplicate(s)";
            if (event.message) label << "  |  " << safe_display(*event.message, 96U);
            events_->add(label.str().c_str());
        }
        std::ostringstream page_label;
        const auto pages = std::max<std::size_t>(1U, (report_->events.size() + kEventPageSize - 1U) / kEventPageSize);
        page_label << "Page " << event_page_ + 1U << " of " << pages;
        event_page_label_->copy_label(page_label.str().c_str());
        events_->value(0);
    }

    void select_event() {
        const int row = events_->value();
        if (row <= 0 || !report_) {
            selected_event_.reset();
        } else {
            const auto index = event_page_ * kEventPageSize + static_cast<std::size_t>(row - 1);
            if (index < report_->events.size()) selected_event_ = index;
            else selected_event_.reset();
        }
        occurrence_page_ = 0U;
        refresh_occurrence_page();
        update_controls();
    }

    void next_occurrence_page() {
        if (!report_ || !selected_event_) return;
        const auto& occurrences = report_->events[*selected_event_].occurrences;
        if ((occurrence_page_ + 1U) * kOccurrencePageSize < occurrences.size()) {
            ++occurrence_page_;
            refresh_occurrence_page();
        }
    }

    void refresh_occurrence_page() {
        occurrences_->clear();
        if (!report_ || !selected_event_ || *selected_event_ >= report_->events.size()) {
            occurrence_page_label_->copy_label("");
            return;
        }
        const auto& event = report_->events[*selected_event_];
        const auto begin = occurrence_page_ * kOccurrencePageSize;
        const auto end = std::min(event.occurrences.size(), begin + kOccurrencePageSize);
        for (std::size_t index = begin; index < end; ++index) {
            const auto& occurrence = event.occurrences[index];
            std::ostringstream label;
            label << safe_display(occurrence.source_name, 80U) << ": line " << occurrence.line_number;
            if (!occurrence.original_timestamp_text.empty())
                label << "  |  source time " << safe_display(occurrence.original_timestamp_text, 80U);
            if (event.message) label << "  |  message: " << safe_display(*event.message, 240U);
            occurrences_->add(label.str().c_str());
        }
        const auto pages = std::max<std::size_t>(1U, (event.occurrences.size() + kOccurrencePageSize - 1U) / kOccurrencePageSize);
        std::ostringstream label;
        label << "Detail page " << occurrence_page_ + 1U << " of " << pages;
        occurrence_page_label_->copy_label(label.str().c_str());
    }

    void set_source_controls_active(bool active) {
        auto set = [active](Fl_Widget* widget) { if (active) widget->activate(); else widget->deactivate(); };
        set(add_files_button_);
        set(remove_file_button_);
        set(files_);
        set(clock_offset_);
        set(apply_offset_button_);
        set(paste_text_);
        set(include_messages_);
        set(default_timezone_);
        set(syslog_year_);
        set(clear_button_);
    }

    void update_controls() {
        if (operation_active_) return;
        analyze_button_->activate();
        const bool has_files = !files_to_read_.empty();
        if (has_files) {
            remove_file_button_->activate();
            apply_offset_button_->activate();
        } else {
            remove_file_button_->deactivate();
            apply_offset_button_->deactivate();
        }
        const bool have_events = report_ && !report_->events.empty();
        if (have_events && event_page_ > 0U) previous_events_button_->activate();
        else previous_events_button_->deactivate();
        if (have_events && (event_page_ + 1U) * kEventPageSize < report_->events.size()) next_events_button_->activate();
        else next_events_button_->deactivate();
        const bool have_occurrences = report_ && selected_event_ && *selected_event_ < report_->events.size();
        if (have_occurrences && occurrence_page_ > 0U) previous_occurrences_button_->activate();
        else previous_occurrences_button_->deactivate();
        if (have_occurrences &&
            (occurrence_page_ + 1U) * kOccurrencePageSize < report_->events[*selected_event_].occurrences.size())
            next_occurrences_button_->activate();
        else next_occurrences_button_->deactivate();
    }

    void set_status(std::string_view message) {
        const std::string bounded = safe_display(message, 1'000U);
        status_->copy_label(bounded.c_str());
        status_->redraw();
    }

    Fl_Tabs* parent_{};
    LogTimelineCorrelatorWorkspaceCallbacks callbacks_;
    Fl_Group* page_{};
    Fl_Button* add_files_button_{};
    Fl_Button* remove_file_button_{};
    Fl_Browser* files_{};
    Fl_Input* clock_offset_{};
    Fl_Button* apply_offset_button_{};
    Fl_Multiline_Input* paste_text_{};
    Fl_Check_Button* include_messages_{};
    Fl_Input* default_timezone_{};
    Fl_Input* syslog_year_{};
    Fl_Button* analyze_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_button_{};
    Fl_Box* status_{};
    Fl_Browser* events_{};
    Fl_Button* previous_events_button_{};
    Fl_Button* next_events_button_{};
    Fl_Box* event_page_label_{};
    Fl_Browser* occurrences_{};
    Fl_Button* previous_occurrences_button_{};
    Fl_Button* next_occurrences_button_{};
    Fl_Box* occurrence_page_label_{};
    std::vector<SelectedFile> files_to_read_;
    std::int64_t paste_clock_offset_milliseconds_{};
    std::optional<timeline::LogTimelineReport> report_;
    std::optional<std::size_t> selected_event_;
    std::size_t event_page_{};
    std::size_t occurrence_page_{};
    bool operation_active_{};
    std::jthread worker_;
    std::mutex completion_mutex_;
    Completion completion_;
    bool completion_pending_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
};

LogTimelineCorrelatorWorkspace::LogTimelineCorrelatorWorkspace(
    Fl_Tabs& parent_tabs, LogTimelineCorrelatorWorkspaceCallbacks callbacks)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(callbacks))) {}

LogTimelineCorrelatorWorkspace::~LogTimelineCorrelatorWorkspace() = default;

} // namespace nudglet::desktop
