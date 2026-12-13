// SPDX-License-Identifier: GPL-3.0-only
#include "ics_calendar_repair_workspace.h"

#include "nudglet/diagnostics/ics_calendar_repair.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cctype>
#include <climits>
#include <cstddef>
#include <cstdint>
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
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

using nudglet::diagnostics::IcsCalendarRepairOptions;
using nudglet::diagnostics::IcsCalendarRepairReport;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kEventPageSize = 32U;
constexpr std::size_t kFindingPageSize = 40U;
constexpr std::size_t kDuplicatePageSize = 32U;
constexpr std::size_t kMaximumRenderedBytes = 2U << 20U;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;

enum class Action {
    load, inspect, cancel, export_preview, replace_source, event_changed, finding_changed, duplicate_changed,
    event_previous, event_next, finding_previous, finding_next, duplicate_previous, duplicate_next,
    source_edited
};

enum class CompletionKind { loaded, inspected, exported, failed };

struct ActionContext { void* owner{}; Action action{}; };

struct Completion {
    CompletionKind kind{CompletionKind::failed};
    std::string status;
    std::string source;
    bool source_is_binary{};
    std::optional<IcsCalendarRepairReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] bool parse_size(const Fl_Input& input, std::size_t maximum, std::size_t& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::size_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed == 0U || parsed > maximum) return false;
    value = parsed;
    return true;
}

[[nodiscard]] std::string safe_display(std::string_view value, std::size_t maximum = 4096U) {
    static constexpr char hex[] = "0123456789ABCDEF";
    struct Hidden { std::string_view bytes; std::string_view escaped; };
    static constexpr std::array<Hidden, 18U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xEF\xBB\xBF", "\\uFEFF"}, {"\xC2\xAD", "\\u00AD"},
        {"\xE2\x80\xA8", "\\u2028"}, {"\xE2\x80\xA9", "\\u2029"}
    }};
    std::string output;
    output.reserve(std::min(value.size(), maximum));
    bool clipped = false;
    for (std::size_t index = 0U; index < value.size();) {
        bool replaced = false;
        for (const auto& sequence : hidden) {
            if (sequence.bytes.size() <= value.size() - index &&
                value.substr(index, sequence.bytes.size()) == sequence.bytes) {
                if (sequence.escaped.size() > maximum - std::min(output.size(), maximum)) {
                    clipped = true;
                    index = value.size();
                } else {
                    output.append(sequence.escaped);
                    index += sequence.bytes.size();
                }
                replaced = true;
                break;
            }
        }
        if (index >= value.size()) break;
        if (replaced) continue;
        const auto byte = static_cast<unsigned char>(value[index]);
        if (byte < 0x20U || byte == 0x7fU) {
            if (output.size() + 4U > maximum) { clipped = true; break; }
            output.append("\\x");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0fU]);
            ++index;
        } else {
            std::size_t amount = 1U;
            if ((byte & 0xe0U) == 0xc0U) amount = 2U;
            else if ((byte & 0xf0U) == 0xe0U) amount = 3U;
            else if ((byte & 0xf8U) == 0xf0U) amount = 4U;
            amount = std::min(amount, value.size() - index);
            if (amount > maximum - std::min(output.size(), maximum)) { clipped = true; break; }
            output.append(value.substr(index, amount));
            index += amount;
        }
    }
    if ((clipped || output.size() < value.size()) && output.size() + 3U <= maximum) output.append("...");
    return output;
}

[[nodiscard]] std::string shorten_utf8(std::string value, std::size_t maximum) {
    if (value.size() <= maximum) return value;
    std::size_t end = maximum > 3U ? maximum - 3U : 0U;
    while (end > 0U && end < value.size() &&
           (static_cast<unsigned char>(value[end]) & 0xc0U) == 0x80U) --end;
    value.resize(end);
    value += "...";
    return value;
}

void append_bounded(std::string& output, std::string_view value, std::size_t maximum) {
    if (output.size() >= maximum) return;
    std::size_t amount = std::min(value.size(), maximum - output.size());
    if (amount < value.size()) {
        while (amount > 0U && amount < value.size() &&
               (static_cast<unsigned char>(value[amount]) & 0xc0U) == 0x80U) --amount;
    }
    output.append(value.substr(0U, amount));
}

void make_caption(int x, int y, int width, const char* label) {
    auto* caption = new Fl_Box(x, y, width, 21, label);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(12);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 32, label);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] Fl_Multiline_Input* make_text_area(int x, int y, int width, int height,
                                                  std::size_t maximum_bytes, bool read_only = false) {
    auto* input = new Fl_Multiline_Input(x, y, width, height);
    input->textsize(12);
    input->maximum_size(static_cast<int>(std::min<std::size_t>(maximum_bytes,
                                                               static_cast<std::size_t>(INT_MAX))));
    input->readonly(read_only ? 1 : 0);
    input->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
    return input;
}

