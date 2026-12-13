// SPDX-License-Identifier: GPL-3.0-only
#include "text_diagnostics_workspace.h"

#include "nudglet/diagnostics/natural_rewrite.h"
#include "nudglet/diagnostics/text_cleanup.h"
#include "nudglet/diagnostics/unicode_detective.h"
#include "nudglet/utility/text_input.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <ios>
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

using nudglet::diagnostics::NaturalRewriteReport;
using nudglet::diagnostics::TextCleanupOptions;
using nudglet::diagnostics::TextCleanupReport;
using nudglet::diagnostics::UnicodeReport;

constexpr std::size_t kMaximumReportDisplayBytes = 1U << 20U;
constexpr std::size_t kMaximumDisplayedFindings = 500U;
constexpr double kPollIntervalSeconds = 0.10;

enum class PaneId : std::size_t { unicode = 0U, cleanup = 1U, rewrite = 2U };
enum class Action { load, analyze, cancel, apply_preview, copy_output, copy_preview };

struct Completion {
    std::string status;
    std::string report;
    std::string preview;
    std::string loaded_input;
    bool is_load{};
    bool has_preview{};
    bool has_report{};
    bool succeeded{};
};

struct ActionContext {
    void* owner{};
    PaneId pane{};
    Action action{};
};

[[nodiscard]] std::string_view pane_name(PaneId pane) noexcept {
    switch (pane) {
    case PaneId::unicode:
        return "Unicode Detective";
    case PaneId::cleanup:
        return "Text Cleanup";
    case PaneId::rewrite:
        return "Natural Rewrite";
    }
    return "Text tool";
}

[[nodiscard]] std::string_view pane_title(PaneId pane) noexcept {
    return pane_name(pane);
}

[[nodiscard]] std::string format_code_point(std::uint32_t code_point) {
    std::ostringstream stream;
    stream << "U+" << std::uppercase << std::hex << std::setfill('0')
           << std::setw(code_point <= 0xFFFFU ? 4 : 6) << code_point;
    return stream.str();
}

void append_bounded(std::string& output, std::string_view line, bool& truncated) {
    if (truncated) return;
    if (line.size() > kMaximumReportDisplayBytes - std::min(output.size(), kMaximumReportDisplayBytes)) {
        static constexpr std::string_view marker =
            "\n[Additional findings hidden to keep this local report within 1 MiB.]\n";
        if (output.size() + marker.size() <= kMaximumReportDisplayBytes) output.append(marker);
        truncated = true;
        return;
    }
    output.append(line);
}

[[nodiscard]] std::string format_unicode_report(const UnicodeReport& report) {
    std::string output;
    output.reserve(std::min<std::size_t>(report.findings.size() * 160U + 192U,
                                         kMaximumReportDisplayBytes));
    bool truncated = false;
    std::ostringstream summary;
    summary << "Input: " << report.byte_count << " bytes, " << report.character_count
            << " Unicode code points\nNFC normalized: " << (report.is_nfc_normalized ? "yes" : "no")
            << "\nNFKC normalized: " << (report.is_nfkc_normalized ? "yes" : "no")
            << "\nFindings: " << report.finding_count;
    if (report.findings_truncated) summary << " (core report capped)";
    summary << "\n\nFindings show offsets and Unicode metadata only; source text is not repeated here.\n";
    append_bounded(output, summary.str(), truncated);

    const auto count = std::min(report.findings.size(), kMaximumDisplayedFindings);
    for (std::size_t index = 0; index < count; ++index) {
        const auto& finding = report.findings[index];
        std::ostringstream line;
        line << "\n" << nudglet::diagnostics::to_string(finding.kind) << " — "
             << format_code_point(finding.code_point) << " " << finding.unicode_name << " ("
             << finding.category << ")\n  Byte offset " << finding.byte_offset << ", length "
             << finding.byte_length << "; zero-based character index " << finding.character_index
             << "\n  " << finding.explanation << "\n";
        append_bounded(output, line.str(), truncated);
        if (truncated) break;
    }
    if (!truncated && report.findings.size() > count) {
        append_bounded(output, "\n[Further findings omitted from the desktop report.]\n", truncated);
    }
    return output;
}

