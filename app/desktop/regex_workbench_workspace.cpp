// SPDX-License-Identifier: GPL-3.0-only
#include "regex_workbench_workspace.h"

#include "nudglet/diagnostics/regex_workbench.h"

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
#include <functional>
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

namespace regex = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumDisplayedReportBytes = 1U << 20U;
constexpr std::string_view kReportTruncated =
    "\n[Further match details hidden at the 1 MiB desktop display limit.]\n";

enum class Action { run, escape_literal, cancel, input_changed };
enum class CompletionKind { matched, escaped };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    CompletionKind kind{CompletionKind::matched};
    bool succeeded{};
    std::string status;
    std::string match_report;
    std::string replacement_preview;
    std::string escaped_pattern;
};

void set_label(Fl_Box* box, std::string_view text) {
    if (box != nullptr) box->copy_label(std::string(text).c_str());
}

[[nodiscard]] Fl_Box* make_caption(int x, int y, int width, const char* label) {
    auto* box = new Fl_Box(x, y, width, 22, label);
    box->align(FL_ALIGN_TOP_LEFT | FL_ALIGN_INSIDE);
    box->labelfont(FL_HELVETICA_BOLD);
    box->labelsize(12);
    return box;
}

[[nodiscard]] Fl_Multiline_Input* make_input(int x, int y, int width, int height,
                                             const char* label, std::size_t maximum_bytes) {
    auto* input = new Fl_Multiline_Input(x, y, width, height, label);
    input->align(FL_ALIGN_TOP_LEFT);
    input->textsize(12);
    input->maximum_size(static_cast<int>(maximum_bytes));
    input->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
    return input;
}

[[nodiscard]] std::string error_status(std::string_view operation,
                                       const nudglet::OperationError& error) {
    return std::string(operation) + " could not complete (" + std::string(nudglet::to_string(error.code)) +
           "): " + error.message;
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
            char escaped[4]{'\\', 'x', kHex[byte >> 4U], kHex[byte & 0x0FU]};
            append_bounded(output, std::string_view(escaped, sizeof(escaped)), truncated);
        } else {
            const char character = static_cast<char>(byte);
            append_bounded(output, std::string_view(&character, 1U), truncated);
        }
    }
}

[[nodiscard]] std::string format_match_report(const regex::RegexWorkbenchReport& report,
                                               std::string_view source) {
    std::string output;
    output.reserve(8'192U);
    bool truncated = false;
    std::ostringstream summary;
    summary << "Pattern: " << (report.pattern_valid ? "valid RE2" : "invalid RE2") << "\n"
            << "Input: " << report.input_bytes << " bytes; pattern: " << report.pattern_bytes
            << " bytes\nMatches: ";
    if (report.match_count_is_lower_bound) summary << "at least ";
    summary << report.match_count << "\nCapture groups are numbered from 1. Locations are zero-based UTF-8 byte ranges.\n";
    append_bounded(output, summary.str(), truncated);

    if (!report.pattern_valid && report.pattern_error) {
        append_bounded(output, "\nPattern error: ", truncated);
        append_bounded(output, *report.pattern_error, truncated);
        append_bounded(output, "\n", truncated);
    }

    if (report.replacement_requested) {
        if (report.replacement_valid.value_or(false)) {
            append_bounded(output, "Replacement syntax: valid\n", truncated);
        } else if (report.replacement_error) {
            append_bounded(output, "Replacement syntax: ", truncated);
            append_bounded(output, *report.replacement_error, truncated);
            append_bounded(output, "\n", truncated);
        }
        if (report.replacement_preview_omitted_reason) {
            append_bounded(output, "Preview omitted: ", truncated);
            append_bounded(output, *report.replacement_preview_omitted_reason, truncated);
            append_bounded(output, "\n", truncated);
        }
    }

    for (std::size_t index = 0U; index < report.matches.size() && !truncated; ++index) {
        const auto& match = report.matches[index];
        if (match.full_match.start_byte > source.size() ||
            match.full_match.byte_length > source.size() - match.full_match.start_byte) {
            append_bounded(output, "\nA match location could not be displayed because it was out of range.\n",
                           truncated);
            break;
        }
        const auto match_value = source.substr(match.full_match.start_byte, match.full_match.byte_length);
        std::ostringstream heading;
        heading << "\nMatch " << (index + 1U) << " [bytes " << match.full_match.start_byte << ".."
                << (match.full_match.start_byte + match.full_match.byte_length) << "): ";
        append_bounded(output, heading.str(), truncated);
        append_safe_value(output, match_value, truncated);
        append_bounded(output, "\n", truncated);

        for (const auto& capture : match.captures) {
            if (truncated) break;
            std::ostringstream capture_line;
            capture_line << "  Capture " << capture.group_number << " ("
                         << regex::to_string(capture.state) << ")";
            if (capture.range) {
                if (capture.range->start_byte > source.size() ||
                    capture.range->byte_length > source.size() - capture.range->start_byte) {
                    capture_line << ": invalid byte range\n";
                    append_bounded(output, capture_line.str(), truncated);
                    continue;
                }
                capture_line << " [bytes " << capture.range->start_byte << ".."
                             << (capture.range->start_byte + capture.range->byte_length) << "): ";
                append_bounded(output, capture_line.str(), truncated);
                append_safe_value(output,
                    source.substr(capture.range->start_byte, capture.range->byte_length), truncated);
                append_bounded(output, "\n", truncated);
            } else {
                capture_line << "\n";
                append_bounded(output, capture_line.str(), truncated);
            }
        }
    }

    if (!report.performance_warnings.empty() && !truncated) {
        append_bounded(output, "\nPerformance and coverage warnings:\n", truncated);
        for (const auto& warning : report.performance_warnings) {
            append_bounded(output, "• ", truncated);
            append_bounded(output, warning.explanation, truncated);
            append_bounded(output, "\n", truncated);
        }
    }
    return output;
}

} // namespace

class RegexWorkbenchWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) {
        const int x = parent_tabs.x();
        const int y = parent_tabs.y();
        const int width = parent_tabs.w();
        const int height = parent_tabs.h();
        const int left = x + 12;
        const int content_width = std::max(200, width - 24);

        parent_tabs.begin();
        page_ = new Fl_Group(x, y, width, height, "Regex Workbench");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 7, content_width, 36,
            "Match and replace with bounded, non-backtracking RE2. Replacement is preview-only; "
            "the source text is never changed.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        status_ = new Fl_Box(left, y + 45, content_width, 26, "Ready. Processing stays on this device.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        const int controls_y = y + 74;
        run_button_ = make_button(left, controls_y, 126, "Run matches", Action::run);
        escape_button_ = make_button(left + 134, controls_y, 180, "Escape literal → pattern",
                                     Action::escape_literal);
        cancel_button_ = make_button(left + 322, controls_y, 84, "Cancel", Action::cancel);
        cancel_button_->deactivate();
        case_sensitive_ = new Fl_Check_Button(left + 418, controls_y + 5, 128, 23, "Case sensitive");
        case_sensitive_->value(1);
        bind(case_sensitive_, Action::input_changed);
        dot_matches_newline_ = new Fl_Check_Button(left + 554, controls_y + 5, 174, 23,
                                                    "Dot matches newline");
        bind(dot_matches_newline_, Action::input_changed);

        use_replacement_ = new Fl_Check_Button(left, controls_y + 30, 318, 22,
            "Use replacement (empty text removes matches)");
        bind(use_replacement_, Action::input_changed);
        auto* limits = new Fl_Box(left + 326, controls_y + 30, std::max(120, content_width - 326), 22,
            "Limits: source 1 MiB · pattern 4 KiB · 64 captures · 10,000 matches · preview 8 MiB");
        limits->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        limits->labelsize(10);