[[nodiscard]] bool valid_utf8_without_nul(std::string_view bytes) {
    for (const unsigned char byte : bytes) if (byte == 0U) return false;
    // The core performs authoritative strict decoding. This display guard only prevents binary
    // data from being passed through FLTK's NUL-terminated text API.
    for (std::size_t i = 0U; i < bytes.size();) {
        const auto lead = static_cast<unsigned char>(bytes[i]);
        if (lead < 0x80U) { ++i; continue; }
        std::size_t count{};
        std::uint32_t codepoint{};
        std::uint32_t minimum{};
        if (lead >= 0xc2U && lead <= 0xdfU) { count = 2U; codepoint = lead & 0x1fU; minimum = 0x80U; }
        else if (lead >= 0xe0U && lead <= 0xefU) { count = 3U; codepoint = lead & 0x0fU; minimum = 0x800U; }
        else if (lead >= 0xf0U && lead <= 0xf4U) { count = 4U; codepoint = lead & 0x07U; minimum = 0x10000U; }
        else return false;
        if (i + count > bytes.size()) return false;
        for (std::size_t j = 1U; j < count; ++j) {
            const auto continuation = static_cast<unsigned char>(bytes[i + j]);
            if ((continuation & 0xc0U) != 0x80U) return false;
            codepoint = (codepoint << 6U) | (continuation & 0x3fU);
        }
        if (codepoint < minimum || (codepoint >= 0xd800U && codepoint <= 0xdfffU) || codepoint > 0x10ffffU) return false;
        i += count;
    }
    return true;
}

[[nodiscard]] std::optional<std::string> read_bounded_file(const std::filesystem::path& path,
                                                            std::size_t maximum_bytes,
                                                            std::stop_token cancellation,
                                                            std::string& error) {
    std::error_code fs_error;
    const auto size = std::filesystem::file_size(path, fs_error);
    if (fs_error) { error = "The selected local file could not be inspected."; return std::nullopt; }
    if (size > maximum_bytes || size > nudglet::diagnostics::kIcsCalendarHardMaximumInputBytes) {
        error = "The selected file exceeds the configured input byte limit.";
        return std::nullopt;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) { error = "The selected local file could not be opened for reading."; return std::nullopt; }
    std::string contents;
    contents.reserve(static_cast<std::size_t>(size));
    std::array<char, 64U << 10U> buffer{};
    while (input) {
        if (cancellation.stop_requested()) { error = "Loading was cancelled; no file was changed."; return std::nullopt; }
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count > 0) {
            const auto amount = static_cast<std::size_t>(count);
            if (contents.size() > maximum_bytes || amount > maximum_bytes - contents.size()) {
                error = "The selected file grew beyond the configured byte limit while it was read.";
                return std::nullopt;
            }
            contents.append(buffer.data(), amount);
        }
    }
    if (!input.eof()) { error = "The selected local file could not be read completely."; return std::nullopt; }
    return contents;
}

[[nodiscard]] bool write_new_file(const std::filesystem::path& path, std::string_view contents,
                                  std::stop_token cancellation, std::string& error) {
#if defined(_WIN32)
    const int descriptor = _wopen(path.c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY,
                                  _S_IREAD | _S_IWRITE);
#else
    const int descriptor = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
#endif
    if (descriptor < 0) {
        error = errno == EEXIST ? "That file already exists. Choose a new filename; existing calendars are never overwritten."
                                : "A new output file could not be created.";
        return false;
    }
    std::size_t offset = 0U;
    while (offset < contents.size()) {
        if (cancellation.stop_requested()) {
            error = "Export was cancelled. The newly created partial output will be removed.";
#if defined(_WIN32)
            _close(descriptor);
#else
            ::close(descriptor);
#endif
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
            return false;
        }
        const auto remaining = contents.size() - offset;
#if defined(_WIN32)
        const unsigned int amount = static_cast<unsigned int>(std::min<std::size_t>(remaining, 1U << 20U));
        const int written = _write(descriptor, contents.data() + offset, amount);
#else
        const auto amount = std::min<std::size_t>(remaining, 1U << 20U);
        const auto written = ::write(descriptor, contents.data() + offset, amount);
#endif
        if (written <= 0) {
            error = "The normalized calendar could not be written completely; the partial output will be removed.";
#if defined(_WIN32)
            _close(descriptor);
#else
            ::close(descriptor);
#endif
            std::error_code ignored;
            std::filesystem::remove(path, ignored);
            return false;
        }
        offset += static_cast<std::size_t>(written);
    }
#if defined(_WIN32)
    const int close_result = _close(descriptor);
#else
    const int close_result = ::close(descriptor);
#endif
    if (close_result != 0) {
        error = "The output file could not be closed cleanly; the partial output will be removed.";
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        return false;
    }
    return true;
}

[[nodiscard]] std::string utf8_path(const std::filesystem::path& path) {
    const auto value = path.generic_u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] std::string event_label(const nudglet::diagnostics::IcsCalendarEventReview& event) {
    std::string label = "#" + std::to_string(event.index) + "  ";
    label += event.summary.empty() ? "(no summary)" : safe_display(event.summary, 120U);
    if (!event.structurally_valid) label += "  [structure warning]";
    return shorten_utf8(std::move(label), 180U);
}

[[nodiscard]] std::string event_details(const nudglet::diagnostics::IcsCalendarEventReview& event) {
    std::string text = "Event " + std::to_string(event.index) + "\nSource line: " +
                       std::to_string(event.line_number) + "\nStructure: " +
                       (event.structurally_valid ? "valid" : "review findings present");
    text += "\n\nUID: " + (event.uid.empty() ? std::string("(missing)") : safe_display(event.uid));
    text += "\nSummary: " + (event.summary.empty() ? std::string("(missing)") : safe_display(event.summary));
    text += "\nStart: " + (event.start.empty() ? std::string("(missing)") : safe_display(event.start));
    text += "\nEnd: " + (event.end.empty() ? std::string("(not present)") : safe_display(event.end));
    text += "\nRecurrence rule: " +
            (event.recurrence_rule.empty() ? std::string("(not present)") : safe_display(event.recurrence_rule));
    text += "\n\nRecurrence values are retained as supplied in the preview. Duplicate groups are suggestions only.";
    return text;
}

