// SPDX-License-Identifier: GPL-3.0-only
#include "secret_scanner_workspace.h"

#include "nudglet/diagnostics/secret_scanner.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <exception>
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

using nudglet::diagnostics::SecretScannerOptions;
using nudglet::diagnostics::SecretScanReport;

constexpr std::size_t kFindingPageSize = 25U;
constexpr std::size_t kMaximumRootPathBytes = 16U << 10U;
constexpr std::size_t kMaximumDisplayBytes = 256U << 10U;
constexpr double kPollIntervalSeconds = 0.10;

enum class Action { choose_directory, scan, cancel, previous_page, next_page };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<SecretScanReport> report;
    std::optional<nudglet::OperationError> error;
};

void make_caption(int x, int y, int width, const char* text) {
    auto* box = new Fl_Box(x, y, width, 22, text);
    box->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    box->labelfont(FL_HELVETICA_BOLD);
    box->labelsize(13);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 34, text);
    button->labelsize(13);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] Fl_Input* make_number_input(int x, int y, int width, std::size_t initial,
                                           std::size_t maximum_digits = 12U) {
    auto* input = new Fl_Input(x, y, width, 30);
    const std::string value = std::to_string(initial);
    input->value(value.c_str());
    input->maximum_size(static_cast<int>(maximum_digits));
    input->textsize(13);
    input->when(FL_WHEN_CHANGED);
    return input;
}

[[nodiscard]] bool parse_limit(const Fl_Input& input, std::size_t hard_maximum,
                               std::size_t& result, bool allow_zero = false) {
    const char* value = input.value();
    if (value == nullptr || value[0] == '\0') return false;
    const std::string_view text(value);
    std::size_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() ||
        (!allow_zero && parsed == 0U) || parsed > hard_maximum) {
        return false;
    }
    result = parsed;
    return true;
}

[[nodiscard]] std::string safe_display(std::string_view value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    struct HiddenSequence {
        std::string_view bytes;
        std::string_view escaped;
    };
    static constexpr std::array<HiddenSequence, 11U> hidden_sequences{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    std::string result;
    result.reserve(value.size());
    for (std::size_t offset = 0U; offset < value.size();) {
        bool hidden = false;
        for (const auto& sequence : hidden_sequences) {
            if (sequence.bytes.size() <= value.size() - offset &&
                value.substr(offset, sequence.bytes.size()) == sequence.bytes) {
                result.append(sequence.escaped);
                offset += sequence.bytes.size();
                hidden = true;
                break;
            }
        }
        if (hidden) continue;
        const auto byte = static_cast<unsigned char>(value[offset]);
        if (byte < 0x20U || byte == 0x7fU) {
            result.append("\\x");
            result.push_back(hex[byte >> 4U]);
            result.push_back(hex[byte & 0x0fU]);
            ++offset;
        } else {
            result.push_back(value[offset++]);
        }
    }
    return result;
}

[[nodiscard]] std::string shorten(std::string value, std::size_t maximum_bytes = 184U) {
    if (value.size() <= maximum_bytes) return value;
    std::size_t prefix = maximum_bytes - 3U;
    while (prefix > 0U && (static_cast<unsigned char>(value[prefix]) & 0xc0U) == 0x80U) --prefix;
    value.resize(prefix);
    value.append("...");
    return value;
}

void append_bounded(std::string& output, std::string_view value, std::size_t cap = kMaximumDisplayBytes) {
    if (output.size() >= cap) return;
    std::size_t amount = std::min(value.size(), cap - output.size());
    if (amount < value.size()) {
        while (amount > 0U && (static_cast<unsigned char>(value[amount]) & 0xc0U) == 0x80U) --amount;
    }
    output.append(value.substr(0U, amount));
}

[[nodiscard]] std::string finding_label(const nudglet::diagnostics::SecretScanFinding& finding,
                                        std::size_t sequence) {
    std::string label = "#" + std::to_string(sequence) + "  [" +
        std::string(nudglet::diagnostics::to_string(finding.severity)) + " " +
        std::string(nudglet::diagnostics::to_string(finding.kind)) + "]  " +
        safe_display(finding.path) + ":" + std::to_string(finding.line_number) + ":" +
        std::to_string(finding.column_number);
    label = shorten(std::move(label));
    std::string browser_safe;
    browser_safe.reserve(label.size());
    for (const char character : label) {
        if (character == '@') browser_safe.append("\\x40");
        else browser_safe.push_back(character);
    }
    return browser_safe;
}

} // namespace

class SecretScannerWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) {
        build_page();
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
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
        self->poll_completion();
        Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    static void finding_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_finding();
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
        page_ = new Fl_Group(x, y, width, height, "Secret Scanner");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 32, full, 48,
            "Inspect a selected project folder locally. The scan is read-only, never uploads files, and returns only redacted findings. Raw matched values are not available to this workspace. High-entropy candidates require nearby credential context by default; context-free mode may add false positives.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(13);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        make_caption(left, y + 82, full, "Project folder");
        root_input_ = new Fl_Input(left, y + 105, full - 182, 32);
        root_input_->textsize(13);
        root_input_->maximum_size(static_cast<int>(kMaximumRootPathBytes));
        browse_button_ = make_button(left + full - 170, y + 104, 170, "Choose folder...");

        const SecretScannerOptions defaults;
        constexpr int gap = 12;
        const int field_width = std::max(100, (full - 3 * gap) / 4);
        const int row_one_y = y + 145;
        make_caption(left, row_one_y, field_width, "Maximum depth (0–32)");
        depth_input_ = make_number_input(left, row_one_y + 22, field_width, defaults.maximum_depth, 3U);
        const int files_x = left + field_width + gap;
        make_caption(files_x, row_one_y, field_width, "Maximum files (1–10,000)");
        files_input_ = make_number_input(files_x, row_one_y + 22, field_width, defaults.maximum_files, 5U);
        const int entries_x = files_x + field_width + gap;
        make_caption(entries_x, row_one_y, field_width, "Maximum directory entries");
        entries_input_ = make_number_input(entries_x, row_one_y + 22, field_width,
                                           defaults.maximum_directory_entries, 6U);
        const int findings_x = entries_x + field_width + gap;
        make_caption(findings_x, row_one_y, field_width, "Maximum findings (1–5,000)");
        findings_input_ = make_number_input(findings_x, row_one_y + 22, field_width,
                                            defaults.maximum_findings, 5U);

        const int row_two_y = y + 204;
        make_caption(left, row_two_y, field_width, "Maximum bytes per file");
        file_bytes_input_ = make_number_input(left, row_two_y + 22, field_width,
                                              defaults.maximum_file_bytes, 8U);
        make_caption(files_x, row_two_y, field_width, "Maximum total bytes");
        total_bytes_input_ = make_number_input(files_x, row_two_y + 22, field_width,
                                               defaults.maximum_total_bytes, 9U);
        make_caption(entries_x, row_two_y, field_width, "Maximum report bytes");
        result_bytes_input_ = make_number_input(entries_x, row_two_y + 22, field_width,
                                                defaults.maximum_result_bytes, 8U);
        all_token_shapes_ = new Fl_Check_Button(findings_x, row_two_y + 27, field_width, 28,
            "Context-free entropy candidates");
        all_token_shapes_->labelsize(12);
        all_token_shapes_->down_box(FL_DOWN_BOX);
        all_token_shapes_->tooltip("Include token-shaped high-entropy values without nearby credential labels; this can add false positives.");

        scan_button_ = make_button(left, y + 266, 178, "Scan folder", true);
        cancel_button_ = make_button(left + 190, y + 266, 110, "Cancel scan");
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 314, y + 266, std::max(100, full - 314), 34,
                             "Choose a project folder to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        summary_ = new Fl_Box(left, y + 304, full, 54,
            "Coverage appears here after the scan, including skipped paths and any traversal, finding, or report truncation.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(12);

        make_caption(left, y + 360, full, "Findings — values remain masked; select a row for redacted context");
        findings_browser_ = new Fl_Hold_Browser(left, y + 383, full, 212);
        findings_browser_->textsize(12);
        findings_browser_->callback(finding_callback, this);