        const int content_y = controls_y + 58;
        const int gap = 10;
        const int half_width = (content_width - gap) / 2;
        const int editor_height = std::max(82, std::min(148, (height - 314) / 3));
        const int row2_y = content_y + editor_height + 8;
        source_input_ = make_input(left, content_y, half_width, editor_height,
                                   "Input text (UTF-8, up to 1 MiB)",
                                   regex::kRegexWorkbenchMaximumInputBytes);
        pattern_input_ = make_input(left + half_width + gap, content_y, half_width, editor_height,
                                    "Pattern (RE2; lookaround and backreferences are unsupported)",
                                    regex::kRegexWorkbenchMaximumPatternBytes);
        replacement_input_ = make_input(left, row2_y, half_width, editor_height,
            "Replacement (optional; RE2 rewrite uses \\1 through \\9)",
            regex::kRegexWorkbenchMaximumReplacementBytes);
        literal_input_ = make_input(left + half_width + gap, row2_y, half_width, editor_height,
            "Literal text to escape (up to 64 KiB); result replaces the pattern", 
            regex::kRegexWorkbenchMaximumEscapeInputBytes);
        bind(source_input_, Action::input_changed);
        bind(pattern_input_, Action::input_changed);
        bind(replacement_input_, Action::input_changed);
        bind(literal_input_, Action::input_changed);
        source_input_->tooltip("UTF-8 input text. The core accepts at most 1 MiB.");
        pattern_input_->tooltip("RE2 syntax, up to 4 KiB. Lookaround and backreferences are unsupported.");
        replacement_input_->tooltip("Optional RE2 rewrite syntax (\\1 through \\9), up to 64 KiB.");
        literal_input_->tooltip("Literal UTF-8 text to quote as RE2 syntax. The escaped pattern must fit 4 KiB.");

        const int output_y = row2_y + editor_height + 10;
        const int output_height = std::max(100, y + height - output_y - 14);
        matches_output_ = new Fl_Multiline_Output(left, output_y, half_width, output_height,
                                                   "Matches, locations, captures, and warnings");
        matches_output_->align(FL_ALIGN_TOP_LEFT);
        matches_output_->textsize(12);
        replacement_output_ = new Fl_Multiline_Output(left + half_width + gap, output_y,
            half_width, output_height, "Replacement preview (source remains unchanged)");
        replacement_output_->align(FL_ALIGN_TOP_LEFT);
        replacement_output_->textsize(12);

        page_->end();
        parent_tabs.end();
        set_busy(false);
        clear_results();
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
    }