[[nodiscard]] std::string finding_label(const nudglet::diagnostics::IcsCalendarFinding& finding) {
    std::string label = std::string(nudglet::diagnostics::to_string(finding.severity)) + "  " +
                        std::string(nudglet::diagnostics::to_string(finding.kind));
    if (finding.event_index != 0U) label += "  event " + std::to_string(finding.event_index);
    if (finding.line_number != 0U) label += "  line " + std::to_string(finding.line_number);
    return shorten_utf8(std::move(label), 180U);
}

[[nodiscard]] std::string finding_detail(const nudglet::diagnostics::IcsCalendarFinding& finding) {
    std::string result;
    result += "Severity: ";
    result += nudglet::diagnostics::to_string(finding.severity);
    result += "\nFinding: ";
    result += nudglet::diagnostics::to_string(finding.kind);
    if (finding.event_index != 0U) result += "\nEvent: " + std::to_string(finding.event_index);
    if (finding.line_number != 0U) result += "\nSource line: " + std::to_string(finding.line_number);
    if (!finding.property_name.empty()) result += "\nProperty name: " + safe_display(finding.property_name, 128U);
    result += "\n\n" + safe_display(finding.explanation, 2048U);
    result += "\n\nFinding details omit calendar property values.";
    return result;
}

} // namespace

class IcsCalendarRepairWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) { build_page(); }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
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
        self->poll_scheduled_ = false;
        self->poll_completion();
        if (self->busy_) self->schedule_poll();
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void schedule_poll() {
        if (poll_scheduled_) return;
        poll_scheduled_ = true;
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 20;
        const int full = std::max(100, width - 40);
        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "ICS Calendar Repair & Deduplicator");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 28, full, 48,
            "Inspect local iCalendar files for event duplicates, time and time-zone issues, recurrence errors, missing UIDs, and encoding problems. Events and recurrence rules are never removed or rewritten; export creates a separate file.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        open_button_ = make_button(left, y + 82, 154, "Open local .ics...");
        inspect_button_ = make_button(left + 164, y + 82, 170, "Inspect and review", true);
        cancel_button_ = make_button(left + 344, y + 82, 86, "Cancel");
        cancel_button_->deactivate();
        export_button_ = make_button(left + 440, y + 82, 190, "Export normalized copy...");
        export_button_->deactivate();
        status_ = new Fl_Box(left, y + 116, full, 27,
            "Ready. Calendar contents stay on this device; no network service is used.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        const int option_y1 = y + 145;
        const int option_y2 = y + 174;
        const int quarter = full / 4;
        make_option("Input bytes", max_input_, left, option_y1, quarter - 4,
                    std::to_string(IcsCalendarRepairOptions{}.maximum_input_bytes));
        make_option("Events", max_events_, left + quarter, option_y1, quarter - 4,
                    std::to_string(IcsCalendarRepairOptions{}.maximum_events));
        make_option("Properties", max_properties_, left + 2 * quarter, option_y1, quarter - 4,
                    std::to_string(IcsCalendarRepairOptions{}.maximum_properties));
        make_option("Physical lines", max_lines_, left + 3 * quarter, option_y1, quarter - 4,
                    std::to_string(IcsCalendarRepairOptions{}.maximum_physical_lines));
        make_option("Line bytes", max_line_bytes_, left, option_y2, quarter - 4,
                    std::to_string(IcsCalendarRepairOptions{}.maximum_line_bytes));
        make_option("Findings", max_findings_, left + quarter, option_y2, quarter - 4,
                    std::to_string(IcsCalendarRepairOptions{}.maximum_findings));
        make_option("Duplicate checks", max_comparisons_, left + 2 * quarter, option_y2, quarter - 4,
                    std::to_string(IcsCalendarRepairOptions{}.maximum_duplicate_comparisons));
        make_option("Preview bytes", max_preview_, left + 3 * quarter, option_y2, quarter - 4,
                    std::to_string(IcsCalendarRepairOptions{}.maximum_preview_bytes));

        make_caption(left, y + 203, std::max(140, full / 3), "Explicit ICU source encoding (optional; BOM takes precedence)");
        encoding_ = new Fl_Input(left + std::max(140, full / 3), y + 201,
                                 std::max(140, full / 3), 26);
        encoding_->maximum_size(80);
        encoding_->textsize(11);
        encoding_->value("");
        encoding_->tooltip("Example: windows-1252. Leave empty for strict UTF-8 unless a UTF BOM is present.");
        encoding_->when(FL_WHEN_CHANGED);

        source_label_ = new Fl_Box(left, y + 233, full, 20,
            "Paste editable UTF-8 text or inspect an opened file. Opened bytes are retained exactly; use Replace with pasted text to start a new source.");
        source_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        source_label_->labelsize(11);
        source_ = make_text_area(left, y + 254, full, std::max(82, height / 5),
                                 nudglet::diagnostics::kIcsCalendarHardMaximumInputBytes);
        source_->when(FL_WHEN_CHANGED);
        source_->value("");
        replace_source_button_ = make_button(left + 640, y + 82, 182, "Replace with pasted text...");
        replace_source_button_->tooltip("Clear the selected file and enter or paste new UTF-8 calendar text.");
        limit_inputs_ = {max_input_, max_events_, max_properties_, max_lines_,
                         max_line_bytes_, max_findings_, max_comparisons_, max_preview_};

        const int review_y = y + 262 + std::max(82, height / 5);
        const int review_height = std::max(120, y + height - review_y - 12);
        review_tabs_ = new Fl_Tabs(left, review_y, full, review_height);
        review_tabs_->begin();
        build_events_page(left, review_y, full, review_height);
        build_findings_page(left, review_y, full, review_height);
        build_duplicates_page(left, review_y, full, review_height);
        build_preview_page(left, review_y, full, review_height);
        review_tabs_->end();
        page_->end();
        parent_tabs_->end();

        bind(open_button_, Action::load, 0U);
        bind(inspect_button_, Action::inspect, 1U);
        bind(cancel_button_, Action::cancel, 2U);
        bind(export_button_, Action::export_preview, 3U);
        bind(events_browser_, Action::event_changed, 4U);
        bind(findings_browser_, Action::finding_changed, 5U);
        bind(duplicates_browser_, Action::duplicate_changed, 6U);
        bind(event_previous_, Action::event_previous, 7U);
        bind(event_next_, Action::event_next, 8U);
        bind(finding_previous_, Action::finding_previous, 9U);
        bind(finding_next_, Action::finding_next, 10U);
        bind(duplicate_previous_, Action::duplicate_previous, 11U);
        bind(duplicate_next_, Action::duplicate_next, 12U);
        bind(replace_source_button_, Action::replace_source, 13U);
        bind(source_, Action::source_edited, 14U);
    }

    void make_option(const char* label, Fl_Input*& input, int x, int y, int width,
                     const std::string& initial) {
        const int label_width = std::clamp(width / 2, 70, 110);
        auto* caption = new Fl_Box(x, y, label_width, 24, label);
        caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        caption->labelsize(10);
        input = new Fl_Input(x + label_width, y, std::max(42, width - label_width), 24);
        input->value(initial.c_str());
        input->maximum_size(12);
        input->textsize(10);
        input->when(FL_WHEN_CHANGED);
    }

    void build_events_page(int x, int y, int width, int height) {
        auto* page = new Fl_Group(x, y, width, height, "Events");
        page->begin();
        make_caption(x + 10, y + 32, width - 20, "Parsed events — source order and recurrence semantics are retained");
        events_browser_ = new Fl_Hold_Browser(x + 10, y + 56,
                                              std::max(190, width / 3 - 16),
                                              std::max(70, height - 100));
        events_browser_->textsize(11);
        event_detail_ = make_text_area(x + width / 3, y + 56,
                                       std::max(120, width - width / 3 - 20),
                                       std::max(70, height - 100), 32U << 10U, true);
        event_detail_->value("Inspect a calendar to review event details.");
        event_page_status_ = new Fl_Box(x + 10, y + height - 37,
                                        std::max(180, width / 3 - 16), 24, "No events");
        event_page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        event_previous_ = make_button(x + width / 3 + 8, y + height - 39, 84, "Previous");
        event_next_ = make_button(x + width / 3 + 100, y + height - 39, 84, "Next");
        event_previous_->deactivate();
        event_next_->deactivate();
        page->end();
    }

    void build_findings_page(int x, int y, int width, int height) {
        auto* page = new Fl_Group(x, y, width, height, "Findings");
        page->begin();
        make_caption(x + 10, y + 32, width - 20,
                     "Diagnostics identify type, severity, event, and line; finding messages omit property values");
        findings_browser_ = new Fl_Hold_Browser(x + 10, y + 56,
                                                std::max(230, width / 2 - 16),
                                                std::max(70, height - 100));
        findings_browser_->textsize(11);
        finding_detail_ = make_text_area(x + width / 2, y + 56,
                                         std::max(120, width - width / 2 - 20),
                                         std::max(70, height - 100), 16U << 10U, true);
        finding_detail_->value("No findings are available until inspection completes.");
        finding_page_status_ = new Fl_Box(x + 10, y + height - 37,
                                           std::max(220, width / 2 - 16), 24, "No findings");
        finding_page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        finding_previous_ = make_button(x + width / 2 + 8, y + height - 39, 84, "Previous");
        finding_next_ = make_button(x + width / 2 + 100, y + height - 39, 84, "Next");
        finding_previous_->deactivate();
        finding_next_->deactivate();
        page->end();
    }

    void build_duplicates_page(int x, int y, int width, int height) {
        auto* page = new Fl_Group(x, y, width, height, "Duplicate groups");
        page->begin();
        make_caption(x + 10, y + 32, width - 20,
                     "Conservative exact-match suggestions only. No events are deduplicated or removed.");
        duplicates_browser_ = new Fl_Hold_Browser(x + 10, y + 56,
                                                  std::max(230, width / 2 - 16),
                                                  std::max(70, height - 100));
        duplicates_browser_->textsize(11);
        duplicate_detail_ = make_text_area(x + width / 2, y + 56,
                                           std::max(120, width - width / 2 - 20),
                                           std::max(70, height - 100), 16U << 10U, true);
        duplicate_detail_->value("No duplicate suggestions are available until inspection completes.");
        duplicate_page_status_ = new Fl_Box(x + 10, y + height - 37,
                                             std::max(220, width / 2 - 16), 24, "No groups");
        duplicate_page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        duplicate_previous_ = make_button(x + width / 2 + 8, y + height - 39, 84, "Previous");
        duplicate_next_ = make_button(x + width / 2 + 100, y + height - 39, 84, "Next");
        duplicate_previous_->deactivate();
        duplicate_next_->deactivate();
        page->end();
    }

    void build_preview_page(int x, int y, int width, int height) {
        auto* page = new Fl_Group(x, y, width, height, "Normalized preview");
        page->begin();
        make_caption(x + 10, y + 32, width - 20,
                     "Review-only UTF-8 preview. Newline markers and legal folding are normalized; calendar properties stay intact.");
        preview_ = make_text_area(x + 10, y + 56, width - 20, std::max(70, height - 68),
                                  kMaximumRenderedBytes, true);
        preview_->value("Inspect a calendar to create a normalized preview.");
        page->end();
    }

    [[nodiscard]] std::optional<IcsCalendarRepairOptions> read_options() {
        IcsCalendarRepairOptions options;
        const std::array<std::pair<Fl_Input*, std::size_t>, 8U> fields{{
            {max_input_, nudglet::diagnostics::kIcsCalendarHardMaximumInputBytes},
            {max_events_, nudglet::diagnostics::kIcsCalendarHardMaximumEvents},
            {max_properties_, nudglet::diagnostics::kIcsCalendarHardMaximumProperties},
            {max_lines_, nudglet::diagnostics::kIcsCalendarHardMaximumPhysicalLines},
            {max_line_bytes_, nudglet::diagnostics::kIcsCalendarHardMaximumLineBytes},
            {max_findings_, nudglet::diagnostics::kIcsCalendarHardMaximumFindings},
            {max_comparisons_, nudglet::diagnostics::kIcsCalendarHardMaximumDuplicateComparisons},
            {max_preview_, nudglet::diagnostics::kIcsCalendarHardMaximumPreviewBytes}
        }};
        std::array<std::size_t, 8U> values{};
        for (std::size_t i = 0U; i < fields.size(); ++i) {
            if (!parse_size(*fields[i].first, fields[i].second, values[i])) {
                set_status("Each resource limit must be a positive whole number within the core hard maximum.");
                return std::nullopt;
            }
        }
        options.maximum_input_bytes = values[0];
        options.maximum_events = values[1];
        options.maximum_properties = values[2];
        options.maximum_physical_lines = values[3];
        options.maximum_line_bytes = values[4];
        options.maximum_findings = values[5];
        options.maximum_duplicate_comparisons = values[6];
        options.maximum_preview_bytes = values[7];
        const char* encoding = encoding_->value();
        if (encoding != nullptr) options.input_encoding = encoding;
        if (options.input_encoding.size() > 80U) {
            set_status("The explicit encoding name must be at most 80 bytes.");
            return std::nullopt;
        }
        return options;
    }

    [[nodiscard]] std::string source_text() const {
        const char* raw = source_->value();
        return raw == nullptr ? std::string{} : std::string(raw);
    }

    [[nodiscard]] std::string active_input() const {
        if (loaded_source_bytes_ && !source_modified_) return *loaded_source_bytes_;
        return source_text();
    }

    void set_status(std::string_view text) { status_->copy_label(std::string(text).c_str()); }

    void clear_report(std::string_view reason) {
        report_.reset();
        event_page_ = finding_page_ = duplicate_page_ = 0U;
        events_browser_->clear(); findings_browser_->clear(); duplicates_browser_->clear();
        event_detail_->value("Inspect a calendar to review event details.");
        finding_detail_->value("No findings are available until inspection completes.");
        duplicate_detail_->value("No duplicate suggestions are available until inspection completes.");
        preview_->value("Inspect a calendar to create a normalized preview.");
        event_page_status_->copy_label("No events"); finding_page_status_->copy_label("No findings");
        duplicate_page_status_->copy_label("No groups");
        export_button_->deactivate();
        set_page_buttons();
        if (!reason.empty()) set_status(reason);
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy) {
            open_button_->deactivate(); inspect_button_->deactivate(); source_->deactivate();
            encoding_->deactivate(); replace_source_button_->deactivate();
            for (auto* input : limit_inputs_) input->deactivate();
            export_button_->deactivate(); cancel_button_->activate();
        } else {
            open_button_->activate(); inspect_button_->activate(); source_->activate();
            encoding_->activate(); replace_source_button_->activate();
            for (auto* input : limit_inputs_) input->activate();
            cancel_button_->deactivate();
            if (report_ && report_->preview_available && !report_->normalized_preview.empty()) export_button_->activate();
        }
    }

    template <typename Job>
    void launch(std::string running_status, Job&& job) {
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        set_busy(true);
        set_status(running_status);
        schedule_poll();
        worker_ = std::jthread([this, work = std::forward<Job>(job)](std::stop_token cancellation) mutable {
            Completion result;
            try { result = work(cancellation); }
            catch (const std::exception&) { result.status = "The local operation failed unexpectedly."; }
            catch (...) { result.status = "The local operation failed unexpectedly."; }
            std::lock_guard lock(completion_mutex_);
            completion_ = std::move(result);
        });
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::load: load_source(); break;
        case Action::inspect: inspect(); break;
        case Action::cancel:
            if (worker_.joinable()) { worker_.request_stop(); set_status("Cancellation requested; waiting for the local operation to stop."); }
            break;
        case Action::export_preview: export_preview(); break;
        case Action::replace_source:
            loaded_source_bytes_.reset();
            source_modified_ = true;
            source_->readonly(0);
            source_->activate();
            loading_source_ = true;
            source_->value("");
            loading_source_ = false;
            clear_report("Paste or type UTF-8 ICS text, then inspect it.");
            source_->take_focus();
            break;
        case Action::event_changed: render_event_selection(); break;
        case Action::finding_changed: render_finding_selection(); break;
        case Action::duplicate_changed: render_duplicate_selection(); break;
        case Action::event_previous: if (event_page_ > 0U) { --event_page_; render_events(); } break;
        case Action::event_next: if (has_more(event_page_, report_ ? report_->events.size() : 0U, kEventPageSize)) { ++event_page_; render_events(); } break;
        case Action::finding_previous: if (finding_page_ > 0U) { --finding_page_; render_findings(); } break;
        case Action::finding_next: if (has_more(finding_page_, report_ ? report_->findings.size() : 0U, kFindingPageSize)) { ++finding_page_; render_findings(); } break;
        case Action::duplicate_previous: if (duplicate_page_ > 0U) { --duplicate_page_; render_duplicates(); } break;
        case Action::duplicate_next: if (has_more(duplicate_page_, report_ ? report_->duplicate_groups.size() : 0U, kDuplicatePageSize)) { ++duplicate_page_; render_duplicates(); } break;
        case Action::source_edited:
            if (!loading_source_) {
                source_modified_ = true;
                loaded_source_bytes_.reset();
                source_->readonly(0);
                clear_report("Calendar text changed. Inspect again to refresh findings and preview.");
            }
            break;
        }
    }

    static bool has_more(std::size_t page, std::size_t count, std::size_t size) {
        return (page + 1U) * size < count;
    }

    void load_source() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Open local iCalendar file");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.filter("iCalendar files\t*.{ics,ical,ifb}\nAll files\t*");
        if (chooser.show() != 0 || chooser.filename() == nullptr) return;
        const std::filesystem::path path = std::filesystem::u8path(chooser.filename());
        if (utf8_path(path).size() > kMaximumPathBytes) { set_status("The selected path exceeds the UI limit."); return; }
        auto options = read_options();
        if (!options) return;
        const auto maximum = options->maximum_input_bytes;
        clear_report("Loading the selected local calendar...");
        launch("Reading the selected local calendar within the configured byte limit...",
            [path, maximum](std::stop_token cancellation) {
                Completion result;
                result.kind = CompletionKind::loaded;
                std::string error;
                auto input = read_bounded_file(path, maximum, cancellation, error);
                if (!input) { result.kind = CompletionKind::failed; result.status = std::move(error); return result; }
                result.source_is_binary = !valid_utf8_without_nul(*input);
                result.source = std::move(*input);
                result.status = "Loaded " + std::to_string(result.source.size()) + " bytes from the selected local calendar.";
                return result;
            });
    }

    void inspect() {
        if (busy_) return;
        auto options = read_options();
        if (!options) return;
        std::string input = active_input();
        if (input.empty()) { set_status("Choose a calendar file or paste ICS text before inspection."); return; }
        if (input.size() > options->maximum_input_bytes) {
            set_status("The current source is larger than the configured input byte limit."); return;
        }
        const auto effective_options = std::move(*options);
        clear_report("Inspecting the calendar locally...");
        launch("Checking encoding, components, events, dates, time zones, recurrence rules, and duplicates...",
            [input = std::move(input), effective_options](std::stop_token cancellation) mutable {
                Completion result;
                result.kind = CompletionKind::inspected;
                auto inspected = nudglet::diagnostics::repair_ics_calendar(input, effective_options, cancellation);
                if (const auto* error = std::get_if<nudglet::OperationError>(&inspected)) {
                    result.kind = CompletionKind::failed;
                    result.error = *error;
                    result.status = error->message;
                    return result;
                }
                result.report.emplace(std::get<IcsCalendarRepairReport>(std::move(inspected)));
                return result;
            });
    }

    void export_preview() {
        if (busy_ || !report_ || !report_->preview_available || report_->normalized_preview.empty()) {
            set_status("There is no complete normalized preview available to export."); return;
        }
        Fl_Native_File_Chooser chooser;
        chooser.title("Export normalized calendar as a new file");
        chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
        chooser.options(Fl_Native_File_Chooser::SAVEAS_CONFIRM);
        chooser.filter("iCalendar files\t*.ics\nAll files\t*");
        if (chooser.show() != 0 || chooser.filename() == nullptr) return;
        std::filesystem::path path = std::filesystem::u8path(chooser.filename());
        if (utf8_path(path).size() > kMaximumPathBytes) { set_status("The output path exceeds the UI limit."); return; }
        std::string extension = path.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (extension != ".ics" && extension != ".ical" && extension != ".ifb") path += ".ics";
        const std::string bytes = report_->normalized_preview;
        launch("Creating an exclusive new calendar file; any existing file is left untouched...",
            [path, bytes](std::stop_token cancellation) {
                Completion result;
                result.kind = CompletionKind::exported;
                std::string error;
                if (!write_new_file(path, bytes, cancellation, error)) {
                    result.kind = CompletionKind::failed;
                    result.status = std::move(error);
                    return result;
                }
                result.status = "Exported " + std::to_string(bytes.size()) + " normalized UTF-8 bytes to " + safe_display(utf8_path(path), 2048U) +
                                ". Source file and event semantics were not modified.";
                return result;
            });
    }

    void poll_completion() {
        std::optional<Completion> result;
        {
            std::lock_guard lock(completion_mutex_);
            if (completion_) { result.emplace(std::move(*completion_)); completion_.reset(); }
        }
        if (!result) return;
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (result->kind == CompletionKind::loaded) {
            loaded_source_bytes_ = std::move(result->source);
            source_modified_ = false;
            const bool binary = result->source_is_binary;
            loading_source_ = true;
            if (binary) {
                source_->value("[Local source retained as original bytes for BOM or explicit-encoding decoding. Use Replace with pasted text to enter a different calendar.]");
            } else {
                source_->value(safe_display(*loaded_source_bytes_, 1U << 20U).c_str());
            }
            source_->readonly(1);
            loading_source_ = false;
            clear_report(result->status);
            return;
        }
        if (result->kind == CompletionKind::inspected && result->report) {
            report_ = std::move(result->report);
            render_all();
            const auto& report = *report_;
            std::string summary = "Inspected " + std::to_string(report.input_bytes) + " bytes as " +
                safe_display(report.detected_encoding, 80U) + ": " + std::to_string(report.events.size()) + " events, " +
                std::to_string(report.findings.size()) + " findings, " + std::to_string(report.duplicate_groups.size()) + " duplicate groups.";
            if (report.input_was_converted) summary += " Source bytes were decoded to UTF-8 for the review preview.";
            if (!report.preview_available) summary += " Preview is unavailable because a configured limit was reached.";
            if (report.events_omitted != 0U || report.findings_omitted != 0U ||
                report.event_scan_truncated || report.duplicate_scan_truncated) {
                summary += " One or more configured scan limits were reached; see the report counts.";
            }
            set_status(summary);
            set_busy(false);
            if (report.preview_available && !report.normalized_preview.empty()) export_button_->activate();
            return;
        }
        set_status(result->status.empty() ? "The local operation did not complete." : result->status);
    }

    void render_all() { render_events(); render_findings(); render_duplicates(); render_preview(); }

    void render_events() {
        events_browser_->clear();
        if (!report_) { event_page_status_->copy_label("No events"); return; }
        const auto begin = std::min(event_page_ * kEventPageSize, report_->events.size());
        const auto end = std::min(begin + kEventPageSize, report_->events.size());
        for (std::size_t i = begin; i < end; ++i) events_browser_->add(event_label(report_->events[i]).c_str());
        events_browser_->value(end > begin ? 1 : 0);
        event_page_status_->copy_label(("Events " + (report_->events.empty() ? std::string("0") : std::to_string(begin + 1U)) +
            "–" + std::to_string(end) + " of " + std::to_string(report_->events.size()) +
            (report_->events_omitted != 0U ? " (additional events omitted by limit)" : "")).c_str());
        render_event_selection();
        set_page_buttons();
    }

    void render_event_selection() {
        if (!report_ || events_browser_->value() <= 0) return;
        const auto index = event_page_ * kEventPageSize + static_cast<std::size_t>(events_browser_->value() - 1);
        if (index < report_->events.size()) event_detail_->value(event_details(report_->events[index]).c_str());
    }

    void render_findings() {
        findings_browser_->clear();
        if (!report_) { finding_page_status_->copy_label("No findings"); return; }
        const auto begin = std::min(finding_page_ * kFindingPageSize, report_->findings.size());
        const auto end = std::min(begin + kFindingPageSize, report_->findings.size());
        for (std::size_t i = begin; i < end; ++i) findings_browser_->add(finding_label(report_->findings[i]).c_str());
        findings_browser_->value(end > begin ? 1 : 0);
        finding_page_status_->copy_label(("Findings " + (report_->findings.empty() ? std::string("0") : std::to_string(begin + 1U)) +
            "–" + std::to_string(end) + " of " + std::to_string(report_->findings.size()) +
            (report_->findings_omitted != 0U ? " (additional findings omitted by limit)" : "")).c_str());
        render_finding_selection();
        set_page_buttons();
    }

    void render_finding_selection() {
        if (!report_ || findings_browser_->value() <= 0) return;
        const auto index = finding_page_ * kFindingPageSize + static_cast<std::size_t>(findings_browser_->value() - 1);
        if (index < report_->findings.size()) finding_detail_->value(finding_detail(report_->findings[index]).c_str());
    }

    void render_duplicates() {
        duplicates_browser_->clear();
        if (!report_) { duplicate_page_status_->copy_label("No groups"); return; }
        const auto begin = std::min(duplicate_page_ * kDuplicatePageSize, report_->duplicate_groups.size());
        const auto end = std::min(begin + kDuplicatePageSize, report_->duplicate_groups.size());
        for (std::size_t i = begin; i < end; ++i) {
            const auto& group = report_->duplicate_groups[i];
            std::string label = "Group " + std::to_string(i + 1U) + " — events ";
            for (std::size_t j = 0U; j < group.event_indexes.size(); ++j) {
                if (j != 0U) label += ", ";
                label += std::to_string(group.event_indexes[j]);
                if (label.size() > 512U) { label += " ..."; break; }
            }
            duplicates_browser_->add(shorten_utf8(std::move(label), 180U).c_str());
        }
        duplicates_browser_->value(end > begin ? 1 : 0);
        duplicate_page_status_->copy_label(("Groups " + (report_->duplicate_groups.empty() ? std::string("0") : std::to_string(begin + 1U)) +
            "–" + std::to_string(end) + " of " + std::to_string(report_->duplicate_groups.size()) +
            (report_->duplicate_scan_truncated ? " (comparison limit reached)" : "")).c_str());
        render_duplicate_selection();
        set_page_buttons();
    }

    void render_duplicate_selection() {
        if (!report_ || duplicates_browser_->value() <= 0) return;
        const auto index = duplicate_page_ * kDuplicatePageSize + static_cast<std::size_t>(duplicates_browser_->value() - 1);
        if (index >= report_->duplicate_groups.size()) return;
        const auto& group = report_->duplicate_groups[index];
        std::string text = "Suggested duplicate group " + std::to_string(index + 1U) + "\n\n";
        for (const auto event_index : group.event_indexes) {
            if (text.size() > (16U << 10U) - 1024U) {
                append_bounded(text, "\nAdditional matching events omitted from this screen detail.\n", 16U << 10U);
                break;
            }
            append_bounded(text, "Event " + std::to_string(event_index) + "\n", 16U << 10U);
            if (event_index > 0U && event_index <= report_->events.size()) {
                const auto& event = report_->events[event_index - 1U];
                append_bounded(text, "Summary: " + safe_display(event.summary.empty() ? "(no summary)" : event.summary, 512U) + "\n", 16U << 10U);
                append_bounded(text, "Start: " + safe_display(event.start.empty() ? "(missing)" : event.start, 256U) + "\n", 16U << 10U);
                append_bounded(text, "End: " + safe_display(event.end.empty() ? "(not present)" : event.end, 256U) + "\n", 16U << 10U);
                append_bounded(text, "Recurrence: " + safe_display(event.recurrence_rule.empty() ? "(not present)" : event.recurrence_rule, 512U) + "\n\n", 16U << 10U);
            }
        }
        append_bounded(text, "\nThese candidates remain in the calendar. Review source semantics before making changes in another tool.", 16U << 10U);
        duplicate_detail_->value(text.c_str());
    }

    void render_preview() {
        if (!report_) return;
        if (!report_->preview_available) {
            preview_->value("A complete normalized preview is unavailable because a configured resource limit was reached. The source remains unchanged.");
            export_button_->deactivate();
            return;
        }
        if (report_->normalized_preview.size() <= kMaximumRenderedBytes) {
            preview_->value(report_->normalized_preview.c_str());
        } else {
            preview_->value(shorten_utf8(report_->normalized_preview, kMaximumRenderedBytes).c_str());
            set_status("The full preview is available for export; the on-screen preview is shortened to keep the interface responsive.");
        }
    }

    void set_page_buttons() {
        set_page_navigation(event_previous_, event_next_, event_page_, report_ ? report_->events.size() : 0U, kEventPageSize);
        set_page_navigation(finding_previous_, finding_next_, finding_page_, report_ ? report_->findings.size() : 0U, kFindingPageSize);
        set_page_navigation(duplicate_previous_, duplicate_next_, duplicate_page_, report_ ? report_->duplicate_groups.size() : 0U, kDuplicatePageSize);
    }

    static void set_page_navigation(Fl_Button* previous, Fl_Button* next, std::size_t page,
                                    std::size_t count, std::size_t size) {
        if (page > 0U) previous->activate(); else previous->deactivate();
        if ((page + 1U) * size < count) next->activate(); else next->deactivate();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Tabs* review_tabs_{};
    Fl_Button *open_button_{}, *inspect_button_{}, *cancel_button_{}, *export_button_{}, *replace_source_button_{};
    Fl_Box* status_{};
    Fl_Input *max_input_{}, *max_events_{}, *max_properties_{}, *max_lines_{}, *max_line_bytes_{},
             *max_findings_{}, *max_comparisons_{}, *max_preview_{}, *encoding_{};
    std::array<Fl_Input*, 8U> limit_inputs_{{max_input_, max_events_, max_properties_, max_lines_,
                                             max_line_bytes_, max_findings_, max_comparisons_, max_preview_}};
    Fl_Box* source_label_{};
    Fl_Multiline_Input* source_{};
    Fl_Hold_Browser *events_browser_{}, *findings_browser_{}, *duplicates_browser_{};
    Fl_Multiline_Input *event_detail_{}, *finding_detail_{}, *duplicate_detail_{}, *preview_{};
    Fl_Box *event_page_status_{}, *finding_page_status_{}, *duplicate_page_status_{};
    Fl_Button *event_previous_{}, *event_next_{}, *finding_previous_{}, *finding_next_{},
              *duplicate_previous_{}, *duplicate_next_{};
    std::array<ActionContext, 15U> contexts_{};
    std::optional<std::string> loaded_source_bytes_;
    bool source_modified_{};
    bool loading_source_{};
    bool busy_{};
    bool poll_scheduled_{};
    std::size_t event_page_{}, finding_page_{}, duplicate_page_{};
    std::optional<IcsCalendarRepairReport> report_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::jthread worker_;
};

IcsCalendarRepairWorkspace::IcsCalendarRepairWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

IcsCalendarRepairWorkspace::~IcsCalendarRepairWorkspace() = default;

} // namespace nudglet::desktop
