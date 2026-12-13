// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "file_folder_content_diff_workspace.h"

#include "nudglet/diagnostics/file_folder_content_diff.h"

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

using nudglet::diagnostics::FileFolderDiffChange;
using nudglet::diagnostics::FileFolderDiffOptions;
using nudglet::diagnostics::FileFolderDiffReport;

constexpr std::size_t kMaximumRootPathBytes = 16U << 10U;
constexpr std::size_t kReviewPageSize = 24U;
constexpr std::size_t kMaximumDetailBytes = 1U << 20U;
constexpr double kPollIntervalSeconds = 0.10;

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) {
        return true;
    }
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    // POSIX has no portable API for determining whether a mount is backed by a network.
    (void)path;
    return false;
#endif
}

[[nodiscard]] bool validate_local_root(const std::filesystem::path& path, std::string& error) {
    try {
        const auto encoded = path.u8string();
        if (path.empty()) {
            error = "Choose a directory for each side of the comparison.";
            return false;
        }
        if (encoded.size() > kMaximumRootPathBytes) {
            error = "The selected directory path exceeds the 16 KiB desktop path limit.";
            return false;
        }
        if (is_remote_path(path)) {
            error = "Choose a directory on a local disk. Network paths are not opened by this workspace.";
            return false;
        }
        return true;
    } catch (const std::exception&) {
        error = "The selected directory path could not be represented as UTF-8.";
        return false;
    }
}

[[nodiscard]] std::string safe_error_description(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return "The selected trees or configured limits could not be compared. Check that both roots are ordinary directories and that the configured bounds are valid.";
    case nudglet::OperationErrorCode::not_found:
        return "A selected directory or entry is no longer available.";
    case nudglet::OperationErrorCode::permission_denied:
        return "The comparison could not read one of the selected trees because access was denied.";
    case nudglet::OperationErrorCode::io_error:
        return "A directory or file could not be read completely, or its type changed during comparison.";
    case nudglet::OperationErrorCode::cancelled:
        return "The comparison was cancelled. No partial report is available.";
    case nudglet::OperationErrorCode::unsupported:
        return "The selected paths are not supported by this local comparison workspace.";
    case nudglet::OperationErrorCode::internal_error:
        return "The comparison stopped after an internal processing error.";
    }
    return "The comparison could not be completed.";
}

enum class Action { choose_left, choose_right, compare, cancel, previous_page, next_page };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<FileFolderDiffReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] bool parse_size(const Fl_Input& input, std::size_t minimum,
                              std::size_t maximum, std::size_t& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::size_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() ||
        parsed < minimum || parsed > maximum) {
        return false;
    }
    value = parsed;
    return true;
}

[[nodiscard]] std::string safe_display(std::string_view text) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string display;
    display.reserve(text.size());
    const auto append_hex_escape = [&display](std::uint32_t value, std::size_t digits) {
        display.append(digits == 2U ? "\\x" : "\\u");
        for (std::size_t shift = digits * 4U; shift > 0U; shift -= 4U) {
            display.push_back(hex[(value >> (shift - 4U)) & 0x0fU]);
        }
    };
    const auto unsafe_unicode = [](std::uint32_t value) {
        return (value >= 0x80U && value <= 0x9fU) || value == 0x061cU ||
               (value >= 0x200bU && value <= 0x200fU) ||
               (value >= 0x202aU && value <= 0x202eU) ||
               value == 0x2060U || (value >= 0x2066U && value <= 0x2069U) ||
               value == 0xfeffU;
    };
    for (std::size_t index = 0U; index < text.size();) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first < 0x80U) {
            if (first < 0x20U || first == 0x7fU || first == '@') {
                append_hex_escape(first, 2U);
            } else {
                display.push_back(static_cast<char>(first));
            }
            ++index;
            continue;
        }

        std::size_t width = 0U;
        std::uint32_t value = 0U;
        if (first >= 0xc2U && first <= 0xdfU) {
            width = 2U;
            value = first & 0x1fU;
        } else if (first >= 0xe0U && first <= 0xefU) {
            width = 3U;
            value = first & 0x0fU;
        } else if (first >= 0xf0U && first <= 0xf4U) {
            width = 4U;
            value = first & 0x07U;
        }
        bool valid = width != 0U && width <= text.size() - index;
        for (std::size_t offset = 1U; valid && offset < width; ++offset) {
            const auto continuation = static_cast<unsigned char>(text[index + offset]);
            valid = (continuation & 0xc0U) == 0x80U;
            if (valid) value = (value << 6U) | (continuation & 0x3fU);
        }
        valid = valid && !((width == 2U && value < 0x80U) || (width == 3U && value < 0x800U) ||
                           (width == 4U && value < 0x10000U) || value > 0x10ffffU ||
                           (value >= 0xd800U && value <= 0xdfffU));
        if (!valid) {
            append_hex_escape(first, 2U);
            ++index;
        } else if (unsafe_unicode(value)) {
            append_hex_escape(value, 4U);
            index += width;
        } else {
            display.append(text.data() + index, width);
            index += width;
        }
    }
    return display;
}

