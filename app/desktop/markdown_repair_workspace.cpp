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

#include "markdown_repair_workspace.h"

#include "nudglet/diagnostics/markdown_repair.h"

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

namespace {
void set_active(Fl_Widget* widget, bool active) {
    if (active) {
        widget->activate();
    } else {
        widget->deactivate();
    }
}
} // namespace
namespace nudglet::desktop {
namespace {

namespace markdown = nudglet::diagnostics;

constexpr double kPollSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kPreviewDisplayBytes = 1U << 20U;
constexpr std::size_t kFindingDisplayBytes = 512U;

enum class Action { open, preview, lint_only, cancel, export_preview, source_changed };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    enum class Kind { loaded, previewed, exported } kind{Kind::previewed};
    std::optional<markdown::MarkdownRepairReport> report;
    std::string source;
    std::string status;
    bool succeeded{};
};

struct ReadResult {
    std::string contents;
    std::string error;
};

[[nodiscard]] std::optional<std::filesystem::path> choose_path(bool output, std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title(output ? "Export Markdown preview to a new file" : "Open a local Markdown file");
    chooser.type(output ? Fl_Native_File_Chooser::BROWSE_SAVE_FILE : Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("Markdown files\t*.{md,markdown,mdown,mkd}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local file picker could not open.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string value(selected);
    if (value.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the 16 KiB path limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(value);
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

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path();
    if (root.empty()) return true;
    const UINT type = GetDriveTypeW(root.c_str());
    return type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_CDROM && type != DRIVE_RAMDISK;
#else
    (void)path;
    // Portable C++ cannot reliably tell a local mount from a network mount.
    return false;
#endif
}

[[nodiscard]] ReadResult read_bounded_markdown(const std::filesystem::path& path,
                                               std::stop_token cancellation) {
    ReadResult result;
    if (path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
        result.error = "The selected path exceeds the 16 KiB path limit.";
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
        result.error = "The selected file could not be opened for local reading.";
        return result;
    }
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    LARGE_INTEGER size{};
    const bool ordinary = GetFileType(file) == FILE_TYPE_DISK &&
        GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) != 0 &&
        (attributes.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0U &&
        GetFileSizeEx(file, &size) != 0 && size.QuadPart >= 0 &&
        static_cast<unsigned long long>(size.QuadPart) <= markdown::kMarkdownRepairMaximumInputBytes;
    if (!ordinary) {
        CloseHandle(file);
        result.error = "Choose an ordinary Markdown file no larger than 1 MiB.";
        return result;
    }
    result.contents.reserve(static_cast<std::size_t>(size.QuadPart));
    std::array<char, 16U << 10U> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            result.contents.clear();
            result.error = "Markdown loading was canceled.";
            return result;
        }
        DWORD count{};
        if (ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &count, nullptr) == 0) {
            CloseHandle(file);
            result.contents.clear();
            result.error = "The selected Markdown file could not be read completely.";
            return result;
        }
        if (count == 0U) break;
        if (count > markdown::kMarkdownRepairMaximumInputBytes - result.contents.size()) {
            CloseHandle(file);
            result.contents.clear();
            result.error = "The Markdown file grew beyond 1 MiB while it was read.";
            return result;
        }
        result.contents.append(chunk.data(), count);
    }
    CloseHandle(file);
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        result.error = "The selected file could not be opened without following its final path component.";
        return result;
    }
    struct stat information{};
    if (::fstat(descriptor, &information) != 0 || !S_ISREG(information.st_mode) || information.st_size < 0 ||
        static_cast<std::uintmax_t>(information.st_size) > markdown::kMarkdownRepairMaximumInputBytes) {
        ::close(descriptor);
        result.error = "Choose an ordinary Markdown file no larger than 1 MiB.";
        return result;
    }
    result.contents.reserve(static_cast<std::size_t>(information.st_size));
    std::array<char, 16U << 10U> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(descriptor);
            result.contents.clear();
            result.error = "Markdown loading was canceled.";
            return result;
        }
        const auto count = ::read(descriptor, chunk.data(), chunk.size());
        if (count == 0) break;
        if (count < 0) {
            if (errno == EINTR) continue;
            ::close(descriptor);
            result.contents.clear();
            result.error = "The selected Markdown file could not be read completely.";
            return result;
        }
        const auto amount = static_cast<std::size_t>(count);
        if (amount > markdown::kMarkdownRepairMaximumInputBytes - result.contents.size()) {
            ::close(descriptor);
            result.contents.clear();
            result.error = "The Markdown file grew beyond 1 MiB while it was read.";
            return result;
        }
        result.contents.append(chunk.data(), amount);
    }
    ::close(descriptor);
