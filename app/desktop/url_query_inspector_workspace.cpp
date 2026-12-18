// SPDX-License-Identifier: GPL-3.0-only
#include "url_query_inspector_workspace.h"

#include "nudglet/diagnostics/url_query_inspector.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace query = nudglet::diagnostics;
constexpr std::size_t kRowsPerPage = 50U;
constexpr std::size_t kMaximumOutputBytes = 1U << 20U;

enum class Action { inspect, previous, next, view_changed, settings_changed };
struct ActionContext { void* owner{}; Action action{}; };

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t limit = 4'096U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 12U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA9", "\\u2069"},
    }};
    std::string output;
    output.reserve(std::min(input.size(), limit));
    for (std::size_t offset = 0U; offset < input.size() && output.size() < limit;) {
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
        } else if (input[offset] == '@') {
            output.append("\\x40");
        } else {
            output.push_back(input[offset]);
        }
        ++offset;
    }
    if (output.size() >= limit && input.size() > output.size()) output.append("...");
    return output;
}

[[nodiscard]] std::optional<std::vector<query::UrlQueryEdit>> parse_edits(std::string_view input,
                                                                           std::string& error) {
    std::vector<query::UrlQueryEdit> edits;
    std::size_t start = 0U;
    while (start < input.size()) {
        const auto newline = input.find('\n', start);
        const auto end = newline == std::string_view::npos ? input.size() : newline;
        auto line = input.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1U);
        if (!line.empty()) {
            if (edits.size() == query::kUrlQueryInspectorMaximumEdits) {
                error = "At most 256 ordered edits may be entered.";
                return std::nullopt;
            }
            const auto space = line.find(' ');
            if (space == std::string_view::npos || space == 0U || space + 1U >= line.size()) {
                error = "Each edit must be 'set name=value', 'append name=value', or 'remove name'.";
                return std::nullopt;
            }
            const auto verb = line.substr(0U, space);
            const auto argument = line.substr(space + 1U);
            query::UrlQueryEdit edit;
            if (verb == "remove") {
                edit.action = query::UrlQueryEditAction::remove;
                edit.name = std::string(argument);
            } else if (verb == "set" || verb == "append") {
                const auto equals = argument.find('=');
                if (equals == std::string_view::npos) {
                    error = "Set and append edits require a name=value pair; use name= for an empty value.";
                    return std::nullopt;
                }
                edit.action = verb == "set" ? query::UrlQueryEditAction::set : query::UrlQueryEditAction::append;
                edit.name = std::string(argument.substr(0U, equals));
                edit.value = std::string(argument.substr(equals + 1U));
            } else {
                error = "Edit actions must be set, append, or remove.";
                return std::nullopt;
            }
            edits.push_back(std::move(edit));
        }
        if (newline == std::string_view::npos) break;
        start = newline + 1U;
    }
    return edits;
}

} // namespace

class UrlQueryInspectorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }
    ~Impl() {
        if (page_ != nullptr) {
            if (page_->parent() != nullptr) page_->parent()->remove(page_);
            delete page_;
        }
    }

