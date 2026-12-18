// SPDX-License-Identifier: GPL-3.0-only
#include "jwt_inspector_workspace.h"

#include "nudglet/diagnostics/jwt_inspector.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <mutex>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

namespace nudglet::desktop {
namespace {

namespace jwt = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumDisplayedReportBytes = 1U << 20U;
constexpr std::string_view kReportTruncated =
    "\n[Further decoded values hidden at the 1 MiB desktop display limit.]\n";

enum class Action { inspect, cancel, clear, reveal_changed, input_changed };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    bool succeeded{};
    std::string status;
    std::optional<jwt::JwtInspectorReport> report;
};

void wipe_string(std::string& value) noexcept {
    volatile char* bytes = value.empty() ? nullptr : value.data();
    for (std::size_t index = 0U; index < value.size(); ++index) bytes[index] = '\0';
    value.clear();
}

class SensitiveStringWiper final {
public:
    explicit SensitiveStringWiper(std::string& value) noexcept : value_(value) {}
    ~SensitiveStringWiper() { wipe_string(value_); }
    SensitiveStringWiper(const SensitiveStringWiper&) = delete;
    SensitiveStringWiper& operator=(const SensitiveStringWiper&) = delete;

private:
    std::string& value_;
};

void wipe_optional(std::optional<std::string>& value) noexcept {
    if (value) wipe_string(*value);
    value.reset();
}

void wipe_report(jwt::JwtInspectorReport& report) noexcept {
    wipe_optional(report.header_json);
    wipe_optional(report.algorithm);
    wipe_optional(report.payload_text);
    wipe_optional(report.payload_json);
    wipe_optional(report.issuer);
    wipe_optional(report.expiration_value);
    wipe_string(report.verification_status);
    wipe_string(report.verification_note);
    for (auto& audience : report.audience) wipe_string(audience);
    report.audience.clear();
    for (auto& claim : report.claims) {
        wipe_string(claim.name);
        wipe_string(claim.type);
        wipe_string(claim.value_preview);
    }
    report.claims.clear();
    for (auto& finding : report.findings) wipe_string(finding.message);
    report.findings.clear();
}

void append_bounded(std::string& output, std::string_view text, bool& truncated) {
    if (truncated) return;
    const auto remaining = kMaximumDisplayedReportBytes -
        std::min(output.size(), kMaximumDisplayedReportBytes);
    if (text.size() > remaining) {
        if (kReportTruncated.size() <= remaining) output.append(kReportTruncated);
        truncated = true;
        return;
    }
    output.append(text);
}

void append_safe_value(std::string& output, std::string_view value, bool& truncated) {
    constexpr char kHex[] = "0123456789ABCDEF";
    for (const unsigned char byte : value) {
        if (truncated) return;
        if (byte < 0x20U || byte == 0x7FU) {
            const char escaped[]{'\\', 'x', kHex[byte >> 4U], kHex[byte & 0x0FU]};
            append_bounded(output, std::string_view(escaped, sizeof(escaped)), truncated);
        } else {
            const char character = static_cast<char>(byte);
            append_bounded(output, std::string_view(&character, 1U), truncated);
        }
    }
}

[[nodiscard]] std::string yes_no(bool value) { return value ? "yes" : "no"; }

[[nodiscard]] std::string format_report(const jwt::JwtInspectorReport& report, bool reveal_values) {
    std::string output;
    output.reserve(16'384U);
    bool truncated = false;
    std::ostringstream summary;
    summary << "Compact structure valid: " << yes_no(report.compact_structure_valid) << "\n"
            << "Token size: " << report.token_bytes << " bytes\n"
            << "Protected header: " << (report.protected_header_segment.base64url_valid ? "decoded" : "unavailable")
            << " (" << report.protected_header_segment.decoded_bytes << " bytes)\n"
            << "Payload: " << (report.payload_json_valid ? "valid JSON" :
                report.payload_utf8_valid ? "UTF-8, not a valid claim object" : "not decoded as UTF-8")
            << " (" << report.payload_segment.decoded_bytes << " bytes)\n"
            << "Signature segment: " << (report.signature_present ? "present" : "empty")
            << "; base64url structure " << (report.signature_structure_valid ? "valid" : "invalid") << "\n"
            << "Signature verification: NOT ATTEMPTED\n"
            << "Claims: " << report.claim_count << (report.claims_truncated ? " or more (display capped)" : "") << "\n";
    append_bounded(output, summary.str(), truncated);

    if (report.algorithm) {
        if (reveal_values) {
            append_bounded(output, "Algorithm: ", truncated);
            append_safe_value(output, *report.algorithm, truncated);
            append_bounded(output, "\n", truncated);
        }
    }

    if (!reveal_values) {
        append_bounded(output,
            "\nDecoded header, payload, claim names, and claim values are hidden. Enable the explicit reveal option to display them.\n",
            truncated);
    } else {
        if (report.header_json) {
            append_bounded(output, "\nProtected header JSON:\n", truncated);
            append_safe_value(output, *report.header_json, truncated);
            append_bounded(output, "\n", truncated);
        }
        if (report.payload_json) {
            append_bounded(output, "\nPayload JSON:\n", truncated);
            append_safe_value(output, *report.payload_json, truncated);
            append_bounded(output, "\n", truncated);
        } else if (report.payload_text) {
            append_bounded(output, "\nDecoded payload text:\n", truncated);
            append_safe_value(output, *report.payload_text, truncated);
            append_bounded(output, "\n", truncated);
        }

        if (!report.claims.empty()) {
            append_bounded(output, "\nClaims:\n", truncated);
            for (const auto& claim : report.claims) {
                append_bounded(output, "  ", truncated);
                append_safe_value(output, claim.name, truncated);
                append_bounded(output, " (", truncated);
                append_safe_value(output, claim.type, truncated);
                append_bounded(output, "): ", truncated);
                append_safe_value(output, claim.value_preview, truncated);
                if (claim.name_truncated || claim.value_truncated) append_bounded(output, " [preview truncated]", truncated);
                append_bounded(output, "\n", truncated);
            }
        }

        if (report.issuer_present) {
            append_bounded(output, "\nIssuer: ", truncated);
            if (report.issuer) append_safe_value(output, *report.issuer, truncated);
            else append_bounded(output, report.issuer_claim_valid ? "unavailable" : "invalid claim", truncated);
            if (report.issuer_truncated) append_bounded(output, " [preview truncated]", truncated);
            append_bounded(output, "\n", truncated);
        }
        if (report.audience_present) {
            append_bounded(output, "Audience: ", truncated);
            if (!report.audience_claim_valid) append_bounded(output, "invalid claim", truncated);
            else if (report.audience.empty()) append_bounded(output, "unavailable", truncated);
            else {
                for (std::size_t index = 0U; index < report.audience.size(); ++index) {
                    if (index != 0U) append_bounded(output, ", ", truncated);
                    append_safe_value(output, report.audience[index], truncated);
                }
            }
            if (report.audience_truncated) append_bounded(output, " [preview truncated]", truncated);
            append_bounded(output, "\n", truncated);
        }
        if (report.expiration_present) {
            append_bounded(output, "Expiration (NumericDate): ", truncated);
            if (report.expiration_value) append_safe_value(output, *report.expiration_value, truncated);
            else append_bounded(output, report.expiration_claim_valid ? "unavailable" : "invalid claim", truncated);
            append_bounded(output, "\n", truncated);
        }
    }

    if (!report.findings.empty()) {
        append_bounded(output, "\nFindings:\n", truncated);
        for (const auto& finding : report.findings) {
            std::ostringstream item;
            item << "  " << jwt::to_string(finding.kind) << " (" << jwt::to_string(finding.segment)
                 << ", token bytes " << finding.token_byte_offset << ".."
                 << (finding.token_byte_offset + finding.token_byte_length) << "): ";
            append_bounded(output, item.str(), truncated);
            append_safe_value(output, finding.message, truncated);
            append_bounded(output, "\n", truncated);
        }
    }

    append_bounded(output,
        "\nDecoding only: a structurally valid signature segment does not establish authenticity.\n",
        truncated);
    return output;
}

void set_label(Fl_Box* box, std::string_view text) {
    if (box != nullptr) box->copy_label(std::string(text).c_str());
}

} // namespace

class JwtInspectorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) {
        const int x = parent_tabs.x();
        const int y = parent_tabs.y();
        const int width = parent_tabs.w();
        const int height = parent_tabs.h();
        const int left = x + 12;
        const int content_width = std::max(200, width - 24);
        const int gap = 10;
        const int half_width = (content_width - gap) / 2;

