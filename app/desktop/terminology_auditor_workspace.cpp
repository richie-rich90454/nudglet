// SPDX-License-Identifier: GPL-3.0-only
#include "terminology_auditor_workspace.h"

#include "nudglet/diagnostics/terminology_auditor.h"
#include "nudglet/utility/text_input.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace terminology = nudglet::diagnostics;
using json = nlohmann::json;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumVisibleContextBytes = 1'200U;
constexpr std::size_t kMaximumReportDisplayBytes = 1U << 20U;
constexpr std::size_t kMaximumDisplayedFindings = 500U;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;

enum class Action { open_text, open_glossary, audit, cancel, finding_selected, source_changed, glossary_changed };
enum class CompletionKind { load_text, load_glossary, audit };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    CompletionKind kind{CompletionKind::audit};
    bool succeeded{};
    std::string status;
    std::string loaded_text;
    std::optional<terminology::TerminologyAuditReport> report;
};

[[nodiscard]] std::string error_status(std::string_view operation, const nudglet::OperationError& error) {
    std::string result(operation);
    result.append(" could not complete (").append(nudglet::to_string(error.code)).append("): ");
    result.append(error.message);
    return result;
}

[[nodiscard]] bool has_excessive_json_nesting(std::string_view text) noexcept {
    constexpr std::size_t maximum_depth = 64U;
    std::size_t depth = 0U;
    bool in_string = false;
    bool escaped = false;
    for (const char character : text) {
        if (in_string) {
            if (escaped) escaped = false;
            else if (character == '\\') escaped = true;
            else if (character == '"') in_string = false;
            continue;
        }
        if (character == '"') in_string = true;
        else if (character == '{' || character == '[') {
            if (++depth > maximum_depth) return true;
        } else if ((character == '}' || character == ']') && depth > 0U) {
            --depth;
        }
    }
    return false;
}

[[nodiscard]] std::optional<std::string> reject_unknown_keys(
    const json& object, std::initializer_list<std::string_view> allowed, std::string_view description) {
    for (auto iterator = object.begin(); iterator != object.end(); ++iterator) {
        const auto key = std::string_view(iterator.key());
        if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) {
            return "The " + std::string(description) + " contains an unsupported field.";
        }
    }
    return std::nullopt;
}

