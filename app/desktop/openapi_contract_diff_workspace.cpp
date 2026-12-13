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
#include <unistd.h>
#endif

#include "openapi_contract_diff_workspace.h"

#include "nudglet/diagnostics/openapi_contract_diff.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Progress.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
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

namespace openapi = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kRowsPerPage = 32U;
constexpr std::size_t kMaximumSummaryBytes = 12U << 10U;
constexpr std::size_t kMaximumDetailBytes = 8U << 10U;

enum class Action { choose_previous, choose_current, compare, cancel, clear, previous_page, next_page };
enum class ChangeFilter { all, breaking, non_breaking, informational };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    bool success{};
    bool cancelled{};
    std::string status;
    std::string summary;
    std::optional<openapi::OpenApiContractDiffReport> report;
};

void wipe_string(std::string& value) noexcept {
    volatile char* cursor = value.empty() ? nullptr : value.data();
    for (std::size_t index = 0U; index < value.size(); ++index) cursor[index] = '\0';
    value.clear();
}

void wipe_report(openapi::OpenApiContractDiffReport& report) noexcept {
    wipe_string(report.previous_format);
    wipe_string(report.current_format);
    wipe_string(report.previous_version);
    wipe_string(report.current_version);
    for (auto& change : report.changes) {
        wipe_string(change.location);
        wipe_string(change.message);
    }
    report.changes.clear();
}

struct StringWiper {
    std::string& value;
    ~StringWiper() { wipe_string(value); }
};

template <std::size_t Size> struct BufferWiper {
    std::array<char, Size>& value;
    ~BufferWiper() {
        volatile char* cursor = value.data();
        for (std::size_t index = 0U; index < Size; ++index) cursor[index] = '\0';
    }
};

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
    for (; offset < input.size() && output.size() < limit;) {
        bool replaced = false;
        bool stop = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                if (replacement.size() > limit - output.size()) {
                    stop = true;
                    break;
                }
                output.append(replacement);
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
        } else if (byte < 0x20U || byte == 0x7FU || input[offset] == '\r' || input[offset] == '\t') {
            output.push_back(' ');
            ++offset;
        } else if (input[offset] == '@') {
            if (limit - output.size() < 4U) break;
            output.append("\\x40");
            ++offset;
        } else if (byte >= 0x80U) {
            std::size_t width{};
            if (byte >= 0xC2U && byte <= 0xDFU) width = 2U;
            else if (byte >= 0xE0U && byte <= 0xEFU) width = 3U;
            else if (byte >= 0xF0U && byte <= 0xF4U) width = 4U;
            bool valid = width != 0U && input.size() - offset >= width;
            for (std::size_t index = 1U; valid && index < width; ++index) {
                valid = (static_cast<unsigned char>(input[offset + index]) & 0xC0U) == 0x80U;
            }
            if (valid && width == 3U) {
                const auto second = static_cast<unsigned char>(input[offset + 1U]);
                valid = !(byte == 0xE0U && second < 0xA0U) && !(byte == 0xEDU && second >= 0xA0U);
            }
            if (valid && width == 4U) {
                const auto second = static_cast<unsigned char>(input[offset + 1U]);
                valid = !(byte == 0xF0U && second < 0x90U) && !(byte == 0xF4U && second >= 0x90U);
            }
            if (valid && output.size() + width <= limit) {
                output.append(input.substr(offset, width));
                offset += width;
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

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] std::string basename_display(const std::filesystem::path& path) {
    try {
        return safe_display(path_to_utf8(path.filename()), 512U);
    } catch (const std::exception&) {
        return "[selected OpenAPI file]";
    }
}

[[nodiscard]] std::optional<std::string> read_openapi_file(const std::filesystem::path& path,
                                                            std::stop_token cancellation,
                                                            std::string& error_text) {
    constexpr auto maximum_bytes = openapi::kOpenApiDiffMaximumInputBytes;
    std::string contents;
    StringWiper wipe_contents_on_failure{contents};
#if defined(_WIN32)
    const auto& native = path.native();
    if (native.rfind(L"\\\\", 0U) == 0U ||
        (!path.root_path().empty() && GetDriveTypeW(path.root_path().c_str()) == DRIVE_REMOTE)) {
        error_text = "UNC paths and mapped network drives are not accepted; choose ordinary local files.";
        return std::nullopt;
    }
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error_text = "The selected file could not be opened as a local ordinary file.";
        return std::nullopt;
    }
    BY_HANDLE_FILE_INFORMATION information{};
    LARGE_INTEGER size{};
    const bool valid = GetFileType(file) == FILE_TYPE_DISK &&
                       GetFileInformationByHandle(file, &information) != 0 &&
                       (information.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
                       GetFileSizeEx(file, &size) != 0 && size.QuadPart > 0 &&
                       static_cast<unsigned long long>(size.QuadPart) <= maximum_bytes;
    if (!valid) {
        CloseHandle(file);
        error_text = "Choose an ordinary local file containing 1 byte to 1 MiB; directories and reparse points are rejected.";
        return std::nullopt;
    }
    contents.reserve(static_cast<std::size_t>(size.QuadPart));
    std::array<char, kReadChunkBytes> chunk{};
    BufferWiper wipe_chunk{chunk};
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            wipe_string(contents);
            error_text = "Reading the selected file was cancelled.";
            return std::nullopt;
        }
        DWORD count{};
        if (ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &count, nullptr) == 0) {
            CloseHandle(file);
            wipe_string(contents);
            error_text = "The selected file could not be read completely.";
            return std::nullopt;
        }
        if (count == 0U) break;
        const auto amount = static_cast<std::size_t>(count);
        if (amount > maximum_bytes - contents.size()) {
            CloseHandle(file);
            wipe_string(contents);
            error_text = "The selected file grew beyond the 1 MiB input limit while being read.";
            return std::nullopt;
        }
        contents.append(chunk.data(), amount);
    }
    CloseHandle(file);