        parent_tabs.begin();
        page_ = new Fl_Group(x, y, width, height, "JWT / JWS Inspector");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 7, content_width, 38,
            "Decode compact JWT/JWS locally. This tool never verifies signatures; treat tokens and decoded claims as sensitive.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        status_ = new Fl_Box(left, y + 47, content_width, 24, "Ready. No token values are revealed by default.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        const int controls_y = y + 76;
        inspect_button_ = new Fl_Button(left, controls_y, 144, 30, "Inspect JWT/JWS");
        inspect_button_->labelsize(11);
        bind(inspect_button_, Action::inspect);
        cancel_button_ = new Fl_Button(left + 152, controls_y, 84, 30, "Cancel");
        cancel_button_->labelsize(11);
        bind(cancel_button_, Action::cancel);
        clear_button_ = new Fl_Button(left + 244, controls_y, 84, 30, "Clear");
        clear_button_->labelsize(11);
        bind(clear_button_, Action::clear);
        reveal_values_ = new Fl_Check_Button(left + 340, controls_y + 4,
            std::max(180, content_width - 340), 23, "Reveal decoded values (sensitive)");
        bind(reveal_values_, Action::reveal_changed);

        const int input_y = controls_y + 39;
        const int input_height = std::max(104, std::min(180, (height - 320) / 3));
        token_input_ = new Fl_Multiline_Input(left, input_y, content_width, input_height,
            "Compact token (up to 1 MiB; input is not saved)");
        token_input_->align(FL_ALIGN_TOP_LEFT);
        token_input_->textsize(12);
        token_input_->maximum_size(static_cast<int>(jwt::kJwtInspectorMaximumTokenBytes));
        token_input_->wrap(1);
        token_input_->when(FL_WHEN_CHANGED);
        token_input_->tooltip("Paste a compact token. Decoding is local and does not verify its signature.");
        bind(token_input_, Action::input_changed);