[[nodiscard]] nudglet::OperationResult<terminology::TerminologyGlossary>
parse_glossary(std::string_view text) {
    if (text.size() > terminology::kTerminologyMaximumInputBytes) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "The terminology glossary exceeds its 1 MiB limit."};
    }
    if (text.empty()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "Enter a JSON glossary before running the audit."};
    }
    if (has_excessive_json_nesting(text)) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "The glossary JSON exceeds the 64-level nesting limit."};
    }

    json value;
    bool duplicate_key = false;
    std::vector<std::unordered_set<std::string>> object_keys;
    const auto parse_event = [&duplicate_key, &object_keys](int, json::parse_event_t event, json& parsed) {
        if (event == json::parse_event_t::object_start) {
            object_keys.emplace_back();
        } else if (event == json::parse_event_t::key && parsed.is_string()) {
            if (object_keys.empty() || !object_keys.back().insert(parsed.get<std::string>()).second) {
                duplicate_key = true;
            }
        } else if (event == json::parse_event_t::object_end && !object_keys.empty()) {
            object_keys.pop_back();
        }
        return true;
    };
    try {
        value = json::parse(text, parse_event);
    } catch (const json::parse_error& error) {
        return nudglet::OperationError{
            nudglet::OperationErrorCode::invalid_input,
            "Could not parse the terminology glossary JSON near byte " + std::to_string(error.byte) + "."};
    } catch (const std::exception&) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "The terminology glossary JSON could not be parsed."};
    }
    if (duplicate_key) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "The terminology glossary JSON contains a duplicate object key."};
    }
    if (!value.is_object()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "The terminology glossary root must be a JSON object."};
    }
    if (const auto error = reject_unknown_keys(value, {"terms", "abbreviations", "known_abbreviations"},
                                               "glossary root");
        error.has_value()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input, *error};
    }

    terminology::TerminologyGlossary glossary;
    std::size_t parsed_forms = 0U;
    const auto validate_array = [&value](std::string_view name, std::size_t maximum,
                                         std::string& error) -> const json* {
        const std::string key(name);
        if (!value.contains(key)) return nullptr;
        const auto& array = value.at(key);
        if (!array.is_array()) {
            error = "The glossary field '" + key + "' must be an array.";
            return nullptr;
        }
        if (array.size() > maximum) {
            error = "The glossary field '" + key + "' exceeds its " + std::to_string(maximum) +
                    "-item limit.";
            return nullptr;
        }
        return &array;
    };

    std::string error;
    const auto* terms = validate_array("terms", terminology::kTerminologyMaximumEntries, error);
    if (!error.empty()) return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input, error};
    if (terms != nullptr) {
        for (std::size_t index = 0U; index < terms->size(); ++index) {
            const auto& item = terms->at(index);
            if (!item.is_object()) {
                error = "Glossary term " + std::to_string(index) + " must be an object.";
                break;
            }
            if (const auto unknown = reject_unknown_keys(item, {"preferred", "variants", "enforce_capitalization"},
                                                         "glossary term");
                unknown.has_value()) {
                error = *unknown;
                break;
            }
            if (!item.contains("preferred") || !item.at("preferred").is_string()) {
                error = "Glossary term " + std::to_string(index) + " needs a string 'preferred' value.";
                break;
            }
            terminology::TerminologyEntry entry;
            entry.preferred_term = item.at("preferred").get<std::string>();
            if (++parsed_forms > terminology::kTerminologyMaximumForms) {
                error = "The glossary exceeds the terminology form limit.";
                break;
            }
            if (item.contains("variants")) {
                const auto& variants = item.at("variants");
                if (!variants.is_array()) {
                    error = "Glossary term " + std::to_string(index) + " has a non-array 'variants' field.";
                    break;
                }
                for (const auto& variant : variants) {
                    if (!variant.is_string()) {
                        error = "Every glossary variant must be a string.";
                        break;
                    }
                    if (++parsed_forms > terminology::kTerminologyMaximumForms) {
                        error = "The glossary exceeds the terminology form limit.";
                        break;
                    }
                    entry.variants.push_back(variant.get<std::string>());
                }
                if (!error.empty()) break;
            }
            if (item.contains("enforce_capitalization")) {
                if (!item.at("enforce_capitalization").is_boolean()) {
                    error = "Glossary field 'enforce_capitalization' must be a boolean.";
                    break;
                }
                entry.enforce_capitalization = item.at("enforce_capitalization").get<bool>();
            }
            glossary.terms.push_back(std::move(entry));
        }
    }
    if (!error.empty()) return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input, error};

    const auto* abbreviations = validate_array("abbreviations", terminology::kTerminologyMaximumEntries, error);
    if (!error.empty()) return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input, error};
    if (abbreviations != nullptr) {
        for (std::size_t index = 0U; index < abbreviations->size(); ++index) {
            const auto& item = abbreviations->at(index);
            if (!item.is_object()) {
                error = "Glossary abbreviation " + std::to_string(index) + " must be an object.";
                break;
            }
            if (const auto unknown = reject_unknown_keys(item, {"abbreviation", "definition"},
                                                         "glossary abbreviation");
                unknown.has_value()) {
                error = *unknown;
                break;
            }
            if (!item.contains("abbreviation") || !item.at("abbreviation").is_string() ||
                !item.contains("definition") || !item.at("definition").is_string()) {
                error = "Glossary abbreviation " + std::to_string(index) +
                        " needs string 'abbreviation' and 'definition' values.";
                break;
            }
            glossary.abbreviations.push_back(terminology::TerminologyAbbreviation{
                item.at("abbreviation").get<std::string>(), item.at("definition").get<std::string>()});
        }
    }
    if (!error.empty()) return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input, error};

    const auto* known = validate_array("known_abbreviations", terminology::kTerminologyMaximumEntries, error);
    if (!error.empty()) return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input, error};
    if (known != nullptr) {
        for (const auto& item : *known) {
            if (!item.is_string()) {
                error = "Every known abbreviation must be a string.";
                break;
            }
            glossary.known_abbreviations.push_back(item.get<std::string>());
        }
    }
    if (!error.empty()) return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input, error};
    return glossary;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_text_file(bool glossary, std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title(glossary ? "Open a terminology glossary" : "Open text for Terminology Auditor");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter(glossary ? "JSON files\t*.json\nAll files\t*" :
                              "Text files\t*.txt\nMarkdown files\t*.md\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local file picker could not open.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string value(filename);
    if (value.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the 16 KiB path limit.";
        return std::nullopt;
    }
    try {
        return std::filesystem::u8path(value);
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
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

[[nodiscard]] std::string safe_review_text(std::string_view text, std::size_t maximum_bytes) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 12U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA9", "\\u2069"},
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

[[nodiscard]] std::string finding_label(const terminology::TerminologyFinding& finding,
                                        std::size_t index) {
    return std::to_string(index + 1U) + "  [" + std::string(terminology::to_string(finding.kind)) +
           "] byte " + std::to_string(finding.byte_offset) + "  (" +
           std::to_string(finding.byte_length) + " bytes)";
}

void append_bounded(std::string& output, std::string_view text, bool& truncated) {
    if (truncated) return;
    if (text.size() > kMaximumReportDisplayBytes - std::min(output.size(), kMaximumReportDisplayBytes)) {
        static constexpr std::string_view marker = "\n[Further findings omitted from this 1 MiB view.]\n";
        if (output.size() + marker.size() <= kMaximumReportDisplayBytes) output.append(marker);
        truncated = true;
        return;
    }
    output.append(text);
}

[[nodiscard]] std::string format_report(const terminology::TerminologyAuditReport& report) {
    std::ostringstream summary;
    summary << "Local glossary audit\n\nInput: " << report.input_bytes << " bytes\nGlossary terms: "
            << report.glossary_entry_count << "\nDeclared abbreviations: " << report.abbreviation_count
            << "\nFindings: " << report.findings.size();
    if (report.findings_truncated) summary << " (core finding limit reached; further findings omitted)";
    summary << "\n\nThis deterministic review uses exact glossary forms and bounded acronym heuristics. "
               "It does not modify the document, infer a domain ontology, or send text over the network.\n";

    std::string output;
    output.reserve(std::min<std::size_t>(report.findings.size() * 160U + 512U,
                                         kMaximumReportDisplayBytes));
    bool truncated = false;
    append_bounded(output, summary.str(), truncated);
    const auto count = std::min(report.findings.size(), kMaximumDisplayedFindings);
    for (std::size_t index = 0U; index < count; ++index) {
        const auto& finding = report.findings[index];
        std::string line = "\n" + finding_label(finding, index) + "\n  " + finding.explanation;
        if (!finding.found_text.empty()) {
            line.append("\n  Found: “").append(safe_review_text(finding.found_text, 256U)).append("”");
        }
        if (!finding.preferred_term.empty()) {
            line.append("\n  Preferred: “").append(safe_review_text(finding.preferred_term, 256U)).append("”");
        }
        line.push_back('\n');
        append_bounded(output, line, truncated);
        if (truncated) break;
    }
    if (!truncated && report.findings.size() > count) {
        append_bounded(output, "\n[Further findings omitted from the desktop view.]\n", truncated);
    }
    return output;
}

[[nodiscard]] nudglet::OperationResult<std::string> read_selected_file(
    const std::filesystem::path& path, std::string_view label, std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                       std::string(label) + " loading was canceled."};
    }
    nudglet::utility::TextInputRequest request;
    request.file = path;
    std::istringstream empty_input;
    auto result = nudglet::utility::read_text_input(request, empty_input, label);
    if (const auto* error = std::get_if<nudglet::OperationError>(&result)) return *error;
    auto text = std::get<std::string>(std::move(result));
    if (text.find('\0') != std::string::npos) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       std::string(label) + " contains NUL bytes and cannot be loaded into the editor."};
    }
    if (cancellation.stop_requested()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                       std::string(label) + " loading was canceled."};
    }
    return text;
}

} // namespace