private:
    static void callback(Fl_Widget*, void* raw) {
        auto* context = static_cast<ActionContext*>(raw);
        static_cast<Impl*>(context->owner)->perform(context->action);
    }

    void build_ui() {
        const int x = parent_->x(), y = parent_->y(), width = parent_->w(), height = parent_->h();
        const int left = x + 14, full = std::max(140, width - 28);
        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "URL Query Inspector");
        page_->begin();
        auto* title = new Fl_Box(left, y + 8, full, 28, "URL Query Inspector & Diff");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); title->labelfont(FL_BOLD); title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 36, full, 44,
            "Inspect HTTP(S) query parameters, compare two URLs, and preview ordered edits. This tool works offline; sensitive values stay redacted unless you opt in.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); intro->labelsize(12);
        url_ = new Fl_Input(left + 92, y + 86, std::max(120, full - 92), 26, "URL");
        url_->align(FL_ALIGN_LEFT); url_->maximum_size(static_cast<int>(query::kUrlQueryInspectorMaximumUrlBytes));
        compare_url_ = new Fl_Input(left + 92, y + 117, std::max(120, full - 92), 26, "Compare URL");
        compare_url_->align(FL_ALIGN_LEFT); compare_url_->maximum_size(static_cast<int>(query::kUrlQueryInspectorMaximumUrlBytes));
        auto* edits_label = new Fl_Box(left, y + 147, full, 20,
            "Optional ordered edits: one per line — set name=value, append name=value, remove name");
        edits_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); edits_label->labelsize(11);
        edits_ = new Fl_Multiline_Input(left, y + 168, full, 64);
        edits_->maximum_size(static_cast<int>(query::kUrlQueryInspectorMaximumEdits * 2U *
                                               query::kUrlQueryInspectorMaximumEditComponentBytes));
        plus_literal_ = new Fl_Check_Button(left, y + 238, 220, 24, "Treat + as a literal plus sign");
        reveal_sensitive_ = new Fl_Check_Button(left + 232, y + 238, 280, 24, "Reveal sensitive values in this report");
        auto plus_context = std::make_unique<ActionContext>(ActionContext{this, Action::settings_changed});
        plus_literal_->callback(callback, plus_context.get()); contexts_.push_back(std::move(plus_context));
        auto reveal_context = std::make_unique<ActionContext>(ActionContext{this, Action::settings_changed});
        reveal_sensitive_->callback(callback, reveal_context.get()); contexts_.push_back(std::move(reveal_context));
        inspect_ = add_button(left, y + 266, 148, "Inspect locally", Action::inspect, true);
        view_ = new Fl_Choice(left + 160, y + 266, 184, 26, "Show");
        view_->align(FL_ALIGN_LEFT); view_->add("Parameters"); view_->add("Query changes"); view_->value(0);
        auto view_context = std::make_unique<ActionContext>(ActionContext{this, Action::view_changed});
        view_->callback(callback, view_context.get()); contexts_.push_back(std::move(view_context));
        status_ = new Fl_Box(left + 360, y + 266, std::max(100, full - 360), 30, "Enter an absolute HTTP(S) URL.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_ = new Fl_Multiline_Input(left, y + 302, full, 78, "Summary");
        summary_->align(FL_ALIGN_TOP_LEFT); summary_->readonly(1);
        rows_ = new Fl_Browser(left, y + 402, full, std::max(80, height - 520)); rows_->type(FL_HOLD_BROWSER); rows_->textsize(11);
        rows_->tooltip("Parameters or query changes. Use Up and Down to review rows; Previous and Next page the list.");
        previous_ = add_button(left, y + height - 94, 100, "Previous", Action::previous);
        page_label_ = new Fl_Box(left + 108, y + height - 94, 210, 28, "No report loaded");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_ = add_button(left + 326, y + height - 94, 100, "Next", Action::next);
        page_->end(); parent_->end();
        page_->resizable(rows_);
        page_->init_sizes();
        previous_->deactivate(); next_->deactivate();
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 28, label); button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        button->callback(callback, context.get()); contexts_.push_back(std::move(context));
        return button;
    }

    void set_status(std::string_view text) {
        const auto shown = "Status: " + safe_display(text, 300U);
        status_->copy_label(shown.c_str());
    }

    void inspect() {
        clear_report();
        const char* raw_url = url_->value();
        const char* raw_compare = compare_url_->value();
        if (raw_url == nullptr || raw_url[0] == '\0') { set_status("Enter the URL to inspect."); return; }
        std::string parse_error;
        auto edits = parse_edits(edits_->value() == nullptr ? "" : edits_->value(), parse_error);
        if (!edits) { set_status(parse_error); return; }
        const std::optional<std::string_view> comparison = raw_compare != nullptr && raw_compare[0] != '\0'
            ? std::optional<std::string_view>(raw_compare) : std::nullopt;
        const query::UrlQueryInspectionRequest request{raw_url, comparison, *edits};
        const query::UrlQueryInspectorOptions options{.plus_as_space = plus_literal_->value() == 0,
                                                       .reveal_sensitive_values = reveal_sensitive_->value() != 0};
        auto result = query::inspect_url_query(request, options);
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            set_status(error->message); return;
        }
        report_ = std::get<query::UrlQueryReport>(std::move(result));
        page_index_ = 0U;
        view_->value(0);
        refresh_summary();
        refresh_rows();
        set_status(report_->sensitive_values_revealed
            ? "Sensitive values are included in this in-memory report by explicit opt-in."
            : "No network access; sensitive values are redacted in values and URL previews.");
    }

    void clear_report() {
        report_.reset();
        rows_->clear();
        summary_->value("");
        page_index_ = 0U;
        set_pagination();
    }

    void refresh_summary() {
        if (!report_) { summary_->value(""); return; }
        const auto& report = *report_;
        std::string text = "Normalized URL: "; text.append(safe_display(report.normalized_url, 8'400U));
        text.append("\nParameters: ").append(std::to_string(report.parameter_count));
        text.append("  |  Duplicates: ").append(std::to_string(report.duplicate_parameter_count));
        text.append("  |  Missing values: ").append(std::to_string(report.missing_value_count));
        text.append("  |  Sensitive values: ").append(std::to_string(report.sensitive_value_count));
        if (report.edited_url) text.append("\nEdited URL preview: ").append(safe_display(*report.edited_url, 8'400U));
        if (report.comparison) {
            text.append("\nQuery changes: ").append(std::to_string(report.comparison->added_count)).append(" added, ")
                .append(std::to_string(report.comparison->removed_count)).append(" removed, ")
                .append(std::to_string(report.comparison->changed_count)).append(" changed, ")
                .append(std::to_string(report.comparison->unchanged_count)).append(" unchanged.");
        }
        if (text.size() > kMaximumOutputBytes) text.resize(kMaximumOutputBytes);
        summary_->value(text.c_str());
    }

    void refresh_rows() {
        rows_->clear();
        std::size_t count = 0U;
        if (report_) {
            if (view_->value() == 1 && report_->comparison) count = report_->comparison->changes.size();
            else count = report_->parameters.size();
        }
        const auto pages = count == 0U ? 0U : (count + kRowsPerPage - 1U) / kRowsPerPage;
        const auto start = page_index_ * kRowsPerPage;
        const auto end = std::min(count, start + kRowsPerPage);
        if (report_ && view_->value() == 1 && report_->comparison) {
            for (std::size_t index = start; index < end; ++index) {
                const auto& item = report_->comparison->changes[index];
                std::string line = "["; line.append(query::to_string(item.kind)).append("] ");
                line.append(safe_display(item.name, 500U)).append("  before: ").append(std::to_string(item.before_count));
                line.append("  after: ").append(std::to_string(item.after_count));
                if (item.sensitive) line.append("  (sensitive parameter; values omitted)");
                rows_->add(line.c_str());
            }
        } else if (report_) {
            for (std::size_t index = start; index < end; ++index) {
                const auto& item = report_->parameters[index];
                std::string line = "#"; line.append(std::to_string(item.position)).append("  ");
                line.append(safe_display(item.name, 500U)).append(" = ");
                if (!item.has_equals) line.append("(value missing)");
                else if (item.value_redacted) line.append("[REDACTED]");
                else if (item.value) line.append(safe_display(*item.value, 1'500U));
                else line.append("(unavailable or invalid encoding)");
                line.append("  [").append(query::to_string(item.sensitivity)).append("]");
                if (item.duplicate_of_position) line.append("  duplicate of #").append(std::to_string(*item.duplicate_of_position));
                if (item.decoding_error) {
                    line.append(item.value_redacted
                        ? "  (percent decoding failed; sensitive raw value withheld)"
                        : "  (percent decoding failed; encoded value shown by explicit opt-in)");
                }
                rows_->add(line.c_str());
            }
        }
        set_pagination(pages, count);
    }

    void set_pagination(std::size_t pages = 0U, std::size_t count = 0U) {
        const auto label = pages == 0U ? "No rows for this view" :
            "Page " + std::to_string(page_index_ + 1U) + " of " + std::to_string(pages) +
            "  —  " + std::to_string(count) + " rows";
        page_label_->copy_label(label.c_str());
        if (pages == 0U || page_index_ == 0U) previous_->deactivate(); else previous_->activate();
        if (pages == 0U || page_index_ + 1U >= pages) next_->deactivate(); else next_->activate();
    }

    void perform(Action action) {
        switch (action) {
        case Action::inspect: inspect(); break;
        case Action::view_changed: page_index_ = 0U; refresh_rows(); break;
        case Action::settings_changed:
            clear_report();
            set_status("Settings changed. Inspect again to refresh the local report.");
            break;
        case Action::previous: if (page_index_ > 0U) --page_index_; refresh_rows(); break;
        case Action::next: {
            std::size_t count = report_ ? report_->parameters.size() : 0U;
            if (report_ && view_->value() == 1 && report_->comparison) count = report_->comparison->changes.size();
            if ((page_index_ + 1U) * kRowsPerPage < count) ++page_index_;
            refresh_rows(); break;
        }
        }
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Input* url_{};
    Fl_Input* compare_url_{};
    Fl_Multiline_Input* edits_{};
    Fl_Check_Button* plus_literal_{};
    Fl_Check_Button* reveal_sensitive_{};
    Fl_Button* inspect_{};
    Fl_Button* previous_{};
    Fl_Button* next_{};
    Fl_Choice* view_{};
    Fl_Box* status_{};
    Fl_Box* page_label_{};
    Fl_Multiline_Input* summary_{};
    Fl_Browser* rows_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
    std::optional<query::UrlQueryReport> report_;
    std::size_t page_index_{};
};

UrlQueryInspectorWorkspace::UrlQueryInspectorWorkspace(Fl_Tabs& parent)
    : impl_(std::make_unique<Impl>(parent)) {}
UrlQueryInspectorWorkspace::~UrlQueryInspectorWorkspace() = default;

} // namespace nudglet::desktop
