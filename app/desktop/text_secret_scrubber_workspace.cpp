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

#include "text_secret_scrubber_workspace.h"

#include "nudglet/diagnostics/text_secret_scrubber.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>
#include <FL/fl_draw.H>

#include <algorithm>
#include <array>
#include <cstddef>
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

namespace secret = nudglet::diagnostics;

constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumReadChunkBytes = 16U << 10U;
constexpr std::size_t kMaximumFindingPageSize = 50U;
constexpr double kPollSeconds = 0.10;

enum class Action { open, scrub, cancel, previous_page, next_page, export_preview, source_changed };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    enum class Kind { loaded, scrubbed, exported } kind{Kind::scrubbed};
    std::optional<secret::TextSecretScrubberReport> report;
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
    chooser.title(output ? "Export redacted preview as a new file" : "Open a local UTF-8 text file");
    chooser.type(output ? Fl_Native_File_Chooser::BROWSE_SAVE_FILE : Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("Text files\t*.{txt,text,md,markdown,csv,json,jsonl,ndjson,yaml,yml,toml,xml,html,htm,ini,conf,log,env}\nAll files\t*");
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
    // Portable C++ cannot reliably distinguish a local mount from a network mount.
    return false;
#endif
}

[[nodiscard]] ReadResult read_bounded_text(const std::filesystem::path& path, std::stop_token cancellation) {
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
        static_cast<unsigned long long>(size.QuadPart) <= secret::kTextSecretScrubberMaximumInputBytes;
    if (!ordinary) {
        CloseHandle(file);
        result.error = "Choose an ordinary local file no larger than 1 MiB.";
        return result;
    }
    result.contents.reserve(static_cast<std::size_t>(size.QuadPart));
    std::array<char, kMaximumReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            result.contents.clear();
            result.error = "Text loading was canceled.";
            return result;
        }
        DWORD count{};
        if (ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &count, nullptr) == 0) {
            CloseHandle(file);
            result.contents.clear();
            result.error = "The selected text file could not be read completely.";
            return result;
        }
        if (count == 0U) break;
        if (count > secret::kTextSecretScrubberMaximumInputBytes - result.contents.size()) {
            CloseHandle(file);
            result.contents.clear();
            result.error = "The file grew beyond the 1 MiB text limit while it was read.";
            return result;
        }
        result.contents.append(chunk.data(), count);
    }
    CloseHandle(file);
#else
    int flags = O_RDONLY | O_CLOEXEC;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(path.c_str(), flags);
    if (descriptor < 0) {
        result.error = "The selected file could not be opened for local reading.";
        return result;
    }
    struct stat details {};
    if (::fstat(descriptor, &details) != 0 || !S_ISREG(details.st_mode) || details.st_size < 0 ||
        static_cast<unsigned long long>(details.st_size) > secret::kTextSecretScrubberMaximumInputBytes) {
        ::close(descriptor);
        result.error = "Choose an ordinary local file no larger than 1 MiB.";
        return result;
    }
    result.contents.reserve(static_cast<std::size_t>(details.st_size));
    std::array<char, kMaximumReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(descriptor);
            result.contents.clear();
            result.error = "Text loading was canceled.";
            return result;
        }
        const auto count = ::read(descriptor, chunk.data(), chunk.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) {
            ::close(descriptor);
            result.contents.clear();
            result.error = "The selected text file could not be read completely.";
            return result;
        }
        if (count == 0) break;
        const auto amount = static_cast<std::size_t>(count);
        if (amount > secret::kTextSecretScrubberMaximumInputBytes - result.contents.size()) {
            ::close(descriptor);
            result.contents.clear();
            result.error = "The file grew beyond the 1 MiB text limit while it was read.";
            return result;
        }
        result.contents.append(chunk.data(), amount);
    }
    ::close(descriptor);
#endif
    if (result.contents.find('\0') != std::string::npos) {
        result.contents.clear();
        result.error = "The selected file contains a NUL byte and is not accepted as UTF-8 text.";
    }
    return result;
}