#endif
    if (cancellation.stop_requested()) {
        result.contents.clear();
        result.error = "Markdown loading was canceled.";
    } else if (result.contents.find('\0') != std::string::npos) {
        result.contents.clear();
        result.error = "The selected file contains NUL bytes and cannot be represented safely in the text editor.";
    }
    return result;
}

[[nodiscard]] bool write_new_markdown(const std::filesystem::path& source,
                                      const std::filesystem::path& destination,
                                      std::string_view bytes,
                                      std::stop_token cancellation,
                                      std::string& error) {
    if (cancellation.stop_requested()) {
        error = "Export was canceled before a file was created.";
        return false;
    }
    if (destination.filename().empty() || is_remote_path(destination)) {
        error = "Choose a local output path with a filename.";
        return false;
    }
    std::error_code compare_error;
    if (!source.empty() && std::filesystem::equivalent(source, destination, compare_error)) {
        error = "The preview must be exported to a new path; the source is never replaced.";
        return false;
    }
    if (compare_error && compare_error != std::errc::no_such_file_or_directory) {
        error = "The source and output paths could not be compared safely.";
        return false;
    }
    const auto parent = destination.parent_path().empty() ? std::filesystem::path(".") : destination.parent_path();
    std::error_code directory_error;
    if (!std::filesystem::is_directory(parent, directory_error) || directory_error) {
        error = "The output directory must already exist.";
        return false;
    }

#if defined(_WIN32)
    HANDLE file = CreateFileW(destination.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS
            ? "The destination already exists. Choose a different name; existing files are never replaced."
            : "A new Markdown output file could not be created.";
        return false;
    }
    bool succeeded = true;
    std::size_t position = 0U;
    while (succeeded && position < bytes.size()) {
        if (cancellation.stop_requested()) {
            error = "Export was canceled; the incomplete new file will be removed.";
            succeeded = false;
            break;
        }
        const DWORD request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - position, 1U << 20U));
        DWORD written{};
        if (WriteFile(file, bytes.data() + position, request, &written, nullptr) == 0 || written == 0U) {
            error = "The complete repaired preview could not be written.";
            succeeded = false;
            break;
        }
        position += written;
    }
    if (succeeded && (cancellation.stop_requested() || FlushFileBuffers(file) == 0)) {
        error = cancellation.stop_requested() ? "Export was canceled; the incomplete new file will be removed."
                                              : "The new Markdown file could not be flushed to disk.";
        succeeded = false;
    }
    if (!succeeded) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        (void)SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    }
    if (CloseHandle(file) == 0 && succeeded) {
        error = "The new Markdown file could not be closed cleanly.";
        succeeded = false;
    }
    return succeeded;
#else
    const int descriptor = ::open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                                  S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        error = errno == EEXIST ? "The destination already exists. Choose a different name; existing files are never replaced."
                                : "A new Markdown output file could not be created.";
        return false;
    }
    bool succeeded = true;
    std::size_t position = 0U;
    while (succeeded && position < bytes.size()) {
        if (cancellation.stop_requested()) {
            error = "Export was canceled; the incomplete new file will be removed.";
            succeeded = false;
            break;
        }
        const auto written = ::write(descriptor, bytes.data() + position,
                                     std::min<std::size_t>(bytes.size() - position, 1U << 20U));
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            error = "The complete repaired preview could not be written.";
            succeeded = false;
            break;
        }
        position += static_cast<std::size_t>(written);
    }
    if (succeeded && (cancellation.stop_requested() || ::fsync(descriptor) != 0)) {
        error = cancellation.stop_requested() ? "Export was canceled; the incomplete new file will be removed."
                                              : "The new Markdown file could not be flushed to disk.";
        succeeded = false;
    }
    if (::close(descriptor) != 0 && succeeded) {
        error = "The new Markdown file could not be closed cleanly.";
        succeeded = false;
    }
    if (!succeeded) (void)::unlink(destination.c_str());
    return succeeded;