private:
    static void on_action(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->handle_action(context->action);
        }
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->poll_completion();
    }

    void bind(Fl_Widget* widget, Action action) {
        if (widget == nullptr || context_count_ >= contexts_.size()) return;
        contexts_[context_count_] = ActionContext{this, action};
        widget->callback(on_action, &contexts_[context_count_]);
        ++context_count_;
    }

    [[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label, Action action) {
        auto* button = new Fl_Button(x, y, width, 30, label);
        button->labelsize(11);
        bind(button, action);
        return button;
    }

    void set_status(std::string_view text) {
        set_label(status_, text);
        if (status_ != nullptr) status_->redraw();
    }

    void clear_results() {
        if (matches_output_ != nullptr) matches_output_->value("No current match report.");
        if (replacement_output_ != nullptr) replacement_output_->value("No replacement preview.");
    }

    void set_busy(bool busy) {
        busy_ = busy;
        for (auto* widget : std::array<Fl_Widget*, 9U>{run_button_, escape_button_, source_input_,
                pattern_input_, replacement_input_, literal_input_, case_sensitive_, dot_matches_newline_,
                use_replacement_}) {
            if (widget == nullptr) continue;
            if (busy) widget->deactivate();
            else widget->activate();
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
                completion.succeeded = false;
                completion.status = "The bounded Regex Workbench operation could not be completed.";
            } catch (...) {
                completion.succeeded = false;
                completion.status = "The bounded Regex Workbench operation could not be completed.";
            }
            {
                std::lock_guard lock(completion_mutex_);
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
                set_status("Cancellation requested; waiting for the bounded RE2 operation to stop.");
            }
            return;
        }
        if (action == Action::input_changed) {
            if (busy_ || updating_ui_) return;
            clear_results();
            set_status("Inputs changed. Run matches again to refresh the report.");
            return;
        }
        if (busy_) return;

        if (action == Action::run) {
            const std::string source = source_input_->value() == nullptr ? "" : source_input_->value();
            const std::string pattern = pattern_input_->value() == nullptr ? "" : pattern_input_->value();
            const std::string replacement = replacement_input_->value() == nullptr ? "" : replacement_input_->value();
            const bool use_replacement = use_replacement_->value() != 0;
            regex::RegexWorkbenchOptions options;
            options.case_sensitive = case_sensitive_->value() != 0;
            options.dot_matches_newline = dot_matches_newline_->value() != 0;
            launch("Matching with bounded, non-backtracking RE2…",
                [source, pattern, replacement, use_replacement, options](std::stop_token cancellation) {
                    Completion completion;
                    auto result = regex::run_regex_workbench(source, pattern,
                        use_replacement ? std::optional<std::string_view>(replacement) : std::nullopt,
                        options, cancellation);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                        completion.status = error_status("Matching", *error);
                        return completion;
                    }
                    const auto& report = std::get<regex::RegexWorkbenchReport>(result);
                    completion.kind = CompletionKind::matched;
                    completion.succeeded = report.pattern_valid;
                    completion.match_report = format_match_report(report, source);
                    if (report.replacement_preview) {
                        completion.replacement_preview = *report.replacement_preview;
                    } else if (report.replacement_requested) {
                        completion.replacement_preview = report.replacement_preview_omitted_reason
                            ? *report.replacement_preview_omitted_reason
                            : (report.replacement_valid.value_or(false)
                                ? "No complete replacement preview is available."
                                : "Replacement preview is unavailable because its syntax is invalid.");
                    } else {
                        completion.replacement_preview = "No replacement was supplied.";
                    }
                    if (report.pattern_valid) {
                        completion.status = report.match_count_is_lower_bound
                            ? "Analysis complete. The displayed match count is a lower bound at the 10,000 match cap."
                            : "Analysis complete. Source text is unchanged; replacement output is preview-only.";
                    } else {
                        completion.status = "Pattern error. Correct the RE2 syntax and run matches again.";
                    }
                    return completion;
                });
            return;
        }

        if (action == Action::escape_literal) {
            const std::string literal = literal_input_->value() == nullptr ? "" : literal_input_->value();
            launch("Escaping literal text for RE2…", [literal](std::stop_token cancellation) {
                Completion completion;
                completion.kind = CompletionKind::escaped;
                auto result = regex::escape_regex_literal(literal, cancellation);
                if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                    completion.status = error_status("Escaping", *error);
                    return completion;
                }
                completion.escaped_pattern = std::get<std::string>(std::move(result));
                if (completion.escaped_pattern.size() > regex::kRegexWorkbenchMaximumPatternBytes) {
                    completion.status = "Escaped literal exceeds the 4 KiB pattern limit. Shorten the literal before using it.";
                    return completion;
                }
                completion.succeeded = true;
                completion.status = "Literal escaped into the pattern field. Review it, then run matches.";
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
        if (completed->kind == CompletionKind::matched) {
            if (completed->succeeded || !completed->match_report.empty()) {
                matches_output_->value(completed->match_report.c_str());
                replacement_output_->value(completed->replacement_preview.c_str());
            } else {
                matches_output_->value("No match report was produced.");
                replacement_output_->value("No replacement preview.");
            }
        } else if (completed->kind == CompletionKind::escaped && completed->succeeded) {
            updating_ui_ = true;
            pattern_input_->value(completed->escaped_pattern.c_str());
            updating_ui_ = false;
            clear_results();
        }
    }

    Fl_Group* page_{};
    Fl_Box* status_{};
    Fl_Button* run_button_{};
    Fl_Button* escape_button_{};
    Fl_Button* cancel_button_{};
    Fl_Check_Button* case_sensitive_{};
    Fl_Check_Button* dot_matches_newline_{};
    Fl_Check_Button* use_replacement_{};
    Fl_Multiline_Input* source_input_{};
    Fl_Multiline_Input* pattern_input_{};
    Fl_Multiline_Input* replacement_input_{};
    Fl_Multiline_Input* literal_input_{};
    Fl_Multiline_Output* matches_output_{};
    Fl_Multiline_Output* replacement_output_{};
    std::array<ActionContext, 10U> contexts_{};
    std::size_t context_count_{};
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::jthread worker_;
    bool busy_{};
    bool updating_ui_{};
};

RegexWorkbenchWorkspace::RegexWorkbenchWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

RegexWorkbenchWorkspace::~RegexWorkbenchWorkspace() = default;

} // namespace nudglet::desktop
