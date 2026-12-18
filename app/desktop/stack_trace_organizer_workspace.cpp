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

#include "stack_trace_organizer_workspace.h"

#include "nudglet/diagnostics/stack_trace_organizer.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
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

#if defined(_WIN32)
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

namespace traces = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kChunkBytes = 64U << 10U;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kRowsPerPage = 40U;
constexpr std::size_t kMaximumDisplayBytes = 32U << 10U;
constexpr std::size_t kMaximumRowBytes = 700U;
constexpr std::size_t kMaximumReportBytes = traces::kStackTraceOrganizerMaximumReportBytes;

enum class Action { choose_files, clear_files, organize, cancel, previous_page, next_page };
enum class Section : int { reports = 0, exact_groups, similar_links, similar_clusters, common_locations, findings };
struct ActionContext { void* owner{}; Action action{}; };

struct Completion {
    std::optional<traces::StackTraceOrganizerReport> report;
    std::optional<nudglet::OperationError> error;
    std::vector<std::string> source_labels;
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
    // Mounted remote filesystems cannot be identified portably on POSIX.
    (void)path;
    return false;
#endif
}

[[nodiscard]] nudglet::OperationError read_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return make_error(code, std::move(message));
}

[[nodiscard]] std::variant<std::string, nudglet::OperationError>
read_bounded_report(const std::filesystem::path& path, std::size_t maximum_bytes,
                    std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return read_error(nudglet::OperationErrorCode::cancelled, "Crash-report loading was canceled.");
    }
    if (is_remote_path(path)) {
        return read_error(nudglet::OperationErrorCode::unsupported,
                          "Choose a local crash-report file. Windows network paths are not accepted.");
    }
    const std::string size_limit_message = maximum_bytes < kMaximumReportBytes
        ? "Selected reports exceed the remaining 4 MiB total-input allowance."
        : "A report exceeds the 512 KiB per-report desktop limit.";
    std::array<char, kChunkBytes> buffer{};
    std::string contents;
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        const auto error = code == ERROR_ACCESS_DENIED ? nudglet::OperationErrorCode::permission_denied
            : code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND ? nudglet::OperationErrorCode::not_found
                                                                            : nudglet::OperationErrorCode::io_error;
        return read_error(error, "A selected report could not be opened as a regular local file.");
    }
    FILE_ATTRIBUTE_TAG_INFO tag_info{};
    LARGE_INTEGER initial_size{};
    const bool metadata_ok = GetFileInformationByHandleEx(file, FileAttributeTagInfo, &tag_info,
                                                           sizeof(tag_info)) != 0 &&
                             GetFileSizeEx(file, &initial_size) != 0;
    if (!metadata_ok || (tag_info.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0U ||
        initial_size.QuadPart < 0) {
        CloseHandle(file);
        return read_error(nudglet::OperationErrorCode::invalid_input,
                          "Choose regular local crash-report files, not links, directories, or special files.");
    }
    if (static_cast<unsigned long long>(initial_size.QuadPart) > maximum_bytes) {
        CloseHandle(file);
        return read_error(nudglet::OperationErrorCode::invalid_input, size_limit_message);
    }
    contents.reserve(static_cast<std::size_t>(initial_size.QuadPart));
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            return read_error(nudglet::OperationErrorCode::cancelled, "Crash-report loading was canceled.");
        }
        const std::size_t remaining = maximum_bytes - contents.size();
        const std::size_t request_size = std::min(buffer.size(), remaining + (remaining < buffer.size() ? 1U : 0U));
        if (request_size == 0U) break;
        DWORD received{};
        if (ReadFile(file, buffer.data(), static_cast<DWORD>(request_size), &received, nullptr) == 0) {
            CloseHandle(file);
            return read_error(nudglet::OperationErrorCode::io_error, "A selected report could not be read completely.");
        }
        if (received == 0U) break;
        if (static_cast<std::size_t>(received) > remaining) {
            CloseHandle(file);
            return read_error(nudglet::OperationErrorCode::invalid_input,
                              "A selected report grew beyond its remaining bounded input allowance while being read.");
        }
        contents.append(buffer.data(), static_cast<std::size_t>(received));
    }
    LARGE_INTEGER final_size{};
    const bool final_size_ok = GetFileSizeEx(file, &final_size) != 0;
    CloseHandle(file);
    if (!final_size_ok || final_size.QuadPart < 0 ||
        static_cast<unsigned long long>(final_size.QuadPart) != contents.size() ||
        contents.size() != static_cast<std::size_t>(initial_size.QuadPart)) {
        return read_error(nudglet::OperationErrorCode::io_error, "A selected report changed size while being read.");
    }
