// SPDX-License-Identifier: GPL-3.0-only
#include "citation_doi_auditor_workspace.h"

#include "nudglet/diagnostics/citation_auditor.h"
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
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace citation = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumVisibleContextBytes = 1'200U;
constexpr std::size_t kTargetsPerPage = 20U;
constexpr std::size_t kMaximumNetworkTargets = citation::kCitationNetworkMaximumTargets;
constexpr std::size_t kMaximumTargetBytes = citation::kCitationNetworkMaximumTargetBytes;
constexpr std::size_t kMaximumCombinedTargetBytes = citation::kCitationNetworkMaximumTotalTargetBytes;

enum class Action {
    load,
    audit,
    cancel,
    finding_selected,
    target_selected,
    add_target,
    remove_target,
    previous_targets,
    next_targets,
    consent_changed,
    check_online
};

struct ActionContext {
    void* owner{};
    Action action{};
};

enum class CompletionKind { load, local_audit, network_check };

struct Completion {
    CompletionKind kind{CompletionKind::local_audit};
    bool succeeded{};
    std::string status;
    std::string loaded_text;
    std::optional<citation::CitationAuditReport> report;
    std::vector<citation::CitationNetworkCheck> network_checks;
};

struct NetworkTarget {
    citation::CitationNetworkTargetKind kind{citation::CitationNetworkTargetKind::url};
    std::size_t value_index{};
};

[[nodiscard]] std::string safe_review_text(std::string_view text, std::size_t maximum_bytes = 4'096U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 16U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xEF\xBB\xBF", "\\uFEFF"}, {"\xE2\x80\xA8", "\\u2028"},
    }};

    std::string output;
    output.reserve(std::min(text.size(), maximum_bytes));
    for (std::size_t offset = 0U; offset < text.size() && output.size() < maximum_bytes;) {
        bool replaced = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (text.size() - offset >= sequence.size() && text.substr(offset, sequence.size()) == sequence) {
                output.append(replacement);
                offset += sequence.size();
                replaced = true;
                break;
            }
        }
        if (replaced) continue;
        const auto byte = static_cast<unsigned char>(text[offset]);
        if (byte == '\n') output.append("\\n\n");
        else if (byte == '\r') output.append("\\r");
        else if (byte == '\t') output.append("\\t");
        else if (byte < 0x20U || byte == 0x7fU) output.push_back(' ');
        else output.push_back(text[offset]);
        ++offset;
    }
    if (output.size() >= maximum_bytes && text.size() > output.size()) output.append("…[truncated]");
    return output;
}