        previous_button_ = make_button(left, y + 602, 112, "Previous page");
        next_button_ = make_button(left + 122, y + 602, 112, "Next page");
        previous_button_->deactivate();
        next_button_->deactivate();
        page_status_ = new Fl_Box(left + 250, y + 602, std::max(100, full - 250), 34,
                                  "No findings to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        page_status_->labelsize(12);

        make_caption(left, y + 638, full, "Selected finding detail (redacted)");
        detail_view_ = new Fl_Multiline_Input(left, y + 661, full, 78);
        detail_view_->readonly(1);
        detail_view_->textsize(12);
        detail_view_->maximum_size(static_cast<int>(kMaximumDisplayBytes));
        detail_view_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        detail_view_->value("Select a finding to see its relative path, line, column, classification, and redacted snippet. The core does not retain raw matched values, so they cannot be revealed.");

        make_caption(left, y + 741, full, "Skipped paths and reasons");
        skipped_view_ = new Fl_Multiline_Input(left, y + 764, full, std::max(48, height - 786));
        skipped_view_->readonly(1);
        skipped_view_->textsize(11);
        skipped_view_->maximum_size(static_cast<int>(kMaximumDisplayBytes));
        skipped_view_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        skipped_view_->value("Unsupported, binary, inaccessible, invalid-encoding, and excluded entries are summarized here after scanning.");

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

    [[nodiscard]] std::optional<std::filesystem::path> selected_root() {
        const char* value = root_input_->value();
        if (value == nullptr || value[0] == '\0') {
            set_status("Choose a project folder before starting the scan.");
            return std::nullopt;
        }
        const std::string path_text(value);
        if (path_text.size() > kMaximumRootPathBytes) {
            set_status("The selected folder path exceeds the 16 KiB desktop path limit.");
            return std::nullopt;
        }
        try {
            return std::filesystem::u8path(path_text);
        } catch (const std::exception&) {
            set_status("The selected folder path could not be represented as UTF-8.");
            return std::nullopt;
        }
    }

    [[nodiscard]] std::optional<SecretScannerOptions> read_options() {
        SecretScannerOptions options;
        if (!parse_limit(*depth_input_, nudglet::diagnostics::kSecretScannerMaximumDepth,
                         options.maximum_depth, true)) {
            set_status("Maximum depth must be an integer from 0 through 32.");
            return std::nullopt;
        }
        if (!parse_limit(*files_input_, nudglet::diagnostics::kSecretScannerMaximumFiles,
                         options.maximum_files)) {
            set_status("Maximum files must be an integer from 1 through 10,000.");
            return std::nullopt;
        }
        if (!parse_limit(*entries_input_, nudglet::diagnostics::kSecretScannerMaximumDirectoryEntries,
                         options.maximum_directory_entries)) {
            set_status("Maximum directory entries must be an integer within the 100,000-entry limit.");
            return std::nullopt;
        }
        if (!parse_limit(*findings_input_, nudglet::diagnostics::kSecretScannerMaximumFindings,
                         options.maximum_findings)) {
            set_status("Maximum findings must be an integer from 1 through 5,000.");
            return std::nullopt;
        }
        if (!parse_limit(*file_bytes_input_, nudglet::diagnostics::kSecretScannerMaximumFileBytes,
                         options.maximum_file_bytes)) {
            set_status("Maximum bytes per file must be an integer within the 2 MiB hard limit.");
            return std::nullopt;
        }
        if (!parse_limit(*total_bytes_input_, nudglet::diagnostics::kSecretScannerMaximumTotalBytes,
                         options.maximum_total_bytes)) {
            set_status("Maximum total bytes must be an integer within the 100 MiB hard limit.");
            return std::nullopt;
        }
        if (!parse_limit(*result_bytes_input_, nudglet::diagnostics::kSecretScannerMaximumResultBytes,
                         options.maximum_result_bytes)) {
            set_status("Maximum report bytes must be an integer within the 4 MiB hard limit.");
            return std::nullopt;
        }
        options.require_secret_context = all_token_shapes_->value() == 0;
        return options;
    }

    void choose_directory() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose a project folder to scan locally");
        chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
        chooser.options(0);
        const int result = chooser.show();
        if (result != 0) {
            if (chooser.error() != 0) set_status("The native folder picker could not open.");
            return;
        }
        const char* selected = chooser.filename();
        if (selected == nullptr || selected[0] == '\0') return;
        const std::string path(selected);
        if (path.size() > kMaximumRootPathBytes) {
            set_status("The selected folder path exceeds the 16 KiB desktop path limit.");
            return;
        }
        root_input_->value(path.c_str());
        set_status("Folder selected. Review the bounded scan settings, then scan locally.");
    }

