// SPDX-License-Identifier: GPL-3.0-only
#include "filename_portability_workspace.h"

#include "nudglet/diagnostics/filename_portability_resolver.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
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

namespace nudglet::desktop {
namespace {

using nudglet::diagnostics::DriveTarget;
using nudglet::diagnostics::FilenamePortabilityChange;
using nudglet::diagnostics::FilenamePortabilityOptions;
using nudglet::diagnostics::FilenamePortabilityReport;

constexpr std::size_t kMaximumRootPathBytes = 16U << 10U;
constexpr std::size_t kReviewPageSize = 25U;
constexpr std::size_t kMaximumDetailBytes = 1U << 20U;
constexpr double kPollIntervalSeconds = 0.10;

enum class Action { choose_directory, scan, cancel, previous_page, next_page };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<FilenamePortabilityReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] std::string_view reason_text(std::string_view reason) noexcept {
    if (reason == "invalid_utf8_escaped") return "Invalid UTF-8 byte escaped for portable display";
    if (reason == "unicode_normalized_nfc") return "Normalized to Unicode NFC";
    if (reason == "unicode_normalization_collision") return "Unicode normalization collision resolved";
    if (reason == "case_collision") return "Case-insensitive name collision resolved";
    if (reason == "normalized_name_collision") return "Normalized name collision resolved";
    if (reason == "collision_resolved") return "Collision-free suffix added";
    if (reason == "reserved_windows_name_corrected") return "Reserved Windows device name corrected";
    if (reason == "invalid_character_replaced") return "Target-invalid character replaced";
    if (reason == "trailing_dot_or_space_removed") return "Trailing period or space removed";
    if (reason == "empty_name_replaced") return "Empty name replaced with a safe name";
    if (reason == "name_shortened") return "Name shortened to target limit";
    if (reason == "extension_shortened") return "Extension shortened to fit target limit";
    if (reason == "parent_directory_renamed") return "Path changed because a parent directory is renamed";
    if (reason == "target_path_changed") return "Path adjusted for selected target rules";
    return reason;
}

[[nodiscard]] bool starts_with_bytes(std::string_view text, std::size_t offset,
                                     std::string_view sequence) noexcept {
    return offset <= text.size() && sequence.size() <= text.size() - offset &&
           text.substr(offset, sequence.size()) == sequence;
}

[[nodiscard]] std::string safe_display_path(std::string_view path) {
    struct HiddenSequence {
        std::string_view bytes;
        std::string_view escaped;
    };
    static constexpr std::array<HiddenSequence, 26U> hidden_sequences{{
        {"\xC2\xAD", "\\u00AD"}, {"\xCD\x8F", "\\u034F"},
        {"\xE1\x85\x9F", "\\u115F"}, {"\xE1\x85\xA0", "\\u1160"},
        {"\xE1\x9E\xB4", "\\u17B4"}, {"\xE1\x9E\xB5", "\\u17B5"},
        {"\xE1\xA0\x8B", "\\u180B"}, {"\xE1\xA0\x8C", "\\u180C"},
        {"\xE1\xA0\x8D", "\\u180D"}, {"\xE1\xA0\x8E", "\\u180E"},
        {"\xE1\xA0\x8F", "\\u180F"}, {"\xE2\x80\x8B", "\\u200B"},
        {"\xE2\x80\x8C", "\\u200C"}, {"\xE2\x80\x8D", "\\u200D"},
        {"\xE2\x80\x8E", "\\u200E"}, {"\xE2\x80\x8F", "\\u200F"},
        {"\xE2\x80\xA8", "\\u2028"}, {"\xE2\x80\xA9", "\\u2029"},
        {"\xE2\x80\xAA", "\\u202A"}, {"\xE2\x80\xAB", "\\u202B"},
        {"\xE2\x80\xAC", "\\u202C"}, {"\xE2\x80\xAD", "\\u202D"},
        {"\xE2\x80\xAE", "\\u202E"}, {"\xE2\x81\xA6", "\\u2066"},
        {"\xE2\x81\xA7", "\\u2067"}, {"\xE2\x81\xA8", "\\u2068"},
    }};
    static constexpr std::array<HiddenSequence, 6U> remaining_hidden_sequences{{
        {"\xE2\x81\xA9", "\\u2069"}, {"\xE2\x81\xA0", "\\u2060"},
        {"\xE2\x81\xA1", "\\u2061"}, {"\xE2\x81\xA2", "\\u2062"},
        {"\xE2\x81\xA3", "\\u2063"}, {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string output;
    output.reserve(path.size());
    for (std::size_t offset = 0; offset < path.size();) {
        const auto byte = static_cast<unsigned char>(path[offset]);
        if (byte < 0x20U || byte == 0x7FU) {
            output.append("\\x");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0FU]);
            ++offset;
            continue;
        }
        if (byte == 0xC2U && offset + 1U < path.size()) {
            const auto second = static_cast<unsigned char>(path[offset + 1U]);
            if (second >= 0x80U && second <= 0x9FU) {
                output.append("\\u00");
                output.push_back(hex[second >> 4U]);
                output.push_back(hex[second & 0x0FU]);
                offset += 2U;
                continue;
            }
        }
        bool hidden = false;
        for (const auto& sequence : hidden_sequences) {
            if (starts_with_bytes(path, offset, sequence.bytes)) {
                output.append(sequence.escaped);
                offset += sequence.bytes.size();
                hidden = true;
                break;
            }
        }
        if (hidden) continue;
        for (const auto& sequence : remaining_hidden_sequences) {
            if (starts_with_bytes(path, offset, sequence.bytes)) {
                output.append(sequence.escaped);
                offset += sequence.bytes.size();
                hidden = true;
                break;
            }
        }
        if (!hidden) output.push_back(path[offset++]);
    }
    return output;
}

[[nodiscard]] std::string shorten_for_list(std::string value, std::size_t maximum_bytes = 176U) {
    if (value.size() <= maximum_bytes) return value;
    std::size_t prefix_size = maximum_bytes - 3U;
    while (prefix_size > 0U && (static_cast<unsigned char>(value[prefix_size]) & 0xC0U) == 0x80U) {
        --prefix_size;
    }
    value.resize(prefix_size);
    value.append("...");
    return value;
}

[[nodiscard]] std::string change_label(const FilenamePortabilityChange& change,
                                       std::size_t sequence_number) {
    std::string current = shorten_for_list(safe_display_path(change.current_relative_path));
    std::string proposed = shorten_for_list(safe_display_path(change.proposed_relative_path));
    std::string result = "#" + std::to_string(sequence_number) + "  ";
    if (change.is_directory) result.append("[Directory] ");
    else if (change.is_symbolic_link) result.append("[Link] ");
    result.append(current).append("  →  ").append(proposed);
    std::string browser_safe;
    browser_safe.reserve(result.size());
    for (const char character : result) {
        if (character == '@') browser_safe.append("\\x40");
        else browser_safe.push_back(character);
    }
    return browser_safe;
}

[[nodiscard]] std::string detail_text(const FilenamePortabilityChange& change,
                                     std::size_t sequence_number) {
    std::string result;
    result.reserve(change.current_relative_path.size() + change.proposed_relative_path.size() + 512U);
    result.append("Proposed change ").append(std::to_string(sequence_number)).append("\n");
    result.append(change.is_directory ? "Entry type: directory\n" : "Entry type: file\n");
    if (change.is_symbolic_link) result.append("Symbolic link: not followed during scan\n");
    result.append("\nCurrent relative path:\n");
    result.append(safe_display_path(change.current_relative_path));
    result.append("\n\nProposed relative path:\n");
    result.append(safe_display_path(change.proposed_relative_path));
    result.append("\n\nReason(s):\n");
    for (const auto& reason : change.reasons) {
        result.append("• ").append(reason_text(reason)).append("\n");
    }
    result.append("\nPreview only — Nudglet will not rename this file.");
    if (result.size() > kMaximumDetailBytes) {
        static constexpr std::string_view marker = "\n[Detail view reached its 1 MiB display cap.]\n";
        result.resize(kMaximumDetailBytes - marker.size());
        result.append(marker);
    }
    return result;
}

void make_caption(int x, int y, int w, const char* text) {
    auto* box = new Fl_Box(x, y, w, 22, text);
    box->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    box->labelfont(FL_HELVETICA_BOLD);
    box->labelsize(13);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int w, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, w, 36, text);
    button->labelsize(13);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] bool parse_limit(const Fl_Input& input, std::size_t minimum, std::size_t maximum,
                               std::size_t& result, bool allow_zero = false) {
    const char* value = input.value();
    if (value == nullptr || value[0] == '\0') return false;
    const std::string_view text(value);
    std::size_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size()) return false;
    if (allow_zero && parsed == 0U) {
        result = 0U;
        return true;
    }
    if (parsed < minimum || parsed > maximum) return false;
    result = parsed;
    return true;
}

} // namespace

class FilenamePortabilityWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs, FilenamePortabilityWorkspaceDependencies dependencies)
        : parent_tabs_(&parent_tabs), dependencies_(std::move(dependencies)) {
        build_page();
    }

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
    struct JobResult {
        std::optional<FilenamePortabilityReport> report;
        std::optional<nudglet::OperationError> error;
    };

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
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

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    static void browser_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_change();
    }

    static void configuration_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->invalidate_preview();
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int w = parent_tabs_->w();
        const int h = parent_tabs_->h();
        const int left = x + 22;
        const int full = std::max(100, w - 44);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, w, h, "Filename Portability & Collision Resolver");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 38, full, 34,
            "Path and component limits use target-specific units: UTF-16 code units for Windows/FAT32, UTF-8 bytes for macOS/Linux. This workspace only previews changes; it never renames files or writes to the selected directory.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(13);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        make_caption(left, y + 77, full, "Directory to inspect");
        root_input_ = new Fl_Input(left, y + 100, full - 182, 34);
        root_input_->textsize(13);
        root_input_->maximum_size(static_cast<int>(kMaximumRootPathBytes));
        root_input_->when(FL_WHEN_CHANGED);
        root_input_->callback(configuration_callback, this);
        browse_button_ = make_button(left + full - 170, y + 99, 170, "Choose directory...");

        const int settings_y = y + 145;
        constexpr int gap = 12;
        const int target_width = 212;
        const int path_width = 156;
        const int component_width = 156;
        const int entry_width = full - target_width - path_width - component_width - gap * 3;
        make_caption(left, settings_y, target_width, "Target platform");
        target_choice_ = new Fl_Choice(left, settings_y + 23, target_width, 32);
        target_choice_->add("Windows");
        target_choice_->add("macOS");
        target_choice_->add("Linux");
        target_choice_->add("FAT32");
        target_choice_->value(0);
        target_choice_->callback(configuration_callback, this);

        const int path_x = left + target_width + gap;
        make_caption(path_x, settings_y, path_width, "Path limit (0 = target default)");
        path_limit_input_ = new Fl_Input(path_x, settings_y + 23, path_width, 32);
        path_limit_input_->value("0");
        path_limit_input_->maximum_size(5);
        path_limit_input_->when(FL_WHEN_CHANGED);
        path_limit_input_->callback(configuration_callback, this);

        const int component_x = path_x + path_width + gap;
        make_caption(component_x, settings_y, component_width, "Component limit");
        component_limit_input_ = new Fl_Input(component_x, settings_y + 23, component_width, 32);
        component_limit_input_->value("255");
        component_limit_input_->maximum_size(4);
        component_limit_input_->when(FL_WHEN_CHANGED);
        component_limit_input_->callback(configuration_callback, this);

        const int entry_x = component_x + component_width + gap;
        make_caption(entry_x, settings_y, entry_width, "Entry limit");
        entry_limit_input_ = new Fl_Input(entry_x, settings_y + 23, entry_width, 32);
        entry_limit_input_->value("50000");
        entry_limit_input_->maximum_size(6);
        entry_limit_input_->when(FL_WHEN_CHANGED);
        entry_limit_input_->callback(configuration_callback, this);

        scan_button_ = make_button(left, y + 190, 178, "Preview filename changes", true);
        cancel_button_ = make_button(left + 190, y + 190, 108, "Cancel scan");
        cancel_button_->deactivate();
        previous_button_ = make_button(left + 310, y + 190, 106, "Previous page");
        previous_button_->deactivate();
        next_button_ = make_button(left + 428, y + 190, 106, "Next page");
        next_button_->deactivate();
        status_ = new Fl_Box(left + 548, y + 190, std::max(100, full - 548), 36,
                             "Choose a directory to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        summary_ = new Fl_Box(left, y + 230, full, 38,
                              "No preview yet. A scan never changes the directory.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(12);
        make_caption(left, y + 270, full, "Proposed changes — browse every result, then select one for full details");
        changes_browser_ = new Fl_Hold_Browser(left, y + 293, full, 320);
        changes_browser_->textsize(12);
        changes_browser_->callback(browser_callback, this);
        make_caption(left, y + 621, full, "Selected change details and reason(s)");
        details_ = new Fl_Multiline_Input(left, y + 644, full, std::max(100, h - 666));
        details_->textsize(12);
        details_->readonly(1);
        details_->maximum_size(static_cast<int>(kMaximumDetailBytes));
        details_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        details_->value("This tool makes no changes. Select a proposed change to see the full current path, proposed path, entry type, and every reason.");

        bind(browse_button_, Action::choose_directory, 0U);
        bind(scan_button_, Action::scan, 1U);
        bind(cancel_button_, Action::cancel, 2U);
        bind(previous_button_, Action::previous_page, 3U);
        bind(next_button_, Action::next_page, 4U);
        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string_view value) {
        status_->copy_label(std::string(value).c_str());
    }

    void invalidate_preview() {
        if (busy_ || !report_) return;
        report_.reset();
        page_index_ = 0U;
        changes_browser_->clear();
        previous_button_->deactivate();
        next_button_->deactivate();
        summary_->copy_label("Directory or target limits changed. Run a new preview to review current suggestions.");
        details_->value("The previous preview was cleared because its directory or target settings changed.");
        set_status("Preview cleared. Run the filename scan again to review the updated selection.");
    }

    void set_busy(bool busy) {
        busy_ = busy;
        root_input_->activate();
        target_choice_->activate();
        path_limit_input_->activate();
        component_limit_input_->activate();
        entry_limit_input_->activate();
        browse_button_->activate();
        scan_button_->activate();
        previous_button_->deactivate();
        next_button_->deactivate();
        changes_browser_->activate();
        if (busy) {
            root_input_->deactivate();
            target_choice_->deactivate();
            path_limit_input_->deactivate();
            component_limit_input_->deactivate();
            entry_limit_input_->deactivate();
            browse_button_->deactivate();
            scan_button_->deactivate();
            cancel_button_->activate();
            changes_browser_->deactivate();
        } else {
            cancel_button_->deactivate();
            update_page_controls();
        }
    }

    [[nodiscard]] std::optional<FilenamePortabilityOptions> read_options() {
        FilenamePortabilityOptions options;
        switch (target_choice_->value()) {
        case 0: options.target = DriveTarget::windows; break;
        case 1: options.target = DriveTarget::macos; break;
        case 2: options.target = DriveTarget::linux; break;
        case 3: options.target = DriveTarget::fat32; break;
        default:
            set_status("Choose Windows, macOS, Linux, or FAT32 as the target platform.");
            return std::nullopt;
        }
        if (!parse_limit(*path_limit_input_, 1U,
                         nudglet::diagnostics::kFilenamePortabilityMaximumPathBytes,
                         options.maximum_path_length, true)) {
            set_status("Path limit must be 0 (the selected target default) or an integer within the 32,768-unit core limit.");
            return std::nullopt;
        }
        if (!parse_limit(*component_limit_input_, 1U,
                         nudglet::diagnostics::kFilenamePortabilityMaximumComponentBytes,
                         options.maximum_component_length)) {
            set_status("Component limit must be an integer from 1 through 4,096 target units.");
            return std::nullopt;
        }
        if (!parse_limit(*entry_limit_input_, 1U,
                         nudglet::diagnostics::kFilenamePortabilityMaximumEntries,
                         options.maximum_entries)) {
            set_status("Entry limit must be an integer from 1 through 100,000.");
            return std::nullopt;
        }
        // Keep the supporting core budgets at their documented hard bounds so a
        // requested scan limit does not silently impose a smaller hidden cap.
        options.maximum_relative_path_bytes =
            nudglet::diagnostics::kFilenamePortabilityMaximumPathBytes;
        options.maximum_total_path_bytes =
            nudglet::diagnostics::kFilenamePortabilityMaximumTotalPathBytes;
        options.maximum_findings = nudglet::diagnostics::kFilenamePortabilityMaximumFindings;
        options.maximum_output_bytes = nudglet::diagnostics::kFilenamePortabilityMaximumOutputBytes;
        return options;
    }

    [[nodiscard]] std::optional<std::filesystem::path> selected_root() {
        const char* value = root_input_->value();
        if (value == nullptr || value[0] == '\0') {
            set_status("Choose or enter a directory before starting the preview.");
            return std::nullopt;
        }
        const std::string path_text(value);
        if (path_text.size() > kMaximumRootPathBytes) {
            set_status("The selected directory path exceeds the desktop's 16 KiB path limit.");
            return std::nullopt;
        }
        try {
            return std::filesystem::u8path(path_text);
        } catch (const std::exception&) {
            set_status("The selected directory path could not be represented as UTF-8.");
            return std::nullopt;
        }
    }

    void choose_directory() {
        if (busy_) return;
        std::optional<std::filesystem::path> selected_path;
        if (dependencies_.choose_directory) {
            std::string error;
            try {
                selected_path = dependencies_.choose_directory(error);
            } catch (...) {
                set_status("The directory picker failed.");
                return;
            }
            if (!error.empty()) {
                set_status("The directory picker could not select a directory.");
                return;
            }
        } else {
            Fl_Native_File_Chooser chooser;
            chooser.title("Choose a directory for filename portability preview");
            chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
            chooser.options(0);
            const int result = chooser.show();
            if (result != 0) {
                if (chooser.error() != 0) set_status("The native directory picker could not open.");
                return;
            }
            const char* selected = chooser.filename();
            if (selected != nullptr && selected[0] != '\0') {
                selected_path = std::filesystem::path(selected);
            }
        }
        if (!selected_path || selected_path->empty()) return;
        std::string path;
        try {
            const auto encoded = selected_path->u8string();
            path.assign(reinterpret_cast<const char*>(encoded.data()), encoded.size());
        } catch (const std::exception&) {
            set_status("The selected directory path could not be represented as UTF-8.");
            return;
        }
        if (path.size() > kMaximumRootPathBytes) {
            set_status("The selected directory path exceeds the desktop's 16 KiB path limit.");
            return;
        }
        root_input_->value(path.c_str());
        invalidate_preview();
        set_status("Directory selected. Review the target and limits, then preview changes.");
    }

    void start_scan() {
        if (busy_) return;
        const auto root = selected_root();
        if (!root) return;
        const auto options = read_options();
        if (!options) return;
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        report_.reset();
        page_index_ = 0U;
        changes_browser_->clear();
        details_->value("Scanning the selected directory locally. Existing names are not changed.");
        summary_->copy_label("Scan in progress. The directory remains untouched.");
        set_busy(true);
        set_status("Scanning locally. Cancel is available; no names are being changed.");
        try {
            worker_ = std::jthread([this, root = *root, options = *options, token](
                                       std::stop_token thread_stop) mutable {
                JobResult result;
                try {
                    auto operation = dependencies_.scan
                        ? dependencies_.scan(root, options, token)
                        : nudglet::diagnostics::preview_filename_portability(root, options, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&operation)) {
                        result.error = *error;
                    } else {
                        result.report = std::get<FilenamePortabilityReport>(std::move(operation));
                    }
                } catch (const std::exception&) {
                    result.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "The filename portability scan stopped after an internal processing error."};
                } catch (...) {
                    result.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "The filename portability scan stopped after an internal processing error."};
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    result.report.reset();
                    result.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::cancelled,
                        "The filename portability scan was cancelled. No complete preview is available."};
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(result);
            });
            schedule_poll();
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The scan worker could not be started. No directory changes were made.");
            details_->value("No preview was produced because the local worker could not be started.");
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_directory:
            choose_directory();
            break;
        case Action::scan:
            start_scan();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The core scan is stopping; this operation never renames files.");
            }
            break;
        case Action::previous_page:
            if (page_index_ > 0U && !busy_) {
                --page_index_;
                render_page();
            }
            break;
        case Action::next_page:
            if (page_index_ + 1U < page_count() && !busy_) {
                ++page_index_;
                render_page();
            }
            break;
        }
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        if (!report_ || report_->changes.empty()) return 0U;
        return (report_->changes.size() + kReviewPageSize - 1U) / kReviewPageSize;
    }

    void update_page_controls() {
        if (busy_ || page_count() == 0U) {
            previous_button_->deactivate();
            next_button_->deactivate();
            return;
        }
        if (page_index_ == 0U) previous_button_->deactivate();
        else previous_button_->activate();
        if (page_index_ + 1U >= page_count()) next_button_->deactivate();
        else next_button_->activate();
    }

    void render_page() {
        changes_browser_->clear();
        if (!report_ || report_->changes.empty()) {
            details_->value("No rename suggestions were produced for this target profile.");
            previous_button_->deactivate();
            next_button_->deactivate();
            return;
        }
        const std::size_t first = page_index_ * kReviewPageSize;
        const std::size_t last = std::min(report_->changes.size(), first + kReviewPageSize);
        for (std::size_t index = first; index < last; ++index) {
            const auto label = change_label(report_->changes[index], index + 1U);
            changes_browser_->add(label.c_str());
        }
        changes_browser_->value(0);
        details_->value("Select a proposed change to inspect its full current path, proposed path, and reason(s).");
        const std::string page_status = "Showing changes " + std::to_string(first + 1U) + "–" +
            std::to_string(last) + " of " + std::to_string(report_->changes.size()) +
            ". Select a row for full details.";
        const auto summary = report_summary() + "\n" + page_status;
        summary_->copy_label(summary.c_str());
        update_page_controls();
    }

    [[nodiscard]] std::string report_summary() const {
        if (!report_) return "No complete scan report is available.";
        return "Target: " + nudglet::diagnostics::to_string(report_->target) +
            "  |  Entries: " + std::to_string(report_->entries_scanned) +
            "  |  Files: " + std::to_string(report_->files_scanned) +
            "  |  Directories: " + std::to_string(report_->directories_scanned) +
            "  |  Suggested path changes: " + std::to_string(report_->changes.size()) +
            "  |  Links not followed: " + std::to_string(report_->symbolic_links_not_followed);
    }

    void show_selected_change() {
        if (!report_ || busy_) return;
        const int selected = changes_browser_->value();
        if (selected <= 0) return;
        const std::size_t index = page_index_ * kReviewPageSize + static_cast<std::size_t>(selected - 1);
        if (index >= report_->changes.size()) return;
        const auto text = detail_text(report_->changes[index], index + 1U);
        details_->value(text.c_str());
    }

    void poll_completion() {
        std::optional<JobResult> completed;
        {
            std::lock_guard lock(result_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        set_busy(false);
        if (completed->error) {
            report_.reset();
            changes_browser_->clear();
            const auto message = "Scan incomplete — " + nudglet::to_string(completed->error->code) +
                ": " + completed->error->message +
                "\n\nNo complete preview is available. No files were renamed or written.";
            details_->value(message.c_str());
            summary_->copy_label("Scan incomplete. Review the full error below; no files were changed.");
            set_status("Scan incomplete. The full error is shown in the review details.");
            update_page_controls();
            return;
        }
        if (!completed->report) {
            report_.reset();
            changes_browser_->clear();
            details_->value("No complete preview was produced. No files were changed.");
            summary_->copy_label("Scan incomplete; no preview is available.");
            set_status("No complete preview was produced.");
            return;
        }
        report_ = std::move(completed->report);
        page_index_ = 0U;
        const auto& report = *report_;
        const auto summary = report_summary();
        summary_->copy_label(summary.c_str());
        if (report.changes.empty()) {
            changes_browser_->clear();
            details_->value("No rename suggestions were produced for this target profile. The scan did not alter any files.");
            set_status("Preview complete. No filename changes were suggested; files remain untouched.");
        } else {
            render_page();
            set_status("Preview complete. Review each proposed rename and reason; no files were changed.");
        }
        page_->redraw();
    }

    Fl_Tabs* parent_tabs_{};
    FilenamePortabilityWorkspaceDependencies dependencies_;
    Fl_Group* page_{};
    Fl_Input* root_input_{};
    Fl_Choice* target_choice_{};
    Fl_Input* path_limit_input_{};
    Fl_Input* component_limit_input_{};
    Fl_Input* entry_limit_input_{};
    Fl_Button* browse_button_{};
    Fl_Button* scan_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Hold_Browser* changes_browser_{};
    Fl_Multiline_Input* details_{};
    std::array<ActionContext, 5U> contexts_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<JobResult> completion_;
    std::optional<FilenamePortabilityReport> report_;
    std::size_t page_index_{};
    bool busy_{};
    bool poll_scheduled_{};
};

FilenamePortabilityWorkspace::FilenamePortabilityWorkspace(
    Fl_Tabs& parent_tabs, FilenamePortabilityWorkspaceDependencies dependencies)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(dependencies))) {}

FilenamePortabilityWorkspace::~FilenamePortabilityWorkspace() = default;

} // namespace nudglet::desktop
