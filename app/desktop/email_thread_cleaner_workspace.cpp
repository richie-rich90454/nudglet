// SPDX-License-Identifier: GPL-3.0-only
#include "email_thread_cleaner_workspace.h"

#include "nudglet/diagnostics/email_thread_cleaner.h"
#include "nudglet/utility/text_input.h"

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
#include <cerrno>
#include <cstddef>
#include <filesystem>
#include <fstream>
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

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

namespace email = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumRows = 300U;
constexpr std::size_t kMaximumDisplayedExcerptBytes = 8U * 1024U;

enum class Action { open, preview, cancel, copy, save, reveal_excerpt, hide_excerpt };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::string status;
    std::string loaded_text;
    std::optional<email::EmailThreadCleanerReport> report;
    std::size_t generation{};
    bool load{};
    bool succeeded{};
};

[[nodiscard]] std::string removal_label(const email::EmailThreadRemoval& removal, std::size_t index) {
    std::string label = std::to_string(index + 1U);
    label.append("  ").append(email::to_string(removal.kind)).append("  lines ");
    label.append(std::to_string(removal.first_line)).append("–").append(std::to_string(removal.last_line));
    label.append("  (").append(std::to_string(removal.removed_lines)).append(" lines)");
    return label;
}

[[nodiscard]] std::string error_text(std::string_view operation, const nudglet::OperationError& error) {
    std::string message(operation);
    message.append(" could not complete (").append(nudglet::to_string(error.code)).append("): ");
    message.append(error.message);
    return message;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_text_file(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Open copied email text");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("Text files\t*.txt\nMarkdown files\t*.md\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local file picker could not open.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string encoded(filename);
    if (encoded.size() > 16U * 1024U) {
        error = "The selected path exceeds the 16 KiB path limit.";
        return std::nullopt;
    }
    try {
        return std::filesystem::u8path(encoded);
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path> choose_output_file(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Save cleaned email as a new file");
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(0);
    chooser.filter("Text files\t*.txt\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local save picker could not open.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string encoded(filename);
    if (encoded.size() > 16U * 1024U) {
        error = "The selected path exceeds the 16 KiB path limit.";
        return std::nullopt;
    }
    try {
        return std::filesystem::u8path(encoded);
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] bool write_exclusive_and_verify(const std::filesystem::path& path, std::string_view bytes,
                                              std::string& error) {
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE | GENERIC_READ | DELETE, 0U, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS
                    ? "That destination already exists; choose a new filename."
                    : "The output file could not be created exclusively.";
        return false;
    }
    bool success = true;
    std::size_t written = 0U;
    while (written < bytes.size()) {
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - written, 1U << 20U));
        DWORD actual = 0U;
        if (!WriteFile(file, bytes.data() + written, amount, &actual, nullptr) || actual == 0U) {
            success = false;
            break;
        }
        written += actual;
    }
    if (success && !FlushFileBuffers(file)) success = false;
    LARGE_INTEGER size{};
    if (success && (!GetFileSizeEx(file, &size) || size.QuadPart < 0 ||
                    static_cast<unsigned long long>(size.QuadPart) != bytes.size())) {
        success = false;
    }
    if (success && SetFilePointer(file, 0, nullptr, FILE_BEGIN) == INVALID_SET_FILE_POINTER &&
        GetLastError() != NO_ERROR) {
        success = false;
    }
    std::string readback;
    if (success) {
        readback.resize(bytes.size());
        std::size_t offset = 0U;
        while (offset < readback.size()) {
            const auto amount = static_cast<DWORD>(std::min<std::size_t>(readback.size() - offset, 1U << 20U));
            DWORD actual = 0U;
            if (!ReadFile(file, readback.data() + offset, amount, &actual, nullptr) || actual == 0U) {
                success = false;
                break;
            }
            offset += actual;
        }
        if (success && std::string_view(readback) != bytes) success = false;
    }
    CloseHandle(file);
    if (!success) {
        const bool removed = DeleteFileW(path.c_str()) != 0;
        error = removed
                    ? "The new output could not be completely written and verified; its partial file was removed."
                    : "The new output could not be verified, and the partial file could not be removed.";
        return false;
    }
#else
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                                  S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        error = errno == EEXIST ? "That destination already exists; choose a new filename."
                                : "The output file could not be created exclusively.";
        return false;
    }
    bool success = true;
    std::size_t written = 0U;
    while (written < bytes.size()) {
        const auto amount = ::write(descriptor, bytes.data() + written, bytes.size() - written);
        if (amount <= 0) {
            success = false;
            break;
        }
        written += static_cast<std::size_t>(amount);
    }
    if (success && ::fsync(descriptor) != 0) success = false;
    struct stat status {};
    if (success && (::fstat(descriptor, &status) != 0 || status.st_size < 0 ||
                    static_cast<std::size_t>(status.st_size) != bytes.size())) {
        success = false;
    }
    std::string readback;
    if (success) {
        readback.resize(bytes.size());
        std::size_t offset = 0U;
        while (offset < readback.size()) {
            const auto amount = ::pread(descriptor, readback.data() + offset, readback.size() - offset,
                                        static_cast<off_t>(offset));
            if (amount <= 0) {
                success = false;
                break;
            }
            offset += static_cast<std::size_t>(amount);
        }
        if (success && std::string_view(readback) != bytes) success = false;
    }
    ::close(descriptor);
    if (!success) {
        std::error_code remove_error;
        std::filesystem::remove(path, remove_error);
        error = remove_error
                    ? "The new output could not be verified, and the partial file could not be removed."
                    : "The new output could not be completely written and verified; its partial file was removed.";
        return false;
    }
#endif
    return true;
}

} // namespace

class EmailThreadCleanerWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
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
    static void widget_callback(Fl_Widget*, void* raw) {
        auto* context = static_cast<ActionContext*>(raw);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->perform(context->action);
    }

    static void input_changed_callback(Fl_Widget*, void* raw) {
        auto* self = static_cast<Impl*>(raw);
        if (self != nullptr) self->source_changed();
    }

    static void removals_changed_callback(Fl_Widget*, void* raw) {
        auto* self = static_cast<Impl*>(raw);
        if (self != nullptr) self->removal_selection_changed();
    }

    static void poll_callback(void* raw) {
        auto* self = static_cast<Impl*>(raw);
        if (self != nullptr) self->poll();
    }

    void bind(Fl_Widget* widget, Action action) {
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        widget->callback(widget_callback, context.get());
        contexts_.push_back(std::move(context));
    }

    Fl_Button* add_button(int x, int y, int width, const char* text, Action action, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 34, text);
        button->labelsize(13);
        if (primary) button->labelfont(FL_HELVETICA_BOLD);
        bind(button, action);
        return button;
    }

    Fl_Check_Button* add_check(int x, int y, const char* text, bool selected) {
        auto* button = new Fl_Check_Button(x, y, 24, 24, text);
        button->value(selected ? 1 : 0);
        button->labelsize(12);
        return button;
    }

    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        constexpr int inset = 14;
        const int content_width = std::max(180, width - inset * 2);
        const int left = x + inset;

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Email Thread Cleaner");
        page_->begin();

        auto* title = new Fl_Box(left, y + 8, content_width, 28, "Email Thread Cleaner");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_HELVETICA_BOLD);
        title->labelsize(17);

        auto* disclosure = new Fl_Box(
            left, y + 38, content_width, 42,
            "Paste a copied conversation or open a local UTF-8 text file. Cleaning is heuristic: review every removal. The source is never changed; export creates and verifies a new file.");
        disclosure->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        disclosure->labelsize(12);

        open_button_ = add_button(left, y + 84, 116, "Open text", Action::open);
        preview_button_ = add_button(left + 124, y + 84, 132, "Clean preview", Action::preview, true);
        cancel_button_ = add_button(left + 264, y + 84, 88, "Cancel", Action::cancel);
        cancel_button_->deactivate();
        copy_button_ = add_button(left + 360, y + 84, 118, "Copy preview", Action::copy);
        copy_button_->deactivate();
        save_button_ = add_button(left + 486, y + 84, 112, "Save new file", Action::save);
        save_button_->deactivate();
        status_ = new Fl_Box(left + 606, y + 84, std::max(90, content_width - 606), 34,
                             "Nothing is removed until you review the preview.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        const int options_y = y + 124;
        quoted_ = add_check(left, options_y, "Quoted replies", true);
        signature_ = add_check(left + 160, options_y, "Signatures", true);
        forwarded_ = add_check(left + 286, options_y, "Forward headers", true);
        footers_ = add_check(left + 450, options_y, "Repeated footers", true);
        mailing_list_ = add_check(left + 616, options_y, "Mailing list text", true);

        const int panes_y = y + 158;
        const int panes_height = std::max(180, height - 174);
        const int gap = 10;
        const int pane_width = std::max(160, (content_width - gap * 2) / 3);
        const int output_x = left + pane_width + gap;
        const int removals_x = output_x + pane_width + gap;
        auto add_caption = [](int px, int py, int pw, const char* label) {
            auto* caption = new Fl_Box(px, py, pw, 22, label);
            caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
            caption->labelfont(FL_HELVETICA_BOLD);
            caption->labelsize(13);
        };
        add_caption(left, panes_y, pane_width, "Original message — unchanged");
        source_ = new Fl_Multiline_Input(left, panes_y + 24, pane_width, panes_height - 24);
        source_->maximum_size(static_cast<int>(email::kEmailThreadCleanerMaximumInputBytes));
        source_->textsize(12);
        source_->when(FL_WHEN_CHANGED);
        source_->callback(input_changed_callback, this);

        add_caption(output_x, panes_y, pane_width, "Cleaned preview — review before use");
        preview_ = new Fl_Multiline_Input(output_x, panes_y + 24, pane_width, panes_height - 24);
        preview_->maximum_size(static_cast<int>(email::kEmailThreadCleanerMaximumInputBytes));
        preview_->textsize(12);
        preview_->readonly(1);

        add_caption(removals_x, panes_y, pane_width, "Detected removals — select a line range");
        removals_ = new Fl_Browser(removals_x, panes_y + 24, pane_width, panes_height - 24);
        removals_->type(FL_HOLD_BROWSER);
        removals_->textsize(12);
        removals_->when(FL_WHEN_CHANGED);
        removals_->callback(removals_changed_callback, this);

        const int removal_body_y = panes_y + 24;
        const int removal_body_height = panes_height - 24;
        const int excerpt_height = std::clamp(removal_body_height / 3, 48, 180);
        const int removal_caption_height = 22;
        const int excerpt_buttons_height = 34;
        const int section_gaps = 14;
        const int removal_list_height =
            std::max(40, removal_body_height - excerpt_height - removal_caption_height -
                                excerpt_buttons_height - section_gaps);
        removals_->resize(removals_x, removal_body_y, pane_width, removal_list_height);

        const int excerpt_caption_y = removal_body_y + removal_list_height + 4;
        add_caption(removals_x, excerpt_caption_y, pane_width, "Selected removal — hidden until revealed");
        const int excerpt_buttons_y = excerpt_caption_y + removal_caption_height;
        const int button_gap = 6;
        const int excerpt_button_width = (pane_width - button_gap) / 2;
        reveal_excerpt_button_ = add_button(removals_x, excerpt_buttons_y, excerpt_button_width,
                                            "Reveal excerpt", Action::reveal_excerpt);
        hide_excerpt_button_ = add_button(removals_x + excerpt_button_width + button_gap, excerpt_buttons_y,
                                          excerpt_button_width, "Hide excerpt", Action::hide_excerpt);
        reveal_excerpt_button_->deactivate();
        hide_excerpt_button_->deactivate();
        const int excerpt_y = excerpt_buttons_y + excerpt_buttons_height + 4;
        const int excerpt_view_height =
            std::max(32, removal_body_y + removal_body_height - excerpt_y);
        excerpt_view_ = new Fl_Multiline_Input(removals_x, excerpt_y, pane_width, excerpt_view_height);
        excerpt_view_->maximum_size(static_cast<int>(kMaximumDisplayedExcerptBytes + 160U));
        excerpt_view_->textsize(11);
        excerpt_view_->readonly(1);
        excerpt_view_->value("Removed source text stays hidden until you reveal an individual range.");

        page_->end();
        parent_->end();
        update_controls();
    }

    void set_status(std::string value) {
        status_text_ = std::move(value);
        status_->copy_label(status_text_.c_str());
        status_->redraw();
    }

    void clear_result() {
        has_current_preview_ = false;
        current_preview_.clear();
        current_report_.reset();
        selected_removal_.reset();
        preview_->value("");
        removals_->clear();
        excerpt_view_->value("Removed source text stays hidden until you reveal an individual range.");
        reveal_excerpt_button_->deactivate();
        hide_excerpt_button_->deactivate();
        copy_button_->deactivate();
        save_button_->deactivate();
    }

    void source_changed() {
        ++generation_;
        clear_result();
        if (active_) {
            cancellation_.request_stop();
            set_status("Canceling the outdated preview. The original text stays unchanged.");
        } else {
            set_status("Source changed. Run a new preview to review current text.");
        }
        update_controls();
    }

    void perform(Action action) {
        switch (action) {
        case Action::open:
            open_file();
            break;
        case Action::preview:
            start_preview();
            break;
        case Action::cancel:
            cancellation_.request_stop();
            set_status("Cancel requested; the current source remains untouched.");
            break;
        case Action::copy:
            if (has_current_preview_) {
                Fl::copy(current_preview_.data(), static_cast<int>(current_preview_.size()), 1);
                set_status("Reviewed preview copied to the clipboard.");
            }
            break;
        case Action::save:
            save_new_file();
            break;
        case Action::reveal_excerpt:
            reveal_selected_excerpt();
            break;
        case Action::hide_excerpt:
            hide_selected_excerpt();
            set_status("The selected source excerpt is hidden again.");
            break;
        }
    }

    void open_file() {
        if (active_) return;
        std::string chooser_error;
        const auto path = choose_text_file(chooser_error);
        if (!chooser_error.empty()) set_status(std::move(chooser_error));
        if (!path.has_value()) return;
        start_load(*path);
    }

    void start_load(const std::filesystem::path& path) {
        begin_worker();
        const auto generation = ++generation_;
        active_ = true;
        clear_result();
        source_->deactivate();
        set_status("Reading a bounded local UTF-8 text file…");
        const auto cancellation = cancellation_.get_token();
        worker_ = std::jthread([this, path, generation, cancellation] {
            Completion completion;
            completion.generation = generation;
            completion.load = true;
            try {
                if (cancellation.stop_requested()) {
                    completion.status = "File open canceled.";
                } else {
                    const nudglet::utility::TextInputRequest request{std::nullopt, path, false};
                    std::istringstream no_stdin;
                    auto result = nudglet::utility::read_text_input(request, no_stdin, "Email Thread Cleaner");
                    if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                        completion.status = error_text("File open", *error);
                    } else {
                        completion.loaded_text = std::get<std::string>(std::move(result));
                        if (completion.loaded_text.find('\0') != std::string::npos) {
                            completion.loaded_text.clear();
                            completion.status =
                                "The selected file contains a NUL byte and cannot be represented safely in the text editor.";
                        } else {
                            completion.status = "Local file loaded. The selected file has not been modified.";
                            completion.succeeded = true;
                        }
                    }
                }
            } catch (const std::exception&) {
                completion.status = "File open failed because of an unexpected local error.";
            }
            publish(std::move(completion));
        });
        schedule_poll();
        update_controls();
    }

    void start_preview() {
        if (active_) return;
        const char* value = source_->value();
        const std::string text = value == nullptr ? std::string{} : std::string(value);
        if (text.size() > email::kEmailThreadCleanerMaximumInputBytes) {
            set_status("Input exceeds the 1 MiB UTF-8 text limit.");
            return;
        }
        begin_worker();
        const auto generation = ++generation_;
        active_ = true;
        clear_result();
        const email::EmailThreadCleanerOptions options{
            .remove_quoted_history = quoted_->value() != 0,
            .remove_signatures = signature_->value() != 0,
            .remove_forwarding_headers = forwarded_->value() != 0,
            .remove_duplicate_footers = footers_->value() != 0,
            .remove_mailing_list_boilerplate = mailing_list_->value() != 0};
        set_status("Analyzing locally. Detected removals require your review.");
        const auto cancellation = cancellation_.get_token();
        worker_ = std::jthread([this, text, options, generation, cancellation] {
            Completion completion;
            completion.generation = generation;
            try {
                auto result = email::clean_email_thread(text, options, cancellation);
                if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                    completion.status = error_text("Preview", *error);
                } else {
                    completion.report = std::get<email::EmailThreadCleanerReport>(std::move(result));
                    completion.status = "Preview ready. Review every reported removal before copying or saving.";
                    completion.succeeded = true;
                }
            } catch (const std::exception&) {
                completion.status = "Preview failed because of an unexpected local error.";
            }
            publish(std::move(completion));
        });
        schedule_poll();
        update_controls();
    }

    void begin_worker() {
        cancellation_ = std::stop_source{};
        if (worker_.joinable()) worker_.join();
    }

    void publish(Completion completion) {
        std::lock_guard lock(completion_mutex_);
        completion_ = std::move(completion);
    }

    void schedule_poll() {
        if (poll_scheduled_) return;
        poll_scheduled_ = true;
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    void poll() {
        poll_scheduled_ = false;
        std::optional<Completion> completion;
        {
            std::lock_guard lock(completion_mutex_);
            if (completion_.has_value()) completion = std::move(completion_);
            completion_.reset();
        }
        if (!completion.has_value()) {
            if (active_) schedule_poll();
            return;
        }
        if (worker_.joinable()) worker_.join();
        active_ = false;
        source_->activate();
        if (completion->generation == generation_) {
            if (completion->load && completion->succeeded) {
                source_->value(completion->loaded_text.c_str());
                clear_result();
                ++generation_;
                set_status(std::move(completion->status));
            } else if (completion->report.has_value() && completion->succeeded) {
                current_report_ = std::move(completion->report);
                display_report(*current_report_);
                current_preview_ = current_report_->cleaned_text;
                has_current_preview_ = true;
                preview_->value(current_preview_.c_str());
                copy_button_->activate();
                save_button_->activate();
                set_status(std::move(completion->status));
            } else {
                set_status(std::move(completion->status));
            }
        } else {
            set_status("The earlier operation was canceled because the source changed.");
        }
        update_controls();
    }

    void display_report(const email::EmailThreadCleanerReport& report) {
        removals_->clear();
        selected_removal_.reset();
        hide_selected_excerpt();
        const auto count = std::min(report.removals.size(), kMaximumRows);
        for (std::size_t index = 0; index < count; ++index) {
            const auto label = removal_label(report.removals[index], index);
            removals_->add(label.c_str());
        }
        if (report.removals.size() > count) {
            removals_->add("Further removals are not displayed.");
        }
        if (report.removals.empty()) {
            removals_->add("No recognized thread boilerplate was found.");
            reveal_excerpt_button_->deactivate();
        } else {
            removals_->select(1);
            selected_removal_ = 0U;
            reveal_excerpt_button_->activate();
        }
        std::string label = "Input ";
        label.append(std::to_string(report.input_bytes)).append(" bytes; preview ");
        label.append(std::to_string(report.output_bytes)).append(" bytes; ");
        label.append(std::to_string(report.removed_lines)).append(" lines removed across ");
        label.append(std::to_string(report.removals.size())).append(" ranges.");
        summary_text_ = std::move(label);
        status_->copy_label(summary_text_.c_str());
        removals_->redraw();
    }

    void removal_selection_changed() {
        hide_selected_excerpt();
        const int row = removals_->value();
        if (!current_report_.has_value() || row < 1 ||
            static_cast<std::size_t>(row) > std::min(current_report_->removals.size(), kMaximumRows)) {
            selected_removal_.reset();
            reveal_excerpt_button_->deactivate();
            set_status("Choose a listed removal range to inspect its source text.");
            return;
        }
        selected_removal_ = static_cast<std::size_t>(row - 1);
        reveal_excerpt_button_->activate();
        set_status("The selected removal excerpt is hidden. Reveal it only if you need to inspect its text.");
    }

    void hide_selected_excerpt() {
        if (excerpt_view_ != nullptr) {
            excerpt_view_->value("Removed source text stays hidden until you reveal an individual range.");
        }
        if (hide_excerpt_button_ != nullptr) hide_excerpt_button_->deactivate();
        if (reveal_excerpt_button_ != nullptr && selected_removal_.has_value()) {
            reveal_excerpt_button_->activate();
        }
    }

    void reveal_selected_excerpt() {
        if (!current_report_.has_value() || !selected_removal_.has_value() ||
            *selected_removal_ >= current_report_->removals.size()) {
            return;
        }
        const auto& source_text = current_report_->removals[*selected_removal_].original_text;
        auto displayed_bytes = std::min(source_text.size(), kMaximumDisplayedExcerptBytes);
        const bool truncated = displayed_bytes < source_text.size();
        if (truncated) {
            while (displayed_bytes > 0U &&
                   (static_cast<unsigned char>(source_text[displayed_bytes]) & 0xC0U) == 0x80U) {
                --displayed_bytes;
            }
        }
        std::string excerpt(source_text.data(), displayed_bytes);
        if (truncated) {
            excerpt.append("\n\n[Excerpt shortened to 8 KiB for display. The full range remains in the original message.]");
        }
        excerpt_view_->value(excerpt.c_str());
        reveal_excerpt_button_->deactivate();
        hide_excerpt_button_->activate();
        const auto& removal = current_report_->removals[*selected_removal_];
        std::string status = "Showing exact source text for lines ";
        status.append(std::to_string(removal.first_line)).append("–").append(std::to_string(removal.last_line));
        if (truncated) status.append("; display is truncated to 8 KiB.");
        else status.append(".");
        set_status(std::move(status));
    }

    void save_new_file() {
        if (!has_current_preview_ || active_) return;
        std::string chooser_error;
        const auto path = choose_output_file(chooser_error);
        if (!chooser_error.empty()) set_status(std::move(chooser_error));
        if (!path.has_value()) return;
        std::string write_error;
        if (!write_exclusive_and_verify(*path, current_preview_, write_error)) {
            set_status(std::move(write_error));
            return;
        }
        set_status("Cleaned preview saved to a new file and verified. The original remains unchanged.");
    }

    void update_controls() {
        if (active_) {
            open_button_->deactivate();
            preview_button_->deactivate();
            cancel_button_->activate();
        } else {
            open_button_->activate();
            preview_button_->activate();
            cancel_button_->deactivate();
        }
        if (!has_current_preview_) {
            copy_button_->deactivate();
            save_button_->deactivate();
        }
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Button* open_button_{};
    Fl_Button* preview_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* copy_button_{};
    Fl_Button* save_button_{};
    Fl_Button* reveal_excerpt_button_{};
    Fl_Button* hide_excerpt_button_{};
    Fl_Check_Button* quoted_{};
    Fl_Check_Button* signature_{};
    Fl_Check_Button* forwarded_{};
    Fl_Check_Button* footers_{};
    Fl_Check_Button* mailing_list_{};
    Fl_Box* status_{};
    Fl_Multiline_Input* source_{};
    Fl_Multiline_Input* preview_{};
    Fl_Browser* removals_{};
    Fl_Multiline_Input* excerpt_view_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::optional<email::EmailThreadCleanerReport> current_report_;
    std::optional<std::size_t> selected_removal_;
    std::stop_source cancellation_;
    std::jthread worker_;
    std::string current_preview_;
    std::string status_text_;
    std::string summary_text_;
    std::size_t generation_{};
    bool active_{};
    bool has_current_preview_{};
    bool poll_scheduled_{};
};

EmailThreadCleanerWorkspace::EmailThreadCleanerWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

EmailThreadCleanerWorkspace::~EmailThreadCleanerWorkspace() = default;

} // namespace nudglet::desktop