    void set_busy(bool busy) {
        busy_ = busy;
        root_input_->activate();
        browse_button_->activate();
        depth_input_->activate();
        files_input_->activate();
        entries_input_->activate();
        findings_input_->activate();
        file_bytes_input_->activate();
        total_bytes_input_->activate();
        result_bytes_input_->activate();
        all_token_shapes_->activate();
        scan_button_->activate();
        findings_browser_->activate();
        if (busy) {
            root_input_->deactivate();
            browse_button_->deactivate();
            depth_input_->deactivate();
            files_input_->deactivate();
            entries_input_->deactivate();
            findings_input_->deactivate();
            file_bytes_input_->deactivate();
            total_bytes_input_->deactivate();
            result_bytes_input_->deactivate();
            all_token_shapes_->deactivate();
            scan_button_->deactivate();
            findings_browser_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
            cancel_button_->activate();
        } else {
            cancel_button_->deactivate();
            update_page_controls();
        }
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
        findings_browser_->clear();
        detail_view_->value("Scanning the selected folder locally. Source files will not be changed. Secret values are never returned unredacted.");
        skipped_view_->value("Scan in progress. Coverage and skipped paths will appear here when the scan finishes.");
        summary_->copy_label("Scan in progress. Review coverage flags after completion; no files are changed.");
        set_busy(true);
        set_status("Scanning locally. Cancellation is available.");
        try {
            worker_ = std::jthread([this, root = *root, options = *options, token](std::stop_token thread_stop) {
                Completion completion;
                try {
                    auto result = nudglet::diagnostics::scan_secrets(root, options, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                        completion.error = *error;
                    } else {
                        completion.report = std::get<SecretScanReport>(std::move(result));
                    }
                } catch (const std::exception&) {
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "The local secret scan stopped after an internal processing error."};
                } catch (...) {
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "The local secret scan stopped after an internal processing error."};
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::cancelled,
                        "The local secret scan was cancelled. No partial report is shown."};
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local scan worker could not be started.");
            detail_view_->value("No report was produced because the local scan worker could not be started.");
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
                set_status("Cancellation requested. The local scan is stopping.");
            }
            break;
        case Action::previous_page:
            if (!busy_ && page_index_ > 0U) {
                --page_index_;
                render_findings();
            }
            break;
        case Action::next_page:
            if (!busy_ && page_index_ + 1U < page_count()) {
                ++page_index_;
                render_findings();
            }
            break;
        }
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        if (!report_ || report_->findings.empty()) return 0U;
        return (report_->findings.size() + kFindingPageSize - 1U) / kFindingPageSize;
    }

    void update_page_controls() {
        const std::size_t pages = page_count();
        if (busy_ || pages == 0U) {
            previous_button_->deactivate();
            next_button_->deactivate();
            page_status_->copy_label("No findings to review.");
            return;
        }
        if (page_index_ == 0U) previous_button_->deactivate();
        else previous_button_->activate();
        if (page_index_ + 1U >= pages) next_button_->deactivate();
        else next_button_->activate();
        const std::size_t first = page_index_ * kFindingPageSize + 1U;
        const std::size_t last = std::min(report_->findings.size(), first + kFindingPageSize - 1U);
        page_status_->copy_label(("Showing findings " + std::to_string(first) + "–" +
            std::to_string(last) + " of " + std::to_string(report_->findings.size())).c_str());
    }

    void render_findings() {
        findings_browser_->clear();
        if (!report_ || report_->findings.empty()) {
            detail_view_->value("No findings were returned. Skipped paths and coverage appear below. Raw matched values are not retained by the core.");
            update_page_controls();
            return;
        }
        const std::size_t first = page_index_ * kFindingPageSize;
        const std::size_t last = std::min(report_->findings.size(), first + kFindingPageSize);
        for (std::size_t index = first; index < last; ++index) {
            const auto label = finding_label(report_->findings[index], index + 1U);
            findings_browser_->add(label.c_str());
        }
        findings_browser_->value(0);
        detail_view_->value("Select a finding to inspect its location, classification, and redacted snippet. Raw values are not part of the core result and cannot be revealed.");
        update_page_controls();
    }

    void show_selected_finding() {
        if (!report_ || busy_) return;
        const int selected = findings_browser_->value();
        if (selected <= 0) return;
        const std::size_t index = page_index_ * kFindingPageSize + static_cast<std::size_t>(selected - 1);
        if (index >= report_->findings.size()) return;
        const auto& finding = report_->findings[index];
        std::string detail;
        detail.append("Finding #").append(std::to_string(index + 1U)).append("\n");
        detail.append("Severity: ").append(nudglet::diagnostics::to_string(finding.severity)).append("\n");
        detail.append("Type: ").append(nudglet::diagnostics::to_string(finding.kind)).append("\n");
        detail.append("Location: ").append(safe_display(finding.path)).append(":")
            .append(std::to_string(finding.line_number)).append(":")
            .append(std::to_string(finding.column_number)).append("\n");
        detail.append("Redacted context: ").append(safe_display(finding.redacted_snippet)).append("\n\n");
        detail.append("The scanner result contains no raw matched value, so this finding cannot be revealed.");
        if (detail.size() > kMaximumDisplayBytes) {
            detail.resize(kMaximumDisplayBytes);
            detail.append("\n[Detail reached its display cap.]\n");
        }
        detail_view_->value(detail.c_str());
    }

    void render_skipped_paths(const SecretScanReport& report) {
        std::string text;
        for (const auto& skipped : report.skipped_paths) {
            append_bounded(text, "[");
            append_bounded(text, nudglet::diagnostics::to_string(skipped.reason));
            append_bounded(text, "] ");
            append_bounded(text, safe_display(skipped.path));
            append_bounded(text, "\n");
        }
        if (report.skipped_paths.empty()) text = "No skipped paths were recorded.\n";
        if (report.skipped_paths_truncated || report.skipped_path_count > report.skipped_paths.size()) {
            append_bounded(text, "Additional skipped paths were omitted by the scanner's reporting limit.\n");
        }
        if (text.size() >= kMaximumDisplayBytes) {
            constexpr std::string_view marker = "\n[Skipped-path display reached its 256 KiB cap.]\n";
            std::size_t keep = kMaximumDisplayBytes - marker.size();
            while (keep > 0U && keep < text.size() &&
                   (static_cast<unsigned char>(text[keep]) & 0xc0U) == 0x80U) --keep;
            text.resize(std::min(keep, text.size()));
            text.append(marker);
        }
        skipped_view_->value(text.c_str());
    }

    [[nodiscard]] std::string coverage_summary(const SecretScanReport& report) const {
        std::string text = "Coverage: " + std::to_string(report.directory_entries_seen) +
            " entries visited, " + std::to_string(report.scanned_file_count) + " file(s), " +
            std::to_string(report.scanned_bytes) + " byte(s). Findings: " +
            std::to_string(report.findings.size()) + "; skipped paths: " +
            std::to_string(report.skipped_path_count) + " (" +
            std::to_string(report.skipped_paths.size()) + " shown).";
        if (report.traversal_truncated) text.append(" Traversal incomplete: a depth, file, byte, or entry limit was reached.");
        if (report.findings_truncated) text.append(" Findings truncated at the configured findings/result limit.");
        if (report.skipped_paths_truncated) text.append(" Skipped-path details truncated.");
        if (report.result_truncated) text.append(" Report size limit reached; coverage may be incomplete.");
        text.append(" All content stayed local; no files were changed.");
        return text;
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(result_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        set_busy(false);
        if (completed->error) {
            report_.reset();
            findings_browser_->clear();
            const std::string message = "Scan incomplete — " + nudglet::to_string(completed->error->code) +
                ": " + completed->error->message +
                "\n\nNo partial report is available. Source files were not changed.";
            detail_view_->value(message.c_str());
            summary_->copy_label("Scan incomplete. Review the error above; no files were changed.");
            skipped_view_->value("No skipped-path report is available for an incomplete operation.");
            set_status("Scan incomplete. No files were changed.");
            update_page_controls();
            return;
        }
        if (!completed->report) {
            report_.reset();
            findings_browser_->clear();
            detail_view_->value("No scan report was produced. No files were changed.");
            summary_->copy_label("No complete scan report is available.");
            update_page_controls();
            return;
        }
        report_ = std::move(completed->report);
        page_index_ = 0U;
        const auto summary = coverage_summary(*report_);
        summary_->copy_label(summary.c_str());
        render_findings();
        render_skipped_paths(*report_);
        set_status("Scan complete. Review redacted findings, skipped paths, and coverage flags.");
        page_->redraw();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Input* root_input_{};
    Fl_Input* depth_input_{};
    Fl_Input* files_input_{};
    Fl_Input* entries_input_{};
    Fl_Input* findings_input_{};
    Fl_Input* file_bytes_input_{};
    Fl_Input* total_bytes_input_{};
    Fl_Input* result_bytes_input_{};
    Fl_Check_Button* all_token_shapes_{};
    Fl_Button* browse_button_{};
    Fl_Button* scan_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Box* page_status_{};
    Fl_Hold_Browser* findings_browser_{};
    Fl_Multiline_Input* detail_view_{};
    Fl_Multiline_Input* skipped_view_{};
    std::array<ActionContext, 5U> contexts_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    std::optional<SecretScanReport> report_;
    std::size_t page_index_{};
    bool busy_{};
};

SecretScannerWorkspace::SecretScannerWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

SecretScannerWorkspace::~SecretScannerWorkspace() = default;

} // namespace nudglet::desktop