class TerminologyAuditorWorkspace::Impl final {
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
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->perform(context->action);
        }
    }

    void bind(Fl_Widget* widget, Action action) {
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        widget->callback(widget_callback, context.get());
        contexts_.push_back(std::move(context));
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action,
                          bool primary = false) {
        auto* button = new Fl_Button(x, y, std::max(78, width), 30, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_HELVETICA_BOLD);
        bind(button, action);
        return button;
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
        page_ = new Fl_Group(x, y, width, height, "Terminology Auditor");
        page_->begin();

        auto* title = new Fl_Box(left, y + 8, full, 28, "Terminology Consistency Auditor");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_HELVETICA_BOLD);
        title->labelsize(17);

        auto* limitations = new Fl_Box(
            left, y + 38, full, 38,
            "Review local UTF-8 text against your glossary. Findings identify exact forms, capitalization, conflicting variants, and likely undefined acronyms; this tool does not edit or upload the document.");
        limitations->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        limitations->labelsize(11);

        open_text_button_ = add_button(left, y + 82, 104, "Open text", Action::open_text);
        open_glossary_button_ = add_button(left + 110, y + 82, 132, "Open glossary", Action::open_glossary);
        audit_button_ = add_button(left + 248, y + 82, 124, "Audit locally", Action::audit, true);
        cancel_button_ = add_button(left + 378, y + 82, 82, "Cancel", Action::cancel);
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 468, y + 82, std::max(100, full - 468), 32,
                             "Paste text and a JSON glossary, or open local files.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        summary_ = new Fl_Multiline_Input(left, y + 118, full, 42, "Summary");
        summary_->align(FL_ALIGN_TOP_LEFT);
        summary_->readonly(1);
        summary_->textsize(11);
        summary_->value("No report. Audits run locally and never change the source document.");

        const int content_y = y + 166;
        const int content_height = std::max(220, height - 178);
        const int top_height = std::max(136, content_height * 42 / 100);
        const int gap = 12;
        const int left_width = std::max(200, (full - gap) * 55 / 100);
        const int right_x = left + left_width + gap;
        const int right_width = std::max(180, full - left_width - gap);

        auto* source_caption = new Fl_Box(left, content_y, left_width, 22, "Document text — edited locally");
        source_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        source_caption->labelfont(FL_HELVETICA_BOLD);
        source_ = new Fl_Multiline_Input(left, content_y + 24, left_width, top_height - 26);
        source_->maximum_size(static_cast<int>(terminology::kTerminologyMaximumInputBytes));
        source_->textsize(11);
        source_->when(FL_WHEN_CHANGED);
        source_->callback(text_changed_callback, this);

        auto* glossary_caption = new Fl_Box(right_x, content_y, right_width, 22,
                                            "User glossary — JSON");
        glossary_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        glossary_caption->labelfont(FL_HELVETICA_BOLD);
        glossary_ = new Fl_Multiline_Input(right_x, content_y + 24, right_width, top_height - 26);
        glossary_->maximum_size(static_cast<int>(terminology::kTerminologyMaximumInputBytes));
        glossary_->textsize(11);
        glossary_->when(FL_WHEN_CHANGED);
        glossary_->callback(glossary_changed_callback, this);
        glossary_->value("{\n  \"terms\": [],\n  \"abbreviations\": [],\n  \"known_abbreviations\": []\n}");

        const int results_y = content_y + top_height + gap;
        const int results_height = std::max(90, content_height - top_height - gap - 24);
        const int findings_width = std::max(220, (full - gap) * 46 / 100);
        const int detail_x = left + findings_width + gap;
        const int detail_width = std::max(180, full - findings_width - gap);
        auto* findings_caption = new Fl_Box(left, results_y, findings_width, 22,
                                            "Findings — select one to inspect its source context");
        findings_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        findings_caption->labelfont(FL_HELVETICA_BOLD);
        findings_ = new Fl_Browser(left, results_y + 24, findings_width, results_height);
        findings_->textsize(11);
        findings_->when(FL_WHEN_CHANGED);
        bind(findings_, Action::finding_selected);

        auto* detail_caption = new Fl_Box(detail_x, results_y, detail_width, 22,
                                          "Finding details and exact text excerpt");
        detail_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        detail_caption->labelfont(FL_HELVETICA_BOLD);
        detail_ = new Fl_Multiline_Input(detail_x, results_y + 24, detail_width, results_height);
        detail_->readonly(1);
        detail_->textsize(11);
        detail_->value("Run the local audit, then select a finding to review its byte offset and source context.");

        page_->end();
        parent_->end();
    }

    static void text_changed_callback(Fl_Widget*, void* raw) {
        auto* self = static_cast<Impl*>(raw);
        if (self != nullptr && !self->busy_) {
            self->invalidate_report("Document text changed. Run the local audit again.");
        }
    }

    static void glossary_changed_callback(Fl_Widget*, void* raw) {
        auto* self = static_cast<Impl*>(raw);
        if (self != nullptr && !self->busy_) {
            self->invalidate_report("Glossary changed. Run the local audit again.");
        }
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
        const auto safe = safe_review_text(text, 900U);
        status_->copy_label(safe.c_str());
    }

    [[nodiscard]] std::string source_text() const {
        const char* raw = source_->value();
        return raw == nullptr ? std::string{} : std::string(raw);
    }

    [[nodiscard]] std::string glossary_text() const {
        const char* raw = glossary_->value();
        return raw == nullptr ? std::string{} : std::string(raw);
    }

    void invalidate_report(std::string_view status) {
        if (busy_) return;
        report_.reset();
        analyzed_source_.clear();
        findings_->clear();
        detail_->value("Run the local audit, then select a finding to review source context.");
        summary_->value("No current report. No source changes have been made.");
        set_status(status);
    }

    void begin_file_load(bool glossary) {
        if (busy_) return;
        std::string chooser_error;
        const auto path = choose_text_file(glossary, chooser_error);
        if (!path) {
            if (!chooser_error.empty()) set_status(chooser_error);
            return;
        }
        invalidate_report(glossary ? "Loading the selected glossary locally…" :
                                     "Loading the selected document locally…");
        const auto selected_path = *path;
        const auto kind = glossary ? CompletionKind::load_glossary : CompletionKind::load_text;
        const auto operation = glossary ? "Terminology glossary" : "Terminology Auditor";
        launch(kind, glossary ? "Reading the local glossary…" : "Reading the local document…",
               [selected_path, kind, operation, glossary](std::stop_token cancellation) {
                   Completion completion;
                   completion.kind = kind;
                   auto result = read_selected_file(selected_path, operation, cancellation);
                   if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                       completion.status = error_status("File loading", *error);
                       return completion;
                   }
                   completion.loaded_text = std::get<std::string>(std::move(result));
                   if (cancellation.stop_requested()) {
                       completion.loaded_text.clear();
                       completion.status = "File loading was canceled.";
                       return completion;
                   }
                   completion.succeeded = true;
                   completion.status = glossary ?
                       "Glossary loaded locally. Review its JSON and run the audit." :
                       "Document loaded locally. Review it and run the terminology audit.";
                   return completion;
               });
    }

    void begin_audit() {
        if (busy_) return;
        auto text = source_text();
        auto glossary = glossary_text();
        if (text.empty()) {
            set_status("Paste or open document text before auditing.");
            return;
        }
        if (text.size() > terminology::kTerminologyMaximumInputBytes) {
            set_status("Terminology Auditor accepts at most 1 MiB of UTF-8 text.");
            return;
        }
        if (glossary.size() > terminology::kTerminologyMaximumInputBytes) {
            set_status("The glossary editor exceeds its 1 MiB limit.");
            return;
        }
        invalidate_report("Running the bounded terminology audit locally…");
        launch(CompletionKind::audit, "Auditing document text against the glossary locally…",
               [text = std::move(text), glossary = std::move(glossary)](std::stop_token cancellation) {
                   Completion completion;
                   completion.kind = CompletionKind::audit;
                   if (cancellation.stop_requested()) {
                       completion.status = "The terminology audit was canceled.";
                       return completion;
                   }
                   auto parsed = parse_glossary(glossary);
                   if (const auto* error = std::get_if<nudglet::OperationError>(&parsed)) {
                       completion.status = error_status("Glossary validation", *error);
                       return completion;
                   }
                   auto result = terminology::audit_terminology(
                       text, std::get<terminology::TerminologyGlossary>(std::move(parsed)));
                   if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                       completion.status = error_status("Terminology audit", *error);
                       return completion;
                   }
                   if (cancellation.stop_requested()) {
                       completion.status = "The terminology audit was canceled; its result was discarded.";
                       return completion;
                   }
                   completion.report = std::get<terminology::TerminologyAuditReport>(std::move(result));
                   completion.loaded_text = text;
                   completion.succeeded = true;
                   completion.status = "Local terminology audit finished. The source document is unchanged.";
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
        open_text_button_->deactivate();
        open_glossary_button_->deactivate();
        audit_button_->deactivate();
        source_->deactivate();
        glossary_->deactivate();
        cancel_button_->activate();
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
            glossary_->activate();
            open_text_button_->activate();
            open_glossary_button_->activate();
            audit_button_->activate();
            cancel_button_->deactivate();
            set_status("The local worker could not be started.");
        }
    }

    void perform(Action action) {
        switch (action) {
        case Action::open_text:
            begin_file_load(false);
            break;
        case Action::open_glossary:
            begin_file_load(true);
            break;
        case Action::audit:
            begin_audit();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The current bounded result will be discarded.");
            }
            break;
        case Action::finding_selected:
            display_selected_finding();
            break;
        case Action::source_changed:
        case Action::glossary_changed:
            break;
        }
    }

    void display_selected_finding() {
        if (!report_ || findings_->value() <= 0) return;
        const auto index = static_cast<std::size_t>(findings_->value() - 1);
        if (index >= report_->findings.size()) return;
        const auto& finding = report_->findings[index];
        const std::string_view source(analyzed_source_);
        const auto start = std::min(finding.byte_offset, source.size());
        const auto end = start + std::min(finding.byte_length, source.size() - start);
        const auto context_start = previous_utf8_boundary(
            source, start > kMaximumVisibleContextBytes / 2U ? start - kMaximumVisibleContextBytes / 2U : 0U);
        const auto wanted_end = std::min(source.size(), end + kMaximumVisibleContextBytes / 2U);
        const auto context_end = next_utf8_boundary(source, wanted_end);

        std::ostringstream detail;
        detail << terminology::to_string(finding.kind) << "\nByte offset " << finding.byte_offset
               << ", length " << finding.byte_length << " bytes\n\n" << finding.explanation;
        if (!finding.found_text.empty()) {
            detail << "\n\nFound text:\n“" << safe_review_text(finding.found_text, 1'000U) << "”";
        }
        if (!finding.preferred_term.empty()) {
            detail << "\nPreferred term:\n“" << safe_review_text(finding.preferred_term, 1'000U) << "”";
        }
        detail << "\n\nSource context, bytes " << context_start << "–" << context_end << ":\n"
               << safe_review_text(source.substr(context_start, context_end - context_start), 4'000U);
        detail_->value(detail.str().c_str());
    }

    void display_report(const terminology::TerminologyAuditReport& report) {
        findings_->clear();
        for (std::size_t index = 0U; index < report.findings.size(); ++index) {
            const auto label = finding_label(report.findings[index], index);
            findings_->add(label.c_str());
        }
        detail_->value(report.findings.empty()
                           ? "No terminology consistency issues were found. Review the glossary coverage and the limits described above."
                           : "Select a finding to review its exact text, preferred form, and surrounding source context.");
        summary_->value(format_report(report).c_str());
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
        glossary_->activate();
        open_text_button_->activate();
        open_glossary_button_->activate();
        audit_button_->activate();
        cancel_button_->deactivate();

        if (completion->succeeded && completion->kind == CompletionKind::load_text) {
            source_->value(completion->loaded_text.c_str());
            report_.reset();
            analyzed_source_.clear();
            findings_->clear();
            detail_->value("Run the local audit, then select a finding to review source context.");
            summary_->value("Text is loaded locally. No network request has been made.");
        } else if (completion->succeeded && completion->kind == CompletionKind::load_glossary) {
            glossary_->value(completion->loaded_text.c_str());
            report_.reset();
            analyzed_source_.clear();
            findings_->clear();
            detail_->value("Run the local audit after reviewing both the document and glossary.");
            summary_->value("Glossary is loaded locally. No network request has been made.");
        } else if (completion->succeeded && completion->kind == CompletionKind::audit && completion->report) {
            analyzed_source_ = std::move(completion->loaded_text);
            report_ = std::move(completion->report);
            display_report(*report_);
        } else if (completion->kind == CompletionKind::audit) {
            report_.reset();
            analyzed_source_.clear();
            findings_->clear();
            detail_->value(completion->status.c_str());
            summary_->value("No current report. Correct the document or glossary input, then retry.");
        }
        set_status(completion->status);
        page_->redraw();
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Button* open_text_button_{};
    Fl_Button* open_glossary_button_{};
    Fl_Button* audit_button_{};
    Fl_Button* cancel_button_{};
    Fl_Box* status_{};
    Fl_Multiline_Input* summary_{};
    Fl_Multiline_Input* source_{};
    Fl_Multiline_Input* glossary_{};
    Fl_Browser* findings_{};
    Fl_Multiline_Input* detail_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
    bool poll_scheduled_{};
    std::optional<terminology::TerminologyAuditReport> report_;
    std::string analyzed_source_;
};

TerminologyAuditorWorkspace::TerminologyAuditorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

TerminologyAuditorWorkspace::~TerminologyAuditorWorkspace() = default;

} // namespace nudglet::desktop