#endif
}

[[nodiscard]] std::string format_report(const markdown::MarkdownRepairReport& report) {
    std::string text;
    text.reserve(std::min<std::size_t>(report.findings.size() * 100U + 256U, 1U << 20U));
    text.append("Input bytes: ").append(std::to_string(report.input_bytes));
    text.append("\nPreview bytes: ").append(std::to_string(report.output_bytes));
    text.append("\nSafe preview repairs: ").append(std::to_string(report.repair_count));
    text.append("\nFindings shown: ").append(std::to_string(report.findings.size()));
    if (report.findings_truncated) text.append("\nFinding list reached the core limit; additional findings are omitted.");
    text.append("\n\nRepairs are conservative suggestions. Review every changed line before export.\n");
    for (const auto& finding : report.findings) {
        text.push_back('\n');
        text.push_back('[');
        text.append(markdown::to_string(finding.kind));
        text.append("] line ").append(std::to_string(finding.line));
        text.append(" | byte ").append(std::to_string(finding.byte_offset));
        text.append(finding.repaired ? " | preview changed: " : " | lint only: ");
        text.append(finding.explanation.substr(0U, kFindingDisplayBytes));
        if (finding.explanation.size() > kFindingDisplayBytes) text.append("…");
        text.push_back('\n');
        if (text.size() >= 1U << 20U) {
            text.append("\nFinding display shortened at the 1 MiB UI limit.\n");
            break;
        }
    }
    return text;
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 36, label);
    button->labelsize(13);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] Fl_Multiline_Input* make_read_only(int x, int y, int width, int height, std::size_t maximum) {
    auto* field = new Fl_Multiline_Input(x, y, width, height);
    field->readonly(1);
    field->maximum_size(static_cast<int>(maximum));
    field->textsize(12);
    field->wrap(1);
    return field;
}

} // namespace

class MarkdownRepairWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) { build_page(); }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
    }