#else
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int file = ::open(path.c_str(), flags);
    if (file < 0) {
        const int code = errno;
        const auto error = code == EACCES ? nudglet::OperationErrorCode::permission_denied
            : code == ENOENT ? nudglet::OperationErrorCode::not_found
            : code == ELOOP ? nudglet::OperationErrorCode::invalid_input
                            : nudglet::OperationErrorCode::io_error;
        return read_error(error, "A selected report could not be opened as a regular local file.");
    }
    struct stat before{};
    if (::fstat(file, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size < 0) {
        ::close(file);
        return read_error(nudglet::OperationErrorCode::invalid_input,
                          "Choose regular local crash-report files, not links, directories, or special files.");
    }
    if (static_cast<unsigned long long>(before.st_size) > maximum_bytes) {
        ::close(file);
        return read_error(nudglet::OperationErrorCode::invalid_input, size_limit_message);
    }
    contents.reserve(static_cast<std::size_t>(before.st_size));
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(file);
            return read_error(nudglet::OperationErrorCode::cancelled, "Crash-report loading was canceled.");
        }
        const std::size_t remaining = maximum_bytes - contents.size();
        const std::size_t request_size = std::min(buffer.size(), remaining + (remaining < buffer.size() ? 1U : 0U));
        if (request_size == 0U) break;
        const auto received = ::read(file, buffer.data(), request_size);
        if (received < 0 && errno == EINTR) continue;
        if (received < 0) {
            ::close(file);
            return read_error(nudglet::OperationErrorCode::io_error, "A selected report could not be read completely.");
        }
        if (received == 0) break;
        if (static_cast<std::size_t>(received) > remaining) {
            ::close(file);
            return read_error(nudglet::OperationErrorCode::invalid_input,
                              "A selected report grew beyond its remaining bounded input allowance while being read.");
        }
        contents.append(buffer.data(), static_cast<std::size_t>(received));
    }
    struct stat after{};
    const bool stat_ok = ::fstat(file, &after) == 0;
    ::close(file);
    if (!stat_ok || after.st_size < 0 || static_cast<unsigned long long>(after.st_size) != contents.size() ||
        contents.size() != static_cast<std::size_t>(before.st_size)) {
        return read_error(nudglet::OperationErrorCode::io_error, "A selected report changed size while being read.");
    }
#endif
    if (cancellation.stop_requested()) {
        return read_error(nudglet::OperationErrorCode::cancelled, "Crash-report loading was canceled.");
    }
    return contents;
}

[[nodiscard]] bool parse_bounded_integer(const Fl_Int_Input& input, std::size_t minimum,
                                        std::size_t maximum, std::size_t& output) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::size_t value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value < minimum || value > maximum) return false;
    output = value;
    return true;
}

[[nodiscard]] bool valid_utf8_sequence(std::string_view text, std::size_t offset,
                                       std::size_t& length, std::uint32_t& codepoint) noexcept {
    const auto first = static_cast<unsigned char>(text[offset]);
    if (first < 0x80U) { length = 1U; codepoint = first; return true; }
    if (first >= 0xc2U && first <= 0xdfU) { length = 2U; codepoint = first & 0x1fU; }
    else if (first >= 0xe0U && first <= 0xefU) { length = 3U; codepoint = first & 0x0fU; }
    else if (first >= 0xf0U && first <= 0xf4U) { length = 4U; codepoint = first & 0x07U; }
    else { length = 0U; codepoint = 0U; return false; }
    if (length > text.size() - offset) return false;
    for (std::size_t index = 1U; index < length; ++index) {
        const auto byte = static_cast<unsigned char>(text[offset + index]);
        if ((byte & 0xc0U) != 0x80U) return false;
        codepoint = (codepoint << 6U) | (byte & 0x3fU);
    }
    if ((length == 3U && codepoint < 0x800U) || (length == 4U && codepoint < 0x10000U) ||
        (codepoint >= 0xd800U && codepoint <= 0xdfffU) || codepoint > 0x10ffffU) return false;
    return true;
}