#else
    const int flags = O_RDONLY | O_CLOEXEC
#ifdef O_NOFOLLOW
                      | O_NOFOLLOW
#endif
        ;
    const int file = ::open(path.c_str(), flags);
    if (file < 0) {
        error_text = errno == ELOOP ? "Symbolic links are not accepted; choose ordinary local files."
                                   : "The selected file could not be opened as a local ordinary file.";
        return std::nullopt;
    }
    struct stat info {};
    if (::fstat(file, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
        static_cast<std::uintmax_t>(info.st_size) > maximum_bytes) {
        ::close(file);
        error_text = "Choose an ordinary file containing 1 byte to 1 MiB; symbolic links and non-files are rejected.";
        return std::nullopt;
    }
    contents.reserve(static_cast<std::size_t>(info.st_size));
    std::array<char, kReadChunkBytes> chunk{};
    BufferWiper wipe_chunk{chunk};
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(file);
            wipe_string(contents);
            error_text = "Reading the selected file was cancelled.";
            return std::nullopt;
        }
        const auto count = ::read(file, chunk.data(), chunk.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) {
            ::close(file);
            wipe_string(contents);
            error_text = "The selected file could not be read completely.";
            return std::nullopt;
        }
        if (count == 0) break;
        const auto amount = static_cast<std::size_t>(count);
        if (amount > maximum_bytes - contents.size()) {
            ::close(file);
            wipe_string(contents);
            error_text = "The selected file grew beyond the 1 MiB input limit while being read.";
            return std::nullopt;
        }
        contents.append(chunk.data(), amount);
    }
    ::close(file);
#endif
    if (contents.empty()) {
        error_text = "The selected file is empty.";
        return std::nullopt;
    }
    if (cancellation.stop_requested()) {
        wipe_string(contents);
        error_text = "Reading the selected file was cancelled.";
        return std::nullopt;
    }
    return std::optional<std::string>(std::move(contents));
}

