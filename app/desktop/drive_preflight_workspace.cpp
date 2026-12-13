// SPDX-License-Identifier: GPL-3.0-only
#include "drive_preflight_workspace.h"

#include "nudglet/diagnostics/drive_preflight.h"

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

namespace nudglet::desktop {
namespace {

using nudglet::diagnostics::DrivePreflightIssue;
using nudglet::diagnostics::DrivePreflightOptions;
using nudglet::diagnostics::DrivePreflightReport;
using nudglet::diagnostics::DriveTarget;
using nudglet::diagnostics::IssueSeverity;

constexpr std::size_t kMaximumRootPathBytes = 16U << 10U;
constexpr std::size_t kReviewPageSize = 25U;
constexpr std::size_t kMaximumDetailBytes = 1U << 20U;
constexpr double kPollIntervalSeconds = 0.10;
constexpr std::uintmax_t kFat32MaximumFileBytes = 4'294'967'295ULL;

enum class Action { choose_directory, choose_destination, scan, cancel, previous_page, next_page };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct JobResult {
    std::optional<DrivePreflightReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] bool parse_size(const Fl_Input& input, std::size_t minimum,
                              std::size_t maximum, std::size_t& result,
                              bool allow_zero = false) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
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

[[nodiscard]] bool parse_uintmax(const Fl_Input& input, std::uintmax_t minimum,
                                 std::uintmax_t maximum, std::uintmax_t& result) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::uintmax_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed < minimum ||
        parsed > maximum) {
        return false;
    }
    result = parsed;
    return true;
}

[[nodiscard]] std::string safe_display(std::string_view input) {
    struct HiddenSequence {
        std::string_view bytes;
        std::string_view escaped;
    };
    static constexpr std::array<HiddenSequence, 32U> hidden_sequences{{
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
        {"\xE2\x81\xA9", "\\u2069"}, {"\xE2\x81\xA0", "\\u2060"},
        {"\xE2\x81\xA1", "\\u2061"}, {"\xE2\x81\xA2", "\\u2062"},
        {"\xEF\xBB\xBF", "\\uFEFF"}, {"\xE2\x81\xA3", "\\u2063"},
    }};
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(input.size());
    for (std::size_t offset = 0U; offset < input.size();) {
        const auto byte = static_cast<unsigned char>(input[offset]);
        if (byte < 0x20U || byte == 0x7FU) {
            result.append("\\x");
            result.push_back(hex[byte >> 4U]);
            result.push_back(hex[byte & 0x0FU]);
            ++offset;
        } else if (byte == 0xC2U && offset + 1U < input.size() &&
                   static_cast<unsigned char>(input[offset + 1U]) >= 0x80U &&
                   static_cast<unsigned char>(input[offset + 1U]) <= 0x9FU) {
            const auto control = static_cast<unsigned char>(input[offset + 1U]);
            result.append("\\u00");
            result.push_back(hex[control >> 4U]);
            result.push_back(hex[control & 0x0FU]);
            offset += 2U;
        } else if (byte == '@') {
            result.push_back('@');
            ++offset;
        } else {
            bool hidden = false;
            for (const auto& sequence : hidden_sequences) {
                if (sequence.bytes.size() <= input.size() - offset &&
                    input.substr(offset, sequence.bytes.size()) == sequence.bytes) {
                    result.append(sequence.escaped);
                    offset += sequence.bytes.size();
                    hidden = true;
                    break;
                }
            }
            if (!hidden) result.push_back(input[offset++]);
        }
    }
    return result;
}

[[nodiscard]] std::string shorten_utf8(std::string value, std::size_t maximum_bytes) {
    if (value.size() <= maximum_bytes) return value;
    std::size_t end = maximum_bytes > 3U ? maximum_bytes - 3U : 0U;
    while (end > 0U && end < value.size() &&
           (static_cast<unsigned char>(value[end]) & 0xC0U) == 0x80U) {
        --end;
    }
    value.resize(end);
    value.append("...");
    return value;
}

