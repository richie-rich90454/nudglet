// SPDX-License-Identifier: GPL-3.0-only
#include "domain_homograph_inspector_workspace.h"
#include "domain_homograph_inspector_workflow.h"

#include "nudglet/diagnostics/domain_homograph_inspector.h"

#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace domain = nudglet::diagnostics;
constexpr std::size_t kRowsPerPage = 32U;
enum class Action { inspect, previous, next, mode_changed };
struct ActionContext { void* owner{}; Action action{}; };

} // namespace

class DomainHomographInspectorWorkspace::Impl final {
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
    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 28, label); button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        button->callback(callback, context.get()); contexts_.push_back(std::move(context));
        return button;
    }

    void build_ui() {
        const int x = parent_->x(), y = parent_->y(), width = parent_->w(), height = parent_->h();
        const int left = x + 14, full = std::max(140, width - 28);
        parent_->begin(); page_ = new Fl_Group(x, y, width, height, "Domain Homograph Inspector"); page_->begin();
        auto* title = new Fl_Box(left, y + 8, full, 28, "Domain Homograph Inspector");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); title->labelfont(FL_BOLD); title->labelsize(16);
        const std::string intro_text = "Inspect one bare domain locally with IDNA and Unicode confusable analysis. " +
            std::string(DomainHomographInspectorWorkflow::interpretation_disclosure());
        auto* intro = new Fl_Box(left, y + 36, full, 42);
        intro->copy_label(intro_text.c_str());
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); intro->labelsize(12);
        input_ = new Fl_Input(left + 92, y + 84, std::max(120, full - 92), 26, "Domain");
        input_->align(FL_ALIGN_LEFT); input_->maximum_size(static_cast<int>(domain::kDomainHomographMaximumDomainBytes));
        comparison_ = new Fl_Input(left + 92, y + 115, std::max(120, full - 92), 26, "Reference");
        comparison_->align(FL_ALIGN_LEFT); comparison_->maximum_size(static_cast<int>(domain::kDomainHomographMaximumDomainBytes));
        inspect_ = add_button(left, y + 150, 152, "Inspect locally", Action::inspect, true);
        mode_ = new Fl_Choice(left + 166, y + 150, 168, 26, "Show"); mode_->align(FL_ALIGN_LEFT);
        mode_->add("Findings"); mode_->add("Domain labels"); mode_->value(0);
        auto mode_context = std::make_unique<ActionContext>(ActionContext{this, Action::mode_changed});
        mode_->callback(callback, mode_context.get()); contexts_.push_back(std::move(mode_context));
        status_ = new Fl_Box(left + 352, y + 150, std::max(120, full - 352), 30,
            DomainHomographInspectorWorkflow::privacy_disclosure().data());
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_ = new Fl_Multiline_Input(left, y + 190, full, 138, "Normalization and comparison");
        summary_->align(FL_ALIGN_TOP_LEFT); summary_->readonly(1);
        rows_ = new Fl_Browser(left, y + 342, full, std::max(80, height - 456)); rows_->textsize(11);
        previous_ = add_button(left, y + height - 96, 100, "Previous", Action::previous);
        page_label_ = new Fl_Box(left + 108, y + height - 96, 200, 26, "No report loaded");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_ = add_button(left + 316, y + height - 96, 100, "Next", Action::next);
        page_->end(); parent_->end();
        page_->resizable(rows_);
        page_->init_sizes();
        previous_->deactivate(); next_->deactivate();
    }

    void set_status(std::string_view text) {
        const auto value = "Status: " + safe_domain_review_display(text, 300U); status_->copy_label(value.c_str());
    }

    void inspect() {
        clear_report();
        const char* raw = input_->value();
        const char* reference_raw = comparison_->value();
        const std::optional<std::string> reference = reference_raw != nullptr && reference_raw[0] != '\0'
            ? std::optional<std::string>(reference_raw) : std::nullopt;
        const auto& state = workflow_.inspect(raw == nullptr ? std::string_view{} : std::string_view(raw), reference);
        if (!state.report) { set_status(state.message); return; }
        render_summary(); render_rows();
        set_status(state.message);
    }

    void render_summary() {
        const auto* current_report = workflow_.state().report ? &*workflow_.state().report : nullptr;
        if (current_report == nullptr) { summary_->value(""); return; }
        const auto& report = *current_report;
        std::string text = "Input: "; text.append(safe_domain_review_display(report.input_domain));
        text.append("\nUnicode domain: ").append(safe_domain_review_display(report.unicode_domain));
        text.append("\nASCII form: ").append(safe_domain_review_display(report.ascii_domain));
        text.append("\nVisual skeleton: ").append(safe_domain_review_display(report.visual_skeleton));
        text.append("\nLabels: ").append(std::to_string(report.labels.size()));
        text.append("  |  Findings: ").append(std::to_string(report.finding_count));
        if (report.findings_truncated) text.append(" (display is incomplete at the configured finding cap)");
        if (report.comparison) {
            text.append("\nReference: ").append(safe_domain_review_display(report.comparison->reference_unicode_domain));
            text.append("  |  Skeletons match: ").append(report.comparison->skeletons_match ? "yes" : "no");
        }
        summary_->value(text.c_str());
    }

    void render_rows() {
        rows_->clear();
        const bool labels_view = mode_->value() == 1;
        const auto* current_report = workflow_.state().report ? &*workflow_.state().report : nullptr;
        const auto count = current_report == nullptr ? 0U :
            (labels_view ? current_report->labels.size() : current_report->findings.size());
        const auto pages = count == 0U ? 0U : (count + kRowsPerPage - 1U) / kRowsPerPage;
        const auto start = page_index_ * kRowsPerPage;
        const auto end = std::min(count, start + kRowsPerPage);
        if (current_report != nullptr && labels_view) {
            for (std::size_t index = start; index < end; ++index) {
                const auto& label = current_report->labels[index];
                std::string line = "Label "; line.append(std::to_string(label.index + 1U)).append(": ");
                line.append(safe_domain_review_display(label.unicode_label, 500U)).append("  →  ");
                line.append(safe_domain_review_display(label.ascii_label, 500U)).append("  scripts: ");
                for (std::size_t script = 0U; script < label.scripts.size(); ++script) {
                    if (script > 0U) line.append(", "); line.append(safe_domain_review_display(label.scripts[script], 80U));
                }
                if (label.has_mixed_scripts) line.append("  [mixed scripts]");
                line.append("  skeleton: ").append(safe_domain_review_display(label.visual_skeleton, 500U));
                rows_->add(line.c_str());
            }
        } else if (current_report != nullptr) {
            for (std::size_t index = start; index < end; ++index) {
                const auto& finding = current_report->findings[index];
                std::string line = "["; line.append(domain::to_string(finding.confidence)).append("] ");
                line.append(domain::to_string(finding.kind));
                if (finding.label_index) line.append("  label ").append(std::to_string(*finding.label_index + 1U));
                if (finding.code_point) line.append("  U+").append(std::to_string(*finding.code_point));
                line.append("  —  ").append(safe_domain_review_display(finding.detail, 700U));
                rows_->add(line.c_str());
            }
        }
        const auto label = pages == 0U ? "No rows for this view" :
            "Page " + std::to_string(page_index_ + 1U) + " of " + std::to_string(pages) +
            "  —  " + std::to_string(count) + " rows";
        page_label_->copy_label(label.c_str());
        if (pages == 0U || page_index_ == 0U) previous_->deactivate(); else previous_->activate();
        if (pages == 0U || page_index_ + 1U >= pages) next_->deactivate(); else next_->activate();
    }

    void clear_report() {
        workflow_.clear(); summary_->value(""); rows_->clear(); page_index_ = 0U;
        page_label_->copy_label("No report loaded"); previous_->deactivate(); next_->deactivate();
    }

    void perform(Action action) {
        switch (action) {
        case Action::inspect: inspect(); break;
        case Action::mode_changed: page_index_ = 0U; render_rows(); break;
        case Action::previous: if (page_index_ > 0U) --page_index_; render_rows(); break;
        case Action::next: {
            const auto* current_report = workflow_.state().report ? &*workflow_.state().report : nullptr;
            const auto count = current_report == nullptr ? 0U :
                (mode_->value() == 1 ? current_report->labels.size() : current_report->findings.size());
            if ((page_index_ + 1U) * kRowsPerPage < count) ++page_index_;
            render_rows(); break;
        }
        }
    }

    Fl_Tabs* parent_{}; Fl_Group* page_{}; Fl_Input* input_{}; Fl_Input* comparison_{};
    Fl_Button* inspect_{}; Fl_Button* previous_{}; Fl_Button* next_{}; Fl_Choice* mode_{};
    Fl_Box* status_{}; Fl_Box* page_label_{}; Fl_Multiline_Input* summary_{}; Fl_Browser* rows_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_; DomainHomographInspectorWorkflow workflow_;
    std::size_t page_index_{};
};

DomainHomographInspectorWorkspace::DomainHomographInspectorWorkspace(Fl_Tabs& parent)
    : impl_(std::make_unique<Impl>(parent)) {}
DomainHomographInspectorWorkspace::~DomainHomographInspectorWorkspace() = default;

} // namespace nudglet::desktop
