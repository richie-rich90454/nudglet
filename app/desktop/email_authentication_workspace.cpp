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

#include "email_authentication_workspace.h"

#include "nudglet/diagnostics/email_authentication_analyzer.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>

namespace nudglet::desktop {
namespace {

namespace email_auth = nudglet::diagnostics;

constexpr std::size_t kMaximumReportDisplayBytes = 256U << 10U;
constexpr std::size_t kPageSize = 25U;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr double kPollIntervalSeconds = 0.10;

enum class Action { choose_and_analyze, cancel, previous_page, next_page };
enum class ReportSection : int { sender_domains = 0, authentication_claims = 1, received_chain = 2, findings = 3 };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<email_auth::EmailAuthenticationReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return nudglet::OperationError{code, std::move(message)};
}

[[nodiscard]] std::string safe_display(std::string_view value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 11U> hidden_sequences{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    std::string result;
    result.reserve(std::min(value.size(), kMaximumReportDisplayBytes));
    for (std::size_t offset = 0U; offset < value.size() && result.size() < kMaximumReportDisplayBytes;) {
        bool hidden = false;
        for (const auto& sequence : hidden_sequences) {
            if (sequence.first.size() <= value.size() - offset &&
                value.substr(offset, sequence.first.size()) == sequence.first) {
                result.append(sequence.second);
                offset += sequence.first.size();
                hidden = true;
                break;
            }
        }
        if (hidden) continue;
        const auto byte = static_cast<unsigned char>(value[offset]);
        if ((byte < 0x20U && value[offset] != '\n') || byte == 0x7fU) {
            result.append("\\x");
            result.push_back(hex[byte >> 4U]);
            result.push_back(hex[byte & 0x0fU]);
            ++offset;
        } else if (value[offset] == '@') {
            // Keep FLTK's browser markup parser from interpreting external text.
            result.append("\\x40");
            ++offset;
        } else {
            result.push_back(value[offset++]);
        }
    }
    if (result.size() >= kMaximumReportDisplayBytes) {
        constexpr std::string_view marker = "\n[Display limit reached.]";
        result.resize(kMaximumReportDisplayBytes - marker.size());
        result.append(marker);
    }
    return result;
}

void append_bounded(std::string& output, std::string_view value) {
    if (output.size() >= kMaximumReportDisplayBytes) return;
    const auto amount = std::min(value.size(), kMaximumReportDisplayBytes - output.size());
    output.append(value.substr(0U, amount));
}

[[nodiscard]] std::optional<std::filesystem::path> choose_header_file(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose an email message or exported header file");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("Email and text files\t*.{eml,mime,txt,headers}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The native file picker could not open.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string selected(filename);
    if (selected.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the supported path limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a file path with a filename.";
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
        (native[1] == L'\\' || native[1] == L'/')) {
        return true;
    }
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::variant<std::string, nudglet::OperationError>
read_bounded_header_file(const std::filesystem::path& path, std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled, "Email header analysis was cancelled.");
    }
    if (is_remote_path(path)) {
        return make_error(nudglet::OperationErrorCode::unsupported,
                          "Network paths are not opened by this workspace.");
    }

    std::error_code file_error;
    const auto size = std::filesystem::file_size(path, file_error);
    if (file_error) {
        return make_error(file_error == std::errc::permission_denied
                              ? nudglet::OperationErrorCode::permission_denied
                              : nudglet::OperationErrorCode::io_error,
                          "Could not read the selected email header file.");
    }
    if (size > email_auth::kEmailAuthenticationMaximumInputBytes) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Email header files are limited to 1 MiB.");
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "Could not open the selected email header file.");
    }

    std::string contents;
    contents.reserve(static_cast<std::size_t>(size));
    std::array<char, 64U << 10U> buffer{};
    while (contents.size() < email_auth::kEmailAuthenticationMaximumInputBytes) {
        if (cancellation.stop_requested()) {
            return make_error(nudglet::OperationErrorCode::cancelled,
                              "Email header analysis was cancelled.");
        }
        const auto remaining = email_auth::kEmailAuthenticationMaximumInputBytes - contents.size();
        const auto request = std::min(buffer.size(), remaining);
        input.read(buffer.data(), static_cast<std::streamsize>(request));
        const auto count = input.gcount();
        if (count > 0) contents.append(buffer.data(), static_cast<std::size_t>(count));
        if (input.bad()) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "Could not read the selected email header file completely.");
        }
        if (input.eof()) break;
        if (input.fail()) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "Could not read the selected email header file completely.");
        }
    }
    if (contents.size() == email_auth::kEmailAuthenticationMaximumInputBytes) {
        char extra{};
        input.read(&extra, 1);
        if (input.gcount() != 0) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "Email header files are limited to 1 MiB.");
        }
        if (input.bad()) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "Could not finish reading the selected email header file.");
        }
    }
    if (contents.size() != static_cast<std::size_t>(size)) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "The selected file changed while it was being read.");
    }
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled,
                          "Email header analysis was cancelled.");
    }
    return contents;
}