[[nodiscard]] std::string issue_label(const DrivePreflightIssue& issue,
                                      std::size_t sequence_number) {
    const char* severity = issue.severity == IssueSeverity::error ? "ERROR" : "WARNING";
    std::string label = "#" + std::to_string(sequence_number) + "  [" + severity + "]  " +
        issue.code + "  —  " + safe_display(issue.relative_path);
    label = shorten_utf8(std::move(label), 220U);
    std::string browser_safe;
    browser_safe.reserve(label.size());
    for (const char character : label) {
        if (character == '@') browser_safe.append("\\x40");
        else browser_safe.push_back(character);
    }
    return browser_safe;
}

[[nodiscard]] std::string issue_detail(const DrivePreflightIssue& issue,
                                       std::size_t sequence_number) {
    std::string detail;
    detail.reserve(issue.relative_path.size() + issue.message.size() + issue.code.size() + 192U);
    detail.append("Finding ").append(std::to_string(sequence_number)).append(" of the retained findings\n");
    detail.append("Severity: ").append(nudglet::diagnostics::to_string(issue.severity)).append("\n");
    detail.append("Code: ").append(safe_display(issue.code)).append("\n\nRelative path:\n");
    detail.append(safe_display(issue.relative_path));
    detail.append("\n\nFinding:\n").append(safe_display(issue.message));
    if (detail.size() > kMaximumDetailBytes) {
        static constexpr std::string_view marker = "\n[Detail view reached its 1 MiB display cap.]\n";
        detail.resize(kMaximumDetailBytes - marker.size());
        detail.append(marker);
    }
    return detail;
}

void make_caption(int x, int y, int width, const char* text) {
    auto* caption = new Fl_Box(x, y, width, 20, text);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(12);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text,
                                     bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 34, text);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

} // namespace

class DrivePreflightWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs, DrivePreflightWorkspaceDependencies dependencies)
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

    static void issue_browser_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_issue();
    }

    static void configuration_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->invalidate_report();
    }

    static void target_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->update_file_size_control();
        self->invalidate_report();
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
        const int left = x + 22;
        const int full = std::max(100, width - 44);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Cross-Platform Drive Preflight");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 34, full, 32,
            "Check local filesystem compatibility before copying. Select an existing destination directory for actual mounted-volume evidence. Windows/FAT32 path units are UTF-16; macOS/Linux units are UTF-8 bytes. Analysis is local and read-only.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        const int source_column_width = (full - 12) / 2;
        const int destination_x = left + source_column_width + 12;
        const int path_button_width = std::min(128, std::max(80, source_column_width / 3));
        const int path_input_width = std::max(80, source_column_width - path_button_width - 10);
        make_caption(left, y + 67, source_column_width, "Directory to inspect");
        root_input_ = new Fl_Input(left, y + 88, path_input_width, 30);
        root_input_->textsize(12);
        root_input_->maximum_size(static_cast<int>(kMaximumRootPathBytes));
        root_input_->when(FL_WHEN_CHANGED);
        root_input_->callback(configuration_callback, this);
        browse_button_ = make_button(left + path_input_width + 10, y + 87, path_button_width,
                                     "Choose source...");
        make_caption(destination_x, y + 67, source_column_width, "Existing destination directory (optional)");
        destination_input_ = new Fl_Input(destination_x, y + 88, path_input_width, 30);
        destination_input_->textsize(12);
        destination_input_->maximum_size(static_cast<int>(kMaximumRootPathBytes));
        destination_input_->when(FL_WHEN_CHANGED);
        destination_input_->callback(configuration_callback, this);
        destination_browse_button_ = make_button(destination_x + path_input_width + 10, y + 87,
                                                 path_button_width, "Choose destination...");

        constexpr int gap = 10;
        const int row1_y = y + 124;
        const int target_width = 158;
        const int path_width = 148;
        const int component_width = 148;
        const int file_width = full - target_width - path_width - component_width - gap * 3;
        make_caption(left, row1_y, target_width, "Target profile");
        target_choice_ = new Fl_Choice(left, row1_y + 20, target_width, 28);
        target_choice_->add("Windows");
        target_choice_->add("macOS");
        target_choice_->add("Linux");
        target_choice_->add("FAT32");
        target_choice_->value(0);
        target_choice_->callback(target_callback, this);

        const int path_x = left + target_width + gap;
        make_caption(path_x, row1_y, path_width, "Path limit (0 = default)");
        path_limit_input_ = new Fl_Input(path_x, row1_y + 20, path_width, 28);
        path_limit_input_->value("0");
        path_limit_input_->maximum_size(5);
        path_limit_input_->when(FL_WHEN_CHANGED);
        path_limit_input_->callback(configuration_callback, this);

        const int component_x = path_x + path_width + gap;
        make_caption(component_x, row1_y, component_width, "Component limit");
        component_limit_input_ = new Fl_Input(component_x, row1_y + 20, component_width, 28);
        component_limit_input_->value("255");
        component_limit_input_->maximum_size(5);
        component_limit_input_->when(FL_WHEN_CHANGED);
        component_limit_input_->callback(configuration_callback, this);

        const int file_x = component_x + component_width + gap;
        make_caption(file_x, row1_y, file_width, "FAT32 maximum file bytes");
        file_size_limit_input_ = new Fl_Input(file_x, row1_y + 20, file_width, 28);
        file_size_limit_input_->value("4294967295");
        file_size_limit_input_->maximum_size(10);
        file_size_limit_input_->when(FL_WHEN_CHANGED);
        file_size_limit_input_->callback(configuration_callback, this);

        const int row2_y = y + 176;
        const int entries_width = (full - gap * 3) / 4;
        const int issues_width = entries_width;
        const int collisions_width = entries_width;
        const int depth_width = full - entries_width - issues_width - collisions_width - gap * 3;
        make_caption(left, row2_y, entries_width, "Entry scan limit");
        entries_limit_input_ = new Fl_Input(left, row2_y + 20, entries_width, 28);
        entries_limit_input_->value("50000");
        entries_limit_input_->maximum_size(6);
        entries_limit_input_->when(FL_WHEN_CHANGED);
        entries_limit_input_->callback(configuration_callback, this);

        const int issues_x = left + entries_width + gap;
        make_caption(issues_x, row2_y, issues_width, "Retained findings");
        issues_limit_input_ = new Fl_Input(issues_x, row2_y + 20, issues_width, 28);
        issues_limit_input_->value("10000");
        issues_limit_input_->maximum_size(6);
        issues_limit_input_->when(FL_WHEN_CHANGED);
        issues_limit_input_->callback(configuration_callback, this);

        const int collisions_x = issues_x + issues_width + gap;
        make_caption(collisions_x, row2_y, collisions_width, "Collision entries (0 = off)");
        collisions_limit_input_ = new Fl_Input(collisions_x, row2_y + 20, collisions_width, 28);
        collisions_limit_input_->value("20000");
        collisions_limit_input_->maximum_size(6);
        collisions_limit_input_->when(FL_WHEN_CHANGED);
        collisions_limit_input_->callback(configuration_callback, this);

        const int depth_x = collisions_x + collisions_width + gap;
        make_caption(depth_x, row2_y, depth_width, "Maximum depth");
        depth_limit_input_ = new Fl_Input(depth_x, row2_y + 20, depth_width, 28);
        depth_limit_input_->value("128");
        depth_limit_input_->maximum_size(3);
        depth_limit_input_->when(FL_WHEN_CHANGED);
        depth_limit_input_->callback(configuration_callback, this);

        const int row3_y = y + 228;
        const int path_bytes_width = (full - gap) / 2;
        const int total_bytes_width = full - path_bytes_width - gap;
        make_caption(left, row3_y, path_bytes_width, "Relative path byte limit");
        relative_path_bytes_input_ = new Fl_Input(left, row3_y + 20, path_bytes_width, 28);
        relative_path_bytes_input_->value("16384");
        relative_path_bytes_input_->maximum_size(5);
        relative_path_bytes_input_->when(FL_WHEN_CHANGED);
        relative_path_bytes_input_->callback(configuration_callback, this);

        const int total_x = left + path_bytes_width + gap;
        make_caption(total_x, row3_y, total_bytes_width, "Aggregate path bytes");
        total_path_bytes_input_ = new Fl_Input(total_x, row3_y + 20, total_bytes_width, 28);
        total_path_bytes_input_->value("33554432");
        total_path_bytes_input_->maximum_size(8);
        total_path_bytes_input_->when(FL_WHEN_CHANGED);
        total_path_bytes_input_->callback(configuration_callback, this);

        scan_button_ = make_button(left, y + 270, 184, "Run read-only preflight", true);
        cancel_button_ = make_button(left + 194, y + 270, 102, "Cancel scan");
        cancel_button_->deactivate();
        previous_button_ = make_button(left + 306, y + 270, 106, "Previous page");
        previous_button_->deactivate();
        next_button_ = make_button(left + 422, y + 270, 106, "Next page");
        next_button_->deactivate();
        status_ = new Fl_Box(left + 540, y + 270, std::max(100, full - 540), 34,
                             "Choose a directory to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        summary_ = new Fl_Box(left, y + 308, full, 38,
                              "No report yet. The selected directory will remain untouched.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(11);

        make_caption(left, y + 347, full,
                     "Coverage and limitations — includes incomplete-scan and truncation state");
        coverage_ = new Fl_Multiline_Input(left, y + 367, full, 90);
        coverage_->textsize(11);
        coverage_->readonly(1);
        coverage_->maximum_size(static_cast<int>(kMaximumDetailBytes));
        coverage_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        coverage_->value("No report available. The analysis is local and read-only.");

        make_caption(left, y + 460, full,
                     "All retained findings — use pages to review each entry, then select one for full detail");
        issues_browser_ = new Fl_Hold_Browser(left, y + 480, full, 137);
        issues_browser_->textsize(11);
        issues_browser_->callback(issue_browser_callback, this);

        make_caption(left, y + 622, full, "Selected finding details");
        details_ = new Fl_Multiline_Input(left, y + 642, full, std::max(100, height - 664));
        details_->textsize(11);
        details_->readonly(1);
        details_->maximum_size(static_cast<int>(kMaximumDetailBytes));
        details_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        details_->value("A preflight only reports compatibility concerns. It never changes files.");

        bind(browse_button_, Action::choose_directory, 0U);
        bind(destination_browse_button_, Action::choose_destination, 1U);
        bind(scan_button_, Action::scan, 2U);
        bind(cancel_button_, Action::cancel, 3U);
        bind(previous_button_, Action::previous_page, 4U);
        bind(next_button_, Action::next_page, 5U);
        page_->end();
        parent_tabs_->end();
        update_file_size_control();
    }

    void set_status(std::string_view text) {
        const std::string copy(text);
        status_->copy_label(copy.c_str());
    }

    void invalidate_report() {
        if (busy_ || (!report_ && !had_report_)) return;
        report_.reset();
        had_report_ = false;
        page_index_ = 0U;
        issues_browser_->clear();
        previous_button_->deactivate();
        next_button_->deactivate();
        summary_->copy_label("Directory or scan settings changed. Run a new preflight to review current results.");
        coverage_->value("The previous coverage report was cleared because the selected directory or limits changed.");
        details_->value("The previous findings were cleared because the selected directory or limits changed.");
        set_status("Report cleared. Run a new preflight to inspect the updated selection.");
    }

    void update_file_size_control() {
        if (file_size_limit_input_ == nullptr || target_choice_ == nullptr) return;
        if (target_choice_->value() == 3) file_size_limit_input_->activate();
        else file_size_limit_input_->deactivate();
    }

    void set_busy(bool busy) {
        busy_ = busy;
        root_input_->activate();
        destination_input_->activate();
        target_choice_->activate();
        path_limit_input_->activate();
        component_limit_input_->activate();
        file_size_limit_input_->activate();
        entries_limit_input_->activate();
        issues_limit_input_->activate();
        collisions_limit_input_->activate();
        depth_limit_input_->activate();
        relative_path_bytes_input_->activate();
        total_path_bytes_input_->activate();
        browse_button_->activate();
        destination_browse_button_->activate();
        scan_button_->activate();
        issues_browser_->activate();
        if (busy) {
            root_input_->deactivate();
            destination_input_->deactivate();
            target_choice_->deactivate();
            path_limit_input_->deactivate();
            component_limit_input_->deactivate();
            file_size_limit_input_->deactivate();
            entries_limit_input_->deactivate();
            issues_limit_input_->deactivate();
            collisions_limit_input_->deactivate();
            depth_limit_input_->deactivate();
            relative_path_bytes_input_->deactivate();
            total_path_bytes_input_->deactivate();
            browse_button_->deactivate();
            destination_browse_button_->deactivate();
            scan_button_->deactivate();
            issues_browser_->deactivate();
            cancel_button_->activate();
            previous_button_->deactivate();
            next_button_->deactivate();
            return;
        }
        cancel_button_->deactivate();
        update_file_size_control();
        update_page_controls();
    }

    [[nodiscard]] std::optional<DrivePreflightOptions> read_options() {
        DrivePreflightOptions options;
        switch (target_choice_->value()) {
        case 0: options.target = DriveTarget::windows; break;
        case 1: options.target = DriveTarget::macos; break;
        case 2: options.target = DriveTarget::linux; break;
        case 3: options.target = DriveTarget::fat32; break;
        default:
            set_status("Choose Windows, macOS, Linux, or FAT32 as the destination profile.");
            return std::nullopt;
        }

        if (!parse_size(*path_limit_input_, 1U,
                        nudglet::diagnostics::kDrivePreflightMaximumPathBytes,
                        options.max_path_length, true)) {
            set_status("Path limit must be 0 (target default) or from 1 through 32,768 target units.");
            return std::nullopt;
        }
        if (!parse_size(*component_limit_input_, 1U,
                        nudglet::diagnostics::kDrivePreflightMaximumComponentLength,
                        options.max_component_length)) {
            set_status("Component limit must be from 1 through 32,768 target units.");
            return std::nullopt;
        }
        if (options.target == DriveTarget::fat32 &&
            !parse_uintmax(*file_size_limit_input_, 1U, kFat32MaximumFileBytes,
                           options.max_file_size)) {
            set_status("FAT32 file size must be from 1 through 4,294,967,295 bytes.");
            return std::nullopt;
        }
        if (!parse_size(*entries_limit_input_, 1U,
                        nudglet::diagnostics::kDrivePreflightMaximumEntries,
                        options.max_entries)) {
            set_status("Entry scan limit must be from 1 through 250,000.");
            return std::nullopt;
        }
        if (!parse_size(*issues_limit_input_, 1U,
                        nudglet::diagnostics::kDrivePreflightMaximumIssues,
                        options.max_issues)) {
            set_status("Retained findings must be from 1 through 100,000.");
            return std::nullopt;
        }
        if (!parse_size(*collisions_limit_input_, 0U,
                        nudglet::diagnostics::kDrivePreflightMaximumCollisionEntries,
                        options.max_collision_entries, true)) {
            set_status("Collision entries must be 0 (disabled) or from 1 through 100,000.");
            return std::nullopt;
        }
        if (!parse_size(*depth_limit_input_, 1U,
                        nudglet::diagnostics::kDrivePreflightMaximumDepth,
                        options.max_depth)) {
            set_status("Maximum depth must be from 1 through 256.");
            return std::nullopt;
        }
        if (!parse_size(*relative_path_bytes_input_, 1U,
                        nudglet::diagnostics::kDrivePreflightMaximumPathBytes,
                        options.max_relative_path_bytes)) {
            set_status("Relative path byte limit must be from 1 through 32,768.");
            return std::nullopt;
        }
        if (!parse_size(*total_path_bytes_input_, 1U,
                        nudglet::diagnostics::kDrivePreflightMaximumTotalPathBytes,
                        options.max_total_path_bytes)) {
            set_status("Aggregate path byte limit must be from 1 through 67,108,864.");
            return std::nullopt;
        }
        const char* destination_text = destination_input_->value();
        if (destination_text != nullptr && destination_text[0] != '\0') {
            const std::string text(destination_text);
            if (text.size() > kMaximumRootPathBytes) {
                set_status("The destination directory path exceeds the desktop's 16 KiB input limit.");
                return std::nullopt;
            }
            try {
                options.destination_path = std::filesystem::u8path(text);
            } catch (const std::exception&) {
                set_status("The destination directory path could not be represented as UTF-8.");
                return std::nullopt;
            }
        }
        return options;
    }

    [[nodiscard]] std::optional<std::filesystem::path> selected_root() {
        const char* raw = root_input_->value();
        if (raw == nullptr || raw[0] == '\0') {
            set_status("Choose or enter a directory before starting the preflight.");
            return std::nullopt;
        }
        const std::string text(raw);
        if (text.size() > kMaximumRootPathBytes) {
            set_status("The directory path exceeds the desktop's 16 KiB input limit.");
            return std::nullopt;
        }
        try {
            return std::filesystem::u8path(text);
        } catch (const std::exception&) {
            set_status("The directory path could not be represented as UTF-8.");
            return std::nullopt;
        }
    }

    void choose_directory() {
        if (busy_) return;
        std::optional<std::filesystem::path> selected_path;
        if (dependencies_.choose_source) {
            std::string error;
            try {
                selected_path = dependencies_.choose_source(error);
            } catch (...) {
                set_status("The source directory picker failed.");
                return;
            }
            if (!error.empty()) {
                set_status("Source directory picker: " + safe_display(error));
                return;
            }
        } else {
            Fl_Native_File_Chooser chooser;
            chooser.title("Choose a directory for read-only drive preflight");
            chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
            chooser.options(0);
            const int result = chooser.show();
            if (result != 0) {
                if (chooser.error() != 0) set_status("The native directory picker could not open.");
                return;
            }
            const char* selected = chooser.filename();
            if (selected != nullptr && selected[0] != '\0') selected_path = std::filesystem::path(selected);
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
            set_status("The selected directory path exceeds the desktop's 16 KiB input limit.");
            return;
        }
        root_input_->value(path.c_str());
        invalidate_report();
        set_status("Directory selected. Review the target and limits, then run the read-only preflight.");
    }

    void choose_destination_directory() {
        if (busy_) return;
        std::optional<std::filesystem::path> selected_path;
        if (dependencies_.choose_destination) {
            std::string error;
            try {
                selected_path = dependencies_.choose_destination(error);
            } catch (...) {
                set_status("The destination directory picker failed.");
                return;
            }
            if (!error.empty()) {
                set_status("Destination directory picker: " + safe_display(error));
                return;
            }
        } else {
            Fl_Native_File_Chooser chooser;
            chooser.title("Choose an existing destination directory to inspect read-only");
            chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
            chooser.options(0);
            const int result = chooser.show();
            if (result != 0) {
                if (chooser.error() != 0) set_status("The native destination directory picker could not open.");
                return;
            }
            const char* selected = chooser.filename();
            if (selected != nullptr && selected[0] != '\0') selected_path = std::filesystem::path(selected);
        }
        if (!selected_path || selected_path->empty()) return;
        std::string path;
        try {
            const auto encoded = selected_path->u8string();
            path.assign(reinterpret_cast<const char*>(encoded.data()), encoded.size());
        } catch (const std::exception&) {
            set_status("The selected destination path could not be represented as UTF-8.");
            return;
        }
        if (path.size() > kMaximumRootPathBytes) {
            set_status("The selected destination path exceeds the desktop's 16 KiB input limit.");
            return;
        }
        destination_input_->value(path.c_str());
        invalidate_report();
        set_status("Destination directory selected. Its mounted-volume evidence will be included when available.");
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
        had_report_ = false;
        page_index_ = 0U;
        issues_browser_->clear();
        coverage_->value("Scanning locally. Coverage and limitations will be shown when the core returns its report.");
        details_->value("Scanning the selected directory. No files are being changed.");
        summary_->copy_label("Preflight in progress. The selected directory remains untouched.");
        set_busy(true);
        set_status("Scanning locally. Cancel is available; the operation is read-only.");
        try {
            worker_ = std::jthread([this, root = *root, options = *options, token](
                                       std::stop_token thread_stop) mutable {
                JobResult result;
                try {
                    auto operation = dependencies_.preflight
                        ? dependencies_.preflight(root, options, token)
                        : nudglet::diagnostics::preflight_directory(root, options, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&operation)) {
                        result.error = *error;
                    } else {
                        result.report = std::get<DrivePreflightReport>(std::move(operation));
                    }
                } catch (const std::exception&) {
                    result.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "The drive preflight stopped after an internal processing error."};
                } catch (...) {
                    result.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "The drive preflight stopped after an internal processing error."};
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    result.report.reset();
                    result.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::cancelled,
                        "The drive preflight was cancelled. No complete report is available."};
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(result);
            });
            schedule_poll();
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The preflight worker could not be started. No files were changed.");
            summary_->copy_label("No report was produced because the local worker could not be started.");
            coverage_->value("No coverage report is available.");
            details_->value("The directory was not modified.");
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_directory:
            choose_directory();
            break;
        case Action::choose_destination:
            choose_destination_directory();
            break;
        case Action::scan:
            start_scan();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The preflight is stopping; the directory remains untouched.");
            }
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
        }
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        if (!report_ || report_->issues.empty()) return 0U;
        return (report_->issues.size() + kReviewPageSize - 1U) / kReviewPageSize;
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
        issues_browser_->clear();
        if (!report_ || report_->issues.empty()) {
            details_->value("No findings were retained for this report. Review coverage and limitations above before drawing conclusions.");
            update_page_controls();
            return;
        }
        const std::size_t first = page_index_ * kReviewPageSize;
        const std::size_t last = std::min(report_->issues.size(), first + kReviewPageSize);
        for (std::size_t index = first; index < last; ++index) {
            const auto label = issue_label(report_->issues[index], index + 1U);
            issues_browser_->add(label.c_str());
        }
        issues_browser_->value(0);
        details_->value("Select a finding to inspect its complete retained path, severity, code, and message.");
        const std::string page_status = "Showing findings " + std::to_string(first + 1U) + "–" +
            std::to_string(last) + " of " + std::to_string(report_->issues.size()) +
            " retained findings.";
        const std::string summary = report_summary() + "  |  " + page_status;
        summary_->copy_label(summary.c_str());
        update_page_controls();
    }

    [[nodiscard]] std::string report_summary() const {
        if (!report_) return "No complete report is available.";
        return "Target: " + nudglet::diagnostics::to_string(report_->target) +
            "  |  Destination volume: " +
            (report_->destination_path_selected && report_->destination_filesystem.filesystem_type_known
                 ? safe_display(report_->destination_filesystem.filesystem_type) : "unknown") +
            "  |  Entries: " + std::to_string(report_->entries_scanned) +
            "  |  Files: " + std::to_string(report_->files_scanned) +
            "  |  Directories: " + std::to_string(report_->directories_scanned) +
            "  |  Findings retained: " + std::to_string(report_->issues.size());
    }

    [[nodiscard]] std::string coverage_text() const {
        if (!report_) return "No report available.";
        std::string text;
        text.reserve(1024U);
        text.append("Scan status: ").append(report_->scan_incomplete ?
            "INCOMPLETE — some directory entries or metadata could not be checked.\n" :
            "Traversal completed within the configured scan limits.\n");
        text.append("Source filesystem: ").append(report_->source_filesystem.filesystem_type_known ?
            safe_display(report_->source_filesystem.filesystem_type) : "unknown").append("\n");
        text.append("Source feature evidence:\n");
        for (const auto& feature : report_->source_filesystem.features) {
            text.append("• ").append(safe_display(feature.name)).append(": ")
                .append(nudglet::diagnostics::to_string(feature.state)).append(" — ")
                .append(safe_display(feature.detail)).append("\n");
        }
        text.append("Destination filesystem: ").append(report_->destination_path_selected &&
            report_->destination_filesystem.filesystem_type_known ?
            safe_display(report_->destination_filesystem.filesystem_type) : "unknown").append("\n");
        text.append("Destination feature evidence:\n");
        for (const auto& feature : report_->destination_filesystem.features) {
            text.append("• ").append(safe_display(feature.name)).append(": ")
                .append(nudglet::diagnostics::to_string(feature.state)).append(" — ")
                .append(safe_display(feature.detail)).append("\n");
        }
        text.append("Finding coverage: ").append(report_->issues_truncated ?
            "TRUNCATED — more findings may exist than are shown.\n" :
            "No finding-list truncation reported.\n");
        text.append("Collision coverage: ").append(report_->collision_checks_truncated ?
            "TRUNCATED OR DISABLED — case/normalization collisions may have been missed.\n" :
            "No collision-check truncation reported.\n");
        if (report_->limitations.empty()) {
            text.append("Core limitations: none reported.\n");
        } else {
            text.append("Core limitations (all reported):\n");
            for (const auto& limitation : report_->limitations) {
                text.append("• ").append(safe_display(limitation)).append("\n");
            }
        }
        text.append("\nProfile caveat: actual destination-volume settings and copy-tool behavior can differ from these rules.");
        text.append("\nRead-only guarantee: this report does not rename, create, delete, or modify files.");
        if (text.size() > kMaximumDetailBytes) {
            static constexpr std::string_view marker = "\n[Coverage display reached its 1 MiB cap.]\n";
            text.resize(kMaximumDetailBytes - marker.size());
            text.append(marker);
        }
        return text;
    }

    void show_selected_issue() {
        if (!report_ || busy_) return;
        const int selected = issues_browser_->value();
        if (selected <= 0) return;
        const std::size_t index = page_index_ * kReviewPageSize +
                                  static_cast<std::size_t>(selected - 1);
        if (index >= report_->issues.size()) return;
        const auto text = issue_detail(report_->issues[index], index + 1U);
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
            had_report_ = false;
            issues_browser_->clear();
            const std::string text = "Preflight did not produce a complete report — " +
                nudglet::to_string(completed->error->code) + ": " +
                safe_display(completed->error->message) +
                "\n\nNo partial findings are presented as a completed scan. The selected directory was not modified.";
            details_->value(text.c_str());
            coverage_->value("No complete coverage report is available. Review the full error in the details panel.");
            summary_->copy_label("Preflight incomplete. No complete report is available; no files were changed.");
            set_status("Preflight incomplete. The error is shown in full in the details panel.");
            update_page_controls();
            return;
        }
        if (!completed->report) {
            report_.reset();
            had_report_ = false;
            issues_browser_->clear();
            coverage_->value("No coverage report is available.");
            details_->value("No report was produced. The directory was not modified.");
            summary_->copy_label("Preflight incomplete; no report is available.");
            set_status("No report was produced. No files were changed.");
            return;
        }

        report_ = std::move(completed->report);
        had_report_ = true;
        page_index_ = 0U;
        const std::string coverage = coverage_text();
        coverage_->value(coverage.c_str());
        const std::string summary = report_summary();
        summary_->copy_label(summary.c_str());
        if (report_->issues.empty()) {
            issues_browser_->clear();
            details_->value("No findings were retained. Read the coverage and limitations panel carefully; no files were changed.");
            set_status(report_->scan_incomplete ?
                "Scan returned no findings but coverage is incomplete; review limitations." :
                "Preflight complete. Review coverage and limitations; no files were changed.");
            update_page_controls();
        } else {
            render_page();
            set_status(report_->scan_incomplete || report_->issues_truncated ||
                       report_->collision_checks_truncated
                ? "Report ready with incomplete or truncated coverage; review every indicator and finding."
                : "Preflight complete. Review all findings and limitations; no files were changed.");
        }
        page_->redraw();
    }

    Fl_Tabs* parent_tabs_{};
    DrivePreflightWorkspaceDependencies dependencies_;
    Fl_Group* page_{};
    Fl_Input* root_input_{};
    Fl_Input* destination_input_{};
    Fl_Choice* target_choice_{};
    Fl_Input* path_limit_input_{};
    Fl_Input* component_limit_input_{};
    Fl_Input* file_size_limit_input_{};
    Fl_Input* entries_limit_input_{};
    Fl_Input* issues_limit_input_{};
    Fl_Input* collisions_limit_input_{};
    Fl_Input* depth_limit_input_{};
    Fl_Input* relative_path_bytes_input_{};
    Fl_Input* total_path_bytes_input_{};
    Fl_Button* browse_button_{};
    Fl_Button* destination_browse_button_{};
    Fl_Button* scan_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Multiline_Input* coverage_{};
    Fl_Hold_Browser* issues_browser_{};
    Fl_Multiline_Input* details_{};
    std::array<ActionContext, 6U> contexts_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<JobResult> completion_;
    std::optional<DrivePreflightReport> report_;
    std::size_t page_index_{};
    bool busy_{};
    bool had_report_{};
    bool poll_scheduled_{};
};

DrivePreflightWorkspace::DrivePreflightWorkspace(
    Fl_Tabs& parent_tabs, DrivePreflightWorkspaceDependencies dependencies)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(dependencies))) {}

DrivePreflightWorkspace::~DrivePreflightWorkspace() = default;

} // namespace nudglet::desktop