[[nodiscard]] std::string format_natural_rewrite_report(const NaturalRewriteReport& report) {
    std::string output;
    output.reserve(std::min<std::size_t>(report.findings.size() * 220U + 512U,
                                         kMaximumReportDisplayBytes));
    bool truncated = false;
    std::ostringstream summary;
    summary << "Deterministic local analysis\n\nWords: " << report.word_count << "\nSentences: "
            << report.sentence_count << "\nAverage sentence length: " << std::fixed
            << std::setprecision(1) << report.average_sentence_words << " words\nSentence-length "
            << "standard deviation: " << report.sentence_length_standard_deviation << " words\n";
    if (report.flesch_reading_ease) {
        summary << "Flesch reading ease: " << std::setprecision(1) << *report.flesch_reading_ease
                << "\n";
    } else {
        summary << "Flesch reading ease: unavailable for this input\n";
    }
    if (report.flesch_kincaid_grade) {
        summary << "Flesch–Kincaid grade estimate: " << std::setprecision(1)
                << *report.flesch_kincaid_grade << "\n";
    } else {
        summary << "Flesch–Kincaid grade estimate: unavailable for this input\n";
    }
    summary << "Input bytes: " << report.input_bytes << "\nSuggested preview bytes: "
            << report.output_bytes << "\nSafe suggestions in preview: "
            << report.applied_suggestion_count << "\nFindings: " << report.findings.size();
    if (report.findings_truncated) summary << " (core report capped)";
    summary << "\n\nFindings identify locations without repeating source excerpts. Suggestions are advisory; "
            << "the input is unchanged until you explicitly use the preview.\n";
    append_bounded(output, summary.str(), truncated);

    const auto count = std::min(report.findings.size(), kMaximumDisplayedFindings);
    for (std::size_t index = 0; index < count; ++index) {
        const auto& finding = report.findings[index];
        std::ostringstream line;
        line << "\n" << nudglet::diagnostics::to_string(finding.kind) << " at byte "
             << finding.byte_offset << " (" << finding.byte_length << " bytes)\n  "
             << finding.explanation;
        if (!finding.suggested_text.empty()) {
            line << "\n  Suggested replacement: “" << finding.suggested_text << "”";
        }
        line << "\n  " << (finding.safe_to_apply ? "Included in preview" : "Review manually")
             << "\n";
        append_bounded(output, line.str(), truncated);
        if (truncated) break;
    }
    if (!truncated && report.findings.size() > count) {
        append_bounded(output, "\n[Further findings omitted from the desktop report.]\n", truncated);
    }
    return output;
}

[[nodiscard]] Completion operation_error(std::string_view operation,
                                         const nudglet::OperationError& error) {
    return Completion{std::string(operation) + " could not complete (" +
                          nudglet::to_string(error.code) + "): " + error.message,
                      {}, {}, {}, false, false, false, false};
}

void set_label(Fl_Box* box, std::string_view text) {
    box->copy_label(std::string(text).c_str());
}

Fl_Box* make_caption(int x, int y, int w, const char* text) {
    auto* box = new Fl_Box(x, y, w, 22, text);
    box->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    box->labelfont(FL_HELVETICA_BOLD);
    box->labelsize(13);
    return box;
}

Fl_Button* make_button(int x, int y, int w, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, w, 36, text);
    button->labelsize(13);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