[[nodiscard]] std::string_view section_name(ReportSection section) noexcept {
    switch (section) {
    case ReportSection::sender_domains: return "Sender domains";
    case ReportSection::authentication_claims: return "Authentication claims";
    case ReportSection::received_chain: return "Received chain";
    case ReportSection::findings: return "Findings";
    }
    return "Report";
}

void make_caption(int x, int y, int width, const char* text) {
    auto* box = new Fl_Box(x, y, width, 22, text);
    box->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    box->labelfont(FL_HELVETICA_BOLD);
    box->labelsize(13);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 36, text);
    button->labelsize(13);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

} // namespace

class EmailAuthenticationWorkspace::Impl final {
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
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    static void section_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) {
            self->section_ = static_cast<ReportSection>(self->section_choice_->value());
            self->page_index_ = 0U;
            self->render_page();
        }
    }

    static void finding_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_item();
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
        page_ = new Fl_Group(x, y, width, height, "Email Authentication");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 30, full, 62,
            "Analyze a locally selected email message or exported header file. The source is never shown in this workspace: raw header values and email local-parts are not displayed or retained in the report. SPF, DKIM, and DMARC results are message-claimed and unverified; no DNS, cryptographic, or policy checks run.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(13);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        choose_button_ = make_button(left, y + 100, 232, "Choose headers and analyze", true);
        cancel_button_ = make_button(left + 244, y + 100, 112, "Cancel analysis");
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 370, y + 100, std::max(100, full - 370), 36,
                             "Choose a local .eml, .mime, .txt, or exported header file.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        summary_ = new Fl_Box(left, y + 145, full, 82,
            "Analysis summary will appear here. The input limit is 1 MiB; report sections are bounded and paged.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(12);

        make_caption(left, y + 233, full, "Privacy-limited report — results below contain domains and parsed claims only");
        section_choice_ = new Fl_Choice(left, y + 258, 250, 32);
        section_choice_->add("Sender domains");
        section_choice_->add("Authentication claims");
        section_choice_->add("Received chain");
        section_choice_->add("Findings");
        section_choice_->value(static_cast<int>(section_));
        section_choice_->callback(section_callback, this);

        findings_browser_ = new Fl_Hold_Browser(left, y + 300, full, std::max(96, height - 435));
        findings_browser_->textsize(12);
        findings_browser_->callback(finding_callback, this);

        previous_button_ = make_button(left, y + height - 126, 122, "Previous page");
        next_button_ = make_button(left + 132, y + height - 126, 122, "Next page");
        previous_button_->deactivate();
        next_button_->deactivate();
        page_status_ = new Fl_Box(left + 266, y + height - 126, std::max(100, full - 266), 36,
                                  "No report items to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_status_->labelsize(12);

        make_caption(left, y + height - 86, full, "Selected item detail");
        detail_ = new Fl_Box(left, y + height - 62, full, 48,
            "No raw header values or email local-parts are included in this report.");
        detail_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        detail_->labelsize(12);

        bind(choose_button_, Action::choose_and_analyze, 0U);
        bind(cancel_button_, Action::cancel, 1U);
        bind(previous_button_, Action::previous_page, 2U);
        bind(next_button_, Action::next_page, 3U);
        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string_view text) {
        const auto safe = safe_display(text);
        status_->copy_label(safe.c_str());
    }

    void set_busy(bool busy) {
        busy_ = busy;
        choose_button_->activate();
        section_choice_->activate();
        findings_browser_->activate();
        if (busy) {
            choose_button_->deactivate();
            section_choice_->deactivate();
            findings_browser_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
            cancel_button_->activate();
        } else {
            cancel_button_->deactivate();
            update_page_controls();
        }
    }

    void choose_and_analyze() {
        if (busy_) return;
        std::string error;
        const auto selected = choose_header_file(error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!selected) return;
        start_analysis(*selected);
    }

    void start_analysis(const std::filesystem::path& path) {
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        report_.reset();
        section_ = ReportSection::sender_domains;
        section_choice_->value(static_cast<int>(section_));
        page_index_ = 0U;
        findings_browser_->clear();
        detail_->copy_label("Analysis in progress. Source headers are not displayed.");
        summary_->copy_label("Reading the selected file locally. The source is not changed or shown.");
        set_busy(true);
        set_status("Analyzing locally. The source path and header values are not shown.");

        try {
            worker_ = std::jthread([this, path, token](std::stop_token thread_stop) {
                Completion completion;
                try {
                    auto read = read_bounded_header_file(path, token);
                    if (const auto* failure = std::get_if<nudglet::OperationError>(&read)) {
                        completion.error = *failure;
                    } else {
                        const auto& bytes = std::get<std::string>(read);
                        email_auth::EmailAuthenticationOptions options;
                        options.maximum_input_bytes = email_auth::kEmailAuthenticationMaximumInputBytes;
                        auto result = email_auth::analyze_email_authentication_headers(bytes, options, token);
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&result)) {
                            completion.error = *failure;
                        } else {
                            completion.report = std::get<email_auth::EmailAuthenticationReport>(std::move(result));
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Email header analysis stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Email header analysis stopped after an internal processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                        "Email header analysis was cancelled. No partial report is shown.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local analysis worker could not be started.");
            detail_->copy_label("No report was produced because the local worker could not be started.");
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_and_analyze:
            choose_and_analyze();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The local analysis is stopping.");
            }
            break;
        case Action::previous_page:
            if (!busy_ && page_index_ > 0U) {
                --page_index_;
                render_page();
            }
            break;
        case Action::next_page:
            if (!busy_ && page_index_ + 1U < page_count()) {
                ++page_index_;
                render_page();
            }
            break;
        }
    }

    [[nodiscard]] std::size_t item_count() const noexcept {
        if (!report_) return 0U;
        switch (section_) {
        case ReportSection::sender_domains: return report_->from_domains.size();
        case ReportSection::authentication_claims: return report_->reported_results.size();
        case ReportSection::received_chain: return report_->received_hops.size();
        case ReportSection::findings: return report_->findings.size();
        }
        return 0U;
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        const auto count = item_count();
        return count == 0U ? 0U : (count + kPageSize - 1U) / kPageSize;
    }

    void update_page_controls() {
        const auto pages = page_count();
        if (busy_ || pages == 0U) {
            previous_button_->deactivate();
            next_button_->deactivate();
            page_status_->copy_label("No report items to review.");
            return;
        }
        if (page_index_ == 0U) previous_button_->deactivate();
        else previous_button_->activate();
        if (page_index_ + 1U >= pages) next_button_->deactivate();
        else next_button_->activate();
        const auto first = page_index_ * kPageSize + 1U;
        const auto last = std::min(item_count(), first + kPageSize - 1U);
        const auto label = "Showing " + std::string(section_name(section_)) + " " +
            std::to_string(first) + "–" + std::to_string(last) + " of " + std::to_string(item_count());
        page_status_->copy_label(label.c_str());
    }

    [[nodiscard]] std::string item_label(std::size_t index) const {
        if (!report_ || index >= item_count()) return {};
        switch (section_) {
        case ReportSection::sender_domains:
            return "#" + std::to_string(index + 1U) + "  " + safe_display(report_->from_domains[index]);
        case ReportSection::authentication_claims: {
            const auto& item = report_->reported_results[index];
            std::string label = "#" + std::to_string(index + 1U) + "  " + safe_display(item.mechanism) +
                "=" + safe_display(item.result) + "  alignment=" +
                safe_display(email_auth::to_string(item.from_alignment));
            if (!item.identity_domain.empty()) label.append("  domain=").append(safe_display(item.identity_domain));
            return label;
        }
        case ReportSection::received_chain: {
            const auto& hop = report_->received_hops[index];
            return "#" + std::to_string(index + 1U) + "  from " +
                (hop.from_host.empty() ? "[unparsed]" : safe_display(hop.from_host)) + "  by " +
                (hop.by_host.empty() ? "[unparsed]" : safe_display(hop.by_host));
        }
        case ReportSection::findings: {
            const auto& finding = report_->findings[index];
            return "#" + std::to_string(index + 1U) + "  [" +
                safe_display(email_auth::to_string(finding.severity)) + "]  " + safe_display(finding.code);
        }
        }
        return {};
    }

    void render_page() {
        findings_browser_->clear();
        const auto first = page_index_ * kPageSize;
        const auto last = std::min(item_count(), first + kPageSize);
        for (std::size_t index = first; index < last; ++index) {
            const auto label = item_label(index);
            findings_browser_->add(label.c_str());
        }
        findings_browser_->value(0);
        if (item_count() == 0U) {
            detail_->copy_label("No entries in this section. Header values and email local-parts are never shown.");
        } else {
            detail_->copy_label("Select an entry for details. This report includes parsed domains and message claims only.");
        }
        update_page_controls();
    }

    void show_selected_item() {
        if (!report_ || busy_) return;
        const auto selected = findings_browser_->value();
        if (selected <= 0) return;
        const auto index = page_index_ * kPageSize + static_cast<std::size_t>(selected - 1);
        if (index >= item_count()) return;
        std::string detail;
        switch (section_) {
        case ReportSection::sender_domains:
            detail = "Sender domain: " + safe_display(report_->from_domains[index]);
            if (report_->from_domains_truncated != 0U) detail.append("\nAdditional domains were omitted by the core limit.");
            break;
        case ReportSection::authentication_claims: {
            const auto& item = report_->reported_results[index];
            detail = "Message-claimed result: " + safe_display(item.mechanism) + "=" + safe_display(item.result);
            detail.append("\nEvidence: unverified message header claim");
            detail.append("\nAuthentication service domain: ").append(
                item.authserv_id.empty() ? "unavailable" : safe_display(item.authserv_id));
            detail.append("\nIdentity domain: ").append(
                item.identity_domain.empty() ? "unavailable" : safe_display(item.identity_domain));
            detail.append("\nSyntactic From alignment: ").append(
                safe_display(email_auth::to_string(item.from_alignment)));
            detail.append("\nHeader line: ").append(std::to_string(item.line));
            detail.append("\n\nNo DNS lookup, SPF evaluation, DKIM signature check, or DMARC policy evaluation was performed.");
            break;
        }
        case ReportSection::received_chain: {
            const auto& hop = report_->received_hops[index];
            detail = "Received hop #" + std::to_string(index + 1U) + "\nFrom host: ";
            detail.append(hop.from_host.empty() ? "unparsed" : safe_display(hop.from_host));
            detail.append("\nBy host: ").append(hop.by_host.empty() ? "unparsed" : safe_display(hop.by_host));
            detail.append("\nHeader line: ").append(std::to_string(hop.line));
            detail.append("\n\nHost names are parsed from message-supplied Received fields and are not independently verified.");
            break;
        }
        case ReportSection::findings: {
            const auto& finding = report_->findings[index];
            detail = "Finding #" + std::to_string(index + 1U) + "\nSeverity: ";
            detail.append(safe_display(email_auth::to_string(finding.severity)));
            detail.append("\nCode: ").append(safe_display(finding.code));
            detail.append("\nLocation: ").append(finding.line == 0U ? "message-level" : "header line ");
            if (finding.line != 0U) detail.append(std::to_string(finding.line));
            detail.append("\n").append(safe_display(finding.message));
            break;
        }
        }
        if (detail.size() > kMaximumReportDisplayBytes) detail.resize(kMaximumReportDisplayBytes);
        const auto safe = safe_display(detail);
        detail_->copy_label(safe.c_str());
    }

    [[nodiscard]] std::string summary_text(const email_auth::EmailAuthenticationReport& report) const {
        std::string text = "Parsed " + std::to_string(report.header_count) + " header field(s).\n";
        text.append("Sender domains: ").append(std::to_string(report.from_domains.size()));
        if (report.from_domains_truncated != 0U) text.append(" (core limit reached)");
        text.append("   Authentication claims: ").append(std::to_string(report.reported_results.size()));
        if (report.results_truncated != 0U) text.append(" (core limit reached)");
        text.append("\nReceived hops: ").append(std::to_string(report.received_hops.size()));
        text.append("   Findings: ").append(std::to_string(report.findings.size()));
        if (report.findings_truncated != 0U) text.append(" (core limit reached)");
        text.append("\nReceived chain inconsistency candidate: ")
            .append(report.received_chain_has_inconsistencies ? "yes" : "no");
        text.append("\n\nSPF, DKIM, and DMARC values are message claims only. Domain alignment is a syntactic candidate; no DNS or cryptographic verification was performed.");
        if (text.size() > kMaximumReportDisplayBytes) text.resize(kMaximumReportDisplayBytes);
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
            report_.reset();
            findings_browser_->clear();
            const auto message = "Analysis incomplete (" +
                safe_display(nudglet::to_string(completed->error->code)) + "): " +
                safe_display(completed->error->message) +
                "\n\nNo partial report is available. The selected file was not changed.";
            const auto safe = safe_display(message);
            detail_->copy_label(safe.c_str());
            summary_->copy_label("Analysis incomplete. No partial report is available.");
            set_status("Analysis incomplete. No file was changed.");
            update_page_controls();
            return;
        }
        if (!completed->report) {
            report_.reset();
            findings_browser_->clear();
            detail_->copy_label("No complete report was produced. No file was changed.");
            summary_->copy_label("No complete report is available.");
            set_status("Analysis produced no report.");
            update_page_controls();
            return;
        }
        report_ = std::move(completed->report);
        page_index_ = 0U;
        const auto summary = safe_display(summary_text(*report_));
        summary_->copy_label(summary.c_str());
        set_status("Analysis complete. Message authentication claims remain unverified.");
        render_page();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* choose_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Choice* section_choice_{};
    Fl_Hold_Browser* findings_browser_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Box* page_status_{};
    Fl_Box* detail_{};
    std::array<ActionContext, 4U> contexts_{};
    std::optional<email_auth::EmailAuthenticationReport> report_;
    ReportSection section_{ReportSection::sender_domains};
    std::size_t page_index_{};
    bool busy_{};
    std::stop_source cancellation_;
    std::jthread worker_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
};

EmailAuthenticationWorkspace::EmailAuthenticationWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

EmailAuthenticationWorkspace::~EmailAuthenticationWorkspace() = default;

} // namespace nudglet::desktop