[[nodiscard]] std::string safe_display(std::string_view text, std::size_t maximum = kMaximumDisplayBytes) {
    static constexpr char hex[] = "0123456789ABCDEF";
    struct HiddenSequence { std::string_view bytes; std::string_view escaped; };
    static constexpr std::array<HiddenSequence, 33U> hidden_sequences{{
        {"\xC2\xAD", "\\u00AD"}, {"\xCD\x8F", "\\u034F"}, {"\xD8\x9C", "\\u061C"},
        {"\xE1\x85\x9F", "\\u115F"}, {"\xE1\x85\xA0", "\\u1160"},
        {"\xE1\x9E\xB4", "\\u17B4"}, {"\xE1\x9E\xB5", "\\u17B5"},
        {"\xE1\xA0\x8B", "\\u180B"}, {"\xE1\xA0\x8C", "\\u180C"},
        {"\xE1\xA0\x8D", "\\u180D"}, {"\xE1\xA0\x8E", "\\u180E"},
        {"\xE1\xA0\x8F", "\\u180F"}, {"\xE2\x80\x8B", "\\u200B"},
        {"\xE2\x80\x8C", "\\u200C"}, {"\xE2\x80\x8D", "\\u200D"},
        {"\xE2\x80\x8E", "\\u200E"}, {"\xE2\x80\x8F", "\\u200F"},
        {"\xE2\x80\xA8", "\\u2028"}, {"\xE2\x80\xA9", "\\u2029"},
        {"\xE2\x80\xAA", "\\u202A"}, {"\xE2\x80\xAB", "\\u202B"},
        {"\xE2\x80\xAC", "\\u202C"}, {"\xE2\x80\xAD", "\\u202D"},
        {"\xE2\x80\xAE", "\\u202E"}, {"\xE2\x81\xA0", "\\u2060"},
        {"\xE2\x81\xA1", "\\u2061"}, {"\xE2\x81\xA2", "\\u2062"},
        {"\xE2\x81\xA3", "\\u2063"}, {"\xE2\x81\xA4", "\\u2064"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
    }};
    std::string result;
    result.reserve(std::min(text.size() + 16U, maximum));
    for (std::size_t offset = 0U; offset < text.size() && result.size() < maximum;) {
        bool hidden = false;
        for (const auto& sequence : hidden_sequences) {
            if (sequence.bytes.size() <= text.size() - offset &&
                text.substr(offset, sequence.bytes.size()) == sequence.bytes) {
                result.append(sequence.escaped);
                offset += sequence.bytes.size();
                hidden = true;
                break;
            }
        }
        if (hidden) continue;
        std::size_t length{};
        std::uint32_t codepoint{};
        if (!valid_utf8_sequence(text, offset, length, codepoint)) {
            const auto byte = static_cast<unsigned char>(text[offset++]);
            result.append("\\x").push_back(hex[byte >> 4U]);
            result.push_back(hex[byte & 0x0fU]);
            continue;
        }
        if (codepoint < 0x20U || (codepoint >= 0x7fU && codepoint <= 0x9fU) || codepoint == '@') {
            for (std::size_t index = 0U; index < length; ++index) {
                const auto byte = static_cast<unsigned char>(text[offset + index]);
                result.append("\\x").push_back(hex[byte >> 4U]);
                result.push_back(hex[byte & 0x0fU]);
            }
        } else {
            result.append(text.substr(offset, length));
        }
        offset += length;
    }
    if (result.size() >= maximum && text.size() > result.size()) result.append("...");
    return result;
}

[[nodiscard]] std::string source_path_display(std::string_view path) {
    const auto safe = safe_display(path, 4096U);
    const auto slash = safe.find_last_of("/\\");
    std::string folded = safe;
    std::transform(folded.begin(), folded.end(), folded.begin(), [](unsigned char value) {
        return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : static_cast<char>(value);
    });
    const bool drive_path = safe.size() >= 2U &&
        ((safe[0] >= 'A' && safe[0] <= 'Z') || (safe[0] >= 'a' && safe[0] <= 'z')) && safe[1] == ':' &&
        (safe.size() == 2U || safe[2] == '/' || safe[2] == '\\');
    const bool home_like = folded.starts_with("users/") || folded.starts_with("home/") ||
        folded.find("/users/") != std::string::npos || folded.find("/home/") != std::string::npos;
    const bool absolute = drive_path || (!safe.empty() && (safe.front() == '/' || safe.front() == '~')) ||
                          safe.starts_with("//") || safe.find("://") != std::string::npos ||
                          folded.starts_with("file:") || home_like;
    if (absolute) return "…/" + (slash == std::string::npos ? safe : safe.substr(slash + 1U));
    return safe;
}

[[nodiscard]] std::string truncate_utf8(std::string value, std::size_t maximum) {
    if (value.size() <= maximum) return value;
    std::size_t end = maximum > 3U ? maximum - 3U : 0U;
    while (end > 0U && end < value.size() &&
           (static_cast<unsigned char>(value[end]) & 0xc0U) == 0x80U) --end;
    value.resize(end);
    value.append("...");
    return value;
}

[[nodiscard]] std::string truncate_row(std::string value) {
    return truncate_utf8(std::move(value), kMaximumRowBytes);
}

void make_caption(int x, int y, int width, const char* text) {
    auto* caption = new Fl_Box(x, y, width, 20, text);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(11);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 30, label);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

} // namespace

class StackTraceOrganizerWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) { worker_.request_stop(); worker_.join(); }
        parent_->remove(page_);
        delete page_;
    }

