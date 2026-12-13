// SPDX-License-Identifier: GPL-3.0-only
#include "redirect_chain_auditor_workspace.h"

#include "nudglet/diagnostics/redirect_chain_auditor.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Window.H>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <exception>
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

namespace redirects = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kFindingsPageSize = 24U;
constexpr std::size_t kMaximumPastedBytes = redirects::kRedirectChainAuditorMaximumTotalTargetBytes +
    redirects::kRedirectChainAuditorMaximumTargets;
constexpr std::size_t kMaximumDisplayedUrlBytes = redirects::kRedirectChainAuditorMaximumUrlBytes;

enum class Action {
    review_consent,
    cancel_run,
    clear,
    previous_page,
    next_page,
    reveal_urls,
    select_entry,
    input_changed,
};
enum class EntryKind { chain, hop };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct RunSnapshot {
    std::vector<std::string> urls;
    std::size_t maximum_redirects{};
    std::chrono::seconds maximum_duration{};
};

struct Completion {
    std::optional<std::vector<redirects::RedirectChainReport>> reports;
    std::optional<nudglet::OperationError> error;
};

struct DisplayEntry {
    EntryKind kind{};
    std::size_t report_index{};
    std::size_t hop_index{};
};

[[nodiscard]] bool is_ascii_space_or_control(unsigned char byte) noexcept {
    return byte <= 0x20U || byte == 0x7fU;
}

[[nodiscard]] bool has_http_scheme(std::string_view value) noexcept {
    if (value.size() < 7U) return false;
    const auto equal_ascii_case_insensitive = [](char left, char right) {
        if (left >= 'A' && left <= 'Z') left = static_cast<char>(left + ('a' - 'A'));
        if (right >= 'A' && right <= 'Z') right = static_cast<char>(right + ('a' - 'A'));
        return left == right;
    };
    constexpr std::string_view http = "http://";
    constexpr std::string_view https = "https://";
    const auto matches = [&value, &equal_ascii_case_insensitive](std::string_view prefix) {
        return value.size() >= prefix.size() &&
               std::equal(prefix.begin(), prefix.end(), value.begin(), equal_ascii_case_insensitive);
    };
    return matches(http) || matches(https);
}

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t maximum_bytes,
                                       bool escape_at_sign = true) {
    // Escape invisible bidi and format characters before showing untrusted URL/header text in FLTK.
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 23U> hidden{{
        {"\xD8\x9C", "\\u061C"}, {"\xE2\x80\x8B", "\\u200B"},
        {"\xE2\x80\x8C", "\\u200C"}, {"\xE2\x80\x8D", "\\u200D"},
        {"\xE2\x80\x8E", "\\u200E"}, {"\xE2\x80\x8F", "\\u200F"},
        {"\xE2\x80\xAA", "\\u202A"}, {"\xE2\x80\xAB", "\\u202B"},
        {"\xE2\x80\xAC", "\\u202C"}, {"\xE2\x80\xAD", "\\u202D"},
        {"\xE2\x80\xAE", "\\u202E"}, {"\xE2\x80\xA8", "\\u2028"},
        {"\xE2\x80\xA9", "\\u2029"}, {"\xE2\x81\xA6", "\\u2066"},
        {"\xE2\x81\xA7", "\\u2067"}, {"\xE2\x81\xA8", "\\u2068"},
        {"\xE2\x81\xA9", "\\u2069"}, {"\xE2\x81\xAA", "\\u206A"},
        {"\xE2\x81\xAB", "\\u206B"}, {"\xE2\x81\xAC", "\\u206C"},
        {"\xE2\x81\xAD", "\\u206D"}, {"\xE2\x81\xAE", "\\u206E"},
        {"\xE2\x81\xAF", "\\u206F"},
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
        if (byte < 0x20U || byte == 0x7fU) {
            output.push_back(' ');
        } else if (escape_at_sign && input[offset] == '@') {
            // FLTK uses @ as a symbol introducer in several label-bearing widgets.
            output.append("\\x40");
        } else {
            output.push_back(input[offset]);
        }
        ++offset;
    }
    if (offset < input.size()) output.append("…[display truncated]");
    return output;
}

[[nodiscard]] std::vector<std::string> parse_targets(std::string_view text, std::string& error) {
    if (text.size() > kMaximumPastedBytes) {
        error = "The pasted target list exceeds the supported input size.";
        return {};
    }
    std::vector<std::string> targets;
    std::size_t total_bytes = 0U;
    std::size_t start = 0U;
    while (start < text.size()) {
        const auto newline = text.find('\n', start);
        const auto end = newline == std::string_view::npos ? text.size() : newline;
        auto line = text.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1U);
        if (!line.empty()) {
            if (targets.size() >= redirects::kRedirectChainAuditorMaximumTargets) {
                error = "At most 20 URL targets can be reviewed in one run.";
                return {};
            }
            if (line.size() > redirects::kRedirectChainAuditorMaximumUrlBytes) {
                error = "Each URL is limited to 8 KiB.";
                return {};
            }
            if (line.size() > redirects::kRedirectChainAuditorMaximumTotalTargetBytes - total_bytes) {
                error = "All URL targets together are limited to 64 KiB.";
                return {};
            }
            if (!has_http_scheme(line)) {
                error = "Each entry must be an absolute HTTP or HTTPS URL with a host.";
                return {};
            }
            if (std::any_of(line.begin(), line.end(), [](unsigned char byte) {
                    return is_ascii_space_or_control(byte);
                })) {
                error = "URLs cannot contain spaces or control characters; remove leading and trailing spaces.";
                return {};
            }
            targets.emplace_back(line);
            total_bytes += line.size();
        }
        if (newline == std::string_view::npos) break;
        start = newline + 1U;
    }
    if (targets.empty()) error = "Paste at least one absolute HTTP or HTTPS URL.";
    return targets;
}