Fl_Multiline_Input* make_text_area(int x, int y, int w, int h, std::size_t maximum_bytes,
                                   bool read_only = false) {
    auto* input = new Fl_Multiline_Input(x, y, w, h);
    input->textsize(13);
    input->maximum_size(static_cast<int>(maximum_bytes));
    input->readonly(read_only ? 1 : 0);
    input->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
    return input;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_text_file(PaneId pane,
                                                                    std::string& error_message) {
    Fl_Native_File_Chooser chooser;
    const auto chooser_title = std::string("Open text for ") + std::string(pane_name(pane));
    chooser.title(chooser_title.c_str());
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("Text files\t*.txt\nMarkdown files\t*.md\nAll files\t*");
    const int result = chooser.show();
    if (result != 0) {
        if (chooser.error() != 0) error_message = "The local file picker could not open.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string filename_text(filename);
    if (filename_text.size() > 16U * 1024U) {
        error_message = "The selected path exceeds the supported path limit.";
        return std::nullopt;
    }
    try {
        return std::filesystem::u8path(filename_text);
    } catch (const std::exception&) {
        error_message = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

} // namespace

class TextDiagnosticsWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) {
        build_pages();
    }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        for (auto& pane : panes_) {
            pane.cancellation.request_stop();
            if (pane.worker.joinable()) {
                pane.worker.request_stop();
                pane.worker.join();
            }
        }
        for (auto* page : pages_) {
            if (page != nullptr) {
                parent_tabs_->remove(page);
                delete page;
            }
        }
    }

private:
    struct Pane {
        Fl_Group* page{};
        Fl_Multiline_Input* source{};
        Fl_Multiline_Input* preview{};
        Fl_Multiline_Input* report{};
        Fl_Button* load_button{};
        Fl_Button* analyze_button{};
        Fl_Button* cancel_button{};
        Fl_Button* apply_button{};
        Fl_Button* copy_button{};
        Fl_Box* status{};
        Fl_Button* preview_copy_button{};
        Fl_Check_Button* cleanup_join_lines{};
        Fl_Check_Button* cleanup_duplicate_lines{};
        Fl_Check_Button* cleanup_artifacts{};
        Fl_Choice* cleanup_quote_style{};
        std::jthread worker;
        std::stop_source cancellation;
        std::mutex completion_mutex;
        std::optional<Completion> completion;
        bool busy{};
        bool preview_available{};
    };

    using Job = std::function<Completion(std::stop_token)>;

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_scheduled_ = false;
        self->poll_completions();
        if (self->any_pane_busy()) self->schedule_poll();
    }

    void schedule_poll() {
        if (poll_scheduled_) return;
        poll_scheduled_ = true;
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    [[nodiscard]] bool any_pane_busy() const noexcept {
        return std::any_of(panes_.begin(), panes_.end(), [](const Pane& target) {
            return target.busy;
        });
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        auto* self = static_cast<Impl*>(context->owner);
        self->handle_action(context->pane, context->action);
    }

    [[nodiscard]] static std::size_t index(PaneId id) noexcept {
        return static_cast<std::size_t>(id);
    }

    [[nodiscard]] Pane& pane(PaneId id) noexcept { return panes_[index(id)]; }

    void bind(Fl_Widget* widget, PaneId id, Action action, std::size_t context_slot) {
        auto& context = contexts_[context_slot];
        context = ActionContext{this, id, action};
        widget->callback(action_callback, &context);
    }

    void build_pages() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int w = parent_tabs_->w();
        const int h = parent_tabs_->h();
        parent_tabs_->begin();
        build_unicode_page(x, y, w, h);
        build_cleanup_page(x, y, w, h);
        build_rewrite_page(x, y, w, h);
        parent_tabs_->end();
    }

    void init_page(PaneId id, int x, int y, int w, int h, const char* privacy_text) {
        auto& target = pane(id);
        auto* page = new Fl_Group(x, y, w, h, pane_title(id).data());
        target.page = page;
        pages_[index(id)] = page;
        page->begin();
        const int left = x + 22;
        const int right_width = std::max(100, w - 44);
        auto* intro = new Fl_Box(left, y + 38, right_width, 32, privacy_text);
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(13);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));
    }

    void finish_page(Fl_Group* page) {
        page->end();
    }

    void build_unicode_page(int x, int y, int w, int h) {
        init_page(PaneId::unicode, x, y, w, h,
                  "Inspect UTF-8 locally. Findings include Unicode names, code points, and offsets; the input is never changed or sent anywhere.");
        auto& target = pane(PaneId::unicode);
        const int left = x + 22;
        const int full = std::max(100, w - 44);
        const int input_limit = static_cast<int>(nudglet::diagnostics::kUnicodeDetectiveMaximumInputBytes);
        target.load_button = make_button(left, y + 78, 176, "Open local text file...");
        target.analyze_button = make_button(left + 188, y + 78, 182, "Inspect Unicode", true);
        target.cancel_button = make_button(left + 382, y + 78, 112, "Cancel");
        target.cancel_button->deactivate();
        target.copy_button = make_button(left + 506, y + 78, 154, "Copy report");
        target.copy_button->deactivate();
        target.status = new Fl_Box(left + 672, y + 78, std::max(100, full - 672), 36,
                                   "Ready. Input is limited to 1 MiB of UTF-8.");
        target.status->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        target.status->labelsize(12);
        make_caption(left, y + 127, full, "Text to inspect");
        target.source = make_text_area(left, y + 150, full, 258, static_cast<std::size_t>(input_limit));
        make_caption(left, y + 421, full, "Unicode report");
        target.report = make_text_area(left, y + 444, full, std::max(100, h - 468),
                                       kMaximumReportDisplayBytes, true);
        target.report->value("No analysis has run. Inspecting text only reports findings; it never normalizes, removes, or replaces characters.");
        bind(target.load_button, PaneId::unicode, Action::load, 0U);
        bind(target.analyze_button, PaneId::unicode, Action::analyze, 1U);
        bind(target.cancel_button, PaneId::unicode, Action::cancel, 2U);
        bind(target.copy_button, PaneId::unicode, Action::copy_output, 3U);
        finish_page(target.page);
    }

    void build_cleanup_page(int x, int y, int w, int h) {
        init_page(PaneId::cleanup, x, y, w, h,
                  "Prepare a local cleanup preview for line breaks, whitespace, quotes, lists, duplicate lines, and copied formatting artifacts. No edit is applied until you choose it.");
        auto& target = pane(PaneId::cleanup);
        const int left = x + 22;
        const int full = std::max(100, w - 44);
        target.load_button = make_button(left, y + 78, 176, "Open local text file...");
        target.analyze_button = make_button(left + 188, y + 78, 182, "Build cleanup preview", true);
        target.cancel_button = make_button(left + 382, y + 78, 112, "Cancel");
        target.cancel_button->deactivate();
        target.status = new Fl_Box(left + 506, y + 78, std::max(100, full - 506), 36,
                                   "Ready. Source and output are limited to 1 MiB.");
        target.status->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        target.status->labelsize(12);

        make_caption(left, y + 121, full, "Original text — unchanged unless you explicitly use the preview");
        target.source = make_text_area(left, y + 144, full, 216,
                                       nudglet::diagnostics::kTextCleanupMaximumInputBytes);

        make_caption(left, y + 366, full, "Cleanup options");
        target.cleanup_join_lines = new Fl_Check_Button(left, y + 389, 265, 26,
                                                        "Join wrapped paragraph lines");
        target.cleanup_join_lines->value(1);
        target.cleanup_duplicate_lines = new Fl_Check_Button(left + 278, y + 389, 275, 26,
                                                            "Remove adjacent duplicate lines");
        target.cleanup_duplicate_lines->value(1);
        target.cleanup_artifacts = new Fl_Check_Button(left + 562, y + 389, 282, 26,
                                                       "Remove copied formatting artifacts");
        target.cleanup_artifacts->value(1);
        auto* quote_label = new Fl_Box(left, y + 420, 150, 28, "Quote style");
        quote_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        quote_label->labelsize(12);
        target.cleanup_quote_style = new Fl_Choice(left + 148, y + 418, 232, 30);
        target.cleanup_quote_style->add("Straight quotes");
        target.cleanup_quote_style->add("Preserve quote style");
        target.cleanup_quote_style->value(0);

        make_caption(left, y + 454, full, "Editable cleanup preview");
        target.preview = make_text_area(left, y + 477, full, std::max(100, h - 562),
                                        nudglet::diagnostics::kTextCleanupMaximumInputBytes);
        target.preview->value("Run cleanup to create a preview. You can edit it before applying it to the input.");
        target.apply_button = make_button(left, y + h - 74, 220, "Use preview in input", true);
        target.apply_button->deactivate();
        target.copy_button = make_button(left + 232, y + h - 74, 154, "Copy preview");
        target.copy_button->deactivate();
        target.status->resize(left + 402, y + h - 74, std::max(100, full - 402), 36);
        bind(target.load_button, PaneId::cleanup, Action::load, 4U);
        bind(target.analyze_button, PaneId::cleanup, Action::analyze, 5U);
        bind(target.cancel_button, PaneId::cleanup, Action::cancel, 6U);
        bind(target.apply_button, PaneId::cleanup, Action::apply_preview, 7U);
        bind(target.copy_button, PaneId::cleanup, Action::copy_output, 8U);
        finish_page(target.page);
    }

    void build_rewrite_page(int x, int y, int w, int h) {
        init_page(PaneId::rewrite, x, y, w, h,
                  "Deterministic local writing analysis. Optional AI rewriting is disabled: no provider, credential, network request, or external context is configured.");
        auto& target = pane(PaneId::rewrite);
        const int left = x + 22;
        const int full = std::max(100, w - 44);
        target.load_button = make_button(left, y + 78, 176, "Open local text file...");
        target.analyze_button = make_button(left + 188, y + 78, 182, "Analyze writing", true);
        target.cancel_button = make_button(left + 382, y + 78, 112, "Cancel");
        target.cancel_button->deactivate();
        target.status = new Fl_Box(left + 506, y + 78, std::max(100, full - 506), 36,
                                   "Ready. Analysis accepts up to 1 MiB of UTF-8 text.");
        target.status->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        target.status->labelsize(12);

        make_caption(left, y + 121, full, "Original text — never changed by analysis");
        target.source = make_text_area(left, y + 144, full, 180,
                                       nudglet::diagnostics::kNaturalRewriteMaximumInputBytes);
        target.copy_button = make_button(left, y + 332, 166, "Copy analysis report");
        target.copy_button->deactivate();
        make_caption(left + 178, y + 338, full - 178,
                     "Suggestions are advisory and any candidate remains a separate preview.");
        make_caption(left, y + 369, full, "Analysis and suggestions");
        target.report = make_text_area(left, y + 392, full, 186,
                                       kMaximumReportDisplayBytes, true);
        target.report->value("Analysis reports repetition, sentence length, readability estimates, style consistency, and awkward phrasing. No change is applied automatically.");
        make_caption(left, y + 586, full, "Suggested draft preview — editable before use");
        target.preview = make_text_area(left, y + 609, full, std::max(100, h - 700),
                                        nudglet::diagnostics::kNaturalRewriteMaximumInputBytes);
        target.preview->value("Analyze text to create a local suggested draft. Review it before choosing to use it.");
        target.apply_button = make_button(left, y + h - 74, 220, "Use suggested draft in input", true);
        target.apply_button->deactivate();
        target.preview_copy_button = make_button(left + 232, y + h - 74, 154,
                                                 "Copy draft preview");
        target.preview_copy_button->deactivate();
        target.status->resize(left + 402, y + h - 74, std::max(100, full - 402), 36);
        bind(target.load_button, PaneId::rewrite, Action::load, 9U);
        bind(target.analyze_button, PaneId::rewrite, Action::analyze, 10U);
        bind(target.cancel_button, PaneId::rewrite, Action::cancel, 11U);
        bind(target.copy_button, PaneId::rewrite, Action::copy_output, 12U);
        bind(target.apply_button, PaneId::rewrite, Action::apply_preview, 13U);
        bind(target.preview_copy_button, PaneId::rewrite, Action::copy_preview, 14U);
        finish_page(target.page);
    }

    void set_busy(Pane& target, bool busy) {
        target.busy = busy;
        if (busy) {
            target.source->deactivate();
            target.load_button->deactivate();
            target.analyze_button->deactivate();
            target.cancel_button->activate();
            if (target.apply_button != nullptr) target.apply_button->deactivate();
            if (target.copy_button != nullptr) target.copy_button->deactivate();
            if (target.preview_copy_button != nullptr) target.preview_copy_button->deactivate();
            if (target.cleanup_join_lines != nullptr) target.cleanup_join_lines->deactivate();
            if (target.cleanup_duplicate_lines != nullptr) target.cleanup_duplicate_lines->deactivate();
            if (target.cleanup_artifacts != nullptr) target.cleanup_artifacts->deactivate();
            if (target.cleanup_quote_style != nullptr) target.cleanup_quote_style->deactivate();
        } else {
            target.source->activate();
            target.load_button->activate();
            target.analyze_button->activate();
            target.cancel_button->deactivate();
            if (target.apply_button != nullptr && target.preview_available) target.apply_button->activate();
            if (target.copy_button != nullptr && target.preview_available) target.copy_button->activate();
            if (target.preview_copy_button != nullptr && target.preview_available) {
                target.preview_copy_button->activate();
            }
            if (target.cleanup_join_lines != nullptr) target.cleanup_join_lines->activate();
            if (target.cleanup_duplicate_lines != nullptr) target.cleanup_duplicate_lines->activate();
            if (target.cleanup_artifacts != nullptr) target.cleanup_artifacts->activate();
            if (target.cleanup_quote_style != nullptr) target.cleanup_quote_style->activate();
        }
    }

    void launch(PaneId id, std::string status, bool is_load, Job job) {
        auto& target = pane(id);
        if (target.busy) return;
        if (target.worker.joinable()) target.worker.join();
        {
            std::lock_guard lock(target.completion_mutex);
            target.completion.reset();
        }
        target.cancellation = std::stop_source{};
        const auto token = target.cancellation.get_token();
        set_busy(target, true);
        target.preview_available = false;
        if (!is_load) {
            if (target.report != nullptr) target.report->value("Working locally…");
            if (target.preview != nullptr) target.preview->value("");
        }
        set_label(target.status, status);
        try {
            target.worker = std::jthread([&target, id, token, job = std::move(job)](
                                             std::stop_token thread_stop) mutable {
                Completion result;
                try {
                    result = job(token);
                } catch (const std::exception&) {
                    result = Completion{std::string(pane_name(id)) +
                                            " stopped after an internal processing error.",
                                        {}, {}, {}, false, false, false, false};
                } catch (...) {
                    result = Completion{std::string(pane_name(id)) +
                                            " stopped after an internal processing error.",
                                        {}, {}, {}, false, false, false, false};
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    result = Completion{"The bounded local operation finished after cancellation was requested; its result was discarded.",
                                        {}, {}, {}, false, false, false, false};
                }
                std::lock_guard lock(target.completion_mutex);
                target.completion = std::move(result);
            });
            schedule_poll();
        } catch (const std::exception&) {
            set_busy(target, false);
            set_label(target.status, "The local worker could not be started.");
        }
    }

    void begin_load(PaneId id) {
        auto& target = pane(id);
        if (target.busy) return;
        std::string chooser_error;
        const auto selected_path = choose_text_file(id, chooser_error);
        if (!selected_path) {
            if (!chooser_error.empty()) set_label(target.status, chooser_error);
            return;
        }
        const auto path = *selected_path;
        launch(id, "Reading the selected local text file…", true,
               [path, id](std::stop_token token) {
                   if (token.stop_requested()) {
                       return Completion{"File loading was canceled.", {}, {}, {}, false, false, false, false};
                   }
                   nudglet::utility::TextInputRequest request;
                   request.file = path;
                   std::istringstream standard_input;
                   auto loaded = nudglet::utility::read_text_input(request, standard_input, pane_name(id));
                   if (const auto* error = std::get_if<nudglet::OperationError>(&loaded)) {
                       return operation_error(pane_name(id), *error);
                   }
                   auto text = std::get<std::string>(std::move(loaded));
                   if (text.find('\0') != std::string::npos) {
                       return Completion{"The selected file contains a NUL byte and cannot be represented safely in the text editor.",
                                         {}, {}, {}, false, false, false, false};
                   }
                   Completion result;
                   result.status = "Local text loaded. Review it, then choose an analysis action.";
                   result.loaded_input = std::move(text);
                   result.is_load = true;
                   result.succeeded = true;
                   return result;
               });
    }

    [[nodiscard]] std::optional<std::string> source_text(PaneId id) {
        auto& target = pane(id);
        const char* value = target.source->value();
        std::string text = value == nullptr ? "" : value;
        std::size_t maximum = nudglet::diagnostics::kUnicodeDetectiveMaximumInputBytes;
        if (id == PaneId::cleanup) maximum = nudglet::diagnostics::kTextCleanupMaximumInputBytes;
        if (id == PaneId::rewrite) maximum = nudglet::diagnostics::kNaturalRewriteMaximumInputBytes;
        if (text.size() > maximum) {
            set_label(target.status, "Text exceeds the 1 MiB per-operation limit.");
            return std::nullopt;
        }
        return text;
    }

    void begin_analysis(PaneId id) {
        auto text = source_text(id);
        if (!text) return;
        if (text->empty()) {
            set_label(pane(id).status, "Enter or open text before starting the local analysis.");
            return;
        }
        if (id == PaneId::unicode) {
            launch(id, "Inspecting Unicode locally…", false,
                   [text = std::move(*text)](std::stop_token token) {
                       if (token.stop_requested()) {
                           return Completion{"Unicode inspection was canceled.", {}, {}, {}, false, false, false, false};
                       }
                       auto result = nudglet::diagnostics::inspect_unicode_text(text);
                       if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                           return operation_error("Unicode Detective", *error);
                       }
                       Completion completion;
                       completion.status = "Unicode inspection finished locally. No characters were changed.";
                       completion.report = format_unicode_report(std::get<UnicodeReport>(result));
                       completion.has_report = true;
                       completion.succeeded = true;
                       return completion;
                   });
            return;
        }
        if (id == PaneId::cleanup) {
            auto& target = pane(id);
            TextCleanupOptions options;
            options.join_wrapped_lines = target.cleanup_join_lines->value() != 0;
            options.remove_consecutive_duplicate_lines = target.cleanup_duplicate_lines->value() != 0;
            options.remove_copied_formatting_artifacts = target.cleanup_artifacts->value() != 0;
            options.quote_style = target.cleanup_quote_style->value() == 1
                ? nudglet::diagnostics::QuoteStyle::preserve
                : nudglet::diagnostics::QuoteStyle::straight;
            launch(id, "Building a cleanup preview locally…", false,
                   [text = std::move(*text), options](std::stop_token token) {
                       if (token.stop_requested()) {
                           return Completion{"Text cleanup was canceled.", {}, {}, {}, false, false, false, false};
                       }
                       auto result = nudglet::diagnostics::cleanup_text(text, options);
                       if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                           return operation_error("Text Cleanup", *error);
                       }
                       const auto& report = std::get<TextCleanupReport>(result);
                       if (report.cleaned_text.size() > nudglet::diagnostics::kTextCleanupMaximumInputBytes) {
                           return Completion{"The cleanup result exceeds the 1 MiB editable-preview limit; the input remains unchanged.",
                                             {}, {}, {}, false, false, false, false};
                       }
                       Completion completion;
                       completion.status = "Preview ready: " + std::to_string(report.changes) +
                           " changes; " + std::to_string(report.input_bytes) + " → " +
                           std::to_string(report.output_bytes) + " bytes. Review or edit it before applying.";
                       completion.preview = report.cleaned_text;
                       completion.has_preview = true;
                       completion.succeeded = true;
                       return completion;
                   });
            return;
        }

        launch(id, "Analyzing writing locally…", false,
               [text = std::move(*text)](std::stop_token token) {
                   if (token.stop_requested()) {
                       return Completion{"Writing analysis was canceled.", {}, {}, {}, false, false, false, false};
                   }
                   auto result = nudglet::diagnostics::analyze_natural_rewrite(text);
                   if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                       return operation_error("Natural Rewrite", *error);
                   }
                   const auto& report = std::get<NaturalRewriteReport>(result);
                   Completion completion;
                   completion.status = "Deterministic analysis finished. The original input remains unchanged.";
                   completion.report = format_natural_rewrite_report(report);
                   if (report.rewritten_text.size() <=
                       nudglet::diagnostics::kNaturalRewriteMaximumInputBytes) {
                       completion.preview = report.rewritten_text;
                       completion.has_preview = true;
                   } else {
                       completion.status = "Analysis finished, but the suggested draft exceeds the 1 MiB preview limit. The input remains unchanged.";
                   }
                   completion.has_report = true;
                   completion.succeeded = true;
                   return completion;
               });
    }

    void handle_action(PaneId id, Action action) {
        auto& target = pane(id);
        switch (action) {
        case Action::load:
            begin_load(id);
            break;
        case Action::analyze:
            begin_analysis(id);
            break;
        case Action::cancel:
            if (target.busy) {
                target.cancellation.request_stop();
                if (target.worker.joinable()) target.worker.request_stop();
                target.cancel_button->deactivate();
                set_label(target.status,
                          "Cancellation requested. The bounded local operation is finishing before its result is discarded.");
            }
            break;
        case Action::apply_preview:
            if (target.preview_available && target.preview != nullptr && !target.busy) {
                const char* preview_text = target.preview->value();
                target.source->value(preview_text == nullptr ? "" : preview_text);
                target.apply_button->deactivate();
                set_label(target.status, "Preview applied to the input by your request. You can edit or analyze it now.");
            }
            break;
        case Action::copy_output:
            if (target.copy_button == nullptr || target.busy) return;
            if (id == PaneId::unicode || id == PaneId::rewrite) {
                if (target.report == nullptr) return;
                const char* report_text = target.report->value();
                if (report_text == nullptr) return;
                const auto size = std::char_traits<char>::length(report_text);
                Fl::copy(report_text, static_cast<int>(size), 1);
                set_label(target.status, "Local analysis report copied to the clipboard.");
            } else if (target.preview != nullptr && target.preview_available) {
                const char* preview_text = target.preview->value();
                if (preview_text == nullptr) return;
                const auto size = std::char_traits<char>::length(preview_text);
                Fl::copy(preview_text, static_cast<int>(size), 1);
                set_label(target.status, "Preview copied to the clipboard. The input remains unchanged.");
            }
            break;
        case Action::copy_preview:
            if (target.preview_copy_button == nullptr || !target.preview_available || target.busy ||
                target.preview == nullptr) return;
            if (const char* preview_text = target.preview->value(); preview_text != nullptr) {
                Fl::copy(preview_text, static_cast<int>(std::char_traits<char>::length(preview_text)), 1);
                set_label(target.status, "Suggested draft copied to the clipboard. The input remains unchanged.");
            }
            break;
        }
    }

    void poll_completions() {
        for (std::size_t pane_index = 0; pane_index < panes_.size(); ++pane_index) {
            auto& target = panes_[pane_index];
            std::optional<Completion> completion;
            {
                std::lock_guard lock(target.completion_mutex);
                if (!target.completion) continue;
                completion = std::move(target.completion);
                target.completion.reset();
            }
            if (!completion) continue;
            set_busy(target, false);
            target.preview_available = completion->has_preview;
            if (completion->is_load && completion->succeeded) {
                target.source->value(completion->loaded_input.c_str());
                if (target.preview != nullptr) target.preview->value("");
                if (target.report != nullptr) target.report->value("");
            } else {
                if (target.report != nullptr && completion->has_report) {
                    target.report->value(completion->report.c_str());
                } else if (target.report != nullptr && !completion->report.empty()) {
                    target.report->value(completion->report.c_str());
                } else if (target.report != nullptr && !completion->succeeded) {
                    target.report->value(completion->status.c_str());
                }
                if (target.preview != nullptr && completion->has_preview) {
                    target.preview->value(completion->preview.c_str());
                } else if (target.preview != nullptr && !completion->succeeded) {
                    target.preview->value("");
                }
            }
            if (target.copy_button != nullptr) {
                const bool copyable = pane_index == index(PaneId::unicode) ||
                                      pane_index == index(PaneId::rewrite)
                    ? completion->has_report
                    : completion->has_preview;
                if (copyable) target.copy_button->activate();
                else target.copy_button->deactivate();
            }
            if (target.apply_button != nullptr && target.preview_available) {
                target.apply_button->activate();
            } else if (target.apply_button != nullptr) {
                target.apply_button->deactivate();
            }
            if (target.preview_copy_button != nullptr && target.preview_available) {
                target.preview_copy_button->activate();
            } else if (target.preview_copy_button != nullptr) {
                target.preview_copy_button->deactivate();
            }
            set_label(target.status, completion->status);
            target.page->redraw();
        }
    }

    Fl_Tabs* parent_tabs_{};
    std::array<Pane, 3U> panes_{};
    std::array<Fl_Group*, 3U> pages_{};
    std::array<ActionContext, 15U> contexts_{};
    bool poll_scheduled_{};
};

TextDiagnosticsWorkspace::TextDiagnosticsWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

TextDiagnosticsWorkspace::~TextDiagnosticsWorkspace() = default;

} // namespace nudglet::desktop