[[nodiscard]] std::optional<secret::TextSecretScrubberOptions> read_patterns(std::string_view input,
                                                                              std::string& error) {
    secret::TextSecretScrubberOptions options;
    std::size_t total_bytes = 0U;
    while (!input.empty()) {
        const auto newline = input.find('\n');
        auto literal = input.substr(0U, newline);
        if (!literal.empty() && literal.back() == '\r') literal.remove_suffix(1U);
        if (!literal.empty()) {
            if (literal.size() > secret::kTextSecretScrubberMaximumPatternBytes ||
                total_bytes > secret::kTextSecretScrubberMaximumTotalPatternBytes - literal.size()) {
                error = "Custom identifiers are limited to 256 bytes each and 4 KiB total.";
                return std::nullopt;
            }
            if (options.custom_patterns.size() == secret::kTextSecretScrubberMaximumCustomPatterns) {
                error = "Enter at most 32 custom identifiers, one per line.";
                return std::nullopt;
            }
            total_bytes += literal.size();
            options.custom_patterns.push_back({std::string(literal)});
        }
        if (newline == std::string_view::npos) break;
        input.remove_prefix(newline + 1U);
    }
    return options;
}

[[nodiscard]] bool write_new_preview(const std::filesystem::path& source,
                                     const std::filesystem::path& destination,
                                     std::string_view contents,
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
        error = "Choose a new output path. The source file is never replaced.";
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
            ? "That output already exists. Choose another name; existing files are never replaced."
            : "A new redacted preview file could not be created.";
        return false;
    }
    bool succeeded = true;
    std::size_t position = 0U;
    while (succeeded && position < contents.size()) {
        if (cancellation.stop_requested()) {
            error = "Export was canceled; the incomplete new file will be removed.";
            succeeded = false;
            break;
        }
        const DWORD request = static_cast<DWORD>(std::min<std::size_t>(contents.size() - position, 1U << 20U));
        DWORD written{};
        if (WriteFile(file, contents.data() + position, request, &written, nullptr) == 0 || written == 0U) {
            error = "The complete redacted preview could not be written.";
            succeeded = false;
            break;
        }
        position += written;
    }
    if (succeeded && (cancellation.stop_requested() || FlushFileBuffers(file) == 0)) {
        error = cancellation.stop_requested() ? "Export was canceled; the incomplete new file will be removed."
                                              : "The new preview file could not be flushed to disk.";
        succeeded = false;
    }
    if (!succeeded) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        (void)SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    }
    if (CloseHandle(file) == 0 && succeeded) {
        error = "The new preview file could not be closed cleanly.";
        succeeded = false;
    }
    return succeeded;
#else
    int flags = O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(destination.c_str(), flags, S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        error = errno == EEXIST ? "That output already exists. Choose another name; existing files are never replaced."
                                : "A new redacted preview file could not be created.";
        return false;
    }
    bool succeeded = true;
    std::size_t position = 0U;
    while (succeeded && position < contents.size()) {
        if (cancellation.stop_requested()) {
            error = "Export was canceled; the incomplete new file will be removed.";
            succeeded = false;
            break;
        }
        const auto written = ::write(descriptor, contents.data() + position,
                                     std::min<std::size_t>(contents.size() - position, 1U << 20U));
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            error = "The complete redacted preview could not be written.";
            succeeded = false;
            break;
        }
        position += static_cast<std::size_t>(written);
    }
    if (succeeded && (cancellation.stop_requested() || ::fsync(descriptor) != 0)) {
        error = cancellation.stop_requested() ? "Export was canceled; the incomplete new file will be removed."
                                              : "The new preview file could not be flushed to disk.";
        succeeded = false;
    }
    if (::close(descriptor) != 0 && succeeded) {
        error = "The new preview file could not be closed cleanly.";
        succeeded = false;
    }
    if (!succeeded) (void)::unlink(destination.c_str());
    return succeeded;
#endif
}

void make_caption(int x, int y, int width, const char* text) {
    auto* box = new Fl_Box(x, y, width, 22, text);
    box->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    box->labelfont(FL_HELVETICA_BOLD);
    box->labelsize(13);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 34, text);
    button->labelsize(13);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

} // namespace

class TextSecretScrubberWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) {
        build_page();
        Fl::add_timeout(kPollSeconds, poll_callback, this);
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
        Fl::repeat_timeout(kPollSeconds, poll_callback, self);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    static void finding_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_finding();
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
        const int left = x + 22;
        const int full = std::max(100, width - 44);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Secret Scrubber");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 28, full, 52,
            "Inspect UTF-8 text locally for likely credentials and personal identifiers. Findings show only category and byte range; matched values are not retained in findings. Review the explicit redacted preview before exporting a new file. The source file is never modified.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(13);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        open_button_ = make_button(left, y + 84, 182, "Open local text…");
        scrub_button_ = make_button(left + 194, y + 84, 188, "Find and redact preview", true);
        cancel_button_ = make_button(left + 394, y + 84, 100, "Cancel");
        cancel_button_->deactivate();
        export_button_ = make_button(left + 506, y + 84, 220, "Export redacted preview…");
        export_button_->deactivate();
        status_ = new Fl_Box(left + 742, y + 84, std::max(100, full - 742), 38,
                             "Paste UTF-8 text or open a local text file.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        make_caption(left, y + 127, full, "UTF-8 source text (up to 1 MiB; native DOCX, ODT, PDF, and image containers are not parsed)");
        source_ = new Fl_Multiline_Input(left, y + 150, full, 160);
        source_->maximum_size(static_cast<int>(secret::kTextSecretScrubberMaximumInputBytes));
        source_->textsize(12);
        source_->when(FL_WHEN_CHANGED);
        source_->callback(action_callback, &contexts_[6]);
        source_->value("");

        make_caption(left, y + 313, full,
                     "Optional exact custom identifiers — one per line, blank lines ignored; literals are case-sensitive");
        patterns_ = new Fl_Multiline_Input(left, y + 336, full, 52);
        patterns_->maximum_size(static_cast<int>(secret::kTextSecretScrubberMaximumTotalPatternBytes + 128U));
        patterns_->textsize(12);

        summary_ = new Fl_Box(left, y + 393, full, 34,
                              "No scan yet. UTF-8 is validated and core limits apply before a preview is created.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(12);

        make_caption(left, y + 430, full, "Findings — matched text is never shown");
        findings_ = new Fl_Browser(left, y + 453, full, 82);
        findings_->type(FL_HOLD_BROWSER);
        findings_->textsize(12);
        findings_->callback(finding_callback, this);
        previous_button_ = make_button(left, y + 540, 132, "Previous findings");
        next_button_ = make_button(left + 144, y + 540, 132, "Next findings");
        previous_button_->deactivate();
        next_button_->deactivate();
        page_status_ = new Fl_Box(left + 292, y + 540, std::max(100, full - 292), 34,
                                  "No findings to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_status_->labelsize(12);

        make_caption(left, y + 577, full, "Redacted preview — all detected ranges appear as [REDACTED]");
        preview_ = new Fl_Multiline_Input(left, y + 600, full, std::max(80, height - 622));
        preview_->readonly(1);
        preview_->textsize(12);
        preview_->maximum_size(static_cast<int>(secret::kTextSecretScrubberMaximumInputBytes +
                                                secret::kTextSecretScrubberMaximumMatches * 10U));
        preview_->wrap(1);
        preview_->value("A new redacted preview will appear after scanning. The source file is never modified.");

        bind(open_button_, Action::open, 0U);
        bind(scrub_button_, Action::scrub, 1U);
        bind(cancel_button_, Action::cancel, 2U);
        bind(previous_button_, Action::previous_page, 3U);
        bind(next_button_, Action::next_page, 4U);
        bind(export_button_, Action::export_preview, 5U);
        contexts_[6] = ActionContext{this, Action::source_changed};
        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string_view value) {
        status_->copy_label(std::string(value).c_str());
    }

    template <typename Work>
    void launch(std::string_view label, Work work) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        set_busy(true);
        set_status(label);
        try {
            worker_ = std::jthread([this, token, work = std::move(work)](std::stop_token thread_token) mutable {
                (void)thread_token;
                Completion completion;
                try {
                    completion = work(token);
                } catch (const std::exception&) {
                    completion.status = "The local operation could not complete.";
                } catch (...) {
                    completion.status = "The local operation could not complete.";
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("A local worker could not be started.");
        }
    }

    void set_busy(bool busy) {
        busy_ = busy;
        source_->activate();
        patterns_->activate();
        open_button_->activate();
        scrub_button_->activate();
        findings_->activate();
        if (busy) {
            source_->deactivate();
            patterns_->deactivate();
            open_button_->deactivate();
            scrub_button_->deactivate();
            findings_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
            export_button_->deactivate();
            cancel_button_->activate();
        } else {
            cancel_button_->deactivate();
            update_page_controls();
            set_active(export_button_, (report_.has_value() ? 1 : 0) != 0);
        }
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(completion_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completed->kind == Completion::Kind::loaded) {
            if (!completed->succeeded) {
                set_status(completed->status);
                return;
            }
            source_->value(completed->source.c_str());
            source_path_ = std::move(pending_source_path_);
            invalidate_preview("Text loaded locally. Source remains unchanged; run the scan to build a new preview.");
            return;
        }
        if (completed->kind == Completion::Kind::scrubbed) {
            if (!completed->succeeded || !completed->report) {
                set_status(completed->status);
                return;
            }
            report_ = std::move(completed->report);
            page_index_ = 0U;
            render_findings();
            preview_->value(report_->redacted_preview.c_str());
            const std::string summary = "Preview ready: " + std::to_string(report_->findings.size()) +
                " merged finding(s), " + std::to_string(report_->input_bytes) + " source bytes, " +
                std::to_string(report_->preview_bytes) + " redacted preview bytes. Categories and byte ranges only; matched values are not retained in findings.";
            summary_->copy_label(summary.c_str());
            export_button_->activate();
            set_status(completed->status);
            return;
        }
        set_status(completed->status);
    }

    void render_findings() {
        findings_->clear();
        if (!report_ || report_->findings.empty()) {
            page_status_->copy_label("No likely secrets found within the supported UTF-8 text checks.");
            update_page_controls();
            return;
        }
        const auto first = page_index_ * kMaximumFindingPageSize;
        const auto last = std::min(report_->findings.size(), first + kMaximumFindingPageSize);
        for (std::size_t index = first; index < last; ++index) {
            const auto& finding = report_->findings[index];
            std::string line = "#" + std::to_string(index + 1U) + "  bytes " +
                std::to_string(finding.start_byte) + "–" + std::to_string(finding.end_byte) + "  [";
            for (std::size_t kind = 0U; kind < finding.kinds.size(); ++kind) {
                if (kind != 0U) line.append(", ");
                line.append(secret::to_string(finding.kinds[kind]));
            }
            line.push_back(']');
            findings_->add(line.c_str());
        }
        const std::string label = "Findings " + std::to_string(first + 1U) + "–" +
            std::to_string(last) + " of " + std::to_string(report_->findings.size()) +
            ". Select a row to see its range and categories; matched text is omitted.";
        page_status_->copy_label(label.c_str());
        update_page_controls();
    }

    void show_selected_finding() {
        if (!report_ || findings_->value() <= 0) return;
        const auto index = page_index_ * kMaximumFindingPageSize +
                           static_cast<std::size_t>(findings_->value() - 1);
        if (index >= report_->findings.size()) return;
        const auto& finding = report_->findings[index];
        std::string detail = "Finding #" + std::to_string(index + 1U) + ", byte range [" +
            std::to_string(finding.start_byte) + ", " + std::to_string(finding.end_byte) + "), categories: ";
        for (std::size_t kind = 0U; kind < finding.kinds.size(); ++kind) {
            if (kind != 0U) detail.append(", ");
            detail.append(secret::to_string(finding.kinds[kind]));
        }
        detail.append(". The matched value is not stored in this finding.");
        page_status_->copy_label(detail.c_str());
    }

    void update_page_controls() {
        if (!report_ || report_->findings.size() <= kMaximumFindingPageSize) {
            previous_button_->deactivate();
            next_button_->deactivate();
            return;
        }
        if (page_index_ == 0U) previous_button_->deactivate();
        else previous_button_->activate();
        const auto page_count = (report_->findings.size() + kMaximumFindingPageSize - 1U) /
                                kMaximumFindingPageSize;
        if (page_index_ + 1U >= page_count) next_button_->deactivate();
        else next_button_->activate();
    }

    void invalidate_preview(std::string_view reason) {
        report_.reset();
        findings_->clear();
        preview_->value("The prior preview was cleared because its source changed. Run the scan again to review the updated text.");
        summary_->copy_label("No current preview. The source is never changed by this tool.");
        export_button_->deactivate();
        page_index_ = 0U;
        render_findings();
        set_status(reason);
    }

    void handle_action(Action action) {
        if (action == Action::cancel) {
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                set_status("Cancellation requested; waiting for the bounded local operation to stop.");
            }
            return;
        }
        if (action == Action::source_changed) {
            if (!busy_) invalidate_preview("Source text changed. Run the scan again before exporting.");
            return;
        }
        if (action == Action::previous_page) {
            if (page_index_ > 0U) {
                --page_index_;
                render_findings();
            }
            return;
        }
        if (action == Action::next_page) {
            if (report_ && (page_index_ + 1U) * kMaximumFindingPageSize < report_->findings.size()) {
                ++page_index_;
                render_findings();
            }
            return;
        }
        if (busy_) return;
        if (action == Action::open) {
            std::string error;
            const auto selected = choose_path(false, error);
            if (!error.empty()) set_status(error);
            if (!selected) return;
            pending_source_path_ = *selected;
            const auto path = *selected;
            launch("Reading the selected local UTF-8 file…", [path](std::stop_token token) {
                Completion result;
                result.kind = Completion::Kind::loaded;
                auto loaded = read_bounded_text(path, token);
                result.succeeded = loaded.error.empty();
                result.source = std::move(loaded.contents);
                result.status = result.succeeded ? "Text loaded locally; the source file was not modified."
                                                 : std::move(loaded.error);
                return result;
            });
            return;
        }
        if (action == Action::scrub) {
            const char* input = source_->value();
            const std::string source = input == nullptr ? std::string{} : std::string(input);
            if (source.size() > secret::kTextSecretScrubberMaximumInputBytes) {
                set_status("Input exceeds the 1 MiB limit. Reduce the text before scanning.");
                return;
            }
            const char* raw_patterns = patterns_->value();
            std::string pattern_error;
            auto options = read_patterns(raw_patterns == nullptr ? std::string_view{} : std::string_view(raw_patterns),
                                         pattern_error);
            if (!options) {
                set_status(pattern_error);
                return;
            }
            report_.reset();
            findings_->clear();
            preview_->value("Scanning locally. No preview is available until the operation completes.");
            summary_->copy_label("Scan in progress. The source text remains unchanged.");
            launch("Scanning locally for likely sensitive values…", [source, options = std::move(*options)](std::stop_token token) {
                Completion result;
                result.kind = Completion::Kind::scrubbed;
                auto scrubbed = secret::scrub_text_secrets(source, options, token);
                if (const auto* error = std::get_if<nudglet::OperationError>(&scrubbed)) {
                    result.status = error->message;
                    return result;
                }
                result.report = std::get<secret::TextSecretScrubberReport>(std::move(scrubbed));
                result.succeeded = true;
                result.status = "Scan complete. Review the redacted preview; the source remains unchanged.";
                return result;
            });
            return;
        }
        if (action == Action::export_preview) {
            if (!report_) {
                set_status("Run a scan and review its redacted preview before exporting.");
                return;
            }
            std::string error;
            const auto selected = choose_path(true, error);
            if (!error.empty()) set_status(error);
            if (!selected) return;
            const auto destination = *selected;
            const auto source_path = source_path_;
            const auto redacted = report_->redacted_preview;
            launch("Creating a new redacted text file…", [source_path, destination, redacted](std::stop_token token) {
                Completion result;
                result.kind = Completion::Kind::exported;
                std::string write_error;
                result.succeeded = write_new_preview(source_path, destination, redacted, token, write_error);
                result.status = result.succeeded
                    ? "Redacted preview saved as a new file. The source and any existing files were preserved."
                    : std::move(write_error);
                return result;
            });
        }
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* open_button_{};
    Fl_Button* scrub_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* export_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Box* page_status_{};
    Fl_Multiline_Input* source_{};
    Fl_Multiline_Input* patterns_{};
    Fl_Browser* findings_{};
    Fl_Multiline_Input* preview_{};
    std::array<ActionContext, 7U> contexts_{};
    std::filesystem::path source_path_;
    std::filesystem::path pending_source_path_;
    std::optional<secret::TextSecretScrubberReport> report_;
    std::size_t page_index_{};
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::stop_source cancellation_;
    std::jthread worker_;
    bool busy_{};
};

TextSecretScrubberWorkspace::TextSecretScrubberWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

TextSecretScrubberWorkspace::~TextSecretScrubberWorkspace() = default;

} // namespace nudglet::desktop
