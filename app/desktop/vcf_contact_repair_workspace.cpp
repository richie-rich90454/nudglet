// SPDX-License-Identifier: GPL-3.0-only
#include "vcf_contact_repair_workspace.h"

#include "nudglet/diagnostics/vcf_contact_repair.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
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
#include <climits>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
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

using nudglet::diagnostics::VcfContactRepairOptions;
using nudglet::diagnostics::VcfContactRepairReport;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kContactPageSize = 40U;
constexpr std::size_t kMergePageSize = 30U;
constexpr std::size_t kFindingPageSize = 40U;
constexpr std::size_t kMaximumDisplayBytes = 1U << 20U;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;

enum class Action {
    load,
    analyze,
    cancel,
    save_normalized,
    save_merge,
    build_merged_book,
    save_merged_book,
    contact_changed,
    merge_changed,
    finding_changed,
    contact_previous,
    contact_next,
    merge_previous,
    merge_next,
    finding_previous,
    finding_next,
    source_edited,
    option_edited,
    normalized_preview_edited,
    merge_preview_edited,
    merged_book_preview_edited
};

enum class CompletionKind { loaded, analyzed, merged_book_ready, saved_normalized, saved_merge, saved_merged_book, failed };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    CompletionKind kind{CompletionKind::failed};
    std::string status;
    std::string source;
    std::string details;
    std::optional<VcfContactRepairReport> report;
    std::optional<nudglet::OperationError> error;
    bool has_source{};
};

[[nodiscard]] bool parse_size(const Fl_Input& input, std::size_t minimum,
                              std::size_t maximum, std::size_t& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::size_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed < minimum || parsed > maximum) {
        return false;
    }
    value = parsed;
    return true;
}

[[nodiscard]] std::string safe_display(std::string_view text, std::size_t maximum = 512U) {
    struct HiddenSequence { std::string_view bytes; std::string_view escaped; };
    static constexpr std::array<HiddenSequence, 20U> hidden_sequences{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xE2\x81\xA0", "\\u2060"}, {"\xEF\xBB\xBF", "\\uFEFF"},
        {"\xC2\xAD", "\\u00AD"}, {"\xCD\x8F", "\\u034F"},
        {"\xE2\x80\xA8", "\\u2028"}, {"\xE2\x80\xA9", "\\u2029"}
    }};
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string output;
    output.reserve(std::min(text.size(), maximum));
    bool clipped = false;
    for (std::size_t index = 0U; index < text.size();) {
        bool hidden = false;
        for (const auto& sequence : hidden_sequences) {
            if (sequence.bytes.size() <= text.size() - index &&
                text.substr(index, sequence.bytes.size()) == sequence.bytes) {
                if (sequence.escaped.size() > maximum - std::min(output.size(), maximum)) {
                    clipped = true;
                    index = text.size();
                    break;
                }
                output.append(sequence.escaped);
                index += sequence.bytes.size();
                hidden = true;
                break;
            }
        }
        if (index >= text.size()) break;
        if (hidden) continue;
        const auto byte = static_cast<unsigned char>(text[index]);
        if (byte == 0xc2U && index + 1U < text.size()) {
            const auto second = static_cast<unsigned char>(text[index + 1U]);
            if (second >= 0x80U && second <= 0x9fU) {
                if (output.size() + 6U > maximum) { clipped = true; break; }
                output.append("\\u00");
                output.push_back(hex[second >> 4U]);
                output.push_back(hex[second & 0x0fU]);
                index += 2U;
                continue;
            }
        }
        if (byte < 0x20U || byte == 0x7fU) {
            if (output.size() + 4U > maximum) { clipped = true; break; }
            output.append("\\x");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0fU]);
            ++index;
        } else {
            std::size_t sequence_size = 1U;
            if ((byte & 0xe0U) == 0xc0U) sequence_size = 2U;
            else if ((byte & 0xf0U) == 0xe0U) sequence_size = 3U;
            else if ((byte & 0xf8U) == 0xf0U) sequence_size = 4U;
            sequence_size = std::min(sequence_size, text.size() - index);
            if (sequence_size > maximum - std::min(output.size(), maximum)) { clipped = true; break; }
            output.append(text.substr(index, sequence_size));
            index += sequence_size;
        }
    }
    if ((clipped || output.size() < text.size()) && output.size() + 3U <= maximum) output.append("...");
    return output;
}

[[nodiscard]] std::string shorten_utf8(std::string text, std::size_t maximum) {
    if (text.size() <= maximum) return text;
    std::size_t end = maximum > 3U ? maximum - 3U : 0U;
    while (end > 0U && end < text.size() &&
           (static_cast<unsigned char>(text[end]) & 0xc0U) == 0x80U) {
        --end;
    }
    text.resize(end);
    text.append("...");
    return text;
}