[[nodiscard]] ChangeFilter filter_from_choice(const Fl_Choice& choice) noexcept {
    switch (choice.value()) {
    case 1: return ChangeFilter::breaking;
    case 2: return ChangeFilter::non_breaking;
    case 3: return ChangeFilter::informational;
    default: return ChangeFilter::all;
    }
}

[[nodiscard]] bool matches_filter(const openapi::OpenApiContractChange& change, ChangeFilter filter) noexcept {
    switch (filter) {
    case ChangeFilter::all: return true;
    case ChangeFilter::breaking: return change.severity == openapi::OpenApiChangeSeverity::breaking;
    case ChangeFilter::non_breaking: return change.severity == openapi::OpenApiChangeSeverity::non_breaking;
    case ChangeFilter::informational: return change.severity == openapi::OpenApiChangeSeverity::informational;
    }
    return true;
}

[[nodiscard]] std::string make_summary(const std::filesystem::path& previous_path,
                                       const std::filesystem::path& current_path,
                                       const openapi::OpenApiContractDiffReport& report) {
    std::string summary = "Previous: " + basename_display(previous_path) + " — OpenAPI " +
                          safe_display(report.previous_version, 256U) + " (" +
                          safe_display(report.previous_format, 32U) + ", " +
                          std::to_string(report.previous_endpoint_count) + " operation(s))";
    summary += "\nCurrent: " + basename_display(current_path) + " — OpenAPI " +
               safe_display(report.current_version, 256U) + " (" +
               safe_display(report.current_format, 32U) + ", " +
               std::to_string(report.current_endpoint_count) + " operation(s))";
    summary += "\nChanges: " + std::to_string(report.breaking_change_count) + " breaking, " +
               std::to_string(report.non_breaking_change_count) + " non-breaking, " +
               std::to_string(report.informational_change_count) + " informational.";
    if (report.changes_truncated) {
        summary += "\nChange output reached the parser's 10,000-item or 8 MiB result limit; coverage is partial.";
    }
    summary += "\nOnly structural comparisons supported by this parser are covered. External references are not fetched. "
               "Schema values and credentials are not copied into findings; endpoint locations are shown for review.";
    return safe_display(summary, kMaximumSummaryBytes);
}

} // namespace

