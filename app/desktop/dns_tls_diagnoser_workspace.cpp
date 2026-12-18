// SPDX-License-Identifier: GPL-3.0-only
#include "dns_tls_diagnoser_workspace.h"

#include "nudglet/diagnostics/dns_tls_diagnoser.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Window.H>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <exception>
#include <iomanip>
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

namespace dns_tls = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kPageSize = 24U;
constexpr std::size_t kMaximumHostnameInputBytes = 1'024U;

enum class Action { review_consent, cancel_run, clear, previous_page, next_page, reveal_sensitive };
enum class ReviewEntryKind { dns_query, dns_answer, certificate, subject_alt_name };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct RunSnapshot {
    std::string hostname;
    int maximum_duration_seconds{};
    std::size_t maximum_tls_addresses{};
};

struct ReviewEntry {
    ReviewEntryKind kind{};
    std::size_t first_index{};
    std::size_t second_index{};
    std::string label;
};

struct Completion {
    std::optional<dns_tls::DnsTlsDiagnoserReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return nudglet::OperationError{code, std::move(message)};
}

[[nodiscard]] std::string escape_bytes(std::string_view value, std::size_t maximum_input_bytes = 4U << 10U) {
    static constexpr char hex[] = "0123456789ABCDEF";
    const auto count = std::min(value.size(), maximum_input_bytes);
    std::string escaped;
    escaped.reserve(count);
    for (std::size_t index = 0U; index < count; ++index) {
        const auto byte = static_cast<unsigned char>(value[index]);
        if (byte >= 0x20U && byte <= 0x7EU && byte != '\\') {
            escaped.push_back(static_cast<char>(byte));
        } else if (byte == '\\') {
            escaped.append("\\\\");
        } else {
            escaped.append("\\x");
            escaped.push_back(hex[byte >> 4U]);
            escaped.push_back(hex[byte & 0x0fU]);
        }
    }
    if (value.size() > count) escaped.append("…[truncated for display]");
    return escaped;
}

[[nodiscard]] std::string_view query_status_text(dns_tls::DnsQueryStatus status) noexcept {
    return dns_tls::to_string(status);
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
    input->wrap(1);
    input->readonly(1);
    return input;
}

[[nodiscard]] std::string safe_error_text(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return "The hostname or bounded DNS/certificate response was declined by the core. Review the bare-hostname format and limits.";
    case nudglet::OperationErrorCode::permission_denied:
        return "The core declined the run because explicit network consent was not present.";
    case nudglet::OperationErrorCode::cancelled:
        return "The DNS/TLS run was cancelled. No partial report is shown.";
    case nudglet::OperationErrorCode::internal_error:
        return "The diagnosis stopped after an internal resolver or TLS processing error.";
    case nudglet::OperationErrorCode::not_found:
    case nudglet::OperationErrorCode::io_error:
    case nudglet::OperationErrorCode::unsupported:
        return "The DNS/TLS diagnosis could not produce a report.";
    }
    return "The DNS/TLS diagnosis could not produce a report.";
}

} // namespace

class DnsTlsDiagnoserWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs, DnsTlsDiagnoserWorkspaceDependencies dependencies)
        : parent_tabs_(&parent_tabs), dependencies_(std::move(dependencies)) {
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

    static void finding_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_entry();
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
        const int left = x + 18;
        const int full = std::max(120, width - 36);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "DNS & TLS Diagnoser");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 18, full, 48,
            "Inspect DNS and a TLS handshake for one bare public hostname. Nothing is resolved or contacted until you review the exact disclosure and authorize that run. No HTTP or application data is sent.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        make_caption(left, y + 68, 300, "Bare public hostname (no scheme, path, port, or IP literal)");
        hostname_ = new Fl_Input(left, y + 89, std::max(220, full - 24), 28);
        hostname_->maximum_size(static_cast<int>(kMaximumHostnameInputBytes));

        const int controls_y = y + 126;
        const int control_width = std::max(145, (full - 36) / 3);
        make_caption(left, controls_y, control_width, "Maximum total run time");
        duration_ = new Fl_Choice(left, controls_y + 21, control_width, 27);
        duration_->add("5 seconds");
        duration_->add("10 seconds");
        duration_->add("20 seconds");
        duration_->add("30 seconds (core maximum)");
        duration_->value(1);
        make_caption(left + control_width + 12, controls_y, control_width, "Maximum public TLS addresses");
        maximum_tls_addresses_ = new Fl_Choice(left + control_width + 12, controls_y + 21,
                                                control_width, 27);
        maximum_tls_addresses_->add("1 address");
        maximum_tls_addresses_->add("2 addresses");
        maximum_tls_addresses_->add("3 addresses");
        maximum_tls_addresses_->add("4 addresses (core maximum)");
        maximum_tls_addresses_->value(1);
        review_consent_button_ = make_button(left + 2 * (control_width + 12), controls_y + 16,
                                             control_width, "Review disclosure & authorize", true);
        cancel_button_ = make_button(left + 2 * (control_width + 12), controls_y + 53,
                                     control_width, "Cancel active run");
        cancel_button_->deactivate();
        status_ = new Fl_Box(left, controls_y + 61, std::max(100, 2 * control_width + 12), 32,
                             "No DNS lookup or TLS connection will occur until per-run consent is confirmed.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);
        clear_button_ = make_button(left + 2 * (control_width + 12), controls_y + 91,
                                    control_width, "Clear hostname and report");

        const int views_y = y + 231;
        const int views_height = std::max(400, height - 245);
        views_ = new Fl_Tabs(left, views_y, full, views_height);
        views_->begin();

        scope_page_ = new Fl_Group(left, views_y + 24, full, views_height - 24, "Scope & safeguards");
        scope_page_->begin();
        auto* scope = make_readonly_text(left + 12, views_y + 34, full - 24,
                                         std::max(180, views_height - 76));
        scope->value(
            "Each authorized run queries A, AAAA, CNAME, MX, and TXT through the device's system-configured DNS resolver. That resolver may forward or log the hostname. A/AAAA answers classified by the core as globally routable may receive a TLS handshake on port 443; the queried hostname is sent as SNI. Addresses are pinned and checked again when the socket is opened. Private/reserved answers are not used for TLS.\n\n"
            "The TLS connection sends no HTTP request or application payload. The core uses the local CA trust configuration and needs its supported OpenSSL-backed TLS client to inspect certificates.\n\n"
            "Hard bounds: 1,024 input bytes; 253 canonical hostname bytes; 30 seconds per run; 128 answers per DNS query; 4 KiB per TXT result; 4 TLS addresses; 16 certificates in the chain; 128 subject alternative names per certificate.\n\n"
            "The report can contain IP addresses, CNAME/MX names, TXT contents (which may include email or verification tokens), certificate subject/issuer, SANs, validity dates, and SHA-256 fingerprints. These values are hidden in the review panel by default and are shown only when you opt in for that report.\n\n"
            "This is a point-in-time view from the configured resolver and local trust store. It does not query DNSSEC or alternate/authoritative resolvers, send HTTP, follow redirects, prove domain or organization ownership, or guarantee that an address classification is a complete security boundary.");
        scope_page_->end();

        report_page_ = new Fl_Group(left, views_y + 24, full, views_height - 24, "Review report");
        report_page_->begin();
        summary_ = make_readonly_text(left + 12, views_y + 30, full - 24, 112);
        summary_->value("No network report yet. Choose a hostname and complete the fresh consent dialog for a single run.");
        entries_ = new Fl_Hold_Browser(left + 12, views_y + 151, full - 24,
                                       std::max(90, views_height - 355));
        entries_->textsize(12);
        entries_->callback(finding_callback, this);
        previous_button_ = make_button(left + 12, views_y + views_height - 193, 120, "Previous page");
        next_button_ = make_button(left + 142, views_y + views_height - 193, 120, "Next page");
        previous_button_->deactivate();
        next_button_->deactivate();
        page_status_ = new Fl_Box(left + 274, views_y + views_height - 193,
                                  std::max(100, full - 300), 31, "No report entries to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_status_->labelsize(11);
        reveal_sensitive_ = new Fl_Check_Button(left + 12, views_y + views_height - 156,
            full - 24, 22, "Reveal DNS answer and certificate identity values in this report");
        reveal_sensitive_->value(0);
        reveal_sensitive_->callback(action_callback, this);
        detail_ = make_readonly_text(left + 12, views_y + views_height - 130, full - 24, 118);
        detail_->value("Select a DNS query, answer, certificate, or certificate name. Sensitive answer and identity values are hidden by default.");
        report_page_->end();
        views_->end();
        page_->end();
        parent_tabs_->end();

        bind(review_consent_button_, Action::review_consent, 0U);
        bind(cancel_button_, Action::cancel_run, 1U);
        bind(clear_button_, Action::clear, 2U);
        bind(previous_button_, Action::previous_page, 3U);
        bind(next_button_, Action::next_page, 4U);
        contexts_[5] = ActionContext{this, Action::reveal_sensitive};
        reveal_sensitive_->callback(action_callback, &contexts_[5]);
    }

    void set_status(std::string_view message) {
        const auto safe = message.substr(0U, 1024U);
        status_->copy_label(std::string(safe).c_str());
    }

    [[nodiscard]] std::optional<RunSnapshot> capture_valid_snapshot() {
        RunSnapshot snapshot;
        snapshot.hostname = hostname_->value();
        if (snapshot.hostname.empty()) {
            set_status("Enter a bare public hostname before opening the consent dialog.");
            return std::nullopt;
        }
        if (snapshot.hostname.size() > kMaximumHostnameInputBytes) {
            set_status("The hostname exceeds the 1,024-byte input limit.");
            return std::nullopt;
        }
        const bool has_forbidden_byte = std::any_of(snapshot.hostname.begin(), snapshot.hostname.end(),
            [](unsigned char byte) { return byte <= 0x20U || byte == 0x7FU; });
        if (has_forbidden_byte) {
            set_status("Use a single bare hostname without whitespace or control characters.");
            return std::nullopt;
        }

        constexpr std::array<int, 4U> duration_seconds{{5, 10, 20, 30}};
        const int duration_index = std::clamp(duration_->value(), 0, 3);
        snapshot.maximum_duration_seconds = duration_seconds[static_cast<std::size_t>(duration_index)];
        snapshot.maximum_tls_addresses = static_cast<std::size_t>(std::clamp(maximum_tls_addresses_->value(), 0, 3) + 1);
        return snapshot;
    }

    void create_consent_window() {
        consent_window_ = new Fl_Window(650, 455, "Authorize one DNS and TLS run");
        consent_window_->begin();

        auto* title = new Fl_Box(18, 14, 614, 32, "Public network disclosure for this run");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_HELVETICA_BOLD);
        title->labelsize(15);
        make_caption(18, 51, 614, "Exact hostname entered (IDNA-normalized to lowercase ASCII before lookup)");
        disclosed_hostname_ = new Fl_Input(18, 72, 614, 27);
        disclosed_hostname_->readonly(1);
        disclosed_hostname_->tooltip("The exact hostname that will be sent to this device's DNS resolver if you consent.");

        disclosure_ = make_readonly_text(18, 109, 614, 229);
        consent_check_ = new Fl_Check_Button(18, 344, 614, 35,
            "I understand and authorize these DNS queries and any eligible TLS handshake for this run.");
        consent_check_->value(0);
        consent_check_->callback(consent_check_callback, this);
        consent_confirm_button_ = make_button(18, 397, 260, "Consent and start this run", true);
        consent_confirm_button_->deactivate();
        consent_confirm_button_->callback(consent_confirm_callback, this);
        consent_cancel_button_ = make_button(290, 397, 150, "Cancel; do not run");
        consent_cancel_button_->callback(consent_cancel_callback, this);
        consent_window_->end();
        consent_window_->set_modal();
        consent_window_->callback(consent_close_callback, this);
    }

    [[nodiscard]] std::string consent_disclosure(const RunSnapshot& snapshot) const {
        std::string text = "If you authorize, Nudglet sends the entered hostname (" + snapshot.hostname + ") to the DNS resolver configured on this device and requests A, AAAA, CNAME, MX, and TXT records. The resolver may forward or log those queries.\n\n";
        text.append("If DNS returns eligible globally routable A/AAAA addresses, Nudglet may attempt a TLS handshake on port 443 with up to ")
            .append(std::to_string(snapshot.maximum_tls_addresses)).append(" pinned address(es), within ")
            .append(std::to_string(snapshot.maximum_duration_seconds)).append(" seconds. The hostname is sent as TLS SNI. The destination address is checked again when the socket opens. Private/reserved answers are not used.\n\n");
        text.append("No HTTP request or application data is sent. The run reads local system resolver and CA trust configuration. A report can include DNS address/name/TXT values and certificate subject, issuer, SANs, dates, and SHA-256 fingerprints; those values remain hidden in the review panel unless you explicitly reveal them.\n\n");
        text.append("Consent applies only to this single run. The core rejects local, reserved, single-label, and IP-literal targets before sending DNS queries. Its address filter and certificate observations are not proof of domain or organization ownership.");
        return text;
    }

    void open_consent_dialog() {
        if (busy_) return;
        auto snapshot = capture_valid_snapshot();
        if (!snapshot) return;
        if (consent_window_ == nullptr) create_consent_window();
        pending_consent_ = std::move(*snapshot);
        disclosed_hostname_->value(pending_consent_->hostname.c_str());
        disclosure_->value(consent_disclosure(*pending_consent_).c_str());
        consent_check_->value(0);
        consent_confirm_button_->deactivate();
        consent_window_->show();
        consent_window_->take_focus();
        consent_check_->take_focus();
        set_status("Review the exact hostname and disclosure. No query has been sent yet.");
    }

    void update_consent_controls() {
        if (consent_confirm_button_ == nullptr || consent_check_ == nullptr) return;
        if (pending_consent_ && consent_check_->value() != 0) consent_confirm_button_->activate();
        else consent_confirm_button_->deactivate();
    }

    void cancel_consent() {
        pending_consent_.reset();
        if (consent_check_ != nullptr) consent_check_->value(0);
        if (consent_confirm_button_ != nullptr) consent_confirm_button_->deactivate();
        if (consent_window_ != nullptr) consent_window_->hide();
        set_status("Consent was not given. No DNS query or TLS connection was started.");
    }

    void confirm_consent_and_start() {
        if (!pending_consent_ || consent_check_ == nullptr || consent_check_->value() == 0) return;
        auto snapshot = std::move(*pending_consent_);
        pending_consent_.reset();
        consent_check_->value(0);
        consent_confirm_button_->deactivate();
        consent_window_->hide();
        start_run(std::move(snapshot));
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy) {
            review_consent_button_->deactivate();
            cancel_button_->activate();
            clear_button_->deactivate();
            hostname_->deactivate();
            duration_->deactivate();
            maximum_tls_addresses_->deactivate();
            entries_->deactivate();
            reveal_sensitive_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
        } else {
            review_consent_button_->activate();
            cancel_button_->deactivate();
            clear_button_->activate();
            hostname_->activate();
            duration_->activate();
            maximum_tls_addresses_->activate();
            entries_->activate();
            reveal_sensitive_->activate();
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
        report_.reset();
        entries_model_.clear();
        entries_->clear();
        page_index_ = 0U;
        summary_->value("Network authorization was given for this single run. Contacting only the configured resolver and eligible pinned public TLS endpoints.");
        detail_->value("No report values are displayed until the bounded run completes.");
        reveal_sensitive_->value(0);
        views_->value(report_page_);
        set_status("DNS/TLS diagnosis is running under the selected time and address limits.");
        set_busy(true);

        auto diagnose = dependencies_.diagnose;
        if (!diagnose) {
            diagnose = [](std::string_view hostname, const dns_tls::DnsTlsDiagnoserOptions& options,
                          std::stop_token cancellation) {
                return dns_tls::diagnose_dns_tls(hostname, options, cancellation);
            };
        }
        try {
            worker_ = std::jthread([this, snapshot = std::move(snapshot), token,
                                    diagnose = std::move(diagnose)](std::stop_token thread_stop) mutable {
                Completion completion;
                try {
                    if (thread_stop.stop_requested() || token.stop_requested()) {
                        completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                            "DNS/TLS diagnosis was cancelled.");
                    } else {
                        dns_tls::DnsTlsDiagnoserOptions options;
                        options.user_confirmed_network_access = true;
                        options.maximum_duration = std::chrono::seconds(snapshot.maximum_duration_seconds);
                        options.maximum_tls_addresses = snapshot.maximum_tls_addresses;
                        auto result = diagnose(snapshot.hostname, options, token);
                        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                            completion.error = *error;
                        } else {
                            completion.report = std::get<dns_tls::DnsTlsDiagnoserReport>(std::move(result));
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "DNS/TLS diagnosis stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "DNS/TLS diagnosis stopped after an internal processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                        "DNS/TLS diagnosis was cancelled. No partial report is shown.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local worker could not be started. No diagnosis report is available.");
        }
    }

    void clear_report_and_input() {
        if (busy_) return;
        if (consent_window_ != nullptr && consent_window_->shown()) cancel_consent();
        hostname_->value("");
        report_.reset();
        entries_model_.clear();
        entries_->clear();
        summary_->value("No network report yet. Choose a hostname and complete the fresh consent dialog for a single run.");
        detail_->value("Sensitive DNS answer and certificate identity values are hidden by default.");
        reveal_sensitive_->value(0);
        page_index_ = 0U;
        views_->value(scope_page_);
        set_status("Hostname and in-workspace report data were cleared.");
        update_page_controls();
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
                set_status("Cancellation requested. The resolver/TLS operation is stopping; partial results will be discarded.");
            }
            break;
        case Action::clear:
            clear_report_and_input();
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
        case Action::reveal_sensitive:
            show_selected_entry();
            break;
        }
    }

    void build_entries(const dns_tls::DnsTlsDiagnoserReport& report) {
        entries_model_.clear();
        for (std::size_t query_index = 0U; query_index < report.dns_queries.size(); ++query_index) {
            const auto& query = report.dns_queries[query_index];
            std::string query_label = "DNS ";
            query_label.append(dns_tls::to_string(query.type)).append(": ");
            query_label.append(query_status_text(query.status)).append(" ( ");
            query_label.append(std::to_string(query.answers.size())).append(" answer(s)");
            if (query.answers_truncated) query_label.append(", core-truncated");
            query_label.push_back(')');
            entries_model_.push_back(ReviewEntry{ReviewEntryKind::dns_query, query_index, 0U,
                                                 std::move(query_label)});
            for (std::size_t answer_index = 0U; answer_index < query.answers.size(); ++answer_index) {
                std::string label = "  ";
                label.append(dns_tls::to_string(query.type)).append(" answer ")
                    .append(std::to_string(answer_index + 1U)).append(" — value hidden");
                entries_model_.push_back(ReviewEntry{ReviewEntryKind::dns_answer, query_index,
                                                     answer_index, std::move(label)});
            }
        }
        for (std::size_t certificate_index = 0U;
             certificate_index < report.tls.certificate_chain.size(); ++certificate_index) {
            const auto& certificate = report.tls.certificate_chain[certificate_index];
            std::string label = "TLS certificate ";
            label.append(std::to_string(certificate_index + 1U)).append(" — identity values hidden");
            entries_model_.push_back(ReviewEntry{ReviewEntryKind::certificate, certificate_index, 0U,
                                                 std::move(label)});
            for (std::size_t name_index = 0U;
                 name_index < certificate.subject_alternative_names.size(); ++name_index) {
                std::string name_label = "  Certificate ";
                name_label.append(std::to_string(certificate_index + 1U)).append(" SAN ")
                    .append(std::to_string(name_index + 1U)).append(" — name hidden");
                entries_model_.push_back(ReviewEntry{ReviewEntryKind::subject_alt_name,
                                                     certificate_index, name_index,
                                                     std::move(name_label)});
            }
        }
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        if (entries_model_.empty()) return 0U;
        return (entries_model_.size() + kPageSize - 1U) / kPageSize;
    }

    void update_page_controls() {
        const auto pages = page_count();
        if (busy_ || pages == 0U) {
            previous_button_->deactivate();
            next_button_->deactivate();
            page_status_->copy_label("No report entries to review.");
            return;
        }
        if (page_index_ == 0U) previous_button_->deactivate(); else previous_button_->activate();
        if (page_index_ + 1U >= pages) next_button_->deactivate(); else next_button_->activate();
        const auto first = page_index_ * kPageSize + 1U;
        const auto last = std::min(entries_model_.size(), first + kPageSize - 1U);
        const auto label = "Showing entries " + std::to_string(first) + "–" +
            std::to_string(last) + " of " + std::to_string(entries_model_.size());
        page_status_->copy_label(label.c_str());
    }

    void render_page() {
        entries_->clear();
        const auto first = page_index_ * kPageSize;
        const auto last = std::min(entries_model_.size(), first + kPageSize);
        for (std::size_t index = first; index < last; ++index) {
            entries_->add(entries_model_[index].label.c_str());
        }
        entries_->value(0);
        if (entries_model_.empty()) {
            detail_->value("No individual DNS answers or certificate-chain entries were returned. Review the run summary and query/TLS statuses.");
        } else {
            detail_->value("Select an entry to review its status, count, TTL, certificate dates, or optional value details.");
        }
        update_page_controls();
    }

    [[nodiscard]] std::string entry_detail(const ReviewEntry& entry) const {
        if (!report_) return "No report is available.";
        const bool reveal = reveal_sensitive_->value() != 0;
        std::string text;
        switch (entry.kind) {
        case ReviewEntryKind::dns_query: {
            if (entry.first_index >= report_->dns_queries.size()) return "The DNS query entry is unavailable.";
            const auto& query = report_->dns_queries[entry.first_index];
            text = "DNS query: ";
            text.append(dns_tls::to_string(query.type)).append("\nStatus: ")
                .append(dns_tls::to_string(query.status));
            text.append("\nAnswers returned: ").append(std::to_string(query.answers.size()));
            text.append("\nAnswers truncated by core: ").append(query.answers_truncated ? "yes" : "no");
            if (!query.explanation.empty()) text.append("\n").append(query.explanation);
            text.append("\nAnswer values are hidden by default.");
            break;
        }
        case ReviewEntryKind::dns_answer: {
            if (entry.first_index >= report_->dns_queries.size()) return "The DNS answer entry is unavailable.";
            const auto& query = report_->dns_queries[entry.first_index];
            if (entry.second_index >= query.answers.size()) return "The DNS answer entry is unavailable.";
            const auto& answer = query.answers[entry.second_index];
            text = "DNS ";
            text.append(dns_tls::to_string(query.type)).append(" answer ")
                .append(std::to_string(entry.second_index + 1U));
            text.append("\nTTL: ").append(std::to_string(answer.ttl_seconds)).append(" seconds");
            if (query.type == dns_tls::DnsRecordType::mx) {
                text.append("\nMX priority: ").append(std::to_string(answer.priority));
            }
            if (reveal) {
                text.append("\nValue: ").append(escape_bytes(answer.value));
            } else {
                text.append("\nValue: hidden. Use the report reveal option to show this IP, DNS name, or TXT content.");
            }
            break;
        }
        case ReviewEntryKind::certificate: {
            if (entry.first_index >= report_->tls.certificate_chain.size()) {
                return "The TLS certificate entry is unavailable.";
            }
            const auto& certificate = report_->tls.certificate_chain[entry.first_index];
            text = "TLS certificate chain item ";
            text.append(std::to_string(entry.first_index + 1U));
            text.append("\nNot before: ").append(escape_bytes(certificate.not_before_utc, 256U));
            text.append("\nNot after: ").append(escape_bytes(certificate.not_after_utc, 256U));
            text.append("\nExpired by the core's current-time check: ").append(certificate.expired ? "yes" : "no");
            text.append("\nSubject alternative names returned: ")
                .append(std::to_string(certificate.subject_alternative_names.size()));
            text.append("\nSAN list truncated: ").append(certificate.subject_alternative_names_truncated ? "yes" : "no");
            if (reveal) {
                text.append("\nSubject: ").append(escape_bytes(certificate.subject));
                text.append("\nIssuer: ").append(escape_bytes(certificate.issuer));
                text.append("\nSHA-256 fingerprint: ").append(escape_bytes(certificate.sha256_fingerprint, 256U));
            } else {
                text.append("\nSubject, issuer, and fingerprint are hidden. Use the report reveal option to show them.");
            }
            break;
        }
        case ReviewEntryKind::subject_alt_name: {
            if (entry.first_index >= report_->tls.certificate_chain.size()) {
                return "The certificate name entry is unavailable.";
            }
            const auto& certificate = report_->tls.certificate_chain[entry.first_index];
            if (entry.second_index >= certificate.subject_alternative_names.size()) {
                return "The certificate name entry is unavailable.";
            }
            text = "Subject alternative name ";
            text.append(std::to_string(entry.second_index + 1U)).append(" from certificate ")
                .append(std::to_string(entry.first_index + 1U));
            if (reveal) {
                text.append("\nName: ").append(escape_bytes(certificate.subject_alternative_names[entry.second_index], 512U));
            } else {
                text.append("\nName: hidden. Use the report reveal option to show certificate identity values.");
            }
            break;
        }
        }
        return text;
    }

    void show_selected_entry() {
        if (!report_ || busy_) return;
        const int selected = entries_->value();
        if (selected <= 0) return;
        const auto index = page_index_ * kPageSize + static_cast<std::size_t>(selected - 1);
        if (index >= entries_model_.size()) return;
        detail_->value(entry_detail(entries_model_[index]).c_str());
    }

    [[nodiscard]] std::string summary_text(const dns_tls::DnsTlsDiagnoserReport& report) const {
        std::size_t total_answers{};
        std::size_t completed_queries{};
        std::size_t query_count_truncated{};
        for (const auto& query : report.dns_queries) {
            total_answers += query.answers.size();
            if (query.status == dns_tls::DnsQueryStatus::success || query.status == dns_tls::DnsQueryStatus::no_records) {
                ++completed_queries;
            }
            if (query.answers_truncated) ++query_count_truncated;
        }
        std::string text = "Point-in-time DNS/TLS observation for ";
        text.append(escape_bytes(report.hostname, dns_tls::kDnsTlsDiagnoserMaximumHostnameBytes));
        text.append("\nDNS queries completed without error/no-record status: ")
            .append(std::to_string(completed_queries)).append(" of ")
            .append(std::to_string(report.dns_queries.size())).append(".");
        text.append(" Total returned DNS answers: ").append(std::to_string(total_answers));
        if (query_count_truncated != 0U) {
            text.append("; core-truncated query results: ").append(std::to_string(query_count_truncated));
        }
        text.append("\nPrivate/reserved A or AAAA answers classified by core: ")
            .append(report.private_or_reserved_addresses_found ? "yes (excluded from TLS attempts)" : "none reported");
        text.append("\nTLS status: ").append(dns_tls::to_string(report.tls.status));
        if (!report.tls.tls_version.empty()) text.append("; version: ").append(escape_bytes(report.tls.tls_version, 128U));
        if (!report.tls.cipher.empty()) text.append("; cipher: ").append(escape_bytes(report.tls.cipher, 256U));
        if (!report.tls.explanation.empty()) text.append("\n").append(report.tls.explanation);
        if (!report.tls.certificate_chain.empty()) {
            text.append("\nCertificate chain entries: ").append(std::to_string(report.tls.certificate_chain.size()));
            text.append("; chain truncated: ").append(report.tls.certificate_chain_truncated ? "yes" : "no");
            text.append("; chain trusted by local CA configuration: ").append(report.tls.certificate_chain_trusted ? "yes" : "no");
            text.append("; leaf hostname matched: ").append(report.tls.hostname_matches ? "yes" : "no");
            text.append("; leaf expired: ").append(report.tls.certificate_expired ? "yes" : "no");
        } else {
            text.append("\nCertificate identity and verification details are unavailable because no chain was captured.");
        }
        if (!report.tls.certificate_verification_message.empty()) {
            text.append("\nCertificate verification detail: ")
                .append(escape_bytes(report.tls.certificate_verification_message, 512U));
        }
        text.append("\nSensitive DNS answers and certificate identity values are hidden in entry details until revealed.");
        text.append("\nThese are observations from the system-configured resolver and this device's trust store, not proof of domain or organization ownership.");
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
            entries_model_.clear();
            entries_->clear();
            const auto safe_text = safe_error_text(completed->error->code);
            summary_->value(safe_text.c_str());
            detail_->value("No report is available. Input values are not copied into the error display.");
            set_status(safe_text);
            update_page_controls();
            return;
        }
        if (!completed->report) {
            report_.reset();
            entries_model_.clear();
            entries_->clear();
            summary_->value("No report was produced.");
            detail_->value("No partial DNS or TLS result is shown.");
            set_status("No complete DNS/TLS report is available.");
            update_page_controls();
            return;
        }
        report_ = std::move(completed->report);
        page_index_ = 0U;
        reveal_sensitive_->value(0);
        summary_->value(summary_text(*report_).c_str());
        build_entries(*report_);
        render_page();
        set_status("Run completed. Review values remain redacted unless you opt in for this report.");
    }

    Fl_Tabs* parent_tabs_{};
    DnsTlsDiagnoserWorkspaceDependencies dependencies_;
    Fl_Group* page_{};
    Fl_Tabs* views_{};
    Fl_Group* scope_page_{};
    Fl_Group* report_page_{};
    Fl_Input* hostname_{};
    Fl_Choice* duration_{};
    Fl_Choice* maximum_tls_addresses_{};
    Fl_Button* review_consent_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Hold_Browser* entries_{};
    Fl_Multiline_Input* summary_{};
    Fl_Multiline_Input* detail_{};
    Fl_Check_Button* reveal_sensitive_{};
    Fl_Box* status_{};
    Fl_Box* page_status_{};
    Fl_Window* consent_window_{};
    Fl_Input* disclosed_hostname_{};
    Fl_Multiline_Input* disclosure_{};
    Fl_Check_Button* consent_check_{};
    Fl_Button* consent_confirm_button_{};
    Fl_Button* consent_cancel_button_{};
    std::array<ActionContext, 6U> contexts_{};
    std::optional<RunSnapshot> pending_consent_;
    std::optional<dns_tls::DnsTlsDiagnoserReport> report_;
    std::vector<ReviewEntry> entries_model_;
    std::size_t page_index_{};
    bool busy_{};
    std::stop_source cancellation_;
    std::jthread worker_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
};

DnsTlsDiagnoserWorkspace::DnsTlsDiagnoserWorkspace(
    Fl_Tabs& parent_tabs, DnsTlsDiagnoserWorkspaceDependencies dependencies)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(dependencies))) {}

DnsTlsDiagnoserWorkspace::~DnsTlsDiagnoserWorkspace() = default;

} // namespace nudglet::desktop