        const int output_y = input_y + input_height + 10;
        const int output_height = std::max(100, y + height - output_y - 14);
        output_ = new Fl_Multiline_Output(left, output_y, content_width, output_height,
            "Structure, claims, and findings");
        output_->align(FL_ALIGN_TOP_LEFT);
        output_->textsize(12);

        page_->end();
        parent_tabs.end();
        page_->resizable(output_);
        page_->init_sizes();
        set_busy(false);
        clear_output();
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        std::lock_guard lock(completion_mutex_);
        wipe_completion(completion_);
        wipe_report(current_report_);
        if (token_input_ != nullptr) token_input_->value("");
        if (output_ != nullptr) output_->value("");
    }

private:
    static void on_action(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->handle_action(context->action);
        }
    }

    static void poll_callback(void* data) {
        if (auto* self = static_cast<Impl*>(data); self != nullptr) self->poll_completion();
    }

    void bind(Fl_Widget* widget, Action action) {
        if (widget == nullptr || context_count_ >= contexts_.size()) return;
        contexts_[context_count_] = ActionContext{this, action};
        widget->callback(on_action, &contexts_[context_count_]);
        ++context_count_;
    }

    void set_status(std::string_view text) {
        set_label(status_, text);
        if (status_ != nullptr) status_->redraw();
    }

    static void wipe_completion(std::optional<Completion>& completion) noexcept {
        if (!completion) return;
        wipe_string(completion->status);
        if (completion->report) wipe_report(*completion->report);
        completion.reset();
    }

    void clear_output() {
        if (output_ != nullptr) output_->value("No current report.");
    }

    void render_current_report() {
        if (!has_report_) {
            clear_output();
            return;
        }
        output_->value("");
        auto formatted = format_report(current_report_, reveal_values_->value() != 0);
        SensitiveStringWiper formatted_wiper(formatted);
        output_->value(formatted.c_str());
    }

    void set_busy(bool busy) {
        busy_ = busy;
        for (auto* widget : std::array<Fl_Widget*, 3U>{inspect_button_, clear_button_, token_input_}) {
            if (widget == nullptr) continue;
            if (busy) widget->deactivate();
            else widget->activate();
        }
        if (reveal_values_ != nullptr) {
            if (busy) reveal_values_->deactivate();
            else reveal_values_->activate();
        }
        if (busy) cancel_button_->activate();
        else cancel_button_->deactivate();
    }

    template <typename Task>
    void launch(std::string status, Task task) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        set_busy(true);
        set_status(status);
        worker_ = std::jthread([this, task = std::move(task)](std::stop_token cancellation) mutable {
            Completion completion;
            try {
                completion = task(cancellation);
            } catch (const std::exception&) {
                completion.status = "The bounded JWT/JWS inspection could not be completed.";
            } catch (...) {
                completion.status = "The bounded JWT/JWS inspection could not be completed.";
            }
            {
                std::lock_guard lock(completion_mutex_);
                wipe_completion(completion_);
                completion_ = std::move(completion);
            }
            Fl::awake();
        });
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    void handle_action(Action action) {
        if (action == Action::cancel) {
            if (busy_ && worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested; waiting for bounded token parsing to stop.");
            }
            return;
        }
        if (action == Action::reveal_changed) {
            if (!busy_) render_current_report();
            return;
        }
        if (action == Action::input_changed) {
            if (busy_) return;
            wipe_report(current_report_);
            has_report_ = false;
            reveal_values_->value(0);
            clear_output();
            set_status("Token changed. Inspect it again to refresh the report.");
            return;
        }
        if (busy_) return;
        if (action == Action::clear) {
            if (token_input_ != nullptr) token_input_->value("");
            wipe_report(current_report_);
            has_report_ = false;
            reveal_values_->value(0);
            clear_output();
            set_status("Cleared the token and report. Re-enter a token to inspect it.");
            return;
        }
        if (action == Action::inspect) {
            reveal_values_->value(0);
            std::string token = token_input_->value() == nullptr ? "" : token_input_->value();
            launch("Inspecting locally; signature verification is not attempted…",
                [token = std::move(token)](std::stop_token cancellation) mutable {
                    SensitiveStringWiper token_wiper(token);
                    Completion completion;
                    auto result = jwt::inspect_jwt_jws(token, cancellation);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                        completion.status = "Inspection could not complete (" +
                            nudglet::to_string(error->code) + "): " + error->message;
                        return completion;
                    }
                    completion.succeeded = true;
                    completion.report = std::get<jwt::JwtInspectorReport>(std::move(result));
                    completion.status = "Inspection complete. JWT/JWS decoding does not verify signature authenticity.";
                    return completion;
                });
        }
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(completion_mutex_);
            if (completion_) {
                completed = std::move(completion_);
                completion_.reset();
            }
        }
        if (!completed) {
            Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, this);
            return;
        }
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        set_status(completed->status);
        if (completed->report) {
            wipe_report(current_report_);
            current_report_ = std::move(*completed->report);
            completed->report.reset();
            has_report_ = true;
            render_current_report();
        } else {
            wipe_report(current_report_);
            has_report_ = false;
            clear_output();
        }
        wipe_completion(completed);
    }

    Fl_Group* page_{};
    Fl_Box* status_{};
    Fl_Button* inspect_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_button_{};
    Fl_Check_Button* reveal_values_{};
    Fl_Multiline_Input* token_input_{};
    Fl_Multiline_Output* output_{};
    std::array<ActionContext, 5U> contexts_{};
    std::size_t context_count_{};
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::jthread worker_;
    jwt::JwtInspectorReport current_report_;
    bool has_report_{};
    bool busy_{};
};

JwtInspectorWorkspace::JwtInspectorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

JwtInspectorWorkspace::~JwtInspectorWorkspace() = default;

} // namespace nudglet::desktop
