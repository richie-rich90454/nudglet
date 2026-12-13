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

#include "build_log_root_cause_workspace.h"

#include "nudglet/diagnostics/build_log_root_cause.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cerrno>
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

namespace build_log = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kDesktopMaximumInputBytes = 8U << 20U;
constexpr std::size_t kCandidatePageSize = 30U;
constexpr std::size_t kDiagnosticPageSize = 40U;
constexpr std::size_t kMaximumDetailBytes = 32U << 10U;
constexpr std::size_t kMaximumRowBytes = 640U;

enum class Action {
    choose_files,
    clear_files,
    analyze,
    cancel,
    clear_all,
    previous_candidate_page,
    next_candidate_page,
    previous_diagnostic_page,
    next_diagnostic_page
};

struct ActionContext {
    void* owner{};
    Action action{};
};

using Completion = BuildLogRootCauseWorkspaceAnalysis;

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
    // POSIX paths backed by network mounts cannot be identified portably.
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::variant<std::string, nudglet::OperationError>
read_bounded_local_log(const std::filesystem::path& path, std::size_t maximum_bytes,
                       std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled, "Log loading was cancelled.");
    }
    if (is_remote_path(path)) {
        return make_error(nudglet::OperationErrorCode::unsupported,
                          "Choose a local disk path. Windows network paths are not opened by this workspace.");
    }
    std::array<char, kReadChunkBytes> buffer{};
    std::string bytes;
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        const auto error = code == ERROR_ACCESS_DENIED ? nudglet::OperationErrorCode::permission_denied
                                                       : code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND
                                                             ? nudglet::OperationErrorCode::not_found
                                                             : nudglet::OperationErrorCode::io_error;
        return make_error(error, "A selected build log could not be opened as a regular local file.");
    }
    FILE_ATTRIBUTE_TAG_INFO tag_info{};
    LARGE_INTEGER initial_size{};
    const bool metadata_ok = GetFileInformationByHandleEx(file, FileAttributeTagInfo, &tag_info,
                                                           sizeof(tag_info)) != 0 &&
                             GetFileSizeEx(file, &initial_size) != 0;
    if (!metadata_ok || (tag_info.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0U ||
        initial_size.QuadPart < 0) {
        CloseHandle(file);
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Choose regular local log files, not links, directories, or special files.");
    }
    if (static_cast<unsigned long long>(initial_size.QuadPart) > maximum_bytes) {
        CloseHandle(file);
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Selected files exceed the 8 MiB desktop input limit.");
    }
    bytes.reserve(static_cast<std::size_t>(initial_size.QuadPart));
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            return make_error(nudglet::OperationErrorCode::cancelled, "Log loading was cancelled.");
        }
        const std::size_t remaining = maximum_bytes - bytes.size();
        const std::size_t request_size = std::min(buffer.size(), remaining + (remaining < buffer.size() ? 1U : 0U));
        if (request_size == 0U) break;
        DWORD read_count{};
        if (ReadFile(file, buffer.data(), static_cast<DWORD>(request_size), &read_count, nullptr) == 0) {
            CloseHandle(file);
            return make_error(nudglet::OperationErrorCode::io_error, "A selected build log could not be read completely.");
        }
        if (read_count == 0U) break;
        if (static_cast<std::size_t>(read_count) > remaining) {
            CloseHandle(file);
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "Selected files grew beyond the 8 MiB desktop input limit while being read.");
        }
        bytes.append(buffer.data(), static_cast<std::size_t>(read_count));
    }
    LARGE_INTEGER final_size{};
    const bool final_size_ok = GetFileSizeEx(file, &final_size) != 0;
    CloseHandle(file);
    if (!final_size_ok || final_size.QuadPart < 0 ||
        static_cast<unsigned long long>(final_size.QuadPart) != bytes.size() ||
        bytes.size() != static_cast<std::size_t>(initial_size.QuadPart)) {
        return make_error(nudglet::OperationErrorCode::io_error, "A selected build log changed size while it was read.");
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
        return make_error(error, "A selected build log could not be opened as a regular local file.");
    }
    struct stat initial_stat {};
    if (::fstat(file, &initial_stat) != 0 || !S_ISREG(initial_stat.st_mode) || initial_stat.st_size < 0) {
        ::close(file);
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Choose regular local log files, not links, directories, or special files.");
    }
    if (static_cast<unsigned long long>(initial_stat.st_size) > maximum_bytes) {
        ::close(file);
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Selected files exceed the 8 MiB desktop input limit.");
    }
    bytes.reserve(static_cast<std::size_t>(initial_stat.st_size));
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(file);
            return make_error(nudglet::OperationErrorCode::cancelled, "Log loading was cancelled.");
        }
        const std::size_t remaining = maximum_bytes - bytes.size();
        const std::size_t request_size = std::min(buffer.size(), remaining + (remaining < buffer.size() ? 1U : 0U));
        if (request_size == 0U) break;
        const auto read_count = ::read(file, buffer.data(), request_size);
        if (read_count < 0 && errno == EINTR) continue;
        if (read_count < 0) {
            ::close(file);
            return make_error(nudglet::OperationErrorCode::io_error, "A selected build log could not be read completely.");
        }
        if (read_count == 0) break;
        if (static_cast<std::size_t>(read_count) > remaining) {
            ::close(file);
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "Selected files grew beyond the 8 MiB desktop input limit while being read.");
        }
        bytes.append(buffer.data(), static_cast<std::size_t>(read_count));
    }
    struct stat final_stat {};
    const bool final_stat_ok = ::fstat(file, &final_stat) == 0;
    ::close(file);
    if (!final_stat_ok || final_stat.st_size < 0 ||
        static_cast<unsigned long long>(final_stat.st_size) != bytes.size() ||
        bytes.size() != static_cast<std::size_t>(initial_stat.st_size)) {
        return make_error(nudglet::OperationErrorCode::io_error, "A selected build log changed size while it was read.");
    }