[[nodiscard]] std::string error_status(std::string_view operation, const nudglet::OperationError& error) {
    std::string result(operation);
    result.append(" could not complete (").append(nudglet::to_string(error.code)).append("): ");
    result.append(error.message);
    return result;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_source_file(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Open text for Citation & DOI Auditor");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("Text files\t*.txt\nMarkdown files\t*.md\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local file picker could not open.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string filename_text(filename);
    if (filename_text.size() > 16U * 1024U) {
        error = "The selected path exceeds the 16 KiB path limit.";
        return std::nullopt;
    }
    try {
        return std::filesystem::u8path(filename_text);
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::string finding_label(const citation::CitationFinding& finding, std::size_t index) {
    std::string label = std::to_string(index + 1U);
    label.append("  [").append(citation::to_string(finding.kind)).append("] at byte ");
    label.append(std::to_string(finding.byte_offset));
    if (!finding.found_text.empty()) {
        label.append("  ").append(safe_review_text(finding.found_text, 140U));
    }
    return label;
}

[[nodiscard]] std::size_t previous_utf8_boundary(std::string_view text, std::size_t position) noexcept {
    position = std::min(position, text.size());
    while (position > 0U && position < text.size() &&
           (static_cast<unsigned char>(text[position]) & 0xc0U) == 0x80U) {
        --position;
    }
    return position;
}

[[nodiscard]] std::size_t next_utf8_boundary(std::string_view text, std::size_t position) noexcept {
    position = std::min(position, text.size());
    while (position < text.size() && (static_cast<unsigned char>(text[position]) & 0xc0U) == 0x80U) {
        ++position;
    }
    return position;
}

} // namespace

class CitationDoiAuditorWorkspace::Impl final {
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

    void bind(Fl_Widget* widget, Action action) {
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        widget->callback(widget_callback, context.get());
        contexts_.push_back(std::move(context));
    }

    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int inset = 14;
        const int full = std::max(160, width - inset * 2);
        const int left = x + inset;

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Citation & DOI Auditor");
        page_->begin();

        auto* title = new Fl_Box(left, y + 8, full, 28, "Citation & DOI Auditor");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_HELVETICA_BOLD);
        title->labelsize(17);

        auto* limitations = new Fl_Box(
            left, y + 38, full, 42,
            "Local UTF-8 text review. Matching uses bounded numeric and author-year heuristics; it does not fully parse BibTeX, LaTeX, CSL, or a journal style guide. Findings are suggestions, never invented references.");
        limitations->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        limitations->labelsize(12);

        load_button_ = add_button(left, y + 86, 116, "Open text", Action::load);
        audit_button_ = add_button(left + 124, y + 86, 142, "Audit locally", Action::audit, true);
        cancel_button_ = add_button(left + 274, y + 86, 92, "Cancel", Action::cancel);
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 378, y + 86, std::max(100, full - 378), 32,
                             "Paste text or open a local UTF-8 text file.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        summary_ = new Fl_Multiline_Input(left, y + 124, full, 52, "Summary");
        summary_->align(FL_ALIGN_TOP_LEFT);
        summary_->readonly(1);
        summary_->textsize(12);
        summary_->value("No report. The source remains on this device unless you explicitly select remote targets and consent to check them.");

        const int tabs_y = y + 184;
        const int tabs_h = std::max(220, height - 198);
        views_ = new Fl_Tabs(left, tabs_y, full, tabs_h);
        views_->begin();

        local_page_ = new Fl_Group(left, tabs_y + 24, full, tabs_h - 24, "Local review");
        local_page_->begin();
        const int content_y = tabs_y + 34;
        const int content_h = std::max(180, tabs_h - 48);
        const int gap = 12;
        const int left_width = std::max(220, (full - gap) * 52 / 100);
        const int right_x = left + left_width + gap;
        const int right_width = std::max(180, full - left_width - gap);

        auto* source_caption = new Fl_Box(left, content_y, left_width, 22, "Source text — edited locally");
        source_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        source_caption->labelfont(FL_HELVETICA_BOLD);
        source_ = new Fl_Multiline_Input(left, content_y + 24, left_width, content_h - 26);
        source_->maximum_size(static_cast<int>(citation::kCitationAuditMaximumInputBytes));
        source_->textsize(12);
        source_->when(FL_WHEN_CHANGED);
        source_->callback(source_changed_callback, this);

        auto* findings_caption = new Fl_Box(right_x, content_y, right_width, 22, "Findings — select to review source context");
        findings_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        findings_caption->labelfont(FL_HELVETICA_BOLD);
        findings_ = new Fl_Browser(right_x, content_y + 24, right_width, content_h * 56 / 100);
        findings_->textsize(11);
        findings_->when(FL_WHEN_CHANGED);
        bind(findings_, Action::finding_selected);
        auto* detail_caption = new Fl_Box(right_x, content_y + 28 + content_h * 56 / 100,
                                          right_width, 20, "Finding details and exact source excerpt");
        detail_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        detail_ = new Fl_Multiline_Input(right_x, content_y + 50 + content_h * 56 / 100,
                                        right_width, std::max(60, content_h * 44 / 100 - 52));
        detail_->readonly(1);
        detail_->textsize(11);
        detail_->value("Run a local audit, then select a finding to see its byte offset, explanation, and source excerpt.");
        local_page_->end();

        remote_page_ = new Fl_Group(left, tabs_y + 24, full, tabs_h - 24, "Optional online checks");
        remote_page_->begin();
        const int remote_y = tabs_y + 33;
        auto* disclosure = new Fl_Box(
            left, remote_y, full, 72,
            "Remote checks are off until you select targets and give consent. DOI requests contact doi.org and may follow validated public redirects; URL checks contact each selected URL host and validated public redirect hosts. Only the selected DOI identifiers or complete URL strings plus ordinary HTTP request metadata are sent. Document text and source excerpts stay local. A URL may contain sensitive query values, so inspect each selected string below.");
        disclosure->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        disclosure->labelsize(11);

        const int remote_controls_y = remote_y + 78;
        const int remote_bottom = tabs_y + tabs_h - 10;
        const int remote_h = std::max(170, remote_bottom - remote_controls_y);
        const int targets_width = std::max(240, full * 52 / 100);
        auto* targets_caption = new Fl_Box(left, remote_controls_y, targets_width, 22,
                                           "Extracted DOI and URL targets");
        targets_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        targets_caption->labelfont(FL_HELVETICA_BOLD);
        targets_ = new Fl_Browser(left, remote_controls_y + 24, targets_width,
                                  std::max(110, remote_h * 48 / 100));
        targets_->textsize(11);
        targets_->when(FL_WHEN_CHANGED);
        bind(targets_, Action::target_selected);

        target_previous_ = add_button(left, remote_controls_y + 29 + remote_h * 48 / 100,
                                      82, "Previous", Action::previous_targets);
        target_page_label_ = new Fl_Box(left + 88, remote_controls_y + 29 + remote_h * 48 / 100,
                                        std::max(80, targets_width - 176), 28, "No targets");
        target_page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        target_next_ = add_button(left + targets_width - 82, remote_controls_y + 29 + remote_h * 48 / 100,
                                  82, "Next", Action::next_targets);
        target_previous_->deactivate();
        target_next_->deactivate();

        const int review_x = left + targets_width + 12;
        const int review_width = std::max(180, full - targets_width - 12);
        auto* current_caption = new Fl_Box(review_x, remote_controls_y, review_width, 22,
                                           "Selected target details");
        current_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        current_caption->labelfont(FL_HELVETICA_BOLD);
        current_target_ = new Fl_Multiline_Input(review_x, remote_controls_y + 24,
                                                review_width, 88);
        current_target_->readonly(1);
        current_target_->textsize(11);
        current_target_->value("Select a target to inspect its complete value.");
        select_target_button_ = add_button(review_x, remote_controls_y + 118,
                                           std::max(126, review_width / 2 - 6),
                                           "Add selected target", Action::add_target);
        select_target_button_->deactivate();
        remove_target_button_ = add_button(review_x + std::max(132, review_width / 2 + 2),
                                           remote_controls_y + 118,
                                           std::max(96, review_width / 2 - 2),
                                           "Remove target", Action::remove_target);
        remove_target_button_->deactivate();

        auto* selected_caption = new Fl_Box(review_x, remote_controls_y + 151, review_width, 20,
                                            "Exact values selected for this request");
        selected_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        selected_caption->labelfont(FL_HELVETICA_BOLD);
        selected_targets_ = new Fl_Multiline_Input(review_x, remote_controls_y + 173,
                                                   review_width, std::max(72, remote_h * 31 / 100));
        selected_targets_->readonly(1);
        selected_targets_->textsize(10);
        selected_targets_->value("No network targets selected.");

        consent_ = new Fl_Check_Button(left, remote_controls_y + remote_h - 105,
                                       full - 220, 26,
                                       "I reviewed the selected values and explicitly consent to send them.");
        bind(consent_, Action::consent_changed);
        check_online_button_ = add_button(left + full - 208,
                                          remote_controls_y + remote_h - 107,
                                          208, "Check selected online", Action::check_online, true);
        check_online_button_->deactivate();

        auto* results_caption = new Fl_Box(left, remote_controls_y + remote_h - 74, full, 20,
                                           "Remote results — status and redirect destination");
        results_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        results_caption->labelfont(FL_HELVETICA_BOLD);
        network_results_ = new Fl_Browser(left, remote_controls_y + remote_h - 52,
                                          full, 49);
        network_results_->textsize(10);
        remote_page_->end();

        views_->end();
        page_->end();
        parent_->end();
        refresh_network_targets();
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action,
                          bool primary = false) {
        auto* button = new Fl_Button(x, y, std::max(70, width), 30, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_HELVETICA_BOLD);
        bind(button, action);
        return button;
    }

    static void source_changed_callback(Fl_Widget*, void* raw) {
        auto* self = static_cast<Impl*>(raw);
        if (self != nullptr && !self->busy_) self->invalidate_report("Source text changed. Run the local audit again.");
    }

    static void poll_callback(void* raw) {
        auto* self = static_cast<Impl*>(raw);
        if (self == nullptr) return;
        self->poll_scheduled_ = false;
        self->poll_completion();
        if (self->busy_) self->schedule_poll();
    }

    void schedule_poll() {
        if (poll_scheduled_) return;
        poll_scheduled_ = true;
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    void set_status(std::string_view text) {
        const auto safe = safe_review_text(text, 800U);
        status_->copy_label(safe.c_str());
    }

    [[nodiscard]] std::string source_text() const {
        const char* raw = source_->value();
        return raw == nullptr ? std::string{} : std::string(raw);
    }

    void invalidate_report(std::string_view status) {
        if (busy_) return;
        report_.reset();
        analyzed_source_.clear();
        findings_->clear();
        detail_->value("Run a local audit, then select a finding to review source context.");
        summary_->value("No current report. Local analysis does not send text over the network.");
        network_targets_.clear();
        selected_target_keys_.clear();
        target_page_index_ = 0U;
        network_results_->clear();
        consent_->value(0);
        refresh_network_targets();
        set_status(status);
    }

    void begin_load() {
        if (busy_) return;
        std::string chooser_error;
        const auto path = choose_source_file(chooser_error);
        if (!path) {
            if (!chooser_error.empty()) set_status(chooser_error);
            return;
        }
        invalidate_report("Loading new local text. The previous audit and remote consent were cleared.");
        const auto selected_path = *path;
        launch(CompletionKind::load, "Reading selected text locally…",
               [selected_path](std::stop_token cancellation) {
                   Completion completion;
                   completion.kind = CompletionKind::load;
                   if (cancellation.stop_requested()) {
                       completion.status = "File loading was canceled.";
                       return completion;
                   }
                   nudglet::utility::TextInputRequest request;
                   request.file = selected_path;
                   std::istringstream empty_input;
                   auto loaded = nudglet::utility::read_text_input(request, empty_input,
                                                                   "Citation & DOI Auditor");
                   if (const auto* error = std::get_if<nudglet::OperationError>(&loaded)) {
                       completion.status = error_status("Text loading", *error);
                       return completion;
                   }
                   auto text = std::get<std::string>(std::move(loaded));
                   if (text.find('\0') != std::string::npos) {
                       completion.status = "The selected file contains a NUL byte and cannot be placed in the text editor.";
                       return completion;
                   }
                   if (cancellation.stop_requested()) {
                       completion.status = "File loading was canceled.";
                       return completion;
                   }
                   completion.succeeded = true;
                   completion.loaded_text = std::move(text);
                   completion.status = "Local text loaded. Review it, then run the local audit.";
                   return completion;
               });
    }

    void begin_local_audit() {
        auto text = source_text();
        if (text.empty()) {
            set_status("Paste or open text before auditing.");
            return;
        }
        if (text.size() > citation::kCitationAuditMaximumInputBytes) {
            set_status("Citation Auditor accepts at most 1 MiB of UTF-8 text.");
            return;
        }
        invalidate_report("The local citation audit is running.");
        launch(CompletionKind::local_audit, "Auditing citations locally…",
               [text = std::move(text)](std::stop_token cancellation) {
                   Completion completion;
                   completion.kind = CompletionKind::local_audit;
                   auto result = citation::audit_citations(text, cancellation);
                   if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                       completion.status = error_status("Citation audit", *error);
                       return completion;
                   }
                   completion.report = std::get<citation::CitationAuditReport>(std::move(result));
                   completion.loaded_text = text;
                   completion.succeeded = true;
                   completion.status = "Local audit finished. No references were created or changed.";
                   return completion;
               });
    }

    void launch(CompletionKind kind, std::string status,
                std::function<Completion(std::stop_token)> job) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        busy_ = true;
        load_button_->deactivate();
        audit_button_->deactivate();
        cancel_button_->activate();
        source_->deactivate();
        check_online_button_->deactivate();
        update_network_controls();
        set_status(status);
        try {
            worker_ = std::jthread([this, token, kind, job = std::move(job)](std::stop_token thread_stop) mutable {
                Completion completion;
                try {
                    completion = job(token);
                } catch (const std::exception&) {
                    completion.kind = kind;
                    completion.status = "The bounded operation stopped after an internal processing error.";
                } catch (...) {
                    completion.kind = kind;
                    completion.status = "The bounded operation stopped after an internal processing error.";
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion = Completion{.kind = kind,
                                            .succeeded = false,
                                            .status = "Cancellation was requested; the operation result was discarded."};
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(completion);
            });
            schedule_poll();
        } catch (const std::exception&) {
            busy_ = false;
            source_->activate();
            load_button_->activate();
            audit_button_->activate();
            cancel_button_->deactivate();
            set_status("The local worker could not be started.");
            update_network_controls();
        }
    }

    void begin_network_check() {
        if (busy_ || !report_) return;
        const auto current_source = source_text();
        if (current_source != analyzed_source_) {
            invalidate_report("The source differs from the reviewed report. Run the local audit again.");
            return;
        }
        if (selected_target_keys_.empty()) {
            set_status("Select one or more DOI or URL targets and inspect their full values before checking.");
            return;
        }
        if (selected_target_keys_.size() > kMaximumNetworkTargets) {
            set_status("Select no more than 20 targets per network operation.");
            return;
        }
        if (consent_->value() == 0) {
            set_status("Remote checks require the separate explicit consent checkbox.");
            return;
        }

        std::vector<std::string> dois;
        std::vector<std::string> urls;
        for (const auto key : selected_target_keys_) {
            if (key >= network_targets_.size()) continue;
            const auto& selected = network_targets_[key];
            if (selected.kind == citation::CitationNetworkTargetKind::doi) {
                dois.push_back(report_->doi_identifiers[selected.value_index]);
            } else {
                urls.push_back(report_->urls[selected.value_index]);
            }
        }
        if (dois.empty() && urls.empty()) {
            set_status("No valid remote targets remain selected.");
            return;
        }
        const citation::CitationNetworkOptions options{
            .resolve_dois = !dois.empty(),
            .check_urls = !urls.empty(),
            .user_confirmed_network_access = true};
        const std::string disclosure_status =
            "Sending only the selected DOI/URL strings and standard request metadata to disclosed public hosts; source text stays local.";
        consent_->value(0);
        network_results_->clear();
        update_network_controls();
        launch(CompletionKind::network_check, disclosure_status,
               [dois = std::move(dois), urls = std::move(urls), options](std::stop_token cancellation) {
                   Completion completion;
                   completion.kind = CompletionKind::network_check;
                   auto result = citation::check_citation_network_targets(dois, urls, options, cancellation);
                   if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                       completion.status = error_status("Remote citation checks", *error);
                       return completion;
                   }
                   completion.network_checks = std::get<std::vector<citation::CitationNetworkCheck>>(
                       std::move(result));
                   completion.succeeded = true;
                   completion.status = "Remote checks finished. Results are local to this session.";
                   return completion;
               });
    }

    void perform(Action action) {
        switch (action) {
        case Action::load:
            begin_load();
            break;
        case Action::audit:
            begin_local_audit();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The bounded operation is stopping before its result is discarded.");
            }
            break;
        case Action::finding_selected:
            display_selected_finding();
            break;
        case Action::target_selected:
            display_selected_target();
            break;
        case Action::add_target:
            add_current_target();
            break;
        case Action::remove_target:
            remove_current_target();
            break;
        case Action::previous_targets:
            if (target_page_index_ > 0U) --target_page_index_;
            refresh_network_targets();
            break;
        case Action::next_targets:
            if ((target_page_index_ + 1U) * kTargetsPerPage < network_targets_.size()) ++target_page_index_;
            refresh_network_targets();
            break;
        case Action::consent_changed:
            update_network_controls();
            break;
        case Action::check_online:
            begin_network_check();
            break;
        }
    }

    void display_selected_finding() {
        if (!report_ || findings_->value() <= 0) return;
        const auto index = static_cast<std::size_t>(findings_->value() - 1);
        if (index >= report_->findings.size()) return;
        const auto& finding = report_->findings[index];
        const auto source = std::string_view(analyzed_source_);
        const auto start = std::min(finding.byte_offset, source.size());
        const auto end = start + std::min(finding.byte_length, source.size() - start);
        const auto context_start = previous_utf8_boundary(source,
            start > kMaximumVisibleContextBytes / 2U ? start - kMaximumVisibleContextBytes / 2U : 0U);
        const auto wanted_end = std::min(source.size(), end + kMaximumVisibleContextBytes / 2U);
        const auto context_end = next_utf8_boundary(source, wanted_end);

        std::ostringstream text;
        text << citation::to_string(finding.kind) << "\nByte offset " << finding.byte_offset
             << ", length " << finding.byte_length << " bytes\n\n" << finding.explanation;
        if (!finding.found_text.empty()) {
            text << "\n\nMatched text:\n" << safe_review_text(finding.found_text, 2'000U);
        }
        text << "\n\nSource context, bytes " << context_start << "–" << context_end << ":\n"
             << safe_review_text(source.substr(context_start, context_end - context_start), 4'000U);
        detail_->value(text.str().c_str());
    }

    [[nodiscard]] std::string target_value(const NetworkTarget& target) const {
        if (!report_) return {};
        if (target.kind == citation::CitationNetworkTargetKind::doi &&
            target.value_index < report_->doi_identifiers.size()) {
            return report_->doi_identifiers[target.value_index];
        }
        if (target.kind == citation::CitationNetworkTargetKind::url && target.value_index < report_->urls.size()) {
            return report_->urls[target.value_index];
        }
        return {};
    }

    [[nodiscard]] std::string target_description(const NetworkTarget& target) const {
        std::string description;
        if (target.kind == citation::CitationNetworkTargetKind::doi) {
            description = "DOI → doi.org: ";
        } else {
            description = "URL → host/redirects: ";
        }
        description.append(target_value(target));
        return description;
    }

    void refresh_network_targets() {
        if (targets_ == nullptr) return;
        targets_->clear();
        const auto begin = std::min(target_page_index_ * kTargetsPerPage, network_targets_.size());
        const auto end = std::min(network_targets_.size(), begin + kTargetsPerPage);
        for (std::size_t index = begin; index < end; ++index) {
            const bool selected = std::find(selected_target_keys_.begin(), selected_target_keys_.end(), index) !=
                                  selected_target_keys_.end();
            std::string label = selected ? "[selected] " : "[ ] ";
            label.append(target_description(network_targets_[index]));
            const auto safe = safe_review_text(label, 700U);
            targets_->add(safe.c_str());
        }
        const auto page_count = network_targets_.empty()
            ? 0U
            : (network_targets_.size() + kTargetsPerPage - 1U) / kTargetsPerPage;
        std::string page_label = page_count == 0U
            ? "No targets"
            : "Page " + std::to_string(target_page_index_ + 1U) + " of " + std::to_string(page_count) +
                " — " + std::to_string(network_targets_.size()) + " targets";
        target_page_label_->copy_label(page_label.c_str());
        if (target_page_index_ == 0U || page_count == 0U) target_previous_->deactivate();
        else target_previous_->activate();
        if (page_count == 0U || target_page_index_ + 1U >= page_count) target_next_->deactivate();
        else target_next_->activate();
        display_selected_target();
        refresh_selected_target_display();
        update_network_controls();
    }

    void display_selected_target() {
        const int browser_row = targets_->value();
        if (browser_row <= 0) {
            current_target_->value("Select a target to inspect its complete value.");
            update_target_buttons();
            return;
        }
        const auto index = target_page_index_ * kTargetsPerPage + static_cast<std::size_t>(browser_row - 1);
        if (index >= network_targets_.size()) return;
        std::string detail = target_description(network_targets_[index]);
        detail.append("\nDestination disclosure: ");
        detail.append(network_targets_[index].kind == citation::CitationNetworkTargetKind::doi
                          ? "doi.org, followed only through validated public redirects."
                          : "the listed URL host and validated public redirect hosts.");
        current_target_->value(safe_review_text(detail, 10'000U).c_str());
        update_target_buttons();
    }

    void update_target_buttons() {
        const auto index = targets_->value() > 0
            ? target_page_index_ * kTargetsPerPage + static_cast<std::size_t>(targets_->value() - 1)
            : network_targets_.size();
        const bool valid = !busy_ && report_.has_value() && index < network_targets_.size();
        const bool selected = valid && std::find(selected_target_keys_.begin(), selected_target_keys_.end(), index) !=
                                         selected_target_keys_.end();
        if (valid && !selected) select_target_button_->activate();
        else select_target_button_->deactivate();
        if (selected) remove_target_button_->activate();
        else remove_target_button_->deactivate();
        if (selected) select_target_button_->copy_label("Selected");
        else select_target_button_->copy_label("Add selected target");
    }

    void add_current_target() {
        if (!report_ || targets_->value() <= 0) return;
        const auto index = target_page_index_ * kTargetsPerPage + static_cast<std::size_t>(targets_->value() - 1);
        if (index >= network_targets_.size()) return;
        if (std::find(selected_target_keys_.begin(), selected_target_keys_.end(), index) != selected_target_keys_.end()) return;
        if (selected_target_keys_.size() >= kMaximumNetworkTargets) {
            set_status("The network checker accepts at most 20 selected targets per operation. Remove one before adding another.");
            return;
        }
        const auto value = target_value(network_targets_[index]);
        std::size_t total = value.size();
        for (const auto selected_key : selected_target_keys_) {
            if (selected_key < network_targets_.size()) {
                const auto selected_value = target_value(network_targets_[selected_key]);
                if (selected_value.size() > kMaximumCombinedTargetBytes - std::min(total, kMaximumCombinedTargetBytes)) {
                    set_status("The combined target strings exceed the 64 KiB per-request limit.");
                    return;
                }
                total += selected_value.size();
            }
        }
        if (value.size() > kMaximumTargetBytes) {
            set_status("This target exceeds the network checker's 8 KiB per-target limit.");
            return;
        }
        if (total > kMaximumCombinedTargetBytes) {
            set_status("The selected target strings exceed the 64 KiB per-request limit.");
            return;
        }
        selected_target_keys_.push_back(index);
        consent_->value(0);
        refresh_network_targets();
        set_status("Target added. Review the complete selected-value list, then give explicit consent before checking.");
    }

    void remove_current_target() {
        if (targets_->value() <= 0) return;
        const auto index = target_page_index_ * kTargetsPerPage + static_cast<std::size_t>(targets_->value() - 1);
        const auto selected = std::find(selected_target_keys_.begin(), selected_target_keys_.end(), index);
        if (selected == selected_target_keys_.end()) return;
        selected_target_keys_.erase(selected);
        consent_->value(0);
        refresh_network_targets();
        set_status("Target removed from the pending remote request.");
    }

    void refresh_selected_target_display() {
        if (selected_targets_ == nullptr) return;
        if (selected_target_keys_.empty()) {
            selected_targets_->value("No network targets selected.");
            return;
        }
        std::string values;
        for (const auto key : selected_target_keys_) {
            if (key >= network_targets_.size()) continue;
            values.append("[").append(citation::to_string(network_targets_[key].kind)).append("] ");
            values.append(safe_review_text(target_value(network_targets_[key]), 8'500U)).append("\n");
        }
        if (values.size() > kMaximumCombinedTargetBytes + 8'000U) {
            values.resize(kMaximumCombinedTargetBytes + 8'000U);
            values.append("\n[display truncated]");
        }
        selected_targets_->value(values.c_str());
    }

    void update_network_controls() {
        if (check_online_button_ == nullptr) return;
        bool enabled = !busy_ && report_.has_value() && !selected_target_keys_.empty() &&
                       selected_target_keys_.size() <= kMaximumNetworkTargets && consent_->value() != 0;
        std::size_t total = 0U;
        if (enabled) {
            for (const auto key : selected_target_keys_) {
                if (key >= network_targets_.size()) { enabled = false; break; }
                const auto bytes = target_value(network_targets_[key]).size();
                if (bytes > kMaximumTargetBytes || bytes > kMaximumCombinedTargetBytes - total) {
                    enabled = false;
                    break;
                }
                total += bytes;
            }
        }
        if (enabled) check_online_button_->activate();
        else check_online_button_->deactivate();
        if (busy_ || !report_) consent_->deactivate();
        else consent_->activate();
        update_target_buttons();
    }

    void display_report(const citation::CitationAuditReport& report) {
        findings_->clear();
        for (std::size_t index = 0U; index < report.findings.size(); ++index) {
            const auto label = finding_label(report.findings[index], index);
            findings_->add(label.c_str());
        }
        detail_->value(report.findings.empty()
            ? "No findings were reported by the local heuristic parser. This is not a certification that the citations or references conform to a style guide."
            : "Select a finding to see its explanation, byte position, matched text, and a source excerpt.");

        std::ostringstream summary;
        summary << "Local report — citations: " << report.citation_count
                << " | bibliography entries recognized: " << report.reference_count
                << " | DOI occurrences: " << report.doi_count
                << " | style heuristic: " << citation::to_string(report.citation_style)
                << " | findings: " << report.findings.size();
        if (report.findings_truncated) summary << " (core limit reached; additional findings omitted)";
        summary << "\nText is kept local. Remote checks are separate and require reviewing the exact target strings and explicit consent.";
        summary_->value(summary.str().c_str());

        network_targets_.clear();
        network_targets_.reserve(report.doi_identifiers.size() + report.urls.size());
        for (std::size_t index = 0U; index < report.doi_identifiers.size(); ++index) {
            network_targets_.push_back(NetworkTarget{citation::CitationNetworkTargetKind::doi, index});
        }
        for (std::size_t index = 0U; index < report.urls.size(); ++index) {
            network_targets_.push_back(NetworkTarget{citation::CitationNetworkTargetKind::url, index});
        }
        selected_target_keys_.clear();
        target_page_index_ = 0U;
        consent_->value(0);
        network_results_->clear();
        refresh_network_targets();
    }

    void poll_completion() {
        std::optional<Completion> completion;
        {
            std::lock_guard lock(completion_mutex_);
            if (!completion_) return;
            completion = std::move(completion_);
            completion_.reset();
        }
        if (!completion) return;
        busy_ = false;
        source_->activate();
        load_button_->activate();
        audit_button_->activate();
        cancel_button_->deactivate();
        if (completion->succeeded && completion->kind == CompletionKind::load) {
            report_.reset();
            analyzed_source_.clear();
            source_->value(completion->loaded_text.c_str());
            findings_->clear();
            detail_->value("Run a local audit, then select a finding to review source context.");
            summary_->value("Text is loaded locally. No network request has been made.");
            network_targets_.clear();
            selected_target_keys_.clear();
            target_page_index_ = 0U;
            consent_->value(0);
            network_results_->clear();
            refresh_network_targets();
        } else if (completion->succeeded && completion->kind == CompletionKind::local_audit && completion->report) {
            analyzed_source_ = std::move(completion->loaded_text);
            report_ = std::move(completion->report);
            display_report(*report_);
        } else if (completion->succeeded && completion->kind == CompletionKind::network_check) {
            network_results_->clear();
            for (const auto& check : completion->network_checks) {
                std::string row;
                row.append("[").append(citation::to_string(check.target_kind)).append("] ")
                    .append(citation::to_string(check.status)).append("  HTTP ")
                    .append(std::to_string(check.http_status)).append("  redirects ")
                    .append(std::to_string(check.redirect_count)).append("  ")
                    .append(safe_review_text(check.target, 4'000U));
                if (!check.final_url.empty()) {
                    row.append("  → ").append(safe_review_text(check.final_url, 4'000U));
                }
                if (!check.explanation.empty()) {
                    row.append(" — ").append(safe_review_text(check.explanation, 1'000U));
                }
                network_results_->add(row.c_str());
            }
        } else if (completion->kind == CompletionKind::local_audit) {
            report_.reset();
            analyzed_source_.clear();
            findings_->clear();
            detail_->value(completion->status.c_str());
            summary_->value("No current audit report. Correct the input or try again.");
            network_targets_.clear();
            selected_target_keys_.clear();
            consent_->value(0);
            refresh_network_targets();
        }
        set_status(completion->status);
        update_network_controls();
        page_->redraw();
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Tabs* views_{};
    Fl_Group* local_page_{};
    Fl_Group* remote_page_{};
    Fl_Multiline_Input* source_{};
    Fl_Browser* findings_{};
    Fl_Multiline_Input* detail_{};
    Fl_Multiline_Input* summary_{};
    Fl_Box* status_{};
    Fl_Button* load_button_{};
    Fl_Button* audit_button_{};
    Fl_Button* cancel_button_{};
    Fl_Browser* targets_{};
    Fl_Button* target_previous_{};
    Fl_Button* target_next_{};
    Fl_Box* target_page_label_{};
    Fl_Multiline_Input* current_target_{};
    Fl_Button* select_target_button_{};
    Fl_Button* remove_target_button_{};
    Fl_Multiline_Input* selected_targets_{};
    Fl_Check_Button* consent_{};
    Fl_Button* check_online_button_{};
    Fl_Browser* network_results_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
    std::optional<citation::CitationAuditReport> report_;
    std::string analyzed_source_;
    std::vector<NetworkTarget> network_targets_;
    std::vector<std::size_t> selected_target_keys_;
    std::size_t target_page_index_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
    bool poll_scheduled_{};
};

CitationDoiAuditorWorkspace::CitationDoiAuditorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

CitationDoiAuditorWorkspace::~CitationDoiAuditorWorkspace() = default;

} // namespace nudglet::desktop