class OpenApiContractDiffWorkspace::Impl final {
  public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        {
            std::lock_guard lock(mutex_);
            if (completion_.has_value() && completion_->report.has_value())
                wipe_report(*completion_->report);
            completion_.reset();
        }
        clear_report("Workspace closed.");
        for (auto* context : contexts_) delete context;
        if (page_ != nullptr && parent_ != nullptr) {
            parent_->remove(page_);
            delete page_;
        }
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->perform(context->action);
        }
    }

    static void path_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->clear_report("Input path changed. Compare again to refresh the report.");
        self->set_status("Input changed; the previous comparison report was cleared.");
        self->set_controls(true);
    }

    static void filter_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->page_index_ = 0U;
        self->detail_->value("Select a change in the filtered list to review its details.");
        self->refresh_changes();
    }

    static void change_selected_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_detail();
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
            fraction = self->progress_fraction_;
            stage = self->progress_stage_;
        }
        self->progress_->value(static_cast<float>(fraction * 100.0));
        if (self->busy_ && !stage.empty()) self->set_status(stage);
        if (completed.has_value()) {
            if (self->worker_.joinable()) self->worker_.join();
            self->busy_ = false;
            self->set_controls(true);
            self->apply_completion(std::move(*completed));
        }
        if (self->busy_) Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
    }

  private:
    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 14;
        const int full = std::max(120, width - 28);
        const int path_label_width = 88;
        const int picker_width = 118;

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "OpenAPI Contract Diff");
        page_->begin();
        auto* title = new Fl_Box(left, y + 8, full, 28, "OpenAPI Contract Diff");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 36, full, 57,
            "Compare two explicitly selected local OpenAPI 3.x JSON or YAML files (1 MiB each). Review classified "
            "breaking, non-breaking, and informational changes. The operation is read-only and does not contact "
            "servers or resolve external references.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(11);

        previous_path_ = new Fl_Input(left + path_label_width, y + 101,
                                      std::max(80, full - path_label_width - picker_width - 8), 27, "Previous");
        previous_path_->align(FL_ALIGN_LEFT);
        previous_path_->maximum_size(static_cast<int>(kMaximumPathBytes));
        choose_previous_ = add_button(left + full - picker_width, y + 101, picker_width,
                                      "Choose previous…", Action::choose_previous);
        current_path_ = new Fl_Input(left + path_label_width, y + 132,
                                     std::max(80, full - path_label_width - picker_width - 8), 27, "Current");
        current_path_->align(FL_ALIGN_LEFT);
        current_path_->maximum_size(static_cast<int>(kMaximumPathBytes));
        choose_current_ = add_button(left + full - picker_width, y + 132, picker_width,
                                     "Choose current…", Action::choose_current);
        previous_path_->callback(path_changed_callback, this);
        current_path_->callback(path_changed_callback, this);

        compare_button_ = add_button(left, y + 166, 142, "Compare contracts", Action::compare, true);
        cancel_button_ = add_button(left + 150, y + 166, 88, "Cancel", Action::cancel);
        cancel_button_->deactivate();
        clear_button_ = add_button(left + 246, y + 166, 108, "Clear report", Action::clear);
        auto* filter_label = new Fl_Box(left + 370, y + 166, 50, 28, "Show");
        filter_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        filter_ = new Fl_Choice(left + 420, y + 166, 174, 28);
        filter_->add("All changes");
        filter_->add("Breaking");
        filter_->add("Non-breaking");
        filter_->add("Informational");
        filter_->value(0);
        filter_->callback(filter_changed_callback, this);

        progress_ = new Fl_Progress(left, y + 201, full, 17);
        progress_->minimum(0.0F);
        progress_->maximum(100.0F);
        progress_->value(0.0F);
        status_ = new Fl_Box(left, y + 222, full, 24, "Choose previous and current OpenAPI documents.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);
        summary_ = new Fl_Box(left, y + 247, full, 39, "No contract comparison has been run.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(11);

        auto* heading = new Fl_Box(left, y + 289, full, 20, "Changes — select a row for its classification and impact details");
        heading->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        heading->labelfont(FL_BOLD);
        changes_ = new Fl_Hold_Browser(left, y + 311, full, std::max(80, height - 463));
        changes_->textsize(11);
        changes_->callback(change_selected_callback, this);

        previous_page_ = add_button(left, y + height - 140, 100, "Previous", Action::previous_page);
        page_label_ = new Fl_Box(left + 110, y + height - 140, 280, 30, "No report loaded");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_page_ = add_button(left + 400, y + height - 140, 100, "Next", Action::next_page);
        detail_ = new Fl_Multiline_Output(left, y + height - 102, full, 90, "Selected change");
        detail_->align(FL_ALIGN_TOP_LEFT);
        detail_->value("No changes are displayed.");

        page_->end();
        parent_->end();
        set_controls(true);
        clear_report("No contract comparison has been run.");
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action,
                          bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 29, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        auto* context = new ActionContext{this, action};
        contexts_.push_back(context);
        button->callback(action_callback, context);
        return button;
    }

    void set_status(std::string_view text) {
        const auto display = safe_display(text, 512U);
        status_->copy_label(display.c_str());
    }

    void set_controls(bool active) {
        for (auto* widget : {static_cast<Fl_Widget*>(previous_path_), static_cast<Fl_Widget*>(current_path_),
                             static_cast<Fl_Widget*>(choose_previous_), static_cast<Fl_Widget*>(choose_current_),
                             static_cast<Fl_Widget*>(compare_button_), static_cast<Fl_Widget*>(clear_button_),
                             static_cast<Fl_Widget*>(filter_), static_cast<Fl_Widget*>(previous_page_),
                             static_cast<Fl_Widget*>(next_page_)}) {
            if (active) widget->activate(); else widget->deactivate();
        }
        if (!active) {
            cancel_button_->activate();
            return;
        }
        cancel_button_->deactivate();
        const char* previous = previous_path_->value();
        const char* current = current_path_->value();
        if (previous == nullptr || previous[0] == '\0' || current == nullptr || current[0] == '\0')
            compare_button_->deactivate();
        update_navigation();
    }

    void choose_file(bool previous) {
        Fl_Native_File_Chooser chooser;
        chooser.title(previous ? "Choose previous OpenAPI specification" : "Choose current OpenAPI specification");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.options(0);
        chooser.filter("OpenAPI and API specifications\t*.{json,yaml,yml}\nAll files\t*");
        if (chooser.show() != 0 || chooser.filename() == nullptr) {
            if (chooser.errmsg() != nullptr) set_status("The local file picker could not open.");
            return;
        }
        const std::string selected(chooser.filename());
        if (selected.empty() || selected.size() > kMaximumPathBytes) {
            set_status("The selected path is empty or exceeds 16 KiB.");
            return;
        }
        auto* input = previous ? previous_path_ : current_path_;
        input->value(selected.c_str());
        clear_report("Inputs changed. Compare contracts to refresh the report.");
        set_status("Selected local file. No server request or external-reference fetch will be made.");
        set_controls(true);
    }

    [[nodiscard]] std::optional<std::filesystem::path> selected_path(const Fl_Input& input,
                                                                     std::string& error) const {
        const char* raw = input.value();
        if (raw == nullptr || raw[0] == '\0') {
            error = "Choose both OpenAPI files first.";
            return std::nullopt;
        }
        if (std::string_view(raw).size() > kMaximumPathBytes) {
            error = "A selected path exceeds 16 KiB.";
            return std::nullopt;
        }
        try {
            auto path = path_from_utf8(raw);
            if (path.empty() || path.filename().empty()) {
                error = "Choose an ordinary file path with a filename.";
                return std::nullopt;
            }
            return path;
        } catch (const std::exception&) {
            error = "A selected path could not be represented as UTF-8.";
            return std::nullopt;
        }
    }

    void compare() {
        std::string path_error;
        auto previous = selected_path(*previous_path_, path_error);
        if (!previous.has_value()) {
            set_status(path_error);
            return;
        }
        auto current = selected_path(*current_path_, path_error);
        if (!current.has_value()) {
            set_status(path_error);
            return;
        }
        const auto previous_name = basename_display(*previous);
        const auto current_name = basename_display(*current);
        clear_report("Comparison is starting…");
        launch([this, previous = *previous, current = *current, previous_name, current_name](std::stop_token token) {
            Completion completion;
            publish_progress(0.04, "Reading previous OpenAPI file: " + previous_name);
            std::string read_error;
            auto previous_text = read_openapi_file(previous, token, read_error);
            if (!previous_text.has_value()) {
                completion.cancelled = token.stop_requested();
                completion.status = completion.cancelled ? "Comparison cancelled while reading the previous file."
                                                         : "Previous file could not be read: " + read_error;
                completion.summary = completion.status;
                return completion;
            }
            StringWiper wipe_previous{*previous_text};
            if (token.stop_requested()) {
                completion.cancelled = true;
                completion.status = "Comparison cancelled before reading the current file.";
                completion.summary = completion.status;
                return completion;
            }
            publish_progress(0.48, "Reading current OpenAPI file: " + current_name);
            auto current_text = read_openapi_file(current, token, read_error);
            if (!current_text.has_value()) {
                completion.cancelled = token.stop_requested();
                completion.status = completion.cancelled ? "Comparison cancelled while reading the current file."
                                                         : "Current file could not be read: " + read_error;
                completion.summary = completion.status;
                return completion;
            }
            StringWiper wipe_current{*current_text};
            publish_progress(0.72, "Comparing bounded OpenAPI structures locally");
            auto diff = openapi::diff_openapi_contracts(*previous_text, *current_text, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&diff)) {
                completion.cancelled = error->code == nudglet::OperationErrorCode::cancelled || token.stop_requested();
                completion.status = completion.cancelled
                    ? "Comparison cancelled; no partial contract report was retained."
                    : "The selected documents could not be compared: " + safe_display(error->message, 512U);
                completion.summary = completion.status;
                return completion;
            }
            auto report = std::get<openapi::OpenApiContractDiffReport>(std::move(diff));
            completion.success = true;
            completion.summary = make_summary(previous, current, report);
            completion.status = report.breaking_change_count != 0U
                ? "Comparison complete. Breaking changes were detected; review the filtered change list."
                : report.changes_truncated
                    ? "Comparison complete with truncated change coverage; review the report limits."
                    : "Comparison complete within the parser's supported structural scope.";
            completion.report = std::move(report);
            publish_progress(1.0, "OpenAPI comparison finished");
            return completion;
        });
    }

    template <typename Work> void launch(Work work) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
            progress_fraction_ = 0.0;
            progress_stage_ = "Starting local comparison";
        }
        busy_ = true;
        set_controls(false);
        cancel_button_->activate();
        progress_->value(0.0F);
        worker_ = std::jthread([this, work = std::move(work)](std::stop_token token) mutable {
            Completion completion;
            try {
                completion = work(token);
            } catch (const std::exception&) {
                completion.status = "Comparison failed safely; no report was retained.";
                completion.summary = completion.status;
            } catch (...) {
                completion.status = "Comparison failed with an unknown safe diagnostic.";
                completion.summary = completion.status;
            }
            if (completion.summary.size() > kMaximumSummaryBytes) {
                completion.summary.resize(kMaximumSummaryBytes);
            }
            {
                std::lock_guard lock(mutex_);
                completion_ = std::move(completion);
            }
        });
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    void publish_progress(double fraction, std::string_view stage) {
        std::lock_guard lock(mutex_);
        progress_fraction_ = std::clamp(fraction, 0.0, 1.0);
        progress_stage_ = safe_display(stage, 512U);
    }

    void apply_completion(Completion completion) {
        set_status(completion.status);
        if (!completion.success || !completion.report.has_value()) {
            clear_report(completion.summary.empty() ? completion.status : completion.summary);
            set_status(completion.status);
            return;
        }
        report_ = std::move(completion.report);
        summary_->copy_label(safe_display(completion.summary, kMaximumSummaryBytes).c_str());
        page_index_ = 0U;
        refresh_changes();
        set_status(completion.status);
        progress_->value(100.0F);
    }

    void rebuild_visible_changes() {
        visible_changes_.clear();
        if (!report_.has_value()) return;
        const auto filter = filter_from_choice(*filter_);
        for (std::size_t index = 0U; index < report_->changes.size(); ++index) {
            if (matches_filter(report_->changes[index], filter)) visible_changes_.push_back(index);
        }
    }

    void update_navigation() {
        if (visible_changes_.empty()) {
            previous_page_->deactivate();
            next_page_->deactivate();
            page_label_->copy_label(report_.has_value() ? "No matching changes" : "No report loaded");
            return;
        }
        const auto pages = (visible_changes_.size() + kRowsPerPage - 1U) / kRowsPerPage;
        const std::string label = "Page " + std::to_string(page_index_ + 1U) + " of " +
                                  std::to_string(pages) + " — " + std::to_string(visible_changes_.size()) +
                                  " change(s)";
        page_label_->copy_label(label.c_str());
        if (page_index_ == 0U) previous_page_->deactivate(); else previous_page_->activate();
        if (page_index_ + 1U >= pages) next_page_->deactivate(); else next_page_->activate();
    }

    void refresh_changes() {
        rebuild_visible_changes();
        changes_->clear();
        const auto start = page_index_ * kRowsPerPage;
        const auto end = std::min(visible_changes_.size(), start + kRowsPerPage);
        for (std::size_t index = start; index < end; ++index) {
            const auto& change = report_->changes[visible_changes_[index]];
            const auto row = "[" + std::string(openapi::to_string(change.severity)) + " · " +
                             std::string(openapi::to_string(change.kind)) + "] " +
                             safe_display(change.location, 512U);
            changes_->add(safe_display(row, 1'024U).c_str());
        }
        update_navigation();
    }

    void show_selected_detail() {
        if (!report_.has_value()) return;
        const int selected = changes_->value();
        if (selected <= 0) return;
        const auto visible_index = page_index_ * kRowsPerPage + static_cast<std::size_t>(selected - 1);
        if (visible_index >= visible_changes_.size()) return;
        const auto& change = report_->changes[visible_changes_[visible_index]];
        std::string details = "Classification: " + std::string(openapi::to_string(change.severity)) +
                              "\nChange kind: " + std::string(openapi::to_string(change.kind)) +
                              "\nLocation: " + safe_display(change.location, 2'048U) +
                              "\n\nImpact: " + safe_display(change.message, 2'048U) +
                              "\n\nThis is a structural compatibility classification from the supported comparison rules. "
                              "Schema values and credentials are omitted; external references are not fetched.";
        detail_->value(safe_display(details, kMaximumDetailBytes).c_str());
    }

    void clear_report(std::string_view message) {
        if (report_.has_value()) wipe_report(*report_);
        report_.reset();
        visible_changes_.clear();
        page_index_ = 0U;
        changes_->clear();
        summary_->copy_label(safe_display(message, kMaximumSummaryBytes).c_str());
        detail_->value("No changes are displayed.");
        progress_->value(0.0F);
        update_navigation();
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_previous: choose_file(true); break;
        case Action::choose_current: choose_file(false); break;
        case Action::compare: compare(); break;
        case Action::cancel:
            if (worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested. Bounded reading and comparison stop at parser safe points.");
            }
            break;
        case Action::clear:
            clear_report("Report cleared. Selected paths remain available for another comparison.");
            set_status("Report cleared from workspace memory; source files were not changed.");
            set_controls(true);
            break;
        case Action::previous_page:
            if (page_index_ > 0U) {
                --page_index_;
                detail_->value("Select a change on this page to review its details.");
            }
            refresh_changes();
            break;
        case Action::next_page:
            if ((page_index_ + 1U) * kRowsPerPage < visible_changes_.size()) {
                ++page_index_;
                detail_->value("Select a change on this page to review its details.");
            }
            refresh_changes();
            break;
        }
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Input* previous_path_{};
    Fl_Input* current_path_{};
    Fl_Button* choose_previous_{};
    Fl_Button* choose_current_{};
    Fl_Button* compare_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* previous_page_{};
    Fl_Button* next_page_{};
    Fl_Choice* filter_{};
    Fl_Hold_Browser* changes_{};
    Fl_Multiline_Output* detail_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Box* page_label_{};
    Fl_Progress* progress_{};
    std::vector<ActionContext*> contexts_;
    std::optional<openapi::OpenApiContractDiffReport> report_;
    std::vector<std::size_t> visible_changes_;
    std::size_t page_index_{};
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    double progress_fraction_{};
    std::string progress_stage_;
    bool busy_{};
};

OpenApiContractDiffWorkspace::OpenApiContractDiffWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

OpenApiContractDiffWorkspace::~OpenApiContractDiffWorkspace() = default;

} // namespace nudglet::desktop