#endif
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled, "Log loading was cancelled.");
    }
    return bytes;
}

[[nodiscard]] std::optional<std::vector<std::filesystem::path>> choose_log_files(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose local compiler or build log files");
    chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
    chooser.options(0);
    chooser.filter("Build and compiler logs\t*.{log,txt,out,err,build}\nAll files\t*");
    const int result = chooser.show();
    if (result != 0) {
        if (chooser.error() != 0) error = "The native file picker could not be opened.";
        return std::nullopt;
    }
    const int selected_count = chooser.count();
    if (selected_count < 0 || static_cast<std::size_t>(selected_count) > build_log::BuildLogOptions{}.maximum_sources) {
        error = "Select no more than 64 local log files; pasted text counts as one source.";
        return std::nullopt;
    }
    std::vector<std::filesystem::path> paths;
    paths.reserve(static_cast<std::size_t>(selected_count));
    for (int index = 0; index < selected_count; ++index) {
        const char* raw = chooser.filename(index);
        if (raw == nullptr || raw[0] == '\0') continue;
        const std::string selected(raw);
        if (selected.size() > kMaximumPathBytes) {
            error = "A selected path exceeds the 16 KiB desktop path limit.";
            return std::nullopt;
        }
        try {
            auto path = std::filesystem::u8path(selected);
            if (path.empty() || path.filename().empty()) {
                error = "A selected item is not a file path.";
                return std::nullopt;
            }
            if (is_remote_path(path)) {
                error = "Choose local disk files. Windows network paths are not opened by this workspace.";
                return std::nullopt;
            }
            paths.push_back(std::move(path));
        } catch (const std::exception&) {
            error = "A selected path could not be represented as UTF-8.";
            return std::nullopt;
        }
    }
    return paths;
}

[[nodiscard]] std::string safe_widget_text(std::string_view value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    struct HiddenSequence { std::string_view bytes; std::string_view escaped; };
    static constexpr std::array<HiddenSequence, 11U> hidden_sequences{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    std::string output;
    output.reserve(std::min(value.size() + 16U, kMaximumDetailBytes));
    for (std::size_t offset = 0U; offset < value.size() && output.size() < kMaximumDetailBytes;) {
        bool escaped_sequence = false;
        for (const auto& sequence : hidden_sequences) {
            if (sequence.bytes.size() <= value.size() - offset &&
                value.substr(offset, sequence.bytes.size()) == sequence.bytes) {
                output.append(sequence.escaped);
                offset += sequence.bytes.size();
                escaped_sequence = true;
                break;
            }
        }
        if (escaped_sequence) continue;
        const auto byte = static_cast<unsigned char>(value[offset]);
        if (byte < 0x20U || byte == 0x7fU || byte == static_cast<unsigned char>('@')) {
            output.append("\\x");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0fU]);
        } else {
            output.push_back(value[offset]);
        }
        ++offset;
    }
    if (output.size() >= kMaximumDetailBytes && value.size() > output.size()) {
        output.append("\n[Display capped.]");
    }
    return output;
}

[[nodiscard]] std::string truncate_row(std::string value) {
    if (value.size() <= kMaximumRowBytes) return value;
    std::size_t end = kMaximumRowBytes - 3U;
    while (end > 0U && end < value.size() &&
           (static_cast<unsigned char>(value[end]) & 0xc0U) == 0x80U) --end;
    value.resize(end);
    value.append("...");
    return value;
}

void make_caption(int x, int y, int width, const char* text) {
    auto* label = new Fl_Box(x, y, width, 20, text);
    label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    label->labelfont(FL_HELVETICA_BOLD);
    label->labelsize(11);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 32, text);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] Fl_Multiline_Input* make_readonly_text(int x, int y, int width, int height) {
    auto* input = new Fl_Multiline_Input(x, y, width, height);
    input->textsize(11);
    input->maximum_size(static_cast<int>(kMaximumDetailBytes));
    input->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
    input->readonly(1);
    return input;
}

[[nodiscard]] std::string location_text(const std::optional<build_log::BuildLogSourceLocation>& location) {
    if (!location) return "No safe relative source location was retained.";
    std::string text = safe_widget_text(location->relative_path) + ":" + std::to_string(location->line);
    if (location->column) text.append(":").append(std::to_string(*location->column));
    return text;
}

} // namespace

namespace {

[[nodiscard]] std::string_view safe_workspace_error_message(nudglet::OperationErrorCode code) noexcept {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return "Selected build log input is invalid or exceeds its configured size limit.";
    case nudglet::OperationErrorCode::not_found:
        return "A selected build log is no longer available.";
    case nudglet::OperationErrorCode::permission_denied:
        return "Access to a selected build log was denied.";
    case nudglet::OperationErrorCode::io_error:
        return "A selected build log could not be read completely.";
    case nudglet::OperationErrorCode::cancelled:
        return "Build log analysis was cancelled. No partial report is shown.";
    case nudglet::OperationErrorCode::unsupported:
        return "A selected build log is outside the supported local-file scope.";
    case nudglet::OperationErrorCode::internal_error:
        return "Build log analysis stopped after an internal processing error.";
    }
    return "Build log analysis did not complete.";
}