private:
    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_completion();
        if (self->busy_) Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
    }

    static void input_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) {
            self->clear_report();
            self->set_status("Pasted report or similarity settings changed. Organize again to refresh results.");
        }
    }

    static void section_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) { self->page_index_ = 0U; self->render_rows(); }
    }

    static void row_selection_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_detail();
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void build_ui() {
        const int x = parent_->x(), y = parent_->y(), width = parent_->w(), height = parent_->h();
        const int left = x + 14, full = std::max(140, width - 28);
        const int content_y = y + 69;
        const int content_height = std::max(180, height - 142);

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Stack Trace Organizer");
        page_->begin();
        auto* intro = new Fl_Box(left, y + 8, full, 52,
            "Group crash reports, compare frame prefixes, and find shared source locations. Raw lines are not displayed. Previews use likely-credential scrubbing; review them before sharing because redaction is not exhaustive.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        content_tabs_ = new Fl_Tabs(left, content_y, full, content_height);
        content_tabs_->begin();
        input_page_ = new Fl_Group(left, content_y + 24, full, content_height - 24, "Inputs");
        input_page_->begin();
        choose_files_button_ = make_button(left + 10, content_y + 31, 154, "Choose report files…");
        clear_files_button_ = make_button(left + 174, content_y + 31, 104, "Clear files");
        file_count_ = new Fl_Box(left + 290, content_y + 31, std::max(120, full - 310), 30,
                                 "No local reports selected. File names stay hidden.");
        file_count_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        file_count_->labelsize(11);
        file_list_ = new Fl_Browser(left + 10, content_y + 66, full - 20, 66);
        file_list_->type(FL_HOLD_BROWSER);
        file_list_->textsize(11);

        make_caption(left + 10, content_y + 139, full - 20,
                     "Optional pasted crash report (one report; up to 512 KiB; combined input cap is 4 MiB)");
        pasted_report_ = new Fl_Multiline_Input(left + 10, content_y + 161, full - 20,
                                                 std::max(90, content_height - 277));
        pasted_report_->maximum_size(static_cast<int>(traces::kStackTraceOrganizerMaximumReportBytes));
        pasted_report_->textsize(11);
        pasted_report_->wrap(1);
        pasted_report_->when(FL_WHEN_CHANGED);
        pasted_report_->callback(input_changed_callback, this);

        make_caption(left + 10, content_y + content_height - 95, 160, "Minimum similarity percent");
        similarity_percent_ = new Fl_Int_Input(left + 174, content_y + content_height - 95, 60, 26);
        similarity_percent_->maximum_size(3);
        similarity_percent_->value("60");
        make_caption(left + 246, content_y + content_height - 95, 210, "Common ordered frame prefix");
        common_prefix_ = new Fl_Int_Input(left + 456, content_y + content_height - 95, 60, 26);
        common_prefix_->maximum_size(3);
        common_prefix_->value("2");
        make_caption(left + 530, content_y + content_height - 95, std::max(120, full - 540),
                     "Similarity ignores source line and column numbers");
        input_page_->end();

        results_page_ = new Fl_Group(left, content_y + 24, full, content_height - 24, "Results");
        results_page_->begin();
        summary_ = new Fl_Multiline_Output(left + 10, content_y + 31, full - 20, 64,
                                           "Organization summary and coverage");
        summary_->align(FL_ALIGN_TOP_LEFT);
        summary_->value("No complete stack-trace organization report is available.");
        section_choice_ = new Fl_Choice(left + 10, content_y + 102, std::min(260, full - 20), 28,
                                        "Review section");
        section_choice_->align(FL_ALIGN_LEFT);
        section_choice_->add("Parsed reports");
        section_choice_->add("Exact failure groups");
        section_choice_->add("Similar trace links");
        section_choice_->add("Similar trace clusters");
        section_choice_->add("Common source locations");
        section_choice_->add("Coverage findings");
        section_choice_->value(static_cast<int>(Section::reports));
        section_choice_->callback(section_changed_callback, this);
        const int rows_y = content_y + 136;
        const int detail_height = 86;
        rows_ = new Fl_Browser(left + 10, rows_y, full - 20,
                               std::max(80, content_height - 246 - detail_height));
        rows_->type(FL_HOLD_BROWSER);
        rows_->textsize(11);
        rows_->callback(row_selection_callback, this);
        make_caption(left + 10, rows_y + rows_->h() + 3, full - 20, "Selected result details");
        detail_ = new Fl_Multiline_Output(left + 10, rows_y + rows_->h() + 24,
                                          full - 20, detail_height);
        detail_->align(FL_ALIGN_TOP_LEFT);
        detail_->value("Select a report, group, similarity link, common location, or finding.");
        previous_button_ = make_button(left + 10, content_y + content_height - 36, 92, "Previous");
        next_button_ = make_button(left + 112, content_y + content_height - 36, 92, "Next");
        page_status_ = new Fl_Box(left + 214, content_y + content_height - 36,
                                  std::max(120, full - 234), 30, "No results to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        page_status_->labelsize(11);
        previous_button_->deactivate(); next_button_->deactivate();
        results_page_->end();
        content_tabs_->end();

        organize_button_ = make_button(left + 10, y + height - 60, 166, "Organize reports", true);
        cancel_button_ = make_button(left + 186, y + height - 60, 92, "Cancel");
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 288, y + height - 62, std::max(120, full - 288), 36,
            "Bounded input: 128 reports, 4 MiB total, 512 KiB each. No source text is written.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(10);
        page_->end();
        parent_->end();

        bind(choose_files_button_, Action::choose_files, 0U);
        bind(clear_files_button_, Action::clear_files, 1U);
        bind(organize_button_, Action::organize, 2U);
        bind(cancel_button_, Action::cancel, 3U);
        bind(previous_button_, Action::previous_page, 4U);
        bind(next_button_, Action::next_page, 5U);
        similarity_percent_->when(FL_WHEN_CHANGED);
        similarity_percent_->callback(input_changed_callback, this);
        common_prefix_->when(FL_WHEN_CHANGED);
        common_prefix_->callback(input_changed_callback, this);
    }

    void set_status(std::string_view message) {
        const auto safe = safe_display(message, 2048U);
        status_->copy_label(safe.c_str());
    }

    void update_file_list() {
        file_list_->clear();
        for (std::size_t index = 0U; index < file_paths_.size(); ++index) {
            const auto line = "Selected report " + std::to_string(index + 1U) + " (name and directory hidden)";
            file_list_->add(line.c_str());
        }
        file_count_->copy_label(file_paths_.empty()
            ? "No local reports selected. File names stay hidden."
            : (std::to_string(file_paths_.size()) + " local report file(s) selected; names stay hidden.").c_str());
    }

    void clear_report() {
        report_.reset();
        source_labels_.clear();
        page_index_ = 0U;
        rows_->clear();
        summary_->value("No complete stack-trace organization report is available.");
        detail_->value("Select a report, group, similarity link, common location, or finding.");
        page_status_->copy_label("No results to review.");
        update_paging();
    }

    void choose_files() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose local UTF-8 crash report files");
        chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
        chooser.options(0);
        chooser.filter("Crash reports and logs\t*.{txt,log,crash,trace,out}\nAll files\t*");
        const int result = chooser.show();
        if (result != 0) {
            if (chooser.errmsg() != nullptr) set_status("The native file picker could not be opened.");
            return;
        }
        const int count = chooser.count();
        if (count < 0) {
            set_status("The native file picker returned an invalid selection count.");
            return;
        }
        const bool has_pasted = pasted_report_->value() != nullptr && pasted_report_->value()[0] != '\0';
        const auto total = static_cast<std::size_t>(count) + static_cast<std::size_t>(has_pasted);
        if (total > traces::kStackTraceOrganizerMaximumReports) {
            set_status("Selected files plus pasted text exceed the 128-report limit.");
            return;
        }
        std::vector<std::filesystem::path> selected;
        selected.reserve(static_cast<std::size_t>(count));
        for (int index = 0; index < count; ++index) {
            const char* raw = chooser.filename(index);
            if (raw == nullptr || raw[0] == '\0') continue;
            const std::string value(raw);
            if (value.size() > kMaximumPathBytes) {
                set_status("A selected path exceeds the 16 KiB desktop path limit.");
                return;
            }
            try {
                auto path = std::filesystem::u8path(value);
                if (is_remote_path(path)) {
                    set_status("Choose local files. Windows network paths are not accepted.");
                    return;
                }
                selected.push_back(std::move(path));
            } catch (const std::exception&) {
                set_status("A selected path could not be represented as UTF-8.");
                return;
            }
        }
        file_paths_ = std::move(selected);
        clear_report();
        update_file_list();
        set_status("Selected files will be read locally. Names and raw report lines stay out of results.");
    }

    void clear_files() {
        if (busy_) return;
        file_paths_.clear();
        clear_report();
        update_file_list();
        set_status("Selected files were cleared. Pasted report text was kept.");
    }

    [[nodiscard]] std::optional<traces::StackTraceOrganizerOptions>
    collect_options(std::string& error) const {
        traces::StackTraceOrganizerOptions options;
        if (!parse_bounded_integer(*similarity_percent_, 1U, 100U, options.minimum_similarity_percent)) {
            error = "Minimum similarity must be from 1 to 100 percent.";
            return std::nullopt;
        }
        if (!parse_bounded_integer(*common_prefix_, 1U, traces::kStackTraceOrganizerMaximumFramesPerReport,
                                   options.minimum_common_frame_prefix)) {
            error = "Common frame prefix must be from 1 to 256 frames.";
            return std::nullopt;
        }
        return options;
    }

    void start_organization() {
        if (busy_) return;
        const char* raw_pasted = pasted_report_->value();
        std::string pasted = raw_pasted == nullptr ? std::string{} : std::string(raw_pasted);
        if (pasted.size() > traces::kStackTraceOrganizerMaximumReportBytes) {
            set_status("Pasted report exceeds the 512 KiB per-report limit.");
            return;
        }
        if (file_paths_.empty() && pasted.empty()) {
            set_status("Choose at least one local report file or paste one crash report.");
            return;
        }
        const std::size_t report_count = file_paths_.size() + static_cast<std::size_t>(!pasted.empty());
        if (report_count > traces::kStackTraceOrganizerMaximumReports) {
            set_status("Selected files plus pasted text exceed the 128-report limit.");
            return;
        }
        std::string option_error;
        auto options = collect_options(option_error);
        if (!options) { set_status(option_error); return; }
        last_similarity_percent_ = options->minimum_similarity_percent;
        last_common_prefix_ = options->minimum_common_frame_prefix;
        const auto paths = file_paths_;
        clear_report();
        summary_->value("Organization is running. No partial results are shown.");
        content_tabs_->value(results_page_);
        set_busy(true);
        set_status("Reading selected reports and organizing locally. Cancellation is available.");
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        try {
            worker_ = std::jthread([this, paths, pasted = std::move(pasted), options = std::move(*options), token]
                                   (std::stop_token thread_stop) mutable {
                Completion completion;
                try {
                    std::vector<std::string> report_texts;
                    report_texts.reserve(paths.size() + static_cast<std::size_t>(!pasted.empty()));
                    completion.source_labels.reserve(report_texts.capacity());
                    std::size_t total_bytes{};
                    for (std::size_t index = 0U; index < paths.size(); ++index) {
                        const std::size_t remaining = traces::kStackTraceOrganizerMaximumTotalInputBytes - total_bytes;
                        const std::size_t maximum = std::min(traces::kStackTraceOrganizerMaximumReportBytes, remaining);
                        auto read = read_bounded_report(paths[index], maximum, token);
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&read)) {
                            completion.error = *failure;
                            break;
                        }
                        auto& text = std::get<std::string>(read);
                        total_bytes += text.size();
                        report_texts.push_back(std::move(text));
                        completion.source_labels.push_back("Report " + std::to_string(index + 1U));
                    }
                    if (!completion.error && !pasted.empty()) {
                        if (pasted.size() > traces::kStackTraceOrganizerMaximumTotalInputBytes - total_bytes) {
                            completion.error = make_error(nudglet::OperationErrorCode::invalid_input,
                                "Selected files plus pasted text exceed the 4 MiB total-input limit.");
                        } else {
                            total_bytes += pasted.size();
                            report_texts.push_back(std::move(pasted));
                            completion.source_labels.push_back("Pasted report");
                        }
                    }
                    if (!completion.error && !token.stop_requested()) {
                        std::vector<std::string_view> inputs;
                        inputs.reserve(report_texts.size());
                        for (const auto& text : report_texts) inputs.emplace_back(text);
                        auto result = traces::organize_stack_traces(inputs, options, token);
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&result)) {
                            completion.error = *failure;
                        } else {
                            completion.report = std::get<traces::StackTraceOrganizerReport>(std::move(result));
                        }
                    }
                } catch (const std::exception&) {
                    completion.report.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "Stack-trace organization stopped after a local processing error.");
                } catch (...) {
                    completion.report.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "Stack-trace organization stopped after a local processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                  "Stack-trace organization was canceled. No partial report is shown.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
            Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local stack-trace worker could not be started.");
            summary_->value("No result is available because the worker could not start.");
        }
    }

    void set_busy(bool busy) {
        busy_ = busy;
        choose_files_button_->activate(); clear_files_button_->activate();
        pasted_report_->activate(); similarity_percent_->activate(); common_prefix_->activate();
        organize_button_->activate();
        if (busy) {
            choose_files_button_->deactivate(); clear_files_button_->deactivate();
            pasted_report_->deactivate(); similarity_percent_->deactivate(); common_prefix_->deactivate();
            organize_button_->deactivate(); cancel_button_->activate();
            section_choice_->deactivate(); rows_->deactivate(); previous_button_->deactivate(); next_button_->deactivate();
        } else {
            cancel_button_->deactivate(); section_choice_->activate(); rows_->activate(); update_paging();
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_files: choose_files(); break;
        case Action::clear_files: clear_files(); break;
        case Action::organize: start_organization(); break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The bounded current read or analysis step may finish first.");
            }
            break;
        case Action::previous_page:
            if (!busy_ && page_index_ > 0U) { --page_index_; render_rows(); }
            break;
        case Action::next_page:
            if (!busy_ && page_index_ + 1U < page_count()) { ++page_index_; render_rows(); }
            break;
        }
    }

    [[nodiscard]] Section section() const noexcept {
        const int value = section_choice_->value();
        return value >= 0 && value <= static_cast<int>(Section::findings)
            ? static_cast<Section>(value) : Section::reports;
    }

    [[nodiscard]] std::size_t section_count(Section value) const noexcept {
        if (!report_) return 0U;
        switch (value) {
        case Section::reports: return report_->reports.size();
        case Section::exact_groups: return report_->identical_failure_groups.size();
        case Section::similar_links: return report_->similar_trace_links.size();
        case Section::similar_clusters: return report_->similar_trace_clusters.size();
        case Section::common_locations: return report_->common_source_locations.size();
        case Section::findings: return report_->findings.size();
        }
        return 0U;
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        const auto count = section_count(section());
        return count == 0U ? 0U : (count + kRowsPerPage - 1U) / kRowsPerPage;
    }

    void update_paging() {
        const auto pages = page_count();
        if (busy_ || pages == 0U) {
            previous_button_->deactivate(); next_button_->deactivate();
            page_status_->copy_label("No results in this section.");
            return;
        }
        if (page_index_ == 0U) previous_button_->deactivate(); else previous_button_->activate();
        if (page_index_ + 1U >= pages) next_button_->deactivate(); else next_button_->activate();
        const auto count = section_count(section());
        const auto first = page_index_ * kRowsPerPage + 1U;
        const auto last = std::min(count, first + kRowsPerPage - 1U);
        page_status_->copy_label(("Showing " + std::to_string(first) + "–" + std::to_string(last) +
                                  " of " + std::to_string(count)).c_str());
    }

    [[nodiscard]] std::string source_label(std::size_t index) const {
        if (index >= source_labels_.size()) return "Report " + std::to_string(index + 1U);
        return source_labels_[index];
    }

    [[nodiscard]] std::string row_text(Section value, std::size_t index) const {
        if (!report_) return {};
        switch (value) {
        case Section::reports: {
            const auto& item = report_->reports[index];
            std::string row = "#" + std::to_string(index + 1U) + "  " + source_label(index) +
                "  " + std::to_string(item.input_bytes) + " bytes  " +
                std::to_string(item.frames.size()) + " frame(s)  " +
                std::to_string(item.exception_chain.size()) + " exception(s)";
            if (item.failure_group_id) row.append("  group #").append(std::to_string(*item.failure_group_id + 1U));
            if (item.frames_truncated || item.exceptions_truncated || item.lines_truncated)
                row.append("  [preview truncated]");
            return truncate_row(safe_display(row, 2048U));
        }
        case Section::exact_groups: {
            const auto& item = report_->identical_failure_groups[index];
            return "Group #" + std::to_string(item.group_id + 1U) + "  " +
                std::to_string(item.report_indices.size()) + " report(s)  " +
                std::to_string(item.exact_duplicate_count) + " exact duplicate(s)";
        }
        case Section::similar_links: {
            const auto& item = report_->similar_trace_links[index];
            return "Group #" + std::to_string(item.first_failure_group_id + 1U) + " ↔ Group #" +
                std::to_string(item.second_failure_group_id + 1U) + "  " +
                std::to_string(item.similarity_percent) + "%  " +
                std::to_string(item.common_frame_prefix_count) + " shared leading frame(s)";
        }
        case Section::similar_clusters: {
            const auto& item = report_->similar_trace_clusters[index];
            return "Cluster #" + std::to_string(item.cluster_id + 1U) + "  " +
                std::to_string(item.failure_group_ids.size()) + " failure group(s)";
        }
        case Section::common_locations: {
            const auto& item = report_->common_source_locations[index];
            std::string row = source_path_display(item.source_path);
            if (item.line_number) row.append(":").append(std::to_string(*item.line_number));
            row.append("  ").append(std::to_string(item.report_indices.size())).append(" report(s)");
            return truncate_row(safe_display(row, 2048U));
        }
        case Section::findings: {
            const auto& item = report_->findings[index];
            return "#" + std::to_string(index + 1U) + "  " +
                std::string(traces::to_string(item.kind)) + "  " + source_label(item.report_index) +
                "  line " + std::to_string(item.line_number) + "  byte " +
                std::to_string(item.byte_offset) + "  " + safe_display(item.explanation, 300U);
        }
        }
        return {};
    }

    void render_rows() {
        rows_->clear();
        const auto value = section();
        const auto count = section_count(value);
        if (page_index_ * kRowsPerPage >= count && page_index_ != 0U) page_index_ = 0U;
        const auto first = page_index_ * kRowsPerPage;
        const auto last = std::min(count, first + kRowsPerPage);
        for (std::size_t index = first; index < last; ++index) {
            const auto row = row_text(value, index);
            rows_->add(row.c_str());
        }
        if (count == 0U) {
            detail_->value("No results were emitted in this section. Review coverage flags before drawing conclusions.");
        } else {
            rows_->value(1);
            show_selected_detail();
        }
        update_paging();
    }

    [[nodiscard]] std::string group_report_list(const std::vector<std::size_t>& indices) const {
        std::string text;
        const std::size_t show = std::min<std::size_t>(indices.size(), 48U);
        for (std::size_t position = 0U; position < show; ++position) {
            if (position != 0U) text.append(", ");
            text.append("#").append(std::to_string(indices[position] + 1U));
        }
        if (indices.size() > show) text.append(", … (+").append(std::to_string(indices.size() - show)).append(" more)");
        return text;
    }

    void show_selected_detail() {
        if (!report_) return;
        const int selected = rows_->value();
        if (selected <= 0) return;
        const auto index = page_index_ * kRowsPerPage + static_cast<std::size_t>(selected - 1);
        if (index >= section_count(section())) return;
        std::string detail;
        switch (section()) {
        case Section::reports: {
            const auto& item = report_->reports[index];
            detail = "Report #" + std::to_string(index + 1U) + " — " + source_label(index) + "\n";
            detail.append("Input bytes: ").append(std::to_string(item.input_bytes)).append("\n");
            if (item.failure_group_id) detail.append("Exact failure group: #").append(std::to_string(*item.failure_group_id + 1U)).append("\n");
            detail.append("Frames: ").append(std::to_string(item.frames.size()));
            if (item.frames_truncated) detail.append(" (additional frames omitted)");
            detail.append("\nExceptions: ").append(std::to_string(item.exception_chain.size()));
            if (item.exceptions_truncated) detail.append(" (additional exceptions omitted)");
            if (item.lines_truncated) detail.append("\nAt least one oversized line was skipped.");
            for (std::size_t exception = 0U; exception < item.exception_chain.size(); ++exception) {
                const auto& entry = item.exception_chain[exception];
                detail.append("\n\nException ").append(std::to_string(exception + 1U)).append(": ")
                    .append(safe_display(entry.type, 512U));
                if (!entry.message_preview.empty()) {
                    detail.append(" — ").append(safe_display(entry.message_preview, 512U));
                    if (entry.message_truncated) detail.append(" [preview shortened]");
                }
            }
            for (const auto& frame : item.frames) {
                detail.append("\n\nFrame ").append(std::to_string(frame.frame_index + 1U)).append(": ")
                    .append(safe_display(frame.function, 512U));
                if (!frame.source_path.empty()) {
                    detail.append("\n  Source: ").append(source_path_display(frame.source_path));
                    if (frame.line_number) detail.append(":").append(std::to_string(*frame.line_number));
                    if (frame.column_number) detail.append(":").append(std::to_string(*frame.column_number));
                }
                if (detail.size() > kMaximumDisplayBytes) break;
            }
            if (item.frames_truncated || item.exceptions_truncated || item.lines_truncated)
                detail.append("\n\nThis report preview is incomplete; some input was omitted or skipped.");
            break;
        }
        case Section::exact_groups: {
            const auto& item = report_->identical_failure_groups[index];
            detail = "Exact failure group #" + std::to_string(item.group_id + 1U) + "\n";
            detail.append("Representative: ").append(source_label(item.representative_report_index)).append("\n");
            detail.append("Reports: ").append(group_report_list(item.report_indices)).append("\n");
            detail.append("Exact duplicate count: ").append(std::to_string(item.exact_duplicate_count));
            break;
        }
        case Section::similar_links: {
            const auto& item = report_->similar_trace_links[index];
            detail = "Similar trace link\nFailure group #" + std::to_string(item.first_failure_group_id + 1U) +
                " ↔ #" + std::to_string(item.second_failure_group_id + 1U) + "\n";
            detail.append("Similarity: ").append(std::to_string(item.similarity_percent)).append("%\n");
            detail.append("Common leading frames: ").append(std::to_string(item.common_frame_prefix_count)).append("\n");
            detail.append("The configured comparison uses ordered frame prefixes and ignores source line/column numbers.");
            break;
        }
        case Section::similar_clusters: {
            const auto& item = report_->similar_trace_clusters[index];
            detail = "Similar trace cluster #" + std::to_string(item.cluster_id + 1U) + "\nFailure groups: ";
            for (std::size_t member = 0U; member < item.failure_group_ids.size(); ++member) {
                if (member != 0U) detail.append(", ");
                detail.append("#").append(std::to_string(item.failure_group_ids[member] + 1U));
                if (member >= 100U) { detail.append(", …"); break; }
            }
            break;
        }
        case Section::common_locations: {
            const auto& item = report_->common_source_locations[index];
            detail = "Repeated source location\nPath: ";
            detail.append(source_path_display(item.source_path));
            if (item.line_number) detail.append(":").append(std::to_string(*item.line_number));
            detail.append("\nOccurrences across frames: ").append(std::to_string(item.occurrence_count));
            detail.append("\nPresent in reports: ").append(group_report_list(item.report_indices));
            break;
        }
        case Section::findings: {
            const auto& item = report_->findings[index];
            detail = "Coverage finding #" + std::to_string(index + 1U) + "\nKind: ";
            detail.append(traces::to_string(item.kind)).append("\nReport: ").append(source_label(item.report_index));
            detail.append("\nLine: ").append(std::to_string(item.line_number));
            detail.append("\nByte offset: ").append(std::to_string(item.byte_offset));
            detail.append("\nAffected byte length: ").append(std::to_string(item.byte_length));
            detail.append("\nExplanation: ").append(safe_display(item.explanation, 2048U));
            detail.append("\nOriginal report text is not included.");
            break;
        }
        }
        detail = truncate_utf8(std::move(detail), kMaximumDisplayBytes);
        detail_->value(detail.c_str());
    }

    [[nodiscard]] std::string report_summary(const traces::StackTraceOrganizerReport& report) const {
        std::size_t exact_duplicates{};
        for (const auto& group : report.identical_failure_groups) exact_duplicates += group.exact_duplicate_count;
        std::string text = "Organized " + std::to_string(report.reports.size()) + " report(s), " +
            std::to_string(report.input_bytes) + " input bytes. Exact groups: " +
            std::to_string(report.identical_failure_groups.size()) + " (" +
            std::to_string(exact_duplicates) + " duplicate report(s)); similar links: " +
            std::to_string(report.similar_trace_links.size()) + "; clusters: " +
            std::to_string(report.similar_trace_clusters.size()) + "; common source locations: " +
            std::to_string(report.common_source_locations.size()) + "; coverage findings: " +
            std::to_string(report.findings.size()) + ".";
        if (report.findings_truncated) text.append(" Findings were capped.");
        if (report.similarities_truncated) text.append(" Similarity links were capped; clusters are still formed from qualifying comparisons.");
        if (report.common_locations_truncated) text.append(" Common source-location list was capped.");
        text.append("\nLimits: 128 reports, 4 MiB total, 512 KiB/report, 16 KiB/line, 256 frames/report, 32 exceptions/report, 512 bytes/preview field, 2,000 findings, 4,096 similarity links, 1,024 common locations.");
        text.append("\nSimilarity threshold used: ").append(std::to_string(last_similarity_percent_)).append("% and ")
            .append(std::to_string(last_common_prefix_)).append(" common leading frames.");
        text.append("\nRecognizes common Python, Java, .NET, Node.js, and symbolized native text traces. Binary dumps, minidumps, unsymbolized addresses, and unrecognized formats are not decoded. Similarity is a heuristic over ordered frame prefixes.");
        text.append("\nInvalid UTF-8 reports, oversized lines, and previews beyond frame/exception caps are reported as findings; skipped or shortened content can affect grouping and must be reviewed.");
        text.append("\nThe core scrubs likely credentials and tokens and shortens home-path prefixes; this is not exhaustive secret removal. Absolute source paths are shown by basename only. Review previews before sharing.");
        text.append("\nRaw stack lines are never included in the displayed report.");
        return text;
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(result_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completed->error) {
            clear_report();
            const auto message = "Organization incomplete — " + std::string(nudglet::to_string(completed->error->code)) +
                ": " + completed->error->message + " No partial report is shown.";
            summary_->value(safe_display(message).c_str());
            set_status("Organization incomplete. No partial report is available.");
            return;
        }
        if (!completed->report) {
            clear_report();
            set_status("No complete stack-trace report was produced.");
            return;
        }
        report_ = std::move(completed->report);
        source_labels_ = std::move(completed->source_labels);
        page_index_ = 0U;
        const auto summary = report_summary(*report_);
        summary_->value(safe_display(summary).c_str());
        render_rows();
        content_tabs_->value(results_page_);
        set_status("Organization complete. Review redacted previews and coverage findings.");
        page_->redraw();
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Tabs* content_tabs_{};
    Fl_Group* input_page_{};
    Fl_Group* results_page_{};
    Fl_Browser* file_list_{};
    Fl_Multiline_Input* pasted_report_{};
    Fl_Int_Input* similarity_percent_{};
    Fl_Int_Input* common_prefix_{};
    Fl_Choice* section_choice_{};
    Fl_Browser* rows_{};
    Fl_Multiline_Output* summary_{};
    Fl_Multiline_Output* detail_{};
    Fl_Button* choose_files_button_{};
    Fl_Button* clear_files_button_{};
    Fl_Button* organize_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Box* file_count_{};
    Fl_Box* status_{};
    Fl_Box* page_status_{};
    std::array<ActionContext, 6U> contexts_{};
    std::vector<std::filesystem::path> file_paths_;
    std::vector<std::string> source_labels_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    std::optional<traces::StackTraceOrganizerReport> report_;
    std::size_t last_similarity_percent_{60U};
    std::size_t last_common_prefix_{2U};
    std::size_t page_index_{};
    bool busy_{};
};

StackTraceOrganizerWorkspace::StackTraceOrganizerWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

StackTraceOrganizerWorkspace::~StackTraceOrganizerWorkspace() = default;

} // namespace nudglet::desktop