void make_caption(int x, int y, int width, const char* text) {
    auto* label = new Fl_Box(x, y, width, 20, text);
    label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    label->labelfont(FL_HELVETICA_BOLD);
    label->labelsize(11);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 31, text);
    button->labelsize(11);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] Fl_Multiline_Input* make_readonly_text(int x, int y, int width, int height) {
    auto* input = new Fl_Multiline_Input(x, y, width, height);
    input->textsize(11);
    input->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
    input->readonly(1);
    return input;
}

[[nodiscard]] std::string plural(std::size_t count, std::string_view singular) {
    std::string result = std::to_string(count);
    result.push_back(' ');
    result.append(singular);
    if (count != 1U) result.push_back('s');
    return result;
}

} // namespace

class RedirectChainAuditorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs, RedirectChainAuditorWorkspaceServices services)
        : parent_tabs_(&parent_tabs), audit_(std::move(services.audit)) {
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
        if (consent_window_ != nullptr) {
            consent_window_->hide();
            delete consent_window_;
            consent_window_ = nullptr;
        }
        if (page_ != nullptr) {
            if (page_->parent() != nullptr) page_->parent()->remove(page_);
            delete page_;
            page_ = nullptr;
        }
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

    static void consent_check_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->update_consent_controls();
    }

    static void consent_confirm_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->confirm_consent_and_start();
    }

    static void consent_cancel_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->cancel_consent();
    }

    static void consent_close_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->cancel_consent();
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
        const int left = x + 16;
        const int full = std::max(120, width - 32);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Redirect Chain Auditor");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 10, full, 42,
            "Review exact HTTP(S) targets first. No request is made during setup; each network run requires a fresh, explicit consent confirmation.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        make_caption(left, y + 53, full, "Absolute HTTP(S) URLs, one per line (paths and query values may be sensitive)");
        targets_ = new Fl_Multiline_Input(left, y + 74, full, 105);
        targets_->textsize(11);
        targets_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        targets_->maximum_size(static_cast<int>(kMaximumPastedBytes));
        targets_->when(FL_WHEN_CHANGED);

        const int controls_y = y + 185;
        const int choice_width = std::max(150, std::min(230, (full - 340) / 2));
        make_caption(left, controls_y, choice_width, "Maximum followed redirects per target");
        maximum_redirects_ = new Fl_Choice(left, controls_y + 21, choice_width, 27);
        maximum_redirects_->add("0 redirects");
        maximum_redirects_->add("1 redirect");
        maximum_redirects_->add("3 redirects");
        maximum_redirects_->add("5 redirects");
        maximum_redirects_->add("10 redirects (core maximum)");
        maximum_redirects_->value(3);

        const int duration_x = left + choice_width + 14;
        make_caption(duration_x, controls_y, choice_width, "Maximum total time for this batch");
        maximum_duration_ = new Fl_Choice(duration_x, controls_y + 21, choice_width, 27);
        maximum_duration_->add("5 seconds");
        maximum_duration_->add("10 seconds");
        maximum_duration_->add("20 seconds");
        maximum_duration_->add("30 seconds (core maximum)");
        maximum_duration_->value(1);

        const int buttons_x = duration_x + choice_width + 14;
        const int button_width = std::max(100, (left + full - buttons_x - 16) / 3);
        review_button_ = make_button(buttons_x, controls_y + 17, button_width,
                                     "Review and authorize", true);
        cancel_button_ = make_button(buttons_x + button_width + 8, controls_y + 17,
                                     button_width, "Cancel run");
        clear_button_ = make_button(buttons_x + 2 * (button_width + 8), controls_y + 17,
                                     button_width, "Clear workspace");
        cancel_button_->deactivate();

        status_ = new Fl_Box(left, controls_y + 53, full, 32,
                             "Offline setup only. Review and confirm consent before any HTTP request can begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        const int views_y = y + 276;
        const int views_height = std::max(220, height - 288);
        views_ = new Fl_Tabs(left, views_y, full, views_height);
        views_->begin();

        report_page_ = new Fl_Group(left, views_y + 24, full, views_height - 24, "Report");
        report_page_->begin();
        summary_ = make_readonly_text(left + 10, views_y + 31, full - 20, 59);
        summary_->value("No redirect audit report. Results contain hop status and risk indicators; URL identities are hidden by default.");
        entries_ = new Fl_Hold_Browser(left + 10, views_y + 97, full - 20,
                                       std::max(70, views_height - 248));
        entries_->textsize(11);
        entries_->callback(action_callback, &contexts_[6]);
        previous_button_ = make_button(left + 10, views_y + views_height - 143, 112, "Previous page");
        next_button_ = make_button(left + 130, views_y + views_height - 143, 112, "Next page");
        page_status_ = new Fl_Box(left + 250, views_y + views_height - 143,
                                  std::max(100, full - 270), 31, "No report entries to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_status_->labelsize(11);
        reveal_urls_ = new Fl_Check_Button(left + 10, views_y + views_height - 108, full - 20, 22,
            "Reveal URL identities in the report (hosts, paths, and query values may be sensitive)");
        reveal_urls_->value(0);
        detail_ = make_readonly_text(left + 10, views_y + views_height - 82, full - 20, 73);
        detail_->value("Select a chain or hop to review status and risk details. Full URLs are hidden until explicitly revealed.");
        report_page_->end();

        scope_page_ = new Fl_Group(left, views_y + 24, full, views_height - 24, "Scope & safeguards");
        scope_page_->begin();
        scope_ = make_readonly_text(left + 10, views_y + 32, full - 20, std::max(160, views_height - 54));
        scope_->value(
            "No network call is made when this workspace opens, when URLs are pasted, or when limits are changed. A fresh modal review and consent confirmation is required for every run. Canceling the review makes no request.\n\n"
            "The exact pasted URLs are shown in the consent dialog. Once authorized, the core normalizes HTTP(S) URLs, removes fragments (which browsers do not send), and accepts only standard HTTP/HTTPS ports. URLs containing credentials, invalid hosts, or private, reserved, local-only, single-label, or otherwise blocked destinations are rejected or not contacted. Every resolved socket address is checked immediately before connect; redirects are requested one hop at a time and checked before another request is made.\n\n"
            "Each request is an HTTP GET with a one-byte Range request. Redirect following is disabled in the HTTP client. The destination host receives the requested path and query values, and may log the request. HTTP and HTTPS hosts in later redirect hops can also receive requests. TLS certificates are verified for HTTPS. The client disables configured proxies, saved credentials, authentication, cookies, and ambient browser state.\n\n"
            "Hard bounds: 20 targets per run; 8 KiB per URL; 64 KiB total URL bytes; at most 10 followed redirects per target; 30 seconds total per batch; 5 seconds per request; 2 seconds to connect; 16 KiB of response headers and 64 KiB of response body per hop. Cancellation discards the report.\n\n"
            "The report identifies HTTP statuses, redirect destinations, hostname changes, HTTPS downgrades, loops, limit stops, and network failures. It is a point-in-time diagnostic, not an uptime guarantee, complete redirect inventory, reputation verdict, proof of ownership, or guarantee that every network policy is covered. The public-address classifier is a safeguard, not a substitute for network isolation. URL values are hidden in report rows and details by default; revealing them can expose hostnames, paths, and tokens or other private query data.");
        scope_page_->end();

        views_->end();
        page_->end();
        parent_tabs_->end();

        bind(review_button_, Action::review_consent, 0U);
        bind(cancel_button_, Action::cancel_run, 1U);
        bind(clear_button_, Action::clear, 2U);
        bind(previous_button_, Action::previous_page, 3U);
        bind(next_button_, Action::next_page, 4U);
        contexts_[5] = ActionContext{this, Action::reveal_urls};
        contexts_[6] = ActionContext{this, Action::select_entry};
        contexts_[7] = ActionContext{this, Action::input_changed};
        reveal_urls_->callback(action_callback, &contexts_[5]);
        targets_->callback(action_callback, &contexts_[7]);
        maximum_redirects_->callback(action_callback, &contexts_[7]);
        maximum_duration_->callback(action_callback, &contexts_[7]);
        update_page_controls();
    }

    void set_status(std::string_view message) {
        const auto safe = safe_display(message, 800U);
        status_->copy_label(safe.c_str());
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::review_consent:
            open_consent_dialog();
            break;
        case Action::cancel_run:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The bounded network operation is stopping; partial reports will be discarded.");
            }
            break;
        case Action::clear:
            clear_workspace();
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
        case Action::reveal_urls:
            if (!busy_) render_page();
            break;
        case Action::select_entry:
            show_selected_entry();
            break;
        case Action::input_changed:
            invalidate_stale_report();
            break;
        }
    }

    [[nodiscard]] std::optional<RunSnapshot> capture_snapshot() {
        std::string parse_error;
        auto urls = parse_targets(targets_->value(), parse_error);
        if (!parse_error.empty()) {
            set_status(parse_error);
            return std::nullopt;
        }
        RunSnapshot snapshot;
        snapshot.urls = std::move(urls);
        constexpr std::array<std::size_t, 5U> redirect_limits{{0U, 1U, 3U, 5U,
            redirects::kRedirectChainAuditorMaximumRedirects}};
        constexpr std::array<int, 4U> duration_limits{{5, 10, 20, 30}};
        const auto redirect_index = static_cast<std::size_t>(std::clamp(maximum_redirects_->value(), 0, 4));
        const auto duration_index = static_cast<std::size_t>(std::clamp(maximum_duration_->value(), 0, 3));
        snapshot.maximum_redirects = redirect_limits[redirect_index];
        snapshot.maximum_duration = std::chrono::seconds(duration_limits[duration_index]);
        return snapshot;
    }

    void create_consent_window() {
        consent_window_ = new Fl_Window(760, 570, "Authorize one redirect audit");
        consent_window_->begin();
        auto* title = new Fl_Box(18, 12, 724, 30, "Review these exact URL targets before authorizing requests");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_HELVETICA_BOLD);
        title->labelsize(14);
        consent_targets_ = make_readonly_text(18, 49, 724, 225);
        disclosure_ = make_readonly_text(18, 282, 724, 178);
        consent_check_ = new Fl_Check_Button(18, 467, 724, 40,
            "I reviewed these targets and authorize one bounded public HTTP(S) redirect audit run.");
        consent_check_->value(0);
        consent_check_->callback(consent_check_callback, this);
        consent_confirm_button_ = make_button(18, 519, 274, "Consent and start this run", true);
        consent_confirm_button_->deactivate();
        consent_confirm_button_->callback(consent_confirm_callback, this);
        consent_cancel_button_ = make_button(304, 519, 200, "Cancel; do not make requests");
        consent_cancel_button_->callback(consent_cancel_callback, this);
        consent_window_->end();
        consent_window_->set_modal();
        consent_window_->callback(consent_close_callback, this);
    }

    [[nodiscard]] std::string disclosure_for(const RunSnapshot& snapshot) const {
        std::string text;
        text.reserve(1800U);
        text.append("One authorization applies to this run only. Nudglet will make HTTP GET requests to the public hosts in the list and to additional hosts named by redirects, up to ")
            .append(std::to_string(snapshot.maximum_redirects))
            .append(" followed redirect(s) per target and ")
            .append(std::to_string(snapshot.maximum_duration.count()))
            .append(" seconds total. The request includes each URL path and query; those values and the request time can be logged by a host.\n\n");
        text.append("No request has been made yet. The exact pasted targets appear above, with invisible formatting characters escaped for display. The client normalizes URL hosts, strips fragments, disables automatic redirect following and proxies, verifies HTTPS, and sends no cookies, saved credentials, or browser state. It asks for one byte with an HTTP Range request; a server may ignore that hint, but response bodies and headers are bounded.\n\n");
        text.append("The core blocks private, reserved, local-only, and non-public resolved socket destinations before connection, rejects credential-bearing URLs and non-standard ports, and checks each redirect before contacting it. Do not authorize targets you do not trust. Network errors and public-address checks do not establish that a site is safe or available.");
        return text;
    }

    void open_consent_dialog() {
        if (busy_) return;
        auto snapshot = capture_snapshot();
        if (!snapshot) return;
        if (consent_window_ == nullptr) create_consent_window();
        pending_snapshot_ = std::move(*snapshot);
        std::string review;
        for (std::size_t index = 0U; index < pending_snapshot_->urls.size(); ++index) {
            review.append(std::to_string(index + 1U)).append(". ")
                .append(safe_display(pending_snapshot_->urls[index], kMaximumDisplayedUrlBytes * 4U, false));
            if (index + 1U < pending_snapshot_->urls.size()) review.push_back('\n');
        }
        consent_targets_->value(review.c_str());
        disclosure_->value(disclosure_for(*pending_snapshot_).c_str());
        consent_check_->value(0);
        consent_confirm_button_->deactivate();
        consent_window_->show();
        consent_window_->take_focus();
        set_status("Review the exact URL list and network disclosure. No HTTP request has started.");
    }

    void update_consent_controls() {
        if (consent_confirm_button_ == nullptr || consent_check_ == nullptr) return;
        if (pending_snapshot_ && consent_check_->value() != 0) consent_confirm_button_->activate();
        else consent_confirm_button_->deactivate();
    }

    void cancel_consent() {
        pending_snapshot_.reset();
        if (consent_check_ != nullptr) consent_check_->value(0);
        if (consent_confirm_button_ != nullptr) consent_confirm_button_->deactivate();
        if (consent_window_ != nullptr) consent_window_->hide();
        set_status("Consent was not given. No request was made.");
    }

    void confirm_consent_and_start() {
        if (!pending_snapshot_ || consent_check_ == nullptr || consent_check_->value() == 0) return;
        auto snapshot = std::move(*pending_snapshot_);
        pending_snapshot_.reset();
        consent_check_->value(0);
        consent_confirm_button_->deactivate();
        consent_window_->hide();
        start_run(std::move(snapshot));
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy_) {
            review_button_->deactivate();
            cancel_button_->activate();
            clear_button_->deactivate();
            targets_->deactivate();
            maximum_redirects_->deactivate();
            maximum_duration_->deactivate();
            entries_->deactivate();
            reveal_urls_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
        } else {
            review_button_->activate();
            cancel_button_->deactivate();
            clear_button_->activate();
            targets_->activate();
            maximum_redirects_->activate();
            maximum_duration_->activate();
            entries_->activate();
            reveal_urls_->activate();
            update_page_controls();
        }
    }

    void start_run(RunSnapshot snapshot) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        reports_.clear();
        entries_model_.clear();
        entries_->clear();
        page_index_ = 0U;
        reveal_urls_->value(0);
        summary_->value("Consent was given for one bounded run. The report will appear when it finishes.");
        detail_->value("No report entries are available while the run is active.");
        views_->value(report_page_);
        set_status("The redirect audit is running within the selected redirect and time limits.");
        set_busy(true);

        try {
            worker_ = std::jthread([this, snapshot = std::move(snapshot), token](std::stop_token thread_stop) mutable {
                Completion completion;
                try {
                    if (thread_stop.stop_requested() || token.stop_requested()) {
                        completion.error = nudglet::OperationError{
                            nudglet::OperationErrorCode::cancelled, "The redirect audit was cancelled."};
                    } else {
                        redirects::RedirectChainOptions options;
                        options.user_confirmed_network_access = true;
                        options.maximum_targets = redirects::kRedirectChainAuditorMaximumTargets;
                        options.maximum_redirects = snapshot.maximum_redirects;
                        options.maximum_duration = snapshot.maximum_duration;
                        auto result = audit_
                            ? audit_(snapshot.urls, options, token)
                            : redirects::audit_redirect_chains(snapshot.urls, options, token);
                        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                            completion.error = *error;
                        } else {
                            completion.reports = std::get<std::vector<redirects::RedirectChainReport>>(
                                std::move(result));
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "The redirect audit stopped after an internal processing error."};
                } catch (...) {
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "The redirect audit stopped after an internal processing error."};
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.reports.reset();
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::cancelled,
                        "The redirect audit was cancelled. Partial reports were discarded."};
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local worker could not be started. No report is available.");
        }
    }

    void poll_completion() {
        std::optional<Completion> completion;
        {
            std::lock_guard lock(result_mutex_);
            if (completion_.has_value()) {
                completion = std::move(completion_);
                completion_.reset();
            }
        }
        if (!completion) return;
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completion->error.has_value()) {
            show_error(*completion->error);
            return;
        }
        if (!completion->reports.has_value()) {
            set_status("The redirect audit finished without a report.");
            return;
        }
        reports_ = std::move(*completion->reports);
        build_entries_model();
        page_index_ = 0U;
        summary_->value(build_summary().c_str());
        views_->value(report_page_);
        render_page();
        const auto failed = std::count_if(reports_.begin(), reports_.end(), [](const auto& report) {
            return report.stop_reason != redirects::RedirectChainStopReason::completed;
        });
        set_status(failed == 0U
            ? "Audit complete. Review the bounded status and redirect findings below."
            : "Audit complete with network, policy, redirect-limit, or invalid-destination stops; review every chain below.");
    }

    void show_error(const nudglet::OperationError& error) {
        switch (error.code) {
        case nudglet::OperationErrorCode::cancelled:
            set_status("The audit was cancelled. Partial reports were discarded.");
            summary_->value("No partial report is retained after cancellation.");
            break;
        case nudglet::OperationErrorCode::invalid_input:
            set_status("The core rejected the target list. Check absolute HTTP(S) URLs, supported ports, credentials, and documented limits.");
            summary_->value("No report was produced because a target failed core validation. Review the supported URL rules in Scope & safeguards.");
            break;
        case nudglet::OperationErrorCode::permission_denied:
            set_status("The network operation was blocked by the core's consent or public-address safeguards.");
            summary_->value("No network report is available. Private, reserved, local-only, or non-public destinations are not contacted.");
            break;
        case nudglet::OperationErrorCode::internal_error:
            set_status("The redirect audit stopped after an internal error. No partial report is shown.");
            summary_->value("No report was produced.");
            break;
        case nudglet::OperationErrorCode::not_found:
        case nudglet::OperationErrorCode::io_error:
        case nudglet::OperationErrorCode::unsupported:
            set_status("The redirect audit could not produce a report.");
            summary_->value("No report was produced.");
            break;
        }
        reports_.clear();
        entries_model_.clear();
        entries_->clear();
        page_index_ = 0U;
        update_page_controls();
    }

    void build_entries_model() {
        entries_model_.clear();
        for (std::size_t report_index = 0U; report_index < reports_.size(); ++report_index) {
            const auto& report = reports_[report_index];
            entries_model_.push_back(DisplayEntry{EntryKind::chain, report_index, 0U});
            for (std::size_t hop_index = 0U; hop_index < report.hops.size(); ++hop_index) {
                entries_model_.push_back(DisplayEntry{EntryKind::hop, report_index, hop_index});
            }
        }
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        return entries_model_.empty() ? 0U : (entries_model_.size() + kFindingsPageSize - 1U) / kFindingsPageSize;
    }

    [[nodiscard]] std::string entry_label(const DisplayEntry& entry) const {
        const auto& report = reports_[entry.report_index];
        std::string label;
        if (entry.kind == EntryKind::chain) {
            label = "Target ";
            label.append(std::to_string(entry.report_index + 1U)).append(" | ")
                .append(plural(report.hops.size(), "response"))
                .append(" | ").append(plural(report.redirect_count, "redirect"))
                .append(" | stop: ").append(redirects::to_string(report.stop_reason))
                .append(" | host changes: ").append(std::to_string(report.hostname_change_count))
                .append(" | HTTPS downgrades: ").append(std::to_string(report.https_downgrade_count));
            if (reveal_urls_->value() != 0) {
                label.append(" | ").append(safe_display(report.initial_url, 180U));
            }
        } else {
            const auto& hop = report.hops[entry.hop_index];
            label = "  Hop ";
            label.append(std::to_string(entry.hop_index + 1U)).append(" | HTTP ")
                .append(std::to_string(hop.status_code));
            if (hop.hostname_changed) label.append(" | host changed");
            if (hop.https_downgrade) label.append(" | HTTPS downgraded");
            if (hop.redirect_to.has_value()) label.append(" | redirects onward");
            if (reveal_urls_->value() != 0) {
                label.append(" | ").append(safe_display(hop.url, 180U));
            }
        }
        return safe_display(label, 520U);
    }

    [[nodiscard]] std::string build_summary() const {
        std::size_t redirects_count = 0U;
        std::size_t hostname_changes = 0U;
        std::size_t downgrades = 0U;
        std::size_t stopped = 0U;
        for (const auto& report : reports_) {
            redirects_count += report.redirect_count;
            hostname_changes += report.hostname_change_count;
            downgrades += report.https_downgrade_count;
            if (report.stop_reason != redirects::RedirectChainStopReason::completed) ++stopped;
        }
        std::string summary = plural(reports_.size(), "target");
        summary.append(" reviewed; ").append(plural(redirects_count, "redirect"))
            .append(" followed; ").append(plural(hostname_changes, "hostname change"))
            .append("; ").append(plural(downgrades, "HTTPS downgrade"))
            .append("; ").append(plural(stopped, "non-completed chain"))
            .append(". URL identities are hidden unless revealed.");
        return summary;
    }

    [[nodiscard]] std::string url_text(std::string_view url) const {
        if (reveal_urls_->value() == 0) return "[URL hidden; reveal URLs to view host, path, and query]";
        return safe_display(url, redirects::kRedirectChainAuditorMaximumUrlBytes * 4U, false);
    }

    [[nodiscard]] std::string detail_for(const DisplayEntry& entry) const {
        const auto& report = reports_[entry.report_index];
        std::string detail;
        if (entry.kind == EntryKind::chain) {
            detail.append("Target ").append(std::to_string(entry.report_index + 1U)).append("\n")
                .append("Initial URL: ").append(url_text(report.initial_url)).append("\n")
                .append("Stop reason: ").append(redirects::to_string(report.stop_reason)).append("\n")
                .append("Network failure: ").append(redirects::to_string(report.network_failure)).append("\n")
                .append("Responses: ").append(std::to_string(report.hops.size()))
                .append("; redirects: ").append(std::to_string(report.redirect_count))
                .append("; hostname changes: ").append(std::to_string(report.hostname_change_count))
                .append("; HTTPS downgrades: ").append(std::to_string(report.https_downgrade_count)).append("\n");
            if (report.rejected_destination.has_value()) {
                detail.append("Rejected, not contacted: ").append(url_text(*report.rejected_destination)).append("\n");
            }
            if (!report.explanation.empty()) {
                detail.append("Explanation: ").append(safe_display(report.explanation, 600U)).append("\n");
            }
            if (report.hops.empty()) detail.append("No HTTP response was recorded for this target.");
        } else {
            const auto& hop = report.hops[entry.hop_index];
            detail.append("Target ").append(std::to_string(entry.report_index + 1U))
                .append(" — hop ").append(std::to_string(entry.hop_index + 1U)).append("\n")
                .append("Requested URL: ").append(url_text(hop.url)).append("\n")
                .append("HTTP status: ").append(std::to_string(hop.status_code)).append("\n")
                .append("Hostname changed: ").append(hop.hostname_changed ? "yes" : "no").append("\n")
                .append("HTTPS downgrade: ").append(hop.https_downgrade ? "yes" : "no").append("\n")
                .append("Redirect destination: ")
                .append(hop.redirect_to.has_value() ? url_text(*hop.redirect_to) : "none");
        }
        return detail;
    }

    void render_page() {
        entries_->clear();
        const auto pages = page_count();
        if (pages == 0U) {
            page_status_->copy_label("No report entries to review.");
            detail_->value("Select a chain or hop to review status and risk details.");
            update_page_controls();
            return;
        }
        const auto first = page_index_ * kFindingsPageSize;
        const auto last = std::min(entries_model_.size(), first + kFindingsPageSize);
        for (auto index = first; index < last; ++index) {
            const auto label = entry_label(entries_model_[index]);
            entries_->add(label.c_str());
        }
        page_status_->copy_label(("Page " + std::to_string(page_index_ + 1U) + " of " + std::to_string(pages) +
                                  " · " + std::to_string(entries_model_.size()) + " findings").c_str());
        if (entries_->size() > 0) {
            entries_->value(1);
            const auto selected_index = first;
            detail_->value(detail_for(entries_model_[selected_index]).c_str());
        }
        update_page_controls();
    }

    void update_page_controls() {
        const auto pages = page_count();
        if (!busy_ && page_index_ > 0U) previous_button_->activate();
        else previous_button_->deactivate();
        if (!busy_ && page_index_ + 1U < pages) next_button_->activate();
        else next_button_->deactivate();
    }

    void show_selected_entry() {
        if (busy_ || reports_.empty()) return;
        const int selected = entries_->value();
        if (selected < 1) return;
        const auto index = page_index_ * kFindingsPageSize + static_cast<std::size_t>(selected - 1);
        if (index >= entries_model_.size()) return;
        detail_->value(detail_for(entries_model_[index]).c_str());
    }

    void clear_workspace() {
        if (busy_) return;
        if (consent_window_ != nullptr && consent_window_->shown()) cancel_consent();
        targets_->value("");
        reports_.clear();
        entries_model_.clear();
        entries_->clear();
        summary_->value("No redirect audit report. Results contain hop status and risk indicators; URL identities are hidden by default.");
        detail_->value("Select a chain or hop to review status and risk details.");
        reveal_urls_->value(0);
        page_index_ = 0U;
        views_->value(scope_page_);
        set_status("The target input and in-workspace report were cleared.");
        update_page_controls();
    }

    void invalidate_stale_report() {
        if (busy_ || reports_.empty()) return;
        reports_.clear();
        entries_model_.clear();
        entries_->clear();
        summary_->value("The target list or limits changed. Run a newly authorized audit to produce a current report.");
        detail_->value("The previous report was cleared because its input or limits changed.");
        page_index_ = 0U;
        set_status("Input or limits changed. The previous report was cleared; a new run requires fresh consent.");
        update_page_controls();
    }

    Fl_Tabs* parent_tabs_{};
    RedirectChainAuditorWorkspaceServices::Audit audit_;
    Fl_Group* page_{};
    Fl_Tabs* views_{};
    Fl_Group* report_page_{};
    Fl_Group* scope_page_{};
    Fl_Multiline_Input* targets_{};
    Fl_Choice* maximum_redirects_{};
    Fl_Choice* maximum_duration_{};
    Fl_Button* review_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_button_{};
    Fl_Box* status_{};
    Fl_Multiline_Input* summary_{};
    Fl_Hold_Browser* entries_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Box* page_status_{};
    Fl_Check_Button* reveal_urls_{};
    Fl_Multiline_Input* detail_{};
    Fl_Multiline_Input* scope_{};
    Fl_Window* consent_window_{};
    Fl_Multiline_Input* consent_targets_{};
    Fl_Multiline_Input* disclosure_{};
    Fl_Check_Button* consent_check_{};
    Fl_Button* consent_confirm_button_{};
    Fl_Button* consent_cancel_button_{};
    std::array<ActionContext, 8U> contexts_{};
    std::optional<RunSnapshot> pending_snapshot_;
    std::vector<redirects::RedirectChainReport> reports_;
    std::vector<DisplayEntry> entries_model_;
    std::size_t page_index_{};
    bool busy_{};
    std::stop_source cancellation_;
    std::jthread worker_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
};

RedirectChainAuditorWorkspace::RedirectChainAuditorWorkspace(
    Fl_Tabs& parent_tabs, RedirectChainAuditorWorkspaceServices services)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(services))) {}

RedirectChainAuditorWorkspace::~RedirectChainAuditorWorkspace() = default;

} // namespace nudglet::desktop