[[nodiscard]] nudglet::OperationError safe_workspace_error(nudglet::OperationErrorCode code) {
    return make_error(code, std::string(safe_workspace_error_message(code)));
}

} // namespace

BuildLogRootCauseWorkspaceAnalysis analyze_build_log_root_cause_workspace(
    std::span<const std::filesystem::path> local_paths, std::string_view pasted_text,
    const BuildLogRootCauseFileReader& read_file, std::stop_token cancellation) {
    BuildLogRootCauseWorkspaceAnalysis completion;
    const build_log::BuildLogOptions options;
    const bool has_pasted = !pasted_text.empty();
    const auto fail = [&](nudglet::OperationErrorCode code) {
        completion.report.reset();
        completion.error = safe_workspace_error(code);
        completion.source_labels.clear();
    };

    if (cancellation.stop_requested()) {
        fail(nudglet::OperationErrorCode::cancelled);
        return completion;
    }
    if (local_paths.empty() && !has_pasted) {
        fail(nudglet::OperationErrorCode::invalid_input);
        return completion;
    }
    if (local_paths.size() > options.maximum_sources ||
        (has_pasted && local_paths.size() == options.maximum_sources) ||
        pasted_text.size() > options.maximum_input_bytes || (!local_paths.empty() && !read_file)) {
        fail(nudglet::OperationErrorCode::invalid_input);
        return completion;
    }

    try {
        std::vector<std::string> source_texts;
        source_texts.reserve(local_paths.size() + static_cast<std::size_t>(has_pasted));
        completion.source_labels.reserve(source_texts.capacity());
        std::size_t total_bytes{};
        for (std::size_t index = 0U; index < local_paths.size(); ++index) {
            if (cancellation.stop_requested()) {
                fail(nudglet::OperationErrorCode::cancelled);
                return completion;
            }
            const std::size_t remaining = options.maximum_input_bytes - total_bytes;
            auto read = read_file(local_paths[index], remaining, cancellation);
            if (const auto* error = std::get_if<nudglet::OperationError>(&read)) {
                fail(error->code);
                return completion;
            }
            auto& bytes = std::get<std::string>(read);
            if (bytes.size() > remaining) {
                fail(nudglet::OperationErrorCode::invalid_input);
                return completion;
            }
            total_bytes += bytes.size();
            source_texts.push_back(std::move(bytes));
            completion.source_labels.push_back("Local log " + std::to_string(index + 1U));
        }
        if (has_pasted) {
            if (cancellation.stop_requested()) {
                fail(nudglet::OperationErrorCode::cancelled);
                return completion;
            }
            if (pasted_text.size() > options.maximum_input_bytes - total_bytes) {
                fail(nudglet::OperationErrorCode::invalid_input);
                return completion;
            }
            source_texts.emplace_back(pasted_text);
            completion.source_labels.emplace_back("Pasted text");
        }

        std::vector<build_log::BuildLogInput> inputs;
        inputs.reserve(source_texts.size());
        for (std::size_t index = 0U; index < source_texts.size(); ++index) {
            inputs.push_back(build_log::BuildLogInput{
                index < local_paths.size() ? std::string_view("selected-local-log")
                                           : std::string_view("pasted-text"),
                source_texts[index]});
        }
        auto analyzed = build_log::extract_build_log_root_causes(inputs, options, cancellation);
        if (const auto* error = std::get_if<nudglet::OperationError>(&analyzed)) {
            fail(error->code);
            return completion;
        }
        if (cancellation.stop_requested()) {
            fail(nudglet::OperationErrorCode::cancelled);
            return completion;
        }
        completion.report = std::get<build_log::BuildLogReport>(std::move(analyzed));
    } catch (...) {
        fail(nudglet::OperationErrorCode::internal_error);
    }
    return completion;
}

void BuildLogRootCauseWorkspaceReview::clear() noexcept {
    report_.reset();
    source_labels_.clear();
}

void BuildLogRootCauseWorkspaceReview::set(build_log::BuildLogReport report,
                                            std::vector<std::string> source_labels) {
    report_ = std::move(report);
    source_labels_ = std::move(source_labels);
}

const std::optional<build_log::BuildLogReport>& BuildLogRootCauseWorkspaceReview::report() const noexcept {
    return report_;
}

const std::vector<std::string>& BuildLogRootCauseWorkspaceReview::source_labels() const noexcept {
    return source_labels_;
}

std::string build_log_root_cause_workspace_coverage_summary(const build_log::BuildLogReport& report) {
    std::string text = "Coverage: " + std::to_string(report.oversized_lines_skipped) +
        " line(s) exceeded 32 KiB and were skipped. Core desktop limits: 8 MiB total input, 64 sources, 5,000 diagnostics, 2,000 candidates, 2 MiB result.";
    if (report.diagnostics_truncated) {
        text.append(" Diagnostics truncated (additional lines omitted: ")
            .append(std::to_string(report.diagnostics_truncated_count)).append(").");
    }
    if (report.candidates_truncated) {
        text.append(" Candidates truncated (additional candidates omitted: ")
            .append(std::to_string(report.candidates_truncated_count)).append(").");
    }
    if (report.result_truncated) text.append(" Report storage limit reached.");
    text.append(" Pattern-based compiler/build-log analysis only; unsupported formats, multiline causal context, and many root-cause relationships may remain unclassified or heuristic.");
    return text;
}