void make_caption(int x, int y, int width, const char* label) {
    auto* caption = new Fl_Box(x, y, width, 20, label);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(12);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label,
                                     bool primary = false) {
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

[[nodiscard]] std::optional<std::string> read_bounded_file(const std::filesystem::path& path,
                                                            std::size_t maximum_bytes,
                                                            std::stop_token cancellation,
                                                            std::string& error) {
    std::error_code fs_error;
    const auto size = std::filesystem::file_size(path, fs_error);
    if (fs_error) {
        error = "The selected local file could not be inspected.";
        return std::nullopt;
    }
    if (size > maximum_bytes || size > nudglet::diagnostics::kVcfContactRepairHardMaximumInputBytes) {
        error = "The selected file exceeds the configured input byte limit.";
        return std::nullopt;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        error = "The selected local file could not be opened for reading.";
        return std::nullopt;
    }
    std::string contents;
    contents.reserve(static_cast<std::size_t>(size));
    std::array<char, 64U << 10U> buffer{};
    while (input) {
        if (cancellation.stop_requested()) {
            error = "Loading was cancelled. No file was changed.";
            return std::nullopt;
        }
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count > 0) {
            const auto bytes = static_cast<std::size_t>(count);
            if (bytes > maximum_bytes - std::min(contents.size(), maximum_bytes)) {
                error = "The selected file grew beyond the configured input byte limit while it was being read.";
                return std::nullopt;
            }
            contents.append(buffer.data(), bytes);
        }
    }
    if (!input.eof()) {
        error = "The selected local file could not be read completely.";
        return std::nullopt;
    }
    if (contents.size() != static_cast<std::size_t>(size)) {
        error = "The selected file changed size while it was being read; load it again before reviewing.";
        return std::nullopt;
    }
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
        error = errno == EEXIST ? "That file already exists. Choose a new filename; existing files are never overwritten."
                                : "A new output file could not be created.";
        return false;
    }
    std::size_t offset = 0U;
    bool succeeded = true;
    while (offset < contents.size()) {
        if (cancellation.stop_requested()) {
            error = "Saving was cancelled. The incomplete new file will be removed where possible.";
            succeeded = false;
            break;
        }
        const auto amount = std::min<std::size_t>(contents.size() - offset,
                                                  static_cast<std::size_t>(INT_MAX));
#if defined(_WIN32)
        const int written = _write(descriptor, contents.data() + offset,
                                   static_cast<unsigned int>(amount));
#else
        const auto written = ::write(descriptor, contents.data() + offset, amount);
#endif
        if (written < 0) {
            if (errno == EINTR) continue;
            error = "The output could not be written completely.";
            succeeded = false;
            break;
        }
        if (written == 0) {
            error = "The output stopped before all bytes were written.";
            succeeded = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
#if defined(_WIN32)
    if (_close(descriptor) != 0) succeeded = false;
#else
    if (::close(descriptor) != 0) succeeded = false;
#endif
    if (succeeded) return true;
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    if (error.empty()) error = "The new output file could not be finalized.";
    return false;
}

[[nodiscard]] std::string contact_label(const nudglet::diagnostics::VcfContactReview& contact) {
    std::string label = "#" + std::to_string(contact.index) + "  ";
    label += contact.formatted_name.empty() ? "(no formatted name)" : safe_display(contact.formatted_name, 112U);
    if (!contact.version.empty()) label += "  · v" + safe_display(contact.version, 12U);
    if (!contact.structurally_valid) label += "  · review required";
    return shorten_utf8(std::move(label), 200U);
}

[[nodiscard]] std::string finding_label(const nudglet::diagnostics::VcfRepairFinding& finding,
                                        std::size_t sequence_number) {
    std::string label = "#" + std::to_string(sequence_number) + "  [";
    label += nudglet::diagnostics::to_string(finding.severity);
    label += "] ";
    label += nudglet::diagnostics::to_string(finding.kind);
    if (finding.contact_index != 0U) label += "  · contact " + std::to_string(finding.contact_index);
    if (!finding.property_name.empty()) label += "  · " + finding.property_name;
    return shorten_utf8(std::move(label), 220U);
}

[[nodiscard]] std::string contact_detail(const nudglet::diagnostics::VcfContactReview& contact) {
    std::string detail = "Contact " + std::to_string(contact.index) + " of the source\nVersion: " +
        (contact.version.empty() ? "not declared" : safe_display(contact.version, 64U)) +
        "\nFormatted name: " + (contact.formatted_name.empty()
            ? "not provided" : safe_display(contact.formatted_name, 1024U)) +
        "\nUID: " + (contact.uid.empty() ? "not provided" : safe_display(contact.uid, 1024U)) +
        "\nStructure: " + (contact.structurally_valid ? "no blocking structural issue was reported"
                                                       : "one or more values were excluded from safe preview output") +
        "\n\nProperties in source order:\n";
    bool truncated = false;
    for (std::size_t index = 0U; index < contact.properties.size(); ++index) {
        const auto& property = contact.properties[index];
        std::string line = std::to_string(index + 1U) + ". ";
        if (!property.group.empty()) line += safe_display(property.group, 64U) + ".";
        line += property.name;
        for (const auto& parameter : property.parameters) {
            line += ";" + parameter.first + "=" + safe_display(parameter.second, 160U);
        }
        line += ":";
        if (property.value_is_binary) line += " [opaque binary value retained as encoded text]";
        else line += safe_display(property.value, 2048U);
        line.push_back('\n');
        if (line.size() > kMaximumDisplayBytes - std::min(detail.size(), kMaximumDisplayBytes)) {
            truncated = true;
            break;
        }
        detail.append(line);
    }
    if (truncated) detail.append("\n[Property detail display reached its 1 MiB cap.]\n");
    return detail;
}

[[nodiscard]] std::string finding_detail(const nudglet::diagnostics::VcfRepairFinding& finding,
                                         std::size_t index) {
    std::string detail = "Finding " + std::to_string(index + 1U) + "\nSeverity: ";
    detail += nudglet::diagnostics::to_string(finding.severity);
    detail += "\nType: ";
    detail += nudglet::diagnostics::to_string(finding.kind);
    if (finding.contact_index != 0U) detail += "\nContact: " + std::to_string(finding.contact_index);
    if (finding.property_index != 0U) detail += "\nProperty position: " + std::to_string(finding.property_index);
    if (!finding.property_name.empty()) detail += "\nProperty: " + safe_display(finding.property_name, 128U);
    detail += "\n\n" + safe_display(finding.explanation, 2048U);
    detail += "\n\nFinding text omits contact values to reduce accidental disclosure.";
    return detail;
}

[[nodiscard]] bool build_merged_address_book(const VcfContactRepairReport& report,
                                             std::size_t maximum_output_bytes,
                                             std::stop_token cancellation,
                                             std::string& output, std::string& details,
                                             std::string& error) {
    if (!report.preview_available || report.normalized_preview.empty()) {
        error = "A complete normalized contact set is not available.";
        return false;
    }
    if (report.duplicate_scan_truncated) {
        error = "The duplicate comparison cap was reached. A complete deduplicated address book cannot be offered from a partial scan.";
        return false;
    }
    const std::string_view normalized = report.normalized_preview;
    static constexpr std::string_view begin_line = "BEGIN:VCARD\r\n";
    static constexpr std::string_view end_line = "END:VCARD\r\n";
    std::vector<std::string_view> cards;
    cards.reserve(report.contacts.size());
    std::size_t cursor = 0U;
    while (cursor < normalized.size()) {
        if (cancellation.stop_requested()) {
            error = "Building the merged address-book preview was cancelled.";
            return false;
        }
        if (normalized.substr(cursor, begin_line.size()) != begin_line) {
            error = "The normalized source could not be split into complete vCard records.";
            return false;
        }
        const std::size_t end = normalized.find(end_line, cursor + begin_line.size());
        if (end == std::string_view::npos) {
            error = "The normalized source contains a contact without a complete ending.";
            return false;
        }
        const std::size_t after = end + end_line.size();
        cards.push_back(normalized.substr(cursor, after - cursor));
        cursor = after;
        if (cards.size() > report.contacts.size()) {
            error = "The normalized source has more records than the contact review.";
            return false;
        }
    }
    if (cards.size() != report.contacts.size()) {
        error = "The normalized source and contact review do not contain the same number of records.";
        return false;
    }

    std::vector<const nudglet::diagnostics::VcfMergeSuggestion*> survivor_suggestions(cards.size(), nullptr);
    std::vector<bool> omitted(cards.size(), false);
    for (std::size_t group_index = 0U; group_index < report.merge_suggestions.size(); ++group_index) {
        if ((group_index & 0xffU) == 0U && cancellation.stop_requested()) {
            error = "Building the merged address-book preview was cancelled.";
            return false;
        }
        const auto& suggestion = report.merge_suggestions[group_index];
        if (suggestion.survivor_contact_index == 0U || suggestion.survivor_contact_index > cards.size()) {
            error = "A merge suggestion referenced a contact outside the complete preview.";
            return false;
        }
        const std::size_t survivor = suggestion.survivor_contact_index - 1U;
        if (survivor_suggestions[survivor] != nullptr || omitted[survivor]) {
            error = "The merge suggestions overlap, so they cannot be safely combined into one address book.";
            return false;
        }
        if (suggestion.merged_preview.size() < begin_line.size() + end_line.size() ||
            suggestion.merged_preview.substr(0U, begin_line.size()) != begin_line ||
            suggestion.merged_preview.substr(suggestion.merged_preview.size() - end_line.size()) != end_line) {
            error = "A merge suggestion does not contain one complete vCard candidate.";
            return false;
        }
        survivor_suggestions[survivor] = &suggestion;
        for (const auto duplicate_index : suggestion.duplicate_contact_indexes) {
            if (duplicate_index == 0U || duplicate_index > cards.size()) {
                error = "A merge suggestion referenced a duplicate outside the complete preview.";
                return false;
            }
            const std::size_t duplicate = duplicate_index - 1U;
            if (duplicate == survivor || omitted[duplicate] || survivor_suggestions[duplicate] != nullptr) {
                error = "The merge suggestions contain overlapping contacts and cannot be combined safely.";
                return false;
            }
            omitted[duplicate] = true;
        }
    }

    output.clear();
    output.reserve(std::min(maximum_output_bytes, normalized.size()));
    for (std::size_t index = 0U; index < cards.size(); ++index) {
        if ((index & 0xffU) == 0U && cancellation.stop_requested()) {
            error = "Building the merged address-book preview was cancelled.";
            output.clear();
            return false;
        }
        if (omitted[index]) continue;
        const std::string_view selected = survivor_suggestions[index] == nullptr
            ? cards[index] : std::string_view(survivor_suggestions[index]->merged_preview);
        if (selected.size() > maximum_output_bytes - std::min(output.size(), maximum_output_bytes)) {
            error = "The combined address-book preview exceeds the configured output limit.";
            output.clear();
            return false;
        }
        output.append(selected);
    }

    details = "Deduplicated address-book draft\n" + std::to_string(cards.size()) + " source contacts; " +
        std::to_string(report.merge_suggestions.size()) + " merge group(s); " +
        std::to_string(std::count(omitted.begin(), omitted.end(), true)) + " duplicate contact(s) omitted.\n\n";
    bool details_truncated = false;
    auto append_detail = [&](std::string_view text) {
        constexpr std::size_t maximum_details = 512U << 10U;
        if (text.size() > maximum_details - std::min(details.size(), maximum_details)) {
            constexpr std::string_view marker = "\n[Additional group details hidden at the 512 KiB display limit.]\n";
            if (marker.size() <= maximum_details - std::min(details.size(), maximum_details)) details.append(marker);
            details_truncated = true;
            return false;
        }
        details.append(text);
        return true;
    };
    for (std::size_t group_index = 0U; group_index < report.merge_suggestions.size() && !details_truncated; ++group_index) {
        if ((group_index & 0xffU) == 0U && cancellation.stop_requested()) {
            error = "Building the merged address-book preview was cancelled.";
            output.clear();
            details.clear();
            return false;
        }
        const auto& suggestion = report.merge_suggestions[group_index];
        if (!append_detail("Group " + std::to_string(group_index + 1U) + " · survivor #" +
                           std::to_string(suggestion.survivor_contact_index) + " · duplicates")) break;
        for (const auto duplicate : suggestion.duplicate_contact_indexes) {
            if (!append_detail(" #" + std::to_string(duplicate))) break;
        }
        if (details_truncated) break;
        if (!append_detail("\n  Copy: ")) break;
        if (suggestion.fields_to_copy.empty() && !append_detail("none")) break;
        for (std::size_t field = 0U; field < suggestion.fields_to_copy.size(); ++field) {
            if (field != 0U && !append_detail(", ")) break;
            if (!append_detail(suggestion.fields_to_copy[field])) break;
        }
        if (details_truncated || !append_detail("\n  Conflicts excluded: ")) break;
        if (suggestion.conflicting_fields.empty() && !append_detail("none")) break;
        for (std::size_t field = 0U; field < suggestion.conflicting_fields.size(); ++field) {
            if (field != 0U && !append_detail(", ")) break;
            if (!append_detail(suggestion.conflicting_fields[field])) break;
        }
        if (details_truncated || !append_detail("\n\n")) break;
    }
    return true;
}

} // namespace

class VcfContactRepairWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) { build_page(); }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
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
        self->poll_scheduled_ = false;
        self->poll_completion();
        if (self->busy_) self->schedule_poll();
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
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
        page_ = new Fl_Group(x, y, width, height, "VCF Contact Repair & Deduplicator");
        page_->begin();
        auto* intro = new Fl_Box(left, y + 30, full, 42,
            "Inspect and normalize local vCard 2.1, 3.0, and 4.0 files. Duplicate groups are suggestions only; nothing is merged or changed unless you review and save a new file. Raw previews preserve invisible Unicode formatting controls; property details escape common direction controls.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        open_button_ = make_button(left, y + 76, 150, "Open local VCF...");
        analyze_button_ = make_button(left + 160, y + 76, 168, "Inspect and preview", true);
        cancel_button_ = make_button(left + 338, y + 76, 92, "Cancel");
        cancel_button_->deactivate();
        save_normalized_button_ = make_button(left + 440, y + 76, 182, "Save normalized as new...");
        save_merge_button_ = make_button(left + 632, y + 76, 176, "Build deduplicated book", true);
        save_normalized_button_->deactivate();
        save_merge_button_->deactivate();
        status_ = new Fl_Box(left, y + 110, full, 28,
                             "Ready. Input and contact data stay on this device; no external service is used.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        const int option_y1 = y + 141;
        const int option_y2 = y + 172;
        make_option("Input bytes", maximum_input_, left, option_y1, full / 4 - 4,
                    std::to_string(VcfContactRepairOptions{}.maximum_input_bytes));
        make_option("Contacts", maximum_contacts_, left + full / 4, option_y1, full / 4 - 4,
                    std::to_string(VcfContactRepairOptions{}.maximum_contacts));
        make_option("Properties/card", maximum_properties_, left + full / 2, option_y1, full / 4 - 4,
                    std::to_string(VcfContactRepairOptions{}.maximum_properties_per_contact));
        make_option("Line bytes", maximum_line_bytes_, left + 3 * full / 4, option_y1,
                    full / 4 - 4, std::to_string(VcfContactRepairOptions{}.maximum_physical_line_bytes));
        make_option("Lines", maximum_lines_, left, option_y2, full / 4 - 4,
                    std::to_string(VcfContactRepairOptions{}.maximum_lines));
        make_option("Findings", maximum_findings_, left + full / 4, option_y2, full / 4 - 4,
                    std::to_string(VcfContactRepairOptions{}.maximum_findings));
        make_option("Comparisons", maximum_comparisons_, left + full / 2, option_y2,
                    full / 4 - 4, std::to_string(VcfContactRepairOptions{}.maximum_duplicate_comparisons));
        make_option("Preview bytes", maximum_preview_bytes_, left + 3 * full / 4, option_y2,
                    full / 4 - 4, std::to_string(VcfContactRepairOptions{}.maximum_preview_bytes));

        normalize_email_ = new Fl_Check_Button(left, y + 204, 194, 22, "Normalize email addresses");
        normalize_email_->value(1);
        normalize_email_->labelsize(11);
        normalize_email_->when(FL_WHEN_CHANGED);
        normalize_phone_ = new Fl_Check_Button(left + 204, y + 204, 194, 22, "Normalize phone formatting");
        normalize_phone_->value(1);
        normalize_phone_->labelsize(11);
        normalize_phone_->when(FL_WHEN_CHANGED);

        make_caption(left, y + 229, full, "Editable source — analyze the current text to create fresh review results");
        source_ = make_text_area(left, y + 250, full, 128,
                                 nudglet::diagnostics::kVcfContactRepairHardMaximumInputBytes);
        source_->when(FL_WHEN_CHANGED);

        review_tabs_ = new Fl_Tabs(left, y + 386, full, std::max(120, height - 405));
        review_tabs_->begin();
        build_preview_page(left, y + 386, full, std::max(120, height - 405));
        build_contacts_page(left, y + 386, full, std::max(120, height - 405));
        build_merges_page(left, y + 386, full, std::max(120, height - 405));
        build_findings_page(left, y + 386, full, std::max(120, height - 405));
        build_merged_book_page(left, y + 386, full, std::max(120, height - 405));
        review_tabs_->end();
        page_->end();
        parent_tabs_->end();

        bind(open_button_, Action::load, 0U);
        bind(analyze_button_, Action::analyze, 1U);
        bind(cancel_button_, Action::cancel, 2U);
        bind(save_normalized_button_, Action::save_normalized, 3U);
        bind(save_merge_button_, Action::build_merged_book, 4U);
        bind(contacts_browser_, Action::contact_changed, 5U);
        bind(merges_browser_, Action::merge_changed, 6U);
        bind(findings_browser_, Action::finding_changed, 7U);
        bind(contact_previous_, Action::contact_previous, 8U);
        bind(contact_next_, Action::contact_next, 9U);
        bind(merge_previous_, Action::merge_previous, 10U);
        bind(merge_next_, Action::merge_next, 11U);
        bind(finding_previous_, Action::finding_previous, 12U);
        bind(finding_next_, Action::finding_next, 13U);
        bind(source_, Action::source_edited, 14U);
        for (std::size_t index = 0U; index < option_inputs_.size(); ++index) {
            bind(option_inputs_[index], Action::option_edited, 15U + index);
        }
        bind(normalize_email_, Action::option_edited, 23U);
        bind(normalize_phone_, Action::option_edited, 24U);
        bind(normalized_preview_, Action::normalized_preview_edited, 25U);
        bind(merge_preview_, Action::merge_preview_edited, 26U);
        bind(save_merge_contact_button_, Action::save_merge, 27U);
        bind(save_merged_book_button_, Action::save_merged_book, 28U);
        bind(merged_book_preview_, Action::merged_book_preview_edited, 29U);
    }

    void make_option(const char* label, Fl_Input*& input, int x, int y, int width,
                     const std::string& initial) {
        const int label_width = std::clamp(width / 2, 78, 112);
        auto* caption = new Fl_Box(x, y, label_width, 25, label);
        caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        caption->labelsize(10);
        input = new Fl_Input(x + label_width, y, std::max(44, width - label_width), 25);
        input->value(initial.c_str());
        input->maximum_size(12);
        input->textsize(11);
        input->when(FL_WHEN_CHANGED);
        option_inputs_[option_input_count_++] = input;
    }

    void build_contacts_page(int x, int y, int width, int height) {
        auto* page = new Fl_Group(x, y, width, height, "Contacts");
        page->begin();
        make_caption(x + 12, y + 36, width - 24, "Parsed contacts — review names and every retained property");
        contacts_browser_ = new Fl_Hold_Browser(x + 12, y + 60, std::max(180, width / 3 - 18),
                                                std::max(80, height - 111));
        contacts_browser_->textsize(11);
        contact_detail_ = make_text_area(x + width / 3, y + 60,
                                         std::max(100, width - width / 3 - 12),
                                         std::max(80, height - 111), kMaximumDisplayBytes, true);
        contact_detail_->value("Run inspection to review contacts. Property values appear only in this local workspace.");
        contact_page_status_ = new Fl_Box(x + 12, y + height - 44, std::max(180, width / 3 - 18),
                                          26, "No contacts");
        contact_page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        contact_previous_ = make_button(x + width / 3 + 8, y + height - 45, 84, "Previous");
        contact_next_ = make_button(x + width / 3 + 100, y + height - 45, 84, "Next");
        contact_previous_->deactivate();
        contact_next_->deactivate();
        page->end();
    }

    void build_preview_page(int x, int y, int width, int height) {
        auto* page = new Fl_Group(x, y, width, height, "Normalized preview");
        page->begin();
        make_caption(x + 12, y + 36, width - 24,
                     "Editable normalized multi-contact preview — changes are saved only to an explicitly chosen new file");
        normalized_preview_ = make_text_area(x + 12, y + 60, width - 24,
                                             std::max(80, height - 74),
                                             nudglet::diagnostics::kVcfContactRepairHardMaximumPreviewBytes);
        normalized_preview_->when(FL_WHEN_CHANGED);
        normalized_preview_->value("Run inspection to create a complete normalized vCard preview.");
        normalized_preview_->deactivate();
        page->end();
    }

    void build_merges_page(int x, int y, int width, int height) {
        auto* page = new Fl_Group(x, y, width, height, "Merge review");
        page->begin();
        make_caption(x + 12, y + 36, width - 24,
                     "Suggestions are conservative candidates; conflicts are excluded from each merged draft");
        merges_browser_ = new Fl_Hold_Browser(x + 12, y + 60,
                                             std::max(180, width / 3 - 18),
                                             std::max(80, height - 111));
        merges_browser_->textsize(11);
        make_caption(x + width / 3, y + 36, std::max(100, width - width / 3 - 12),
                     "Selected suggestion — duplicate indexes and field decisions");
        merge_metadata_ = make_text_area(x + width / 3, y + 58,
                                         std::max(100, width - width / 3 - 12), 78,
                                         512U << 10U, true);
        merge_metadata_->value("Select a group to see its complete contact list and merge decisions.");
        make_caption(x + width / 3, y + 139, std::max(100, width - width / 3 - 12),
                     "Editable single-contact draft — changes save only to a new .vcf file");
        merge_preview_ = make_text_area(x + width / 3, y + 160,
                                        std::max(100, width - width / 3 - 12),
                                        std::max(70, height - 215),
                                        nudglet::diagnostics::kVcfContactRepairHardMaximumPreviewBytes);
        merge_preview_->when(FL_WHEN_CHANGED);
        merge_preview_->value("Select a duplicate group to review its suggested merged contact.");
        merge_preview_->deactivate();
        merge_page_status_ = new Fl_Box(x + 12, y + height - 44, std::max(180, width / 3 - 18),
                                        26, "No merge suggestions");
        merge_page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        merge_previous_ = make_button(x + width / 3 + 8, y + height - 45, 84, "Previous");
        merge_next_ = make_button(x + width / 3 + 100, y + height - 45, 84, "Next");
        save_merge_contact_button_ = make_button(x + width / 3 + 194, y + height - 45, 190,
                                                 "Save merged contact as new...");
        save_merge_contact_button_->deactivate();
        merge_previous_->deactivate();
        merge_next_->deactivate();
        page->end();
    }

    void build_findings_page(int x, int y, int width, int height) {
        auto* page = new Fl_Group(x, y, width, height, "Findings");
        page->begin();
        make_caption(x + 12, y + 36, width - 24,
                     "Diagnostics identify issue type and property position; finding text never includes contact values");
        findings_browser_ = new Fl_Hold_Browser(x + 12, y + 60,
                                                std::max(240, width / 2 - 18),
                                                std::max(80, height - 111));
        findings_browser_->textsize(11);
        finding_detail_ = make_text_area(x + width / 2, y + 60,
                                         std::max(100, width - width / 2 - 12),
                                         std::max(80, height - 111), 16U << 10U, true);
        finding_detail_->value("No findings are available until inspection completes.");
        finding_page_status_ = new Fl_Box(x + 12, y + height - 44, std::max(240, width / 2 - 18),
                                           26, "No findings");
        finding_page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        finding_previous_ = make_button(x + width / 2 + 8, y + height - 45, 84, "Previous");
        finding_next_ = make_button(x + width / 2 + 100, y + height - 45, 84, "Next");
        finding_previous_->deactivate();
        finding_next_->deactivate();
        page->end();
    }

    void build_merged_book_page(int x, int y, int width, int height) {
        auto* page = new Fl_Group(x, y, width, height, "Deduplicated book");
        page->begin();
        make_caption(x + 12, y + 36, width - 24,
                     "Editable full-book draft applying every listed merge group. Inspect the group decisions before saving.");
        merged_book_summary_ = make_text_area(x + 12, y + 58, width - 24, 92, 512U << 10U, true);
        merged_book_summary_->value("Select Build deduplicated book to combine all complete merge suggestions.");
        make_caption(x + 12, y + 153, width - 24,
                     "The source book remains unchanged. This candidate is written only to a new local file.");
        merged_book_preview_ = make_text_area(x + 12, y + 175, width - 24,
                                              std::max(70, height - 224),
                                              nudglet::diagnostics::kVcfContactRepairHardMaximumPreviewBytes);
        merged_book_preview_->when(FL_WHEN_CHANGED);
        merged_book_preview_->value("No deduplicated address-book preview has been built.");
        merged_book_preview_->deactivate();
        save_merged_book_button_ = make_button(x + width - 234, y + height - 45, 220,
                                               "Save deduplicated book as new...");
        save_merged_book_button_->deactivate();
        page->end();
    }

    [[nodiscard]] std::optional<VcfContactRepairOptions> read_options() {
        VcfContactRepairOptions options;
        const std::array<std::pair<Fl_Input*, std::pair<std::size_t, std::size_t>>, 8U> fields{{
            {maximum_input_, {1U, nudglet::diagnostics::kVcfContactRepairHardMaximumInputBytes}},
            {maximum_contacts_, {1U, nudglet::diagnostics::kVcfContactRepairHardMaximumContacts}},
            {maximum_properties_, {1U, nudglet::diagnostics::kVcfContactRepairHardMaximumPropertiesPerContact}},
            {maximum_line_bytes_, {1U, nudglet::diagnostics::kVcfContactRepairHardMaximumPhysicalLineBytes}},
            {maximum_lines_, {1U, nudglet::diagnostics::kVcfContactRepairHardMaximumLines}},
            {maximum_findings_, {1U, nudglet::diagnostics::kVcfContactRepairHardMaximumFindings}},
            {maximum_comparisons_, {1U, nudglet::diagnostics::kVcfContactRepairHardMaximumComparisons}},
            {maximum_preview_bytes_, {1U, nudglet::diagnostics::kVcfContactRepairHardMaximumPreviewBytes}}
        }};
        std::array<std::size_t, 8U> values{};
        for (std::size_t index = 0U; index < fields.size(); ++index) {
            if (!parse_size(*fields[index].first, fields[index].second.first,
                            fields[index].second.second, values[index])) {
                set_status("Every resource limit must be a whole number within the hard maximum shown by the core.");
                return std::nullopt;
            }
        }
        options.maximum_input_bytes = values[0];
        options.maximum_contacts = values[1];
        options.maximum_properties_per_contact = values[2];
        options.maximum_physical_line_bytes = values[3];
        options.maximum_lines = values[4];
        options.maximum_findings = values[5];
        options.maximum_duplicate_comparisons = values[6];
        options.maximum_preview_bytes = values[7];
        options.normalize_email_addresses = normalize_email_->value() != 0;
        options.normalize_phone_numbers = normalize_phone_->value() != 0;
        return options;
    }

    [[nodiscard]] std::string source_text() const {
        const char* raw = source_->value();
        return raw == nullptr ? std::string{} : std::string(raw);
    }

    void set_status(std::string_view text) { status_->copy_label(std::string(text).c_str()); }

    void set_preview_value(Fl_Multiline_Input* widget, std::string_view value, bool& edited) {
        const bool was_updating = updating_previews_;
        updating_previews_ = true;
        const std::string copy(value);
        widget->value(copy.c_str());
        edited = false;
        updating_previews_ = was_updating;
    }

    void clear_report(std::string_view reason) {
        report_.reset();
        report_rendered_ = false;
        selected_merge_.reset();
        contact_page_ = merge_page_ = finding_page_ = 0U;
        set_preview_value(normalized_preview_, "", normalized_preview_edited_);
        set_preview_value(merge_preview_, "Select a duplicate group after running inspection.", merge_preview_edited_);
        merge_metadata_->value("Select a group to see its complete contact list and merge decisions.");
        merged_book_available_ = false;
        building_merged_book_ = false;
        set_preview_value(merged_book_preview_, "No deduplicated address-book preview has been built.", merged_book_preview_edited_);
        merged_book_summary_->value("Select Build deduplicated book to combine all complete merge suggestions.");
        contacts_browser_->clear();
        merges_browser_->clear();
        findings_browser_->clear();
        contact_detail_->value("Run inspection to review contacts. Property values appear only in this local workspace.");
        finding_detail_->value("No findings are available until inspection completes.");
        contact_page_status_->copy_label("No contacts");
        merge_page_status_->copy_label("No merge suggestions");
        finding_page_status_->copy_label("No findings");
        save_normalized_button_->deactivate();
        save_merge_button_->deactivate();
        save_merge_contact_button_->deactivate();
        save_merged_book_button_->deactivate();
        normalized_preview_->deactivate();
        merge_preview_->deactivate();
        merged_book_preview_->deactivate();
        set_page_buttons();
        if (!reason.empty()) set_status(reason);
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy) {
            open_button_->deactivate();
            analyze_button_->deactivate();
            source_->deactivate();
            for (auto* input : option_inputs_) input->deactivate();
            normalize_email_->deactivate();
            normalize_phone_->deactivate();
            save_normalized_button_->deactivate();
            save_merge_button_->deactivate();
            save_merge_contact_button_->deactivate();
            save_merged_book_button_->deactivate();
            normalized_preview_->deactivate();
            merge_preview_->deactivate();
            merged_book_preview_->deactivate();
            contacts_browser_->deactivate();
            merges_browser_->deactivate();
            findings_browser_->deactivate();
            contact_previous_->deactivate(); contact_next_->deactivate();
            merge_previous_->deactivate(); merge_next_->deactivate();
            finding_previous_->deactivate(); finding_next_->deactivate();
            cancel_button_->activate();
        } else {
            open_button_->activate();
            analyze_button_->activate();
            source_->activate();
            for (auto* input : option_inputs_) input->activate();
            normalize_email_->activate();
            normalize_phone_->activate();
            cancel_button_->deactivate();
            contacts_browser_->activate();
            merges_browser_->activate();
            findings_browser_->activate();
            set_page_buttons();
            normalized_preview_->deactivate();
            merge_preview_->deactivate();
            merged_book_preview_->deactivate();
            if (report_ && report_->preview_available) {
                normalized_preview_->activate();
            }
            if (report_ && selected_merge_) merge_preview_->activate();
            if (merged_book_available_) merged_book_preview_->activate();
            if (report_ && report_->preview_available && !report_->normalized_preview.empty()) {
                save_normalized_button_->activate();
            }
            if (report_ && report_->preview_available && !report_->duplicate_scan_truncated &&
                !report_->merge_suggestions.empty()) save_merge_button_->activate();
            if (report_ && selected_merge_) save_merge_contact_button_->activate();
            if (merged_book_available_) save_merged_book_button_->activate();
        }
    }

    template <typename Job>
    void launch(std::string running_status, Job&& job) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        set_busy(true);
        set_status(running_status);
        try {
            worker_ = std::jthread([this, token, work = std::forward<Job>(job)](std::stop_token thread_stop) mutable {
                Completion result;
                try {
                    result = work(token, thread_stop);
                } catch (const std::exception&) {
                    result.kind = CompletionKind::failed;
                    result.status = "The local VCF operation stopped after an internal processing error.";
                } catch (...) {
                    result.kind = CompletionKind::failed;
                    result.status = "The local VCF operation stopped after an internal processing error.";
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    result = Completion{};
                    result.status = "The operation was cancelled. No source file was changed.";
                }
                {
                    std::lock_guard lock(completion_mutex_);
                    completion_ = std::move(result);
                }
            });
            schedule_poll();
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local worker could not be started. The selected source remains unchanged.");
        }
    }

    void choose_and_load() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Open a local vCard file for repair and review");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.filter("vCard files\t*.vcf\nAll files\t*");
        chooser.options(0);
        const int result = chooser.show();
        if (result != 0) {
            if (chooser.error() != 0) set_status("The local file picker could not open.");
            return;
        }
        const char* raw = chooser.filename();
        if (raw == nullptr || raw[0] == '\0') return;
        const std::string path_text(raw);
        if (path_text.size() > kMaximumPathBytes) {
            set_status("The selected local path exceeds the 16 KiB path limit.");
            return;
        }
        const auto options = read_options();
        if (!options) return;
        std::filesystem::path path;
        try {
            path = std::filesystem::u8path(path_text);
        } catch (const std::exception&) {
            set_status("The selected path could not be represented for local file access.");
            return;
        }
        clear_report("Loading a bounded local file. The source is read-only.");
        const auto maximum_input_bytes = options->maximum_input_bytes;
        const auto load_options = *options;
        launch("Loading the selected vCard locally…", [path, maximum_input_bytes, load_options](std::stop_token token, std::stop_token) {
            std::string error;
            const auto bytes = read_bounded_file(path, maximum_input_bytes, token, error);
            Completion result;
            if (!bytes) {
                result.status = std::move(error);
                return result;
            }
            const bool utf16_bom = bytes->size() >= 2U &&
                ((static_cast<unsigned char>((*bytes)[0]) == 0xffU &&
                  static_cast<unsigned char>((*bytes)[1]) == 0xfeU) ||
                 (static_cast<unsigned char>((*bytes)[0]) == 0xfeU &&
                  static_cast<unsigned char>((*bytes)[1]) == 0xffU));
            if (utf16_bom || bytes->find('\0') != std::string::npos) {
                if (!utf16_bom) {
                    result.status = "The selected file contains binary NUL bytes and cannot be displayed as editable vCard text.";
                    return result;
                }
                auto converted = nudglet::diagnostics::repair_vcf_contacts(*bytes, load_options, token);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&converted)) {
                    result.status = "The UTF-16 vCard could not be reviewed (" +
                        std::string(nudglet::to_string(failure->code)) + "): " + failure->message;
                    return result;
                }
                result.kind = CompletionKind::analyzed;
                result.report.emplace(std::get<VcfContactRepairReport>(std::move(converted)));
                result.has_source = true;
                if (result.report->preview_available &&
                    result.report->normalized_preview.size() <= nudglet::diagnostics::kVcfContactRepairHardMaximumInputBytes) {
                    result.source = result.report->normalized_preview;
                    result.status = "UTF-16 source converted to the editable normalized UTF-8 preview. Review results below; the original file was not changed.";
                } else if (result.report->preview_available) {
                    result.source = "The UTF-16 source is larger than the editable source limit. The normalized preview remains available on the review tab.";
                    result.status = "UTF-16 input was decoded for review, but the converted source exceeds the editable-source limit. The original file was not changed.";
                } else {
                    result.source = "The source uses UTF-16 and has no complete editable preview. Review the findings and contacts below.";
                    result.status = "UTF-16 input was decoded for review, but a complete normalized preview is unavailable. The original file was not changed.";
                }
                return result;
            }
            result.kind = CompletionKind::loaded;
            result.source = *bytes;
            result.status = "Local file loaded into the editable source area. Nothing was written.";
            return result;
        });
    }

    void start_analysis() {
        if (busy_) return;
        const auto options = read_options();
        if (!options) return;
        auto input = source_text();
        if (input.empty()) {
            set_status("Open a local vCard or paste vCard data into the source area first.");
            return;
        }
        if (input.size() > options->maximum_input_bytes) {
            set_status("The current source exceeds the configured input byte limit. Increase the limit or reduce the text.");
            return;
        }
        clear_report("Starting a fresh local review; old previews have been cleared.");
        launch("Inspecting contacts and preparing review previews locally…",
               [input = std::move(input), options = *options](std::stop_token token, std::stop_token) mutable {
            Completion result;
            auto operation = nudglet::diagnostics::repair_vcf_contacts(input, options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&operation)) {
                result.status = "VCF inspection could not complete (" +
                    std::string(nudglet::to_string(error->code)) + "): " + error->message;
                return result;
            }
            result.kind = CompletionKind::analyzed;
            result.report.emplace(std::get<VcfContactRepairReport>(std::move(operation)));
            const auto& report = *result.report;
            result.status = "Review ready: " + std::to_string(report.contacts.size()) + " contact(s), " +
                std::to_string(report.findings.size()) + " finding(s), " +
                std::to_string(report.merge_suggestions.size()) + " merge suggestion(s). Source stays unchanged until you edit or save a new file.";
            return result;
        });
    }

    void start_merged_book_build() {
        if (busy_ || !report_) return;
        const auto options = read_options();
        if (!options) return;
        if (!report_->preview_available || report_->normalized_preview.empty() ||
            report_->merge_suggestions.empty()) {
            set_status("A complete source preview and at least one merge suggestion are needed to build a deduplicated address book.");
            return;
        }
        if (report_->duplicate_scan_truncated) {
            set_status("The duplicate comparison cap was reached, so a complete deduplicated book cannot be built from partial results.");
            return;
        }
        const auto snapshot = report_;
        const auto maximum_output_bytes = options->maximum_preview_bytes;
        merged_book_available_ = false;
        building_merged_book_ = true;
        set_preview_value(merged_book_preview_, "Building a bounded merged address-book preview locally…", merged_book_preview_edited_);
        merged_book_summary_->value("The merged draft is being assembled from the complete review report.");
        save_merged_book_button_->deactivate();
        launch("Building a full address-book draft from the reviewed merge suggestions…",
               [snapshot, maximum_output_bytes](std::stop_token token, std::stop_token) {
            Completion result;
            std::string output;
            std::string details;
            std::string error;
            if (!build_merged_address_book(*snapshot, maximum_output_bytes, token,
                                           output, details, error)) {
                result.status = std::move(error);
                return result;
            }
            result.kind = CompletionKind::merged_book_ready;
            result.source = std::move(output);
            result.details = std::move(details);
            result.status = "Deduplicated address-book preview is ready. Review all group decisions and edit the complete draft before saving.";
            return result;
        });
        if (!busy_) {
            building_merged_book_ = false;
            set_preview_value(merged_book_preview_, "No deduplicated address-book preview was built.", merged_book_preview_edited_);
        }
    }

    void choose_and_save(bool merged) {
        if (busy_ || !report_) return;
        const auto options = read_options();
        if (!options) return;
        std::string contents;
        if (merged) {
            if (!selected_merge_ || merge_preview_ == nullptr) {
                set_status("Select a duplicate group and review its merged draft first.");
                return;
            }
            const char* raw = merge_preview_->value();
            if (raw == nullptr || raw[0] == '\0') {
                set_status("The merged-contact draft is empty and cannot be saved.");
                return;
            }
            contents = raw;
        } else {
            if (!report_->preview_available) {
                set_status("A complete normalized preview is unavailable because the source or a configured limit prevented it.");
                return;
            }
            const char* raw = normalized_preview_->value();
            if (raw == nullptr || raw[0] == '\0') {
                set_status("The normalized preview is empty and cannot be saved.");
                return;
            }
            contents = raw;
        }
        if (contents.size() > nudglet::diagnostics::kVcfContactRepairHardMaximumPreviewBytes) {
            set_status("The edited preview exceeds the supported output byte limit.");
            return;
        }
        if (contents.size() > options->maximum_preview_bytes) {
            set_status("The edited preview exceeds the configured output byte limit.");
            return;
        }
        const bool edited = merged ? merge_preview_edited_ : normalized_preview_edited_;
        const bool validate_content = contents.size() <= nudglet::diagnostics::kVcfContactRepairHardMaximumInputBytes;
        if (!validate_content && edited) {
            set_status("An edited preview larger than the 16 MiB parser limit cannot be revalidated. Reduce its size before saving.");
            return;
        }
        Fl_Native_File_Chooser chooser;
        chooser.title(merged ? "Save reviewed merged contact as a new local file"
                             : "Save normalized vCard preview as a new local file");
        chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
        chooser.filter("vCard files\t*.vcf\nAll files\t*");
        chooser.options(0);
        chooser.preset_file(merged ? "merged-contact.vcf" : "normalized-contacts.vcf");
        const int choice = chooser.show();
        if (choice != 0) {
            if (chooser.error() != 0) set_status("The local save dialog could not open.");
            return;
        }
        const char* raw_path = chooser.filename();
        if (raw_path == nullptr || raw_path[0] == '\0') return;
        const std::string path_text(raw_path);
        if (path_text.size() > kMaximumPathBytes) {
            set_status("The output path exceeds the 16 KiB path limit.");
            return;
        }
        std::filesystem::path output_path;
        try {
            output_path = std::filesystem::u8path(path_text);
        } catch (const std::exception&) {
            set_status("The output path could not be represented for local file access.");
            return;
        }
        const auto kind = merged ? CompletionKind::saved_merge : CompletionKind::saved_normalized;
        auto validation_options = *options;
        validation_options.maximum_input_bytes = nudglet::diagnostics::kVcfContactRepairHardMaximumInputBytes;
        launch(merged ? "Saving the reviewed merged preview to a new file…"
                      : "Saving the normalized preview to a new file…",
               [output_path = std::move(output_path), contents = std::move(contents), kind, validation_options, validate_content]
               (std::stop_token token, std::stop_token) mutable {
            Completion result;
            if (validate_content) {
                auto validation = nudglet::diagnostics::repair_vcf_contacts(contents, validation_options, token);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&validation)) {
                    result.status = "The edited preview is not valid within the current limits (" +
                        std::string(nudglet::to_string(failure->code)) + "): " + failure->message +
                        ". Nothing was saved.";
                    return result;
                }
                if (!std::get<VcfContactRepairReport>(validation).preview_available) {
                    result.status = "The edited preview has structural, encoding, or completeness issues. Review findings before saving; nothing was saved.";
                    return result;
                }
            }
            std::string error;
            if (!write_new_file(output_path, contents, token, error)) {
                result.status = std::move(error);
                return result;
            }
            result.kind = kind;
            result.status = "A new local vCard file was created. Existing files are never overwritten.";
            return result;
        });
    }

    void choose_and_save_book() {
        if (busy_ || !report_ || !merged_book_available_) return;
        const auto options = read_options();
        if (!options) return;
        const char* raw = merged_book_preview_->value();
        if (raw == nullptr || raw[0] == '\0') {
            set_status("The deduplicated address-book draft is empty and cannot be saved.");
            return;
        }
        std::string contents(raw);
        if (contents.size() > nudglet::diagnostics::kVcfContactRepairHardMaximumPreviewBytes ||
            contents.size() > options->maximum_preview_bytes) {
            set_status("The edited address-book draft exceeds the configured output byte limit.");
            return;
        }
        const bool validate_content = contents.size() <= nudglet::diagnostics::kVcfContactRepairHardMaximumInputBytes;
        if (!validate_content && merged_book_preview_edited_) {
            set_status("An edited address book larger than the 16 MiB parser limit cannot be revalidated. Reduce its size before saving.");
            return;
        }
        Fl_Native_File_Chooser chooser;
        chooser.title("Save the reviewed deduplicated address book as a new local file");
        chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
        chooser.filter("vCard files\t*.vcf\nAll files\t*");
        chooser.options(0);
        chooser.preset_file("deduplicated-contacts.vcf");
        const int choice = chooser.show();
        if (choice != 0) {
            if (chooser.error() != 0) set_status("The local save dialog could not open.");
            return;
        }
        const char* raw_path = chooser.filename();
        if (raw_path == nullptr || raw_path[0] == '\0') return;
        const std::string path_text(raw_path);
        if (path_text.size() > kMaximumPathBytes) {
            set_status("The output path exceeds the 16 KiB path limit.");
            return;
        }
        std::filesystem::path output_path;
        try {
            output_path = std::filesystem::u8path(path_text);
        } catch (const std::exception&) {
            set_status("The output path could not be represented for local file access.");
            return;
        }
        auto validation_options = *options;
        validation_options.maximum_input_bytes = nudglet::diagnostics::kVcfContactRepairHardMaximumInputBytes;
        launch("Validating and saving the deduplicated book to a new local file…",
               [output_path = std::move(output_path), contents = std::move(contents), validation_options, validate_content]
               (std::stop_token token, std::stop_token) mutable {
            Completion result;
            if (validate_content) {
                auto validation = nudglet::diagnostics::repair_vcf_contacts(contents, validation_options, token);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&validation)) {
                    result.status = "The edited address-book draft is not valid within the current limits (" +
                        std::string(nudglet::to_string(failure->code)) + "): " + failure->message +
                        ". Nothing was saved.";
                    return result;
                }
                if (!std::get<VcfContactRepairReport>(validation).preview_available) {
                    result.status = "The edited address-book draft has structural, encoding, or completeness issues. Review it before saving; nothing was saved.";
                    return result;
                }
            }
            std::string error;
            if (!write_new_file(output_path, contents, token, error)) {
                result.status = std::move(error);
                return result;
            }
            result.kind = CompletionKind::saved_merged_book;
            result.status = "A new deduplicated vCard file was created. Existing files are never overwritten.";
            return result;
        });
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(completion_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        set_busy(false);
        if (completed->kind == CompletionKind::loaded) {
            source_->value(completed->source.c_str());
            clear_report({});
        } else if (completed->kind == CompletionKind::analyzed && completed->report) {
            if (completed->has_source || !completed->source.empty()) source_->value(completed->source.c_str());
            report_ = std::make_shared<VcfContactRepairReport>(std::move(*completed->report));
            render_report();
        } else if (completed->kind == CompletionKind::merged_book_ready) {
            merged_book_available_ = true;
            set_preview_value(merged_book_preview_, completed->source, merged_book_preview_edited_);
            merged_book_summary_->value(completed->details.c_str());
            merged_book_preview_->activate();
            save_merged_book_button_->activate();
        }
        if (building_merged_book_) {
            building_merged_book_ = false;
            if (completed->kind != CompletionKind::merged_book_ready) {
                set_preview_value(merged_book_preview_, "No deduplicated address-book preview was built.", merged_book_preview_edited_);
                merged_book_summary_->value(completed->status.c_str());
            }
        }
        if (completed->kind != CompletionKind::analyzed) set_status(completed->status);
    }

    void render_report() {
        if (!report_) return;
        const auto& report = *report_;
        contacts_browser_->clear();
        merges_browser_->clear();
        findings_browser_->clear();
        for (std::size_t index = contact_page_ * kContactPageSize;
             index < std::min(report.contacts.size(), (contact_page_ + 1U) * kContactPageSize); ++index) {
            contacts_browser_->add(contact_label(report.contacts[index]).c_str());
        }
        for (std::size_t index = merge_page_ * kMergePageSize;
             index < std::min(report.merge_suggestions.size(), (merge_page_ + 1U) * kMergePageSize); ++index) {
            const auto& suggestion = report.merge_suggestions[index];
            std::string label = "Keep #" + std::to_string(suggestion.survivor_contact_index) + " · " +
                     std::to_string(suggestion.duplicate_contact_indexes.size()) + " duplicate(s) · copy " +
                     std::to_string(suggestion.fields_to_copy.size()) +
                     " · conflict " + std::to_string(suggestion.conflicting_fields.size());
            merges_browser_->add(shorten_utf8(std::move(label), 220U).c_str());
        }
        for (std::size_t index = finding_page_ * kFindingPageSize;
             index < std::min(report.findings.size(), (finding_page_ + 1U) * kFindingPageSize); ++index) {
            findings_browser_->add(finding_label(report.findings[index], index + 1U).c_str());
        }
        const std::string summary = "Encoding: " + report.detected_encoding +
            (report.input_was_converted ? " (converted for review)" : "") +
            " · Input: " + std::to_string(report.input_bytes) + " bytes · Contacts: " +
            std::to_string(report.contacts.size()) +
            (report.contacts_omitted != 0U ? " retained; " + std::to_string(report.contacts_omitted) + " omitted by limit" : "") +
            " · Findings: " + std::to_string(report.findings.size()) +
            (report.findings_omitted != 0U ? " retained; more omitted by limit" : "") +
            " · Duplicate comparisons: " + std::to_string(report.duplicate_comparisons) +
            (report.duplicate_scan_truncated ? " (scan capped)" : "") +
            "\nPreview: " + (report.preview_available ? "available and editable" : "unavailable; source is incomplete or preview limits were reached");
        if (!report_rendered_) set_preview_value(normalized_preview_, report.normalized_preview, normalized_preview_edited_);
        normalized_preview_->deactivate();
        if (report.preview_available) normalized_preview_->activate();
        save_normalized_button_->activate();
        if (!report.preview_available || report.normalized_preview.empty()) save_normalized_button_->deactivate();
        save_merge_button_->deactivate();
        if (report.preview_available && !report.duplicate_scan_truncated && !report.merge_suggestions.empty()) {
            save_merge_button_->activate();
        }
        save_merge_contact_button_->deactivate();
        if (report.duplicate_scan_truncated) {
            merged_book_summary_->value("The duplicate comparison cap was reached. A complete deduplicated address-book draft is disabled; review the retained groups individually.");
        } else {
            merged_book_summary_->value("Select Build deduplicated book to combine all complete merge suggestions.");
        }
        contact_detail_->value("Select a contact to inspect its retained properties. Names and property values are displayed locally.");
        finding_detail_->value("Select a finding to review its value-free explanation.");
        if (report.merge_suggestions.empty()) {
            merge_metadata_->value("No duplicate contact groups were suggested.");
            set_preview_value(merge_preview_, "No merged-contact draft is available.", merge_preview_edited_);
        } else if (!selected_merge_) {
            merge_metadata_->value("Select a group to see its complete contact list and merge decisions.");
            set_preview_value(merge_preview_, "Select a duplicate group to review its suggested merged contact.", merge_preview_edited_);
        }
        contact_page_status_->copy_label(page_text(contact_page_, report.contacts.size(), kContactPageSize, "contacts").c_str());
        merge_page_status_->copy_label(page_text(merge_page_, report.merge_suggestions.size(), kMergePageSize, "groups").c_str());
        finding_page_status_->copy_label(page_text(finding_page_, report.findings.size(), kFindingPageSize, "findings").c_str());
        set_page_buttons();
        report_rendered_ = true;
        set_status(summary);
    }

    [[nodiscard]] static std::string page_text(std::size_t page, std::size_t total,
                                               std::size_t size, std::string_view unit) {
        if (total == 0U) return "No " + std::string(unit);
        const auto first = page * size + 1U;
        const auto last = std::min(total, (page + 1U) * size);
        return "Showing " + std::to_string(first) + "–" + std::to_string(last) +
               " of " + std::to_string(total);
    }

    void set_page_buttons() {
        const bool contacts = report_ && !report_->contacts.empty();
        contact_previous_->deactivate(); contact_next_->deactivate();
        merge_previous_->deactivate(); merge_next_->deactivate();
        finding_previous_->deactivate(); finding_next_->deactivate();
        if (!report_) return;
        if (contact_page_ > 0U && contacts) contact_previous_->activate();
        if ((contact_page_ + 1U) * kContactPageSize < report_->contacts.size()) contact_next_->activate();
        if (merge_page_ > 0U && !report_->merge_suggestions.empty()) merge_previous_->activate();
        if ((merge_page_ + 1U) * kMergePageSize < report_->merge_suggestions.size()) merge_next_->activate();
        if (finding_page_ > 0U && !report_->findings.empty()) finding_previous_->activate();
        if ((finding_page_ + 1U) * kFindingPageSize < report_->findings.size()) finding_next_->activate();
    }

    void select_contact() {
        if (!report_) return;
        const int row = contacts_browser_->value();
        if (row <= 0) return;
        const std::size_t index = contact_page_ * kContactPageSize + static_cast<std::size_t>(row - 1);
        if (index >= report_->contacts.size()) return;
        contact_detail_->value(contact_detail(report_->contacts[index]).c_str());
    }

    void select_merge() {
        if (!report_) return;
        const int row = merges_browser_->value();
        if (row <= 0) return;
        const std::size_t index = merge_page_ * kMergePageSize + static_cast<std::size_t>(row - 1);
        if (index >= report_->merge_suggestions.size()) return;
        selected_merge_ = index;
        const auto& suggestion = report_->merge_suggestions[index];
        set_preview_value(merge_preview_, suggestion.merged_preview, merge_preview_edited_);
        merge_preview_->activate();
        std::string metadata = "Suggestion " + std::to_string(index + 1U) + "\nSurvivor contact: #" +
            std::to_string(suggestion.survivor_contact_index) + "\nDuplicate contacts (" +
            std::to_string(suggestion.duplicate_contact_indexes.size()) + "):";
        bool metadata_truncated = false;
        const auto append_metadata = [&](std::string_view text) {
            constexpr std::size_t maximum_metadata = 512U << 10U;
            if (text.size() > maximum_metadata - std::min(metadata.size(), maximum_metadata)) {
                constexpr std::string_view marker = "\n[Additional merge metadata hidden at the 512 KiB display limit.]";
                if (marker.size() <= maximum_metadata - std::min(metadata.size(), maximum_metadata)) {
                    metadata.append(marker);
                }
                metadata_truncated = true;
                return false;
            }
            metadata.append(text);
            return true;
        };
        for (const auto duplicate : suggestion.duplicate_contact_indexes) {
            if (!append_metadata(" #" + std::to_string(duplicate))) break;
        }
        if (!metadata_truncated) {
            append_metadata("\n\nFields copied into the draft: ");
            if (suggestion.fields_to_copy.empty()) append_metadata("none");
            for (std::size_t field = 0U; field < suggestion.fields_to_copy.size() && !metadata_truncated; ++field) {
                if (field != 0U && !append_metadata(", ")) break;
                if (!append_metadata(suggestion.fields_to_copy[field])) break;
            }
        }
        if (!metadata_truncated) {
            append_metadata("\nConflicting fields excluded: ");
            if (suggestion.conflicting_fields.empty()) append_metadata("none");
            for (std::size_t field = 0U; field < suggestion.conflicting_fields.size() && !metadata_truncated; ++field) {
                if (field != 0U && !append_metadata(", ")) break;
                if (!append_metadata(suggestion.conflicting_fields[field])) break;
            }
        }
        merge_metadata_->value(metadata.c_str());
        const std::string status = "Group " + std::to_string(index + 1U) + " selected. Review the draft before saving.";
        merge_page_status_->copy_label(status.c_str());
        save_merge_contact_button_->activate();
    }

    void select_finding() {
        if (!report_) return;
        const int row = findings_browser_->value();
        if (row <= 0) return;
        const std::size_t index = finding_page_ * kFindingPageSize + static_cast<std::size_t>(row - 1);
        if (index >= report_->findings.size()) return;
        finding_detail_->value(finding_detail(report_->findings[index], index).c_str());
    }

    void invalidate_from_edit(std::string_view description) {
        if (busy_ || !report_) return;
        clear_report(description);
    }

    void handle_action(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::load: choose_and_load(); break;
        case Action::analyze: start_analysis(); break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The bounded local operation is stopping.");
            }
            break;
        case Action::save_normalized: choose_and_save(false); break;
        case Action::save_merge: choose_and_save(true); break;
        case Action::build_merged_book: start_merged_book_build(); break;
        case Action::save_merged_book: choose_and_save_book(); break;
        case Action::contact_changed: select_contact(); break;
        case Action::merge_changed: select_merge(); break;
        case Action::finding_changed: select_finding(); break;
        case Action::contact_previous:
            if (contact_page_ > 0U) { --contact_page_; render_report(); }
            break;
        case Action::contact_next:
            if (report_ && (contact_page_ + 1U) * kContactPageSize < report_->contacts.size()) { ++contact_page_; render_report(); }
            break;
        case Action::merge_previous:
            if (merge_page_ > 0U) { --merge_page_; render_report(); }
            break;
        case Action::merge_next:
            if (report_ && (merge_page_ + 1U) * kMergePageSize < report_->merge_suggestions.size()) { ++merge_page_; render_report(); }
            break;
        case Action::finding_previous:
            if (finding_page_ > 0U) { --finding_page_; render_report(); }
            break;
        case Action::finding_next:
            if (report_ && (finding_page_ + 1U) * kFindingPageSize < report_->findings.size()) { ++finding_page_; render_report(); }
            break;
        case Action::source_edited: invalidate_from_edit("Source text changed. Run a new inspection before using any preview."); break;
        case Action::option_edited: invalidate_from_edit("Settings changed. Run a new inspection before saving a preview."); break;
        case Action::normalized_preview_edited:
            if (report_ && !updating_previews_) {
                normalized_preview_edited_ = true;
                set_status("Normalized preview edited. Review it, then save it as a separate new vCard file.");
            }
            break;
        case Action::merge_preview_edited:
            if (report_ && !updating_previews_) {
                merge_preview_edited_ = true;
                set_status("Merged-contact draft edited. It will be checked before a new file is created.");
            }
            break;
        case Action::merged_book_preview_edited:
            if (report_ && !updating_previews_) {
                merged_book_preview_edited_ = true;
                set_status("Deduplicated book edited. It will be checked before a new file is created.");
            }
            break;
        }
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Tabs* review_tabs_{};
    Fl_Button* open_button_{};
    Fl_Button* analyze_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* save_normalized_button_{};
    Fl_Button* save_merge_button_{};
    Fl_Box* status_{};
    Fl_Multiline_Input* source_{};
    Fl_Multiline_Input* normalized_preview_{};
    Fl_Multiline_Input* merge_preview_{};
    Fl_Multiline_Input* merge_metadata_{};
    Fl_Multiline_Input* merged_book_summary_{};
    Fl_Multiline_Input* merged_book_preview_{};
    Fl_Multiline_Input* contact_detail_{};
    Fl_Multiline_Input* finding_detail_{};
    Fl_Hold_Browser* contacts_browser_{};
    Fl_Hold_Browser* merges_browser_{};
    Fl_Hold_Browser* findings_browser_{};
    Fl_Box* contact_page_status_{};
    Fl_Box* merge_page_status_{};
    Fl_Box* finding_page_status_{};
    Fl_Button* contact_previous_{};
    Fl_Button* contact_next_{};
    Fl_Button* merge_previous_{};
    Fl_Button* merge_next_{};
    Fl_Button* finding_previous_{};
    Fl_Button* finding_next_{};
    Fl_Button* save_merge_contact_button_{};
    Fl_Button* save_merged_book_button_{};
    Fl_Input* maximum_input_{};
    Fl_Input* maximum_contacts_{};
    Fl_Input* maximum_properties_{};
    Fl_Input* maximum_line_bytes_{};
    Fl_Input* maximum_lines_{};
    Fl_Input* maximum_findings_{};
    Fl_Input* maximum_comparisons_{};
    Fl_Input* maximum_preview_bytes_{};
    std::array<Fl_Input*, 8U> option_inputs_{};
    std::size_t option_input_count_{};
    Fl_Check_Button* normalize_email_{};
    Fl_Check_Button* normalize_phone_{};
    std::array<ActionContext, 30U> contexts_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::shared_ptr<VcfContactRepairReport> report_;
    std::optional<std::size_t> selected_merge_;
    std::size_t contact_page_{};
    std::size_t merge_page_{};
    std::size_t finding_page_{};
    bool busy_{};
    bool poll_scheduled_{};
    bool report_rendered_{};
    bool merged_book_available_{};
    bool building_merged_book_{};
    bool normalized_preview_edited_{};
    bool merge_preview_edited_{};
    bool merged_book_preview_edited_{};
    bool updating_previews_{};
};

VcfContactRepairWorkspace::VcfContactRepairWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

VcfContactRepairWorkspace::~VcfContactRepairWorkspace() = default;

} // namespace nudglet::desktop