[[nodiscard]] std::string shorten_utf8(std::string value, std::size_t maximum_bytes) {
    if (value.size() <= maximum_bytes) return value;
    std::size_t end = maximum_bytes > 3U ? maximum_bytes - 3U : 0U;
    while (end > 0U && end < value.size() &&
           (static_cast<unsigned char>(value[end]) & 0xc0U) == 0x80U) {
        --end;
    }
    value.resize(end);
    value.append("...");
    return value;
}

void make_caption(int x, int y, int width, const char* label) {
    auto* caption = new Fl_Box(x, y, width, 20, label);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(12);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label,
                                     bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 36, label);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] std::string change_label(const FileFolderDiffChange& change,
                                       std::size_t sequence_number) {
    std::string label = "#" + std::to_string(sequence_number) + "  [" +
        std::string(nudglet::diagnostics::to_string(change.kind)) + "]  ";
    if (change.entry_type == nudglet::diagnostics::FileFolderDiffEntryType::directory) {
        label.append("[Directory] ");
    } else if (change.entry_type == nudglet::diagnostics::FileFolderDiffEntryType::symbolic_link) {
        label.append("[Link] ");
    } else if (change.entry_type == nudglet::diagnostics::FileFolderDiffEntryType::other) {
        label.append("[Other] ");
    }
    label.append(safe_display(change.path));
    if (change.previous_path) {
        label.append("  (from ").append(safe_display(*change.previous_path)).append(")");
    }
    return shorten_utf8(std::move(label), 240U);
}

[[nodiscard]] std::string change_details(const FileFolderDiffChange& change,
                                         std::size_t sequence_number,
                                         std::size_t total_changes) {
    std::string text = "Change " + std::to_string(sequence_number) + " of " +
        std::to_string(total_changes) + "\nClassification: ";
    text.append(nudglet::diagnostics::to_string(change.kind));
    text.append("\nEntry type: ");
    text.append(nudglet::diagnostics::to_string(change.entry_type));
    text.append("\n\nRelative path:\n").append(safe_display(change.path));
    if (change.previous_path) {
        text.append("\n\nPrevious relative path (rename source):\n")
            .append(safe_display(*change.previous_path));
    }
    if (change.previous_entry_type) {
        text.append("\nPrevious entry type: ");
        text.append(nudglet::diagnostics::to_string(*change.previous_entry_type));
    }
    text.append("\n\nContent comparison: ");
    text.append(change.contents_changed ? "different file content detected" :
                "no content difference reported");
    text.append("\nMetadata categories that differ:");
    if (change.metadata_changes.empty()) {
        text.append(" none");
    } else {
        for (const auto field : change.metadata_changes) {
            text.append("\n• ").append(nudglet::diagnostics::to_string(field));
        }
    }
    text.append("\n\nThis report contains relative paths and classifications only. File contents, "
                "fingerprints, symlink targets, and absolute paths are not shown. Both trees "
                "remain unchanged.");
    if (text.size() > kMaximumDetailBytes) {
        static constexpr std::string_view marker = "\n[Detail view reached its 1 MiB display cap.]\n";
        text.resize(kMaximumDetailBytes - marker.size());
        text.append(marker);
    }
    return text;
}

} // namespace

class FileFolderContentDiffWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs, FileFolderContentDiffWorkspaceDependencies dependencies)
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

    static void change_browser_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->select_change();
    }

    static void input_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) self->invalidate_report();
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
        const int margin = 20;
        const int full = std::max(200, width - margin * 2);
        const int input_x = x + margin + 126;
        const int browse_width = 96;
        const int input_width = std::max(120, full - 126 - browse_width - 10);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "File & Folder Diff");
        page_->begin();

        auto* intro = new Fl_Box(x + margin, y + 25, full, 44,
            "Compare two local directory trees with bounded, cancellable inspection. Review added, removed, changed, renamed, content, and metadata findings. The operation is strictly read-only.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        make_caption(x + margin, y + 79, 120, "Left directory");
        left_root_input_ = new Fl_Input(input_x, y + 77, input_width, 30);
        left_root_input_->tooltip("Local left-hand directory tree. No source files are modified.");
        left_browse_button_ = make_button(input_x + input_width + 10, y + 75, browse_width, "Browse…");
        bind(left_browse_button_, Action::choose_left, 0U);
        left_root_input_->callback(input_callback, this);

        make_caption(x + margin, y + 119, 120, "Right directory");
        right_root_input_ = new Fl_Input(input_x, y + 117, input_width, 30);
        right_root_input_->tooltip("Local right-hand directory tree. No source files are modified.");
        right_browse_button_ = make_button(input_x + input_width + 10, y + 115, browse_width, "Browse…");
        bind(right_browse_button_, Action::choose_right, 1U);
        right_root_input_->callback(input_callback, this);

        const int column_gap = 16;
        const int column_width = (full - column_gap * 2) / 3;
        const int limits_y[2] = {y + 163, y + 213};
        const char* labels[6] = {"Maximum depth", "Entries per tree", "Maximum file bytes",
                                 "Total bytes read", "Rename comparisons", "Report bytes"};
        const std::array<std::size_t, 6U> defaults{{
            48U, 50'000U, 256U << 20U, 1U << 30U, 100'000U, 16U << 20U}};
        const std::array<std::size_t, 6U> maxima{{
            nudglet::diagnostics::kFileFolderDiffHardMaximumDepth,
            nudglet::diagnostics::kFileFolderDiffHardMaximumEntriesPerTree,
            nudglet::diagnostics::kFileFolderDiffHardMaximumFileBytes,
            nudglet::diagnostics::kFileFolderDiffHardMaximumTotalBytes,
            nudglet::diagnostics::kFileFolderDiffHardMaximumRenameComparisons,
            nudglet::diagnostics::kFileFolderDiffHardMaximumResultBytes}};
        for (std::size_t index = 0U; index < limits_.size(); ++index) {
            const int column = static_cast<int>(index % 3U);
            const int row = static_cast<int>(index / 3U);
            const int control_x = x + margin + column * (column_width + column_gap);
            const int control_y = limits_y[row];
            make_caption(control_x, control_y, column_width, labels[index]);
            limits_[index] = new Fl_Input(control_x, control_y + 19, column_width, 28);
            const std::string value = std::to_string(defaults[index]);
            limits_[index]->value(value.c_str());
            limits_[index]->tooltip(index == 0U ? "1 to 64 directory levels." :
                (index == 1U ? "Maximum entries enumerated in each tree." :
                 (index == 2U ? "Largest regular file whose content may be read." :
                  (index == 3U ? "Combined bytes read from both trees." :
                   (index == 4U ? "Maximum exact-content rename candidate comparisons." :
                                  "Maximum logical size of the retained report.")))));
            limits_[index]->callback(input_callback, this);
            limit_maxima_[index] = maxima[index];
        }

        const int action_y = y + 269;
        compare_button_ = make_button(x + margin, action_y, 128, "Compare trees", true);
        bind(compare_button_, Action::compare, 2U);
        cancel_button_ = make_button(x + margin + 138, action_y, 96, "Cancel");
        bind(cancel_button_, Action::cancel, 3U);
        cancel_button_->deactivate();
        status_ = new Fl_Box(x + margin + 250, action_y, full - 250, 36,
            "Choose both local directories and compare. Nothing is changed.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        summary_ = new Fl_Box(x + margin, y + 314, full, 48,
            "Coverage and errors for the latest completed comparison appear here.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(12);

        const int review_y = y + 371;
        const int review_height = std::max(105, height - 465);
        const int browser_width = std::max(200, full * 47 / 100);
        changes_browser_ = new Fl_Hold_Browser(x + margin, review_y, browser_width, review_height,
                                               "Changes (relative paths)");
        changes_browser_->callback(change_browser_callback, this);
        details_ = new Fl_Multiline_Input(x + margin + browser_width + 14, review_y,
            std::max(160, full - browser_width - 14), review_height, "Selected change");
        details_->readonly(1);
        details_->value("Completed comparisons are listed in pages of 24. Select a change to see its classification and relative-path evidence.");

        const int pager_y = review_y + review_height + 10;
        previous_button_ = make_button(x + margin, pager_y, 104, "Previous page");
        bind(previous_button_, Action::previous_page, 4U);
        page_status_ = new Fl_Box(x + margin + 112, pager_y, 230, 36, "No report available");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_button_ = make_button(x + margin + 350, pager_y, 104, "Next page");
        bind(next_button_, Action::next_page, 5U);
        previous_button_->deactivate();
        next_button_->deactivate();

        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string_view text) {
        const std::string safe(text);
        status_->copy_label(safe.c_str());
        page_->redraw();
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy) {
            left_root_input_->deactivate();
            right_root_input_->deactivate();
            left_browse_button_->deactivate();
            right_browse_button_->deactivate();
            for (auto* limit : limits_) limit->deactivate();
            compare_button_->deactivate();
            cancel_button_->activate();
            previous_button_->deactivate();
            next_button_->deactivate();
            changes_browser_->deactivate();
            schedule_poll();
        } else {
            left_root_input_->activate();
            right_root_input_->activate();
            left_browse_button_->activate();
            right_browse_button_->activate();
            for (auto* limit : limits_) limit->activate();
            compare_button_->activate();
            cancel_button_->deactivate();
            changes_browser_->activate();
            update_page_controls();
        }
    }

    void choose_root(bool left) {
        std::string error;
        std::optional<std::filesystem::path> selected;
        if (dependencies_.choose_directory) {
            selected = dependencies_.choose_directory(left, error);
        } else {
            Fl_Native_File_Chooser chooser;
            chooser.title(left ? "Choose the left local directory tree" :
                                 "Choose the right local directory tree");
            chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
            chooser.options(0);
            if (chooser.show() != 0) {
                if (chooser.errmsg() != nullptr) {
                    set_status("The local directory chooser could not open.");
                }
                return;
            }
            const char* filename = chooser.filename();
            if (filename == nullptr || filename[0] == '\0') return;
            try {
                selected = std::filesystem::u8path(filename);
            } catch (const std::exception&) {
                set_status("The selected directory path could not be represented as UTF-8.");
                return;
            }
        }
        if (!error.empty()) {
            set_status("The local directory chooser could not select a directory.");
            return;
        }
        if (!selected) return;
        if (!validate_local_root(*selected, error)) {
            set_status(error);
            return;
        }
        const auto encoded = selected->u8string();
        const std::string path(reinterpret_cast<const char*>(encoded.data()), encoded.size());
        (left ? left_root_input_ : right_root_input_)->value(path.c_str());
        invalidate_report();
        set_status("Directory selected. Comparison remains local and read-only.");
    }

    [[nodiscard]] bool read_options(FileFolderDiffOptions& options) {
        std::array<std::size_t, 6U> parsed{};
        for (std::size_t index = 0U; index < parsed.size(); ++index) {
            if (!parse_size(*limits_[index], 1U, limit_maxima_[index], parsed[index])) {
                set_status("Every limit must be a positive whole number within its supported maximum. No comparison was started.");
                return false;
            }
        }
        options.maximum_depth = parsed[0U];
        options.maximum_entries_per_tree = parsed[1U];
        options.maximum_file_bytes = parsed[2U];
        options.maximum_total_bytes = parsed[3U];
        options.maximum_rename_candidate_comparisons = parsed[4U];
        options.maximum_result_bytes = parsed[5U];
        return true;
    }

    [[nodiscard]] bool path_from_input(const Fl_Input& input, std::filesystem::path& path,
                                       const char* side) {
        const char* raw = input.value();
        if (raw == nullptr || raw[0] == '\0') {
            set_status(std::string("Choose the ") + side + " directory before comparing.");
            return false;
        }
        const std::string value(raw);
        if (value.size() > kMaximumRootPathBytes) {
            set_status(std::string("The ") + side + " directory path exceeds the 16 KiB limit.");
            return false;
        }
        try {
            path = std::filesystem::u8path(value);
        } catch (const std::exception&) {
            set_status(std::string("The ") + side + " directory path could not be represented as UTF-8.");
            return false;
        }
        std::string error;
        if (!validate_local_root(path, error)) {
            set_status(error);
            return false;
        }
        return true;
    }

    void start_comparison() {
        if (busy_) return;
        std::filesystem::path left;
        std::filesystem::path right;
        if (!path_from_input(*left_root_input_, left, "left") ||
            !path_from_input(*right_root_input_, right, "right")) {
            return;
        }
        FileFolderDiffOptions options;
        if (!read_options(options)) return;

        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        report_.reset();
        page_index_ = 0U;
        changes_browser_->clear();
        details_->value("Comparison is running. Both directory trees are being read without modification.");
        summary_->copy_label("Inspection is bounded by the configured depth, entry, file-byte, total-byte, rename-comparison, and report-size limits.");
        page_status_->copy_label("Comparison in progress");
        set_busy(true);
        set_status("Comparing local trees asynchronously. Cancel is available; source paths and contents are not changed.");

        auto analyze = dependencies_.analyze;
        if (!analyze) {
            analyze = [](const std::filesystem::path& left_root,
                         const std::filesystem::path& right_root,
                         const FileFolderDiffOptions& compare_options,
                         std::stop_token cancellation) {
                return nudglet::diagnostics::compare_file_folder_trees(
                    left_root, right_root, compare_options, cancellation);
            };
        }
        try {
            worker_ = std::jthread([this, left = std::move(left), right = std::move(right), options,
                                    token, analyze = std::move(analyze)](std::stop_token thread_stop) mutable {
                Completion completed;
                try {
                    auto result = analyze(left, right, options, token);
                    if (auto* report = std::get_if<FileFolderDiffReport>(&result)) {
                        completed.report = std::move(*report);
                    } else {
                        completed.error = std::get<nudglet::OperationError>(std::move(result));
                    }
                } catch (const std::exception&) {
                    completed.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "The comparison could not be completed because an unexpected internal error occurred."};
                } catch (...) {
                    completed.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "The comparison could not be completed because an unexpected internal error occurred."};
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completed.report.reset();
                    completed.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::cancelled,
                        "The comparison was cancelled. No partial report is available."};
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(completed);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local comparison worker could not be started.");
        }
    }

    void cancel_comparison() {
        if (!busy_) return;
        cancellation_.request_stop();
        if (worker_.joinable()) worker_.request_stop();
        cancel_button_->deactivate();
        set_status("Cancellation requested. The comparison is stopping; no partial report will be presented as complete and neither tree was modified.");
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_left:
            if (!busy_) choose_root(true);
            break;
        case Action::choose_right:
            if (!busy_) choose_root(false);
            break;
        case Action::compare:
            start_comparison();
            break;
        case Action::cancel:
            cancel_comparison();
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

    void invalidate_report() {
        report_.reset();
        page_index_ = 0U;
        changes_browser_->clear();
        details_->value("The inputs changed. Start a new comparison to create a fresh review report.");
        summary_->copy_label("No current report. Choose both roots and compare to inspect coverage.");
        page_status_->copy_label("No report available");
        update_page_controls();
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        if (!report_ || report_->changes.empty()) return 0U;
        return (report_->changes.size() + kReviewPageSize - 1U) / kReviewPageSize;
    }

    [[nodiscard]] std::size_t selected_change_index() const noexcept {
        if (changes_browser_->value() <= 0) return report_ ? report_->changes.size() : 0U;
        return page_index_ * kReviewPageSize +
               static_cast<std::size_t>(changes_browser_->value() - 1);
    }

    void update_page_controls() {
        const bool pages_exist = !busy_ && page_count() > 0U;
        if (pages_exist && page_index_ > 0U) previous_button_->activate();
        else previous_button_->deactivate();
        if (pages_exist && page_index_ + 1U < page_count()) next_button_->activate();
        else next_button_->deactivate();
    }

    void select_change() {
        if (!report_ || busy_) return;
        const std::size_t index = selected_change_index();
        if (index >= report_->changes.size()) return;
        const std::string detail = change_details(report_->changes[index], index + 1U,
                                                   report_->changes.size());
        details_->value(detail.c_str());
    }

    [[nodiscard]] std::string summary_text() const {
        if (!report_) return "No complete report is available.";
        return "Complete coverage: left tree " + std::to_string(report_->left_entry_count) +
            " entries (" + std::to_string(report_->left_file_count) + " files, " +
            std::to_string(report_->left_directory_count) + " directories, " +
            std::to_string(report_->left_symbolic_link_count) + " symbolic links); right tree " +
            std::to_string(report_->right_entry_count) + " entries (" +
            std::to_string(report_->right_file_count) + " files, " +
            std::to_string(report_->right_directory_count) + " directories, " +
            std::to_string(report_->right_symbolic_link_count) + " symbolic links). Changes: " +
            std::to_string(report_->added_count) + " added, " +
            std::to_string(report_->removed_count) + " removed, " +
            std::to_string(report_->changed_count) + " changed, " +
            std::to_string(report_->renamed_count) + " renamed; read " +
            std::to_string(report_->content_bytes_read) + " content bytes, used " +
            std::to_string(report_->rename_candidate_comparisons) +
            " rename comparisons, report size " + std::to_string(report_->result_bytes) +
            " bytes. No errors; both trees remain unchanged.";
    }

    void render_page() {
        changes_browser_->clear();
        if (!report_) {
            page_status_->copy_label("No report available");
            update_page_controls();
            return;
        }
        if (report_->changes.empty()) {
            page_status_->copy_label("No changes found");
            details_->value("The comparison completed successfully with no reported differences. Both trees remain unchanged.");
            update_page_controls();
            return;
        }
        const std::size_t first = page_index_ * kReviewPageSize;
        const std::size_t last = std::min(report_->changes.size(), first + kReviewPageSize);
        for (std::size_t index = first; index < last; ++index) {
            const std::string label = change_label(report_->changes[index], index + 1U);
            changes_browser_->add(label.c_str());
        }
        changes_browser_->value(1);
        const std::string status = "Changes " + std::to_string(first + 1U) + "–" +
            std::to_string(last) + " of " + std::to_string(report_->changes.size());
        page_status_->copy_label(status.c_str());
        select_change();
        update_page_controls();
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
        if (completed->error) {
            report_.reset();
            changes_browser_->clear();
            const std::string error = "Comparison did not produce a complete report — " +
                nudglet::to_string(completed->error->code) + ": " +
                safe_error_description(completed->error->code) +
                "\n\nCoverage is incomplete; no partial results are presented as complete. "
                "No files or directories were modified.";
            details_->value(error.c_str());
            summary_->copy_label("Comparison incomplete. Review the error at right. No source paths or contents were changed.");
            page_status_->copy_label("No complete report available");
            set_status("Comparison incomplete. The error is shown in the review pane; both trees remain unchanged.");
            update_page_controls();
            return;
        }
        if (!completed->report) {
            report_.reset();
            changes_browser_->clear();
            details_->value("No complete report was produced. Neither tree was changed.");
            summary_->copy_label("No complete report is available.");
            page_status_->copy_label("No report available");
            set_status("No report was produced; the source directories remain unchanged.");
            update_page_controls();
            return;
        }
        report_ = std::move(completed->report);
        page_index_ = 0U;
        const std::string summary = summary_text();
        summary_->copy_label(summary.c_str());
        render_page();
        set_status(report_->changes.empty()
            ? "Comparison complete. No differences were found; both directory trees remain unchanged."
            : "Comparison complete. Review the paged findings; the directory trees were inspected without modification.");
        page_->redraw();
    }

    Fl_Tabs* parent_tabs_{};
    FileFolderContentDiffWorkspaceDependencies dependencies_;
    Fl_Group* page_{};
    Fl_Input* left_root_input_{};
    Fl_Input* right_root_input_{};
    std::array<Fl_Input*, 6U> limits_{};
    std::array<std::size_t, 6U> limit_maxima_{};
    Fl_Button* left_browse_button_{};
    Fl_Button* right_browse_button_{};
    Fl_Button* compare_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Box* page_status_{};
    Fl_Hold_Browser* changes_browser_{};
    Fl_Multiline_Input* details_{};
    std::array<ActionContext, 6U> contexts_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::optional<FileFolderDiffReport> report_;
    std::size_t page_index_{};
    bool busy_{};
    bool poll_scheduled_{};
};

FileFolderContentDiffWorkspace::FileFolderContentDiffWorkspace(
    Fl_Tabs& parent_tabs, FileFolderContentDiffWorkspaceDependencies dependencies)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(dependencies))) {}

FileFolderContentDiffWorkspace::~FileFolderContentDiffWorkspace() = default;

} // namespace nudglet::desktop