class BuildLogRootCauseWorkspace::Impl final {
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

    static void candidate_selection_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_candidate();
    }

    static void diagnostic_selection_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_diagnostic();
    }

    static void pasted_text_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) {
            self->clear_report();
            self->set_status("Pasted text changed. Analyze again to refresh the report.");
        }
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
        const int content_y = y + 74;
        const int content_height = std::max(120, height - 90);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Build Log Root-Cause Extractor");
        page_->begin();
        auto* intro = new Fl_Box(left, y + 15, full, 53,
            "Analyze selected local logs and pasted text. Common GCC/Clang, MSVC, rustc, linker, CMake, Ninja, and Make signatures only; classifications and cause links are heuristic, not definitive. Reports show fixed summaries and safe relative locations, never raw log lines or absolute paths. Nothing is uploaded or modified.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        content_tabs_ = new Fl_Tabs(left, content_y, full, content_height);
        content_tabs_->begin();
        input_page_ = new Fl_Group(left, content_y + 24, full, content_height - 24, "Inputs");
        input_page_->begin();
        make_caption(left + 10, content_y + 30, full - 20,
                     "Optional local log files — file names and directories are omitted from report rows");
        choose_files_button_ = make_button(left + 10, content_y + 52, 150, "Choose log files…");
        clear_files_button_ = make_button(left + 170, content_y + 52, 112, "Clear files");
        file_count_ = new Fl_Box(left + 294, content_y + 52, std::max(100, full - 314),
                                 32, "No local files selected.");
        file_count_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        file_count_->labelsize(11);
        source_list_ = new Fl_Hold_Browser(left + 10, content_y + 89, full - 20, 100);
        source_list_->textsize(11);

        make_caption(left + 10, content_y + 195, full - 20,
                     "Optional pasted compiler/build text (8 MiB maximum; combined inputs share the desktop limit)");
        pasted_text_ = new Fl_Multiline_Input(left + 10, content_y + 217, full - 20,
                                               std::max(100, content_height - 358));
        pasted_text_->textsize(11);
        pasted_text_->maximum_size(static_cast<int>(kDesktopMaximumInputBytes));
        pasted_text_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        pasted_text_->when(FL_WHEN_CHANGED);
        pasted_text_->callback(pasted_text_changed_callback, this);

        const int action_y = content_y + content_height - 80;
        analyze_button_ = make_button(left + 10, action_y, 160, "Analyze logs", true);
        cancel_button_ = make_button(left + 180, action_y, 90, "Cancel");
        clear_all_button_ = make_button(left + 280, action_y, 100, "Clear all");
        cancel_button_->deactivate();
        input_status_ = new Fl_Box(left + 392, action_y - 2, std::max(100, full - 410), 40,
                                   "Core defaults: 64 sources, 8 MiB total input, 32 KiB lines, 5,000 diagnostics, 2,000 candidates, and 2 MiB report.");
        input_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        input_status_->labelsize(10);
        input_page_->end();

        results_page_ = new Fl_Group(left, content_y + 24, full, content_height - 24, "Results");
        results_page_->begin();
        result_summary_ = new Fl_Box(left + 10, content_y + 30, full - 20, 44,
                                     "No complete analysis report is available.");
        result_summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        result_summary_->labelsize(11);
        coverage_text_ = make_readonly_text(left + 10, content_y + 77, full - 20, 54);
        coverage_text_->value("Coverage and truncation indicators will appear after analysis.");

        const int results_tabs_y = content_y + 136;
        const int results_tabs_height = std::max(100, content_height - 144);
        result_tabs_ = new Fl_Tabs(left + 10, results_tabs_y, full - 20, results_tabs_height);
        result_tabs_->begin();
        candidates_page_ = new Fl_Group(left + 10, results_tabs_y + 24, full - 20,
                                        results_tabs_height - 24, "Root-cause candidates");
        candidates_page_->begin();
        const int candidate_caption_y = results_tabs_y + 30;
        const int results_inner_width = std::max(100, full - 40);
        make_caption(left + 20, candidate_caption_y, results_inner_width,
                     "Candidates are ordered by first occurrence; only explicit compatibility and dependency signals are strong");
        const int candidate_browser_y = candidate_caption_y + 22;
        const int candidate_browser_height = std::max(80, results_tabs_height - 170);
        candidate_browser_ = new Fl_Hold_Browser(left + 20, candidate_browser_y, results_inner_width,
                                                  candidate_browser_height);
        candidate_browser_->textsize(11);
        candidate_browser_->callback(candidate_selection_callback, this);
        make_caption(left + 20, candidate_browser_y + candidate_browser_height + 3,
                     results_inner_width, "Selected candidate detail");
        candidate_detail_ = make_readonly_text(left + 20, candidate_browser_y + candidate_browser_height + 24,
                                               results_inner_width, 54);
        candidate_detail_->value("Select a candidate to inspect its fixed explanation, source, location, and linked diagnostics.");
        candidate_previous_ = make_button(left + 20, results_tabs_y + results_tabs_height - 40, 88, "Previous");
        candidate_next_ = make_button(left + 116, results_tabs_y + results_tabs_height - 40, 88, "Next");
        candidate_page_status_ = new Fl_Box(left + 214, results_tabs_y + results_tabs_height - 40,
                                            std::max(100, full - 244), 32, "No candidates to review.");
        candidate_page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        candidate_page_status_->labelsize(11);
        candidate_previous_->deactivate();
        candidate_next_->deactivate();
        candidates_page_->end();

        diagnostics_page_ = new Fl_Group(left + 10, results_tabs_y + 24, full - 20,
                                         results_tabs_height - 24, "Diagnostics");
        diagnostics_page_->begin();
        const int diagnostic_caption_y = results_tabs_y + 30;
        make_caption(left + 20, diagnostic_caption_y, results_inner_width,
                     "Diagnostics show fixed summaries and identifiers, never raw log lines");
        const int diagnostic_browser_y = diagnostic_caption_y + 22;
        const int diagnostic_browser_height = std::max(80, results_tabs_height - 170);
        diagnostic_browser_ = new Fl_Hold_Browser(left + 20, diagnostic_browser_y, results_inner_width,
                                                   diagnostic_browser_height);
        diagnostic_browser_->textsize(11);
        diagnostic_browser_->callback(diagnostic_selection_callback, this);
        make_caption(left + 20, diagnostic_browser_y + diagnostic_browser_height + 3,
                     results_inner_width, "Selected diagnostic detail");
        diagnostic_detail_ = make_readonly_text(left + 20, diagnostic_browser_y + diagnostic_browser_height + 24,
                                                results_inner_width, 54);
        diagnostic_detail_->value("Select a diagnostic to inspect its classification, role, tool, source, safe location, and optional code.");
        diagnostic_previous_ = make_button(left + 20, results_tabs_y + results_tabs_height - 40, 88, "Previous");
        diagnostic_next_ = make_button(left + 116, results_tabs_y + results_tabs_height - 40, 88, "Next");
        diagnostic_page_status_ = new Fl_Box(left + 214, results_tabs_y + results_tabs_height - 40,
                                             std::max(100, full - 244), 32, "No diagnostics to review.");
        diagnostic_page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        diagnostic_page_status_->labelsize(11);
        diagnostic_previous_->deactivate();
        diagnostic_next_->deactivate();
        diagnostics_page_->end();
        result_tabs_->end();
        results_page_->end();
        content_tabs_->end();
        page_->end();
        parent_tabs_->end();

        bind(choose_files_button_, Action::choose_files, 0U);
        bind(clear_files_button_, Action::clear_files, 1U);
        bind(analyze_button_, Action::analyze, 2U);
        bind(cancel_button_, Action::cancel, 3U);
        bind(clear_all_button_, Action::clear_all, 4U);
        bind(candidate_previous_, Action::previous_candidate_page, 5U);
        bind(candidate_next_, Action::next_candidate_page, 6U);
        bind(diagnostic_previous_, Action::previous_diagnostic_page, 7U);
        bind(diagnostic_next_, Action::next_diagnostic_page, 8U);
    }

    void set_status(std::string_view value) {
        const auto safe = safe_widget_text(value);
        input_status_->copy_label(safe.c_str());
    }

    void update_file_list() {
        source_list_->clear();
        for (std::size_t index = 0U; index < file_paths_.size(); ++index) {
            const auto label = "Local log " + std::to_string(index + 1U) +
                " selected (file name and directory hidden)";
            source_list_->add(label.c_str());
        }
        if (file_paths_.empty()) file_count_->copy_label("No local files selected.");
        else file_count_->copy_label((std::to_string(file_paths_.size()) +
                                      " local file(s) selected. Files are read only during analysis.").c_str());
    }

    void clear_report() {
        review_.clear();
        candidate_page_index_ = 0U;
        diagnostic_page_index_ = 0U;
        candidate_browser_->clear();
        diagnostic_browser_->clear();
        candidate_detail_->value("Select a candidate to inspect its fixed explanation, source, location, and linked diagnostics.");
        diagnostic_detail_->value("Select a diagnostic to inspect its classification, role, tool, source, safe location, and optional code.");
        result_summary_->copy_label("No complete analysis report is available.");
        coverage_text_->value("Coverage and truncation indicators will appear after analysis.");
        candidate_page_status_->copy_label("No candidates to review.");
        diagnostic_page_status_->copy_label("No diagnostics to review.");
        update_paging();
    }

    void choose_files() {
        if (busy_) return;
        std::string error;
        auto selected = choose_log_files(error);
        if (!error.empty()) set_status(error);
        if (!selected) return;
        const char* raw_pasted = pasted_text_->value();
        const bool has_pasted = raw_pasted != nullptr && raw_pasted[0] != '\0';
        if (selected->size() + static_cast<std::size_t>(has_pasted) >
            build_log::BuildLogOptions{}.maximum_sources) {
            set_status("The selected files plus pasted text exceed the 64-source desktop limit.");
            return;
        }
        file_paths_ = std::move(*selected);
        clear_report();
        update_file_list();
        set_status("Selected local paths. No file is opened until analysis begins.");
    }

    void clear_files() {
        if (busy_) return;
        file_paths_.clear();
        clear_report();
        update_file_list();
        set_status("Selected local file list cleared. Pasted text was kept.");
    }

    void set_busy(bool busy) {
        busy_ = busy;
        choose_files_button_->activate();
        clear_files_button_->activate();
        pasted_text_->activate();
        analyze_button_->activate();
        clear_all_button_->activate();
        if (busy) {
            choose_files_button_->deactivate();
            clear_files_button_->deactivate();
            pasted_text_->deactivate();
            analyze_button_->deactivate();
            clear_all_button_->deactivate();
            cancel_button_->activate();
            candidate_browser_->deactivate();
            diagnostic_browser_->deactivate();
            candidate_previous_->deactivate();
            candidate_next_->deactivate();
            diagnostic_previous_->deactivate();
            diagnostic_next_->deactivate();
        } else {
            cancel_button_->deactivate();
            candidate_browser_->activate();
            diagnostic_browser_->activate();
            update_paging();
        }
    }

    void start_analysis() {
        if (busy_) return;
        const char* raw_pasted = pasted_text_->value();
        std::string pasted = raw_pasted == nullptr ? std::string{} : std::string(raw_pasted);
        if (file_paths_.empty() && pasted.empty()) {
            set_status("Select at least one local log file or paste compiler/build output.");
            return;
        }
        build_log::BuildLogOptions options;
        if (pasted.size() > options.maximum_input_bytes) {
            set_status("Pasted text exceeds the 8 MiB desktop total-input limit.");
            return;
        }
        const std::size_t source_count = file_paths_.size() + static_cast<std::size_t>(!pasted.empty());
        if (source_count > options.maximum_sources) {
            set_status("Local files plus pasted text exceed the 64-source desktop limit.");
            return;
        }
        auto paths = file_paths_;
        clear_report();
        result_summary_->copy_label("Analysis in progress. No partial report is shown.");
        coverage_text_->value("Reading local files and analyzing text. Cancellation is available.");
        content_tabs_->value(results_page_);
        set_busy(true);
        set_status("Analyzing locally. No raw lines or absolute paths will appear in results.");
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        try {
            worker_ = std::jthread([this, paths = std::move(paths), pasted = std::move(pasted),
                                    token](std::stop_token thread_stop) mutable {
                Completion completion = analyze_build_log_root_cause_workspace(
                    paths, pasted,
                    [](const std::filesystem::path& path, std::size_t maximum_bytes,
                       std::stop_token read_cancellation) {
                        return read_bounded_local_log(path, maximum_bytes, read_cancellation);
                    },
                    token);
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.error = safe_workspace_error(nudglet::OperationErrorCode::cancelled);
                    completion.source_labels.clear();
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local analysis worker could not be started.");
            result_summary_->copy_label("No analysis report is available because the worker could not start.");
        }
    }

    void clear_all() {
        if (busy_) return;
        file_paths_.clear();
        pasted_text_->value("");
        update_file_list();
        clear_report();
        content_tabs_->value(input_page_);
        set_status("Selected paths, pasted text, and report cleared.");
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_files: choose_files(); break;
        case Action::clear_files: clear_files(); break;
        case Action::analyze: start_analysis(); break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. Analysis is stopping.");
            }
            break;
        case Action::clear_all: clear_all(); break;
        case Action::previous_candidate_page:
            if (!busy_ && candidate_page_index_ > 0U) { --candidate_page_index_; render_candidates(); }
            break;
        case Action::next_candidate_page:
            if (!busy_ && candidate_page_index_ + 1U < candidate_page_count()) { ++candidate_page_index_; render_candidates(); }
            break;
        case Action::previous_diagnostic_page:
            if (!busy_ && diagnostic_page_index_ > 0U) { --diagnostic_page_index_; render_diagnostics(); }
            break;
        case Action::next_diagnostic_page:
            if (!busy_ && diagnostic_page_index_ + 1U < diagnostic_page_count()) { ++diagnostic_page_index_; render_diagnostics(); }
            break;
        }
    }

    [[nodiscard]] std::size_t candidate_page_count() const noexcept {
        if (!review_.report() || review_.report()->root_cause_candidates.empty()) return 0U;
        return (review_.report()->root_cause_candidates.size() + kCandidatePageSize - 1U) / kCandidatePageSize;
    }

    [[nodiscard]] std::size_t diagnostic_page_count() const noexcept {
        if (!review_.report() || review_.report()->diagnostics.empty()) return 0U;
        return (review_.report()->diagnostics.size() + kDiagnosticPageSize - 1U) / kDiagnosticPageSize;
    }

    void update_paging() {
        const auto candidate_pages = candidate_page_count();
        if (busy_ || candidate_pages == 0U) {
            candidate_previous_->deactivate();
            candidate_next_->deactivate();
            candidate_page_status_->copy_label("No candidates to review.");
        } else {
            if (candidate_page_index_ == 0U) candidate_previous_->deactivate();
            else candidate_previous_->activate();
            if (candidate_page_index_ + 1U >= candidate_pages) candidate_next_->deactivate();
            else candidate_next_->activate();
            const std::size_t first = candidate_page_index_ * kCandidatePageSize + 1U;
            const std::size_t last = std::min(review_.report()->root_cause_candidates.size(), first + kCandidatePageSize - 1U);
            candidate_page_status_->copy_label(("Showing candidates " + std::to_string(first) + "–" +
                std::to_string(last) + " of " + std::to_string(review_.report()->root_cause_candidates.size())).c_str());
        }
        const auto diagnostic_pages = diagnostic_page_count();
        if (busy_ || diagnostic_pages == 0U) {
            diagnostic_previous_->deactivate();
            diagnostic_next_->deactivate();
            diagnostic_page_status_->copy_label("No diagnostics to review.");
        } else {
            if (diagnostic_page_index_ == 0U) diagnostic_previous_->deactivate();
            else diagnostic_previous_->activate();
            if (diagnostic_page_index_ + 1U >= diagnostic_pages) diagnostic_next_->deactivate();
            else diagnostic_next_->activate();
            const std::size_t first = diagnostic_page_index_ * kDiagnosticPageSize + 1U;
            const std::size_t last = std::min(review_.report()->diagnostics.size(), first + kDiagnosticPageSize - 1U);
            diagnostic_page_status_->copy_label(("Showing diagnostics " + std::to_string(first) + "–" +
                std::to_string(last) + " of " + std::to_string(review_.report()->diagnostics.size())).c_str());
        }
    }

    [[nodiscard]] std::string source_label(std::size_t index) const {
        if (index >= review_.source_labels().size()) return "Source " + std::to_string(index + 1U);
        return review_.source_labels()[index];
    }

    [[nodiscard]] std::string candidate_row(const build_log::BuildLogRootCauseCandidate& candidate) const {
        std::string row = "#" + std::to_string(candidate.candidate_id + 1U) + "  " +
            std::string(build_log::to_string(candidate.kind)) + "  " +
            std::string(build_log::to_string(candidate.confidence)) + "  " +
            source_label(candidate.source_index) + "  log line " + std::to_string(candidate.first_log_line);
        if (candidate.source_location) row.append("  ").append(location_text(candidate.source_location));
        return truncate_row(safe_widget_text(row));
    }

    [[nodiscard]] std::string diagnostic_row(const build_log::BuildLogDiagnostic& diagnostic,
                                             std::size_t index) const {
        std::string row = "#" + std::to_string(index + 1U) + "  " +
            std::string(build_log::to_string(diagnostic.role)) + "  " +
            std::string(build_log::to_string(diagnostic.kind)) + "  " +
            std::string(build_log::to_string(diagnostic.tool)) + "  " +
            source_label(diagnostic.source_index) + "  log line " + std::to_string(diagnostic.log_line);
        if (diagnostic.diagnostic_code) row.append("  ").append(*diagnostic.diagnostic_code);
        if (diagnostic.source_location) row.append("  ").append(location_text(diagnostic.source_location));
        return truncate_row(safe_widget_text(row));
    }

    void render_candidates() {
        candidate_browser_->clear();
        if (!review_.report() || review_.report()->root_cause_candidates.empty()) {
            candidate_detail_->value("No root-cause candidates were emitted. Review diagnostics and coverage indicators.");
            update_paging();
            return;
        }
        const std::size_t first = candidate_page_index_ * kCandidatePageSize;
        const std::size_t last = std::min(review_.report()->root_cause_candidates.size(), first + kCandidatePageSize);
        for (std::size_t index = first; index < last; ++index) {
            const auto row = candidate_row(review_.report()->root_cause_candidates[index]);
            candidate_browser_->add(row.c_str());
        }
        candidate_browser_->value(1);
        show_selected_candidate();
        update_paging();
    }

    void show_selected_candidate() {
        if (!review_.report()) return;
        const int selected = candidate_browser_->value();
        if (selected <= 0) return;
        const std::size_t index = candidate_page_index_ * kCandidatePageSize + static_cast<std::size_t>(selected - 1);
        if (index >= review_.report()->root_cause_candidates.size()) return;
        const auto& candidate = review_.report()->root_cause_candidates[index];
        std::string detail = "Candidate #" + std::to_string(candidate.candidate_id + 1U) + "\n";
        detail.append("Classification: ").append(build_log::to_string(candidate.kind)).append("\n");
        detail.append("Confidence: ").append(build_log::to_string(candidate.confidence)).append("\n");
        detail.append("Source: ").append(safe_widget_text(source_label(candidate.source_index))).append("\n");
        detail.append("First log line: ").append(std::to_string(candidate.first_log_line)).append("\n");
        detail.append("Source location: ").append(location_text(candidate.source_location)).append("\n");
        detail.append("Explanation: ").append(safe_widget_text(candidate.explanation)).append("\n");
        detail.append("Linked diagnostic rows: ");
        for (std::size_t item = 0U; item < candidate.diagnostic_indices.size(); ++item) {
            if (item != 0U) detail.append(", ");
            detail.append("#").append(std::to_string(candidate.diagnostic_indices[item] + 1U));
            if (item >= 39U) { detail.append(" …"); break; }
        }
        if (detail.size() > kMaximumDetailBytes) detail.resize(kMaximumDetailBytes);
        candidate_detail_->value(detail.c_str());
    }

    void render_diagnostics() {
        diagnostic_browser_->clear();
        if (!review_.report() || review_.report()->diagnostics.empty()) {
            diagnostic_detail_->value("No recognized error or warning diagnostics were emitted.");
            update_paging();
            return;
        }
        const std::size_t first = diagnostic_page_index_ * kDiagnosticPageSize;
        const std::size_t last = std::min(review_.report()->diagnostics.size(), first + kDiagnosticPageSize);
        for (std::size_t index = first; index < last; ++index) {
            const auto row = diagnostic_row(review_.report()->diagnostics[index], index);
            diagnostic_browser_->add(row.c_str());
        }
        diagnostic_browser_->value(1);
        show_selected_diagnostic();
        update_paging();
    }

    void show_selected_diagnostic() {
        if (!review_.report()) return;
        const int selected = diagnostic_browser_->value();
        if (selected <= 0) return;
        const std::size_t index = diagnostic_page_index_ * kDiagnosticPageSize + static_cast<std::size_t>(selected - 1);
        if (index >= review_.report()->diagnostics.size()) return;
        const auto& diagnostic = review_.report()->diagnostics[index];
        std::string detail = "Diagnostic #" + std::to_string(index + 1U) + "\n";
        detail.append("Classification: ").append(build_log::to_string(diagnostic.kind)).append("\n");
        detail.append("Role: ").append(build_log::to_string(diagnostic.role)).append("\n");
        detail.append("Tool: ").append(build_log::to_string(diagnostic.tool)).append("\n");
        detail.append("Source: ").append(safe_widget_text(source_label(diagnostic.source_index))).append("\n");
        detail.append("Log line: ").append(std::to_string(diagnostic.log_line)).append("\n");
        detail.append("Source location: ").append(location_text(diagnostic.source_location)).append("\n");
        if (diagnostic.diagnostic_code) {
            detail.append("Code: ").append(safe_widget_text(*diagnostic.diagnostic_code)).append("\n");
        }
        detail.append("Summary: ").append(safe_widget_text(diagnostic.summary)).append("\n");
        if (diagnostic.root_cause_candidate_id) {
            detail.append("Linked candidate: #").append(std::to_string(*diagnostic.root_cause_candidate_id + 1U)).append("\n");
        }
        detail.append("Raw log text is not part of the report.");
        if (detail.size() > kMaximumDetailBytes) detail.resize(kMaximumDetailBytes);
        diagnostic_detail_->value(detail.c_str());
    }

    [[nodiscard]] std::string report_summary(const build_log::BuildLogReport& report) const {
        std::string text = "Analyzed " + std::to_string(report.sources_inspected) + " source(s), " +
            std::to_string(report.input_bytes) + " bytes and " + std::to_string(report.log_lines_scanned) +
            " lines. Found " + std::to_string(report.root_cause_candidates.size()) +
            " candidate(s) and " + std::to_string(report.diagnostics.size()) + " diagnostic(s).";
        if (report.first_error_diagnostic_index && *report.first_error_diagnostic_index < report.diagnostics.size()) {
            const auto& first = report.diagnostics[*report.first_error_diagnostic_index];
            text.append(" First error: ").append(build_log::to_string(first.kind)).append(" in ")
                .append(source_label(first.source_index)).append(" at log line ")
                .append(std::to_string(first.log_line)).append(".");
        }
        return text;
    }

    [[nodiscard]] std::string coverage_summary(const build_log::BuildLogReport& report) const {
        return build_log_root_cause_workspace_coverage_summary(report);
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(result_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        set_busy(false);
        if (completed->error) {
            clear_report();
            const std::string message = "Analysis incomplete — " +
                nudglet::to_string(completed->error->code) + ": " + completed->error->message +
                " No partial report is shown.";
            result_summary_->copy_label(message.c_str());
            coverage_text_->value("The operation did not complete; no partial diagnostics or candidates are available.");
            set_status("Analysis incomplete. No partial report is available.");
            return;
        }
        if (!completed->report) {
            clear_report();
            set_status("No complete build-log report was produced.");
            return;
        }
        review_.set(std::move(*completed->report), std::move(completed->source_labels));
        candidate_page_index_ = 0U;
        diagnostic_page_index_ = 0U;
        const auto summary = report_summary(*review_.report());
        const auto coverage = coverage_summary(*review_.report());
        result_summary_->copy_label(summary.c_str());
        coverage_text_->value(coverage.c_str());
        render_candidates();
        render_diagnostics();
        content_tabs_->value(results_page_);
        set_status("Analysis complete. Review candidates, diagnostics, and coverage flags.");
        page_->redraw();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Tabs* content_tabs_{};
    Fl_Group* input_page_{};
    Fl_Group* results_page_{};
    Fl_Tabs* result_tabs_{};
    Fl_Group* candidates_page_{};
    Fl_Group* diagnostics_page_{};
    Fl_Hold_Browser* source_list_{};
    Fl_Multiline_Input* pasted_text_{};
    Fl_Hold_Browser* candidate_browser_{};
    Fl_Hold_Browser* diagnostic_browser_{};
    Fl_Multiline_Input* candidate_detail_{};
    Fl_Multiline_Input* diagnostic_detail_{};
    Fl_Multiline_Input* coverage_text_{};
    Fl_Button* choose_files_button_{};
    Fl_Button* clear_files_button_{};
    Fl_Button* analyze_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_all_button_{};
    Fl_Button* candidate_previous_{};
    Fl_Button* candidate_next_{};
    Fl_Button* diagnostic_previous_{};
    Fl_Button* diagnostic_next_{};
    Fl_Box* file_count_{};
    Fl_Box* input_status_{};
    Fl_Box* result_summary_{};
    Fl_Box* candidate_page_status_{};
    Fl_Box* diagnostic_page_status_{};
    std::array<ActionContext, 9U> contexts_{};
    std::vector<std::filesystem::path> file_paths_;
    BuildLogRootCauseWorkspaceReview review_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    std::size_t candidate_page_index_{};
    std::size_t diagnostic_page_index_{};
    bool busy_{};
};

BuildLogRootCauseWorkspace::BuildLogRootCauseWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

BuildLogRootCauseWorkspace::~BuildLogRootCauseWorkspace() = default;

} // namespace nudglet::desktop