private:
    static void poll_callback(void* context) {
        auto* self = static_cast<Impl*>(context);
        if (self == nullptr) return;
        self->poll_completion();
        if (self->busy_) Fl::repeat_timeout(kPollSeconds, poll_callback, self);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    void bind(Fl_Widget* widget, Action action, std::size_t index) {
        contexts_[index] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[index]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = std::max(parent_tabs_->w(), 360);
        const int height = std::max(parent_tabs_->h(), 500);
        const int left = x + 18;
        const int full = width - 36;
        constexpr int gap = 10;
        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Markdown Repair");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 18, full, 48,
            "Inspect UTF-8 Markdown locally, review conservative repair suggestions, and export a separate preview. The source file is never changed; POSIX network mounts may not be distinguishable from local paths.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(13);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        open_button_ = make_button(left, y + 72, 190, "Open local Markdown…");
        preview_button_ = make_button(left + 200, y + 72, 190, "Build repair preview", true);
        cancel_button_ = make_button(left + 400, y + 72, 104, "Cancel");
        lint_only_ = new Fl_Check_Button(left + 514, y + 76, 180, 28, "Lint only (no edits)");
        lint_only_->value(0);
        export_button_ = make_button(left + 704, y + 72, 210, "Export preview as new file…");
        status_ = new Fl_Box(left, y + 112, full, 28, "Paste text or open a local file. Input limit: 1 MiB / 100,000 lines.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        const int column_gap = 14;
        const int column = (full - column_gap) / 2;
        const int right = left + column + column_gap;
        const int content_top = y + 145;
        const int remaining = std::max(270, height - 165);
        const int source_height = std::max(100, remaining / 3);
        const int report_height = std::max(100, remaining / 3);
        const int preview_height = std::max(100, remaining - source_height - report_height - 20);

        make_caption(left, content_top, column, "Source Markdown (editable, capped at 1 MiB)");
        source_ = new Fl_Multiline_Input(left, content_top + 23, column, source_height);
        source_->maximum_size(static_cast<int>(markdown::kMarkdownRepairMaximumInputBytes));
        source_->textsize(12);
        source_->wrap(1);
        source_->value("");
        bind(source_, Action::source_changed, 5U);

        make_caption(right, content_top, column, "Lint findings and coverage");
        findings_ = make_read_only(right, content_top + 23, column, report_height, 1U << 20U);
        findings_->value("No report yet. Core bounds: 1 MiB input, 100,000 lines, 10,000 findings, and 4 MiB output. Checks recognize fence, table, front-matter, heading, list indentation, escaping, and formatting-artifact patterns; this is not a full CommonMark or YAML parser and does not apply project-specific style rules.");

        const int preview_y = content_top + 23 + std::max(source_height, report_height) + 10;
        make_caption(left, preview_y, full, "Repaired preview (display capped at 1 MiB; export includes the bounded full preview)");
        preview_ = make_read_only(left, preview_y + 23, full, preview_height, kPreviewDisplayBytes + 64U);
        preview_->value("No preview generated. The core output is capped at 4 MiB.");

        bind(open_button_, Action::open, 0U);
        bind(preview_button_, Action::preview, 1U);
        bind(cancel_button_, Action::cancel, 2U);
        bind(export_button_, Action::export_preview, 3U);
        bind(lint_only_, Action::lint_only, 4U);
        page_->end();
        parent_tabs_->end();
    }

    static Fl_Box* make_caption(int x, int y, int width, const char* value) {
        auto* caption = new Fl_Box(x, y, width, 20, value);
        caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        caption->labelfont(FL_HELVETICA_BOLD);
        caption->labelsize(13);
        return caption;
    }

    void set_status(std::string_view value) {
        const auto bounded = std::string(value.substr(0U, 1U << 10U));
        status_->copy_label(bounded.c_str());
        status_->redraw();
    }

    void set_busy(bool busy) {
        busy_ = busy;
        set_active(open_button_, (busy ? 0 : 1) != 0);
        set_active(preview_button_, (busy ? 0 : 1) != 0);
        set_active(lint_only_, (busy ? 0 : 1) != 0);
        set_active(cancel_button_, (busy ? 1 : 0) != 0);
        set_active(export_button_, (!busy && report_.has_value() ? 1 : 0) != 0);
        set_active(source_, (busy ? 0 : 1) != 0);
    }

    void launch(std::string status, auto job) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        set_busy(true);
        set_status(status);
        worker_ = std::jthread([this, token, job = std::move(job)](std::stop_token thread_stop) mutable {
            (void)thread_stop;
            Completion result;
            try {
                result = job(token);
            } catch (const std::exception&) {
                result.status = "The bounded local operation stopped after a processing error.";
            } catch (...) {
                result.status = "The bounded local operation stopped after an unknown processing error.";
            }
            {
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(result);
            }
        });
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(completion_mutex_);
            if (completion_.has_value()) completed = std::move(completion_);
        }
        if (!completed.has_value()) return;
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completed->report.has_value()) {
            report_ = std::move(completed->report);
            findings_->value(format_report(*report_).c_str());
            const auto& full = report_->repaired_text;
            if (full.size() <= kPreviewDisplayBytes) {
                preview_->value(full.c_str());
            } else {
                std::string display(full.substr(0U, kPreviewDisplayBytes));
                display.append("\n\n[Preview display shortened. Export writes the complete core preview.]");
                preview_->value(display.c_str());
            }
        }
        if (completed->kind == Completion::Kind::loaded && completed->succeeded) {
            source_->value(completed->source.c_str());
            report_.reset();
            preview_->value("No preview generated for this source yet.");
            findings_->value("Source loaded. Build a preview to inspect supported checks.");
            source_path_ = std::move(pending_source_path_);
            set_active(preview_button_, (1) != 0);
            export_button_->deactivate();
        }
        if (completed->kind == Completion::Kind::exported && completed->succeeded) {
            set_status(completed->status);
            return;
        }
        set_status(completed->status);
        set_active(export_button_, (report_.has_value() ? 1 : 0) != 0);
    }

    void invalidate_preview(std::string_view reason) {
        report_.reset();
        findings_->value("Build a new lint or repair preview to inspect this source.");
        preview_->value("The prior preview was cleared because its source or mode changed.");
        export_button_->deactivate();
        set_status(reason);
    }

    void handle_action(Action action) {
        if (action == Action::cancel) {
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                set_status("Cancellation requested; waiting for the bounded operation to stop.");
            }
            return;
        }
        if (action == Action::lint_only || action == Action::source_changed) {
            if (!busy_) invalidate_preview(action == Action::lint_only
                ? "Lint mode changed. Build a new preview before exporting."
                : "Source changed. Build a new preview before exporting.");
            return;
        }
        if (action == Action::open) {
            std::string error;
            const auto selected = choose_path(false, error);
            if (!error.empty()) set_status(error);
            if (!selected.has_value()) return;
            pending_source_path_ = *selected;
            const auto path = *selected;
            launch("Reading selected local Markdown…", [this, path](std::stop_token token) {
                const auto result = read_bounded_markdown(path, token);
                Completion completion;
                completion.kind = Completion::Kind::loaded;
                completion.succeeded = result.error.empty();
                completion.source = result.contents;
                completion.status = result.error.empty()
                    ? "Markdown loaded locally. The source remains unchanged."
                    : result.error;
                return completion;
            });
            return;
        }
        if (action == Action::preview) {
            const char* value = source_->value();
            const std::string source = value == nullptr ? std::string{} : std::string(value);
            if (source.size() > markdown::kMarkdownRepairMaximumInputBytes) {
                set_status("Input exceeds the core 1 MiB limit; shorten the Markdown before previewing.");
                return;
            }
            const bool apply = lint_only_->value() == 0;
            launch(apply ? "Linting and building a conservative preview…" : "Linting without applying edits…",
                   [source, apply](std::stop_token token) {
                Completion completion;
                completion.kind = Completion::Kind::previewed;
                const auto result = markdown::repair_markdown(source, markdown::MarkdownRepairOptions{apply}, token);
                if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                    completion.status = error->message;
                    return completion;
                }
                completion.report = std::get<markdown::MarkdownRepairReport>(result);
                completion.succeeded = true;
                completion.status = "Preview ready. Review findings and the bounded output before exporting.";
                if (completion.report->findings_truncated) {
                    completion.status.append(" The core omitted findings after its safety cap.");
                }
                return completion;
            });
            return;
        }
        if (action == Action::export_preview) {
            if (!report_.has_value()) {
                set_status("Build a repair preview before exporting.");
                return;
            }
            std::string error;
            const auto selected = choose_path(true, error);
            if (!error.empty()) set_status(error);
            if (!selected.has_value()) return;
            const auto destination = *selected;
            const auto source_path = source_path_;
            const auto output = report_->repaired_text;
            launch("Creating a new Markdown preview file…", [source_path, destination, output](std::stop_token token) {
                Completion completion;
                completion.kind = Completion::Kind::exported;
                std::string write_error;
                completion.succeeded = write_new_markdown(source_path, destination, output, token, write_error);
                completion.status = completion.succeeded
                    ? "Preview exported to a new file. The source and any existing file were preserved."
                    : std::move(write_error);
                return completion;
            });
        }
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* open_button_{};
    Fl_Button* preview_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* export_button_{};
    Fl_Check_Button* lint_only_{};
    Fl_Box* status_{};
    Fl_Multiline_Input* source_{};
    Fl_Multiline_Input* findings_{};
    Fl_Multiline_Input* preview_{};
    std::array<ActionContext, 6U> contexts_{};
    std::filesystem::path source_path_;
    std::filesystem::path pending_source_path_;
    std::optional<markdown::MarkdownRepairReport> report_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::stop_source cancellation_;
    std::jthread worker_;
    bool busy_{};
};

MarkdownRepairWorkspace::MarkdownRepairWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

MarkdownRepairWorkspace::~MarkdownRepairWorkspace() = default;

} // namespace nudglet::desktop
