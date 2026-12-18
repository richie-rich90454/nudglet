// SPDX-License-Identifier: GPL-3.0-only
#include "markdown_asset_auditor_workspace.h"

#include "nudglet/diagnostics/markdown_asset_auditor.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace audit = nudglet::diagnostics;
constexpr double kPollSeconds = 0.10;
constexpr std::size_t kPageSize = 50U;
constexpr std::size_t kMaximumPathBytes = 4U << 10U;
constexpr std::size_t kMaximumDisplayBytes = 1U << 20U;

enum class Action { choose_folder, audit, cancel, previous, next, selection_changed };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<audit::MarkdownAssetAuditReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t limit = 1'500U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 15U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
    }};
    std::string output;
    output.reserve(std::min(input.size(), limit));
    std::size_t offset = 0U;
    while (offset < input.size() && output.size() < limit) {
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
        if (byte < 0x20U || byte == 0x7FU) output.push_back(' ');
        else output.push_back(input[offset]);
        ++offset;
    }
    if (offset < input.size()) output.append("...");
    return output;
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

} // namespace

class MarkdownAssetAuditorWorkspace::Impl final {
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
    static void action_callback(Fl_Widget*, void* raw) {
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
        const int full = std::max(160, width - 28);

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Markdown Asset Auditor");
        page_->begin();

        auto* title = new Fl_Box(left, y + 8, full, 28, "Markdown Asset & Link Auditor");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 36, full, 40,
            "Inspect a local documentation folder for missing images, broken relative links, path-case mismatches, missing anchors, unused images, and duplicate references. The audit is read-only and makes no network requests.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        choose_folder_ = add_button(left, y + 82, 164, "Choose project folder…", Action::choose_folder);
        audit_ = add_button(left + 172, y + 82, 126, "Audit folder", Action::audit, true);
        cancel_ = add_button(left + 306, y + 82, 90, "Cancel", Action::cancel);
        cancel_->deactivate();
        folder_ = new Fl_Input(left, y + 116, full, 26, "Folder");
        folder_->readonly(1);
        folder_->textsize(11);

        status_ = new Fl_Box(left, y + 146, full, 30, "Choose a documentation project folder.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_ = new Fl_Multiline_Input(left, y + 180, full, 82, "Scan summary and coverage");
        summary_->align(FL_ALIGN_TOP_LEFT);
        summary_->readonly(1);
        findings_ = new Fl_Browser(left, y + 274, full, std::max(80, height - 380));
        findings_->type(FL_HOLD_BROWSER);
        findings_->textsize(11);
        auto selection_context = std::make_unique<ActionContext>(ActionContext{this, Action::selection_changed});
        findings_->callback(action_callback, selection_context.get());
        contexts_.push_back(std::move(selection_context));

        previous_ = add_button(left, y + height - 94, 100, "Previous", Action::previous);
        page_label_ = new Fl_Box(left + 108, y + height - 94, 220, 26, "No findings loaded");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_ = add_button(left + 336, y + height - 94, 100, "Next", Action::next);
        detail_ = new Fl_Multiline_Input(left + 446, y + height - 128, std::max(150, full - 446), 66,
                                         "Selected finding");
        detail_->align(FL_ALIGN_TOP_LEFT);
        detail_->readonly(1);

        page_->end();
        parent_->end();
        page_->resizable(findings_);
        page_->init_sizes();
        previous_->deactivate();
        next_->deactivate();
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 28, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        button->callback(action_callback, context.get());
        contexts_.push_back(std::move(context));
        return button;
    }

    void set_status(std::string_view message) {
        const auto text = "Status: " + safe_display(message, 400U);
        status_->copy_label(text.c_str());
    }

    void choose_folder() {
        Fl_Native_File_Chooser chooser;
        chooser.title("Select a local documentation project folder");
        chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
        chooser.options(0);
        if (chooser.show() != 0) {
            if (chooser.errmsg() != nullptr) set_status("The local folder picker could not open.");
            return;
        }
        const char* raw = chooser.filename();
        if (raw == nullptr || raw[0] == '\0') return;
        if (std::char_traits<char>::length(raw) > kMaximumPathBytes) {
            set_status("The selected path exceeds the 4 KiB path limit.");
            return;
        }
        try {
            const auto selected = std::filesystem::u8path(raw);
            if (selected.empty()) {
                set_status("Choose an existing local project folder.");
                return;
            }
            folder_path_ = selected;
            const auto label = safe_display(path_to_utf8(folder_path_), 2'000U);
            folder_->value(label.c_str());
            clear_report();
            set_status("Folder selected. The audit reads supported Markdown and image files locally.");
        } catch (const std::exception&) {
            set_status("The selected path could not be represented as UTF-8.");
        }
    }

    void start_audit() {
        if (busy_) return;
        if (folder_path_.empty()) {
            set_status("Choose a project folder before starting the audit.");
            return;
        }
        if (path_to_utf8(folder_path_).size() > kMaximumPathBytes) {
            set_status("The selected path exceeds the 4 KiB path limit.");
            return;
        }
        clear_report();
        busy_ = true;
        choose_folder_->deactivate();
        audit_->deactivate();
        cancel_->activate();
        set_status("Auditing the selected project locally. No files will be changed and no network requests will be made.");
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
        }
        const auto root = folder_path_;
        worker_ = std::jthread([this, root](std::stop_token cancellation) {
            Completion completed;
            try {
                auto result = audit::audit_markdown_project(root, {}, cancellation);
                if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                    completed.error = *error;
                } else {
                    completed.report = std::get<audit::MarkdownAssetAuditReport>(std::move(result));
                }
            } catch (const std::exception&) {
                completed.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "The local Markdown audit stopped after a processing error."};
            } catch (...) {
                completed.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "The local Markdown audit stopped after an unknown processing error."};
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
        busy_ = false;
        choose_folder_->activate();
        audit_->activate();
        cancel_->deactivate();
        if (completed->error) {
            set_status(completed->error->message);
            return;
        }
        if (!completed->report) {
            set_status("The audit returned no report.");
            return;
        }
        report_ = std::move(completed->report);
        page_index_ = 0U;
        render_summary();
        render_page();
        set_status(report_->findings.empty() && report_->limitations.empty()
                       ? "Audit complete. No supported local link or image issues were found."
                       : "Audit complete. Review findings and coverage notes before acting on them.");
    }

    void render_summary() {
        if (!report_) {
            summary_->value("");
            return;
        }
        std::string text = "Markdown files scanned: " + std::to_string(report_->markdown_files_scanned);
        text.append("  |  Image assets: ").append(std::to_string(report_->image_assets_scanned));
        text.append("  |  References checked: ").append(std::to_string(report_->references_scanned));
        text.append("  |  Findings: ").append(std::to_string(report_->findings.size()));
        if (report_->findings_truncated) text.append(" (finding limit reached)");
        if (report_->references_truncated) text.append(" (reference limit reached)");
        if (!report_->limitations.empty()) text.append("\nCoverage notes:");
        for (const auto& limitation : report_->limitations) {
            if (text.size() >= kMaximumDisplayBytes) break;
            text.append("\n- ").append(safe_display(limitation, 1'000U));
        }
        if (text.size() > kMaximumDisplayBytes) text.resize(kMaximumDisplayBytes);
        summary_->value(text.c_str());
    }

    void render_page() {
        findings_->clear();
        detail_->value("");
        const auto count = report_ ? report_->findings.size() : 0U;
        const auto page_count = count == 0U ? 0U : (count + kPageSize - 1U) / kPageSize;
        const auto begin = page_index_ * kPageSize;
        const auto end = std::min(count, begin + kPageSize);
        if (report_) {
            for (std::size_t index = begin; index < end; ++index) {
                const auto& finding = report_->findings[index];
                std::string line = "[";
                line.append(audit::to_string(finding.kind)).append("] ");
                line.append(safe_display(finding.source_path, 400U));
                if (finding.line != 0U) line.append(":").append(std::to_string(finding.line));
                line.append("  →  ").append(safe_display(finding.target, 700U));
                findings_->add(line.c_str());
            }
        }
        const auto label = page_count == 0U
                               ? "No findings reported"
                               : "Page " + std::to_string(page_index_ + 1U) + " of " +
                                     std::to_string(page_count) + " — " + std::to_string(count) + " findings";
        page_label_->copy_label(label.c_str());
        if (page_count == 0U || page_index_ == 0U) previous_->deactivate();
        else previous_->activate();
        if (page_count == 0U || page_index_ + 1U >= page_count) next_->deactivate();
        else next_->activate();
    }

    void show_selected_detail() {
        if (!report_ || findings_->value() <= 0) {
            detail_->value("");
            return;
        }
        const auto index = page_index_ * kPageSize + static_cast<std::size_t>(findings_->value() - 1);
        if (index >= report_->findings.size()) return;
        const auto& finding = report_->findings[index];
        std::string text = "Finding: ";
        text.append(audit::to_string(finding.kind));
        text.append("\nSource: ").append(safe_display(finding.source_path, 2'000U));
        if (finding.line != 0U) text.append("\nLine: ").append(std::to_string(finding.line));
        text.append("\nTarget: ").append(safe_display(finding.target, 4'000U));
        text.append("\nDetails: ").append(safe_display(finding.explanation, 4'000U));
        detail_->value(text.c_str());
    }

    void clear_report() {
        report_.reset();
        page_index_ = 0U;
        findings_->clear();
        summary_->value("");
        detail_->value("");
        page_label_->copy_label("No findings loaded");
        previous_->deactivate();
        next_->deactivate();
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_folder:
            choose_folder();
            break;
        case Action::audit:
            start_audit();
            break;
        case Action::cancel:
            if (worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested; waiting for the local scan to stop.");
            }
            break;
        case Action::previous:
            if (page_index_ > 0U) --page_index_;
            render_page();
            break;
        case Action::next:
            if (report_ && (page_index_ + 1U) * kPageSize < report_->findings.size()) ++page_index_;
            render_page();
            break;
        case Action::selection_changed:
            show_selected_detail();
            break;
        }
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Input* folder_{};
    Fl_Box* status_{};
    Fl_Box* page_label_{};
    Fl_Multiline_Input* summary_{};
    Fl_Multiline_Input* detail_{};
    Fl_Browser* findings_{};
    Fl_Button* choose_folder_{};
    Fl_Button* audit_{};
    Fl_Button* cancel_{};
    Fl_Button* previous_{};
    Fl_Button* next_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
    std::filesystem::path folder_path_;
    std::optional<audit::MarkdownAssetAuditReport> report_;
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    std::size_t page_index_{};
    bool busy_{};
};

MarkdownAssetAuditorWorkspace::MarkdownAssetAuditorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

MarkdownAssetAuditorWorkspace::~MarkdownAssetAuditorWorkspace() = default;

} // namespace nudglet::desktop
