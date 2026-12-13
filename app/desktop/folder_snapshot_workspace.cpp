// SPDX-License-Identifier: GPL-3.0-only
#include "folder_snapshot_workspace.h"

#include "nudglet/diagnostics/folder_snapshot.h"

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
#include <charconv>
#include <cstddef>
#include <cstdint>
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

using nudglet::diagnostics::FolderSnapshot;
using nudglet::diagnostics::FolderSnapshotChange;
using nudglet::diagnostics::FolderSnapshotComparisonReport;
using nudglet::diagnostics::FolderSnapshotEntry;
using nudglet::diagnostics::FolderSnapshotManifestOptions;
using nudglet::diagnostics::FolderSnapshotManifestWriteReport;
using nudglet::diagnostics::FolderSnapshotOptions;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kReviewPageSize = 32U;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumDetailBytes = 1U << 20U;
enum class Action {
    choose_root, choose_manifest_output, choose_before_directory, choose_before_manifest,
    choose_after_directory, choose_after_manifest, create_snapshot, compare, cancel,
    previous_page, next_page
};

struct ActionContext { void* owner{}; Action action{}; };

struct Completion {
    std::optional<FolderSnapshot> snapshot;
    std::optional<FolderSnapshotComparisonReport> comparison_report;
    std::optional<FolderSnapshotManifestWriteReport> manifest;
    std::optional<nudglet::OperationError> error;
};

struct ReviewRow {
    bool change{};
    std::size_t index{};
};

[[nodiscard]] bool parse_limit(const Fl_Input& input, std::uint64_t minimum,
                               std::uint64_t maximum, std::uint64_t& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::uint64_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() ||
        parsed < minimum || parsed > maximum) return false;
    value = parsed;
    return true;
}

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t maximum = 4096U) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(std::min(input.size(), maximum));
    bool truncated = false;
    std::size_t index = 0U;
    for (; index < input.size();) {
        const auto byte = static_cast<unsigned char>(input[index]);
        if (result.size() >= maximum) { truncated = true; break; }
        if (byte == '@') {
            if (result.size() + std::string_view("＠").size() > maximum) { truncated = true; break; }
            result.append("＠");
        }
        else if (byte < 0x20U || byte == 0x7FU) {
            if (result.size() + 4U > maximum) { truncated = true; break; }
            result.append("\\x");
            result.push_back(hex[byte >> 4U]);
            result.push_back(hex[byte & 0x0fU]);
        } else if (byte < 0x80U) {
            if (result.size() + 1U > maximum) { truncated = true; break; }
            result.push_back(static_cast<char>(byte));
        } else {
            std::size_t count = byte >= 0xF0U ? 4U : byte >= 0xE0U ? 3U : byte >= 0xC2U ? 2U : 1U;
            if (count == 1U || count > input.size() - index || result.size() + count > maximum) {
                truncated = true;
                break;
            }
            bool valid = true;
            for (std::size_t continuation = 1U; continuation < count; ++continuation) {
                const auto next = static_cast<unsigned char>(input[index + continuation]);
                if ((next & 0xC0U) != 0x80U) { valid = false; break; }
            }
            if (!valid) {
                if (result.size() + 4U > maximum) { truncated = true; break; }
                result.append("\\x");
                result.push_back(hex[byte >> 4U]);
                result.push_back(hex[byte & 0x0fU]);
                ++index;
                continue;
            }
            result.append(input.substr(index, count));
            index += count;
            continue;
        }
        ++index;
    }
    if (truncated || index < input.size()) {
        constexpr std::string_view marker = "...";
        while (result.size() + marker.size() > maximum && !result.empty()) {
            std::size_t start = result.size() - 1U;
            while (start > 0U &&
                   (static_cast<unsigned char>(result[start]) & 0xC0U) == 0x80U) --start;
            result.resize(start);
        }
        if (result.size() + marker.size() <= maximum) result.append(marker);
    }
    return result;
}

[[nodiscard]] std::string entry_label(const FolderSnapshotEntry& entry, std::size_t index) {
    std::string label = "#" + std::to_string(index + 1U) + "  [" +
        std::string(nudglet::diagnostics::to_string(entry.type)) + "]  " +
        safe_display(entry.relative_path, 160U);
    if (entry.size_bytes.has_value()) label.append("  ").append(std::to_string(*entry.size_bytes)).append(" B");
    if (entry.sha256.has_value()) label.append("  SHA-256");
    return label;
}

[[nodiscard]] std::string change_label(const FolderSnapshotChange& change, std::size_t index) {
    std::string label = "#" + std::to_string(index + 1U) + "  [" +
        std::string(nudglet::diagnostics::to_string(change.kind)) + "]  " +
        safe_display(change.relative_path, 160U);
    return label;
}

Fl_Box* make_caption(int x, int y, int width, const char* label) {
    auto* caption = new Fl_Box(x, y, width, 19, label);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelsize(11);
    return caption;
}

Fl_Button* make_button(int x, int y, int width, const char* label, bool emphasized = false) {
    auto* button = new Fl_Button(x, y, width, 27, label);
    if (emphasized) button->labelfont(FL_BOLD);
    return button;
}

} // namespace

class FolderSnapshotWorkspace::Impl final {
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
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    static void browser_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->select_row();
    }

    static void input_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) self->invalidate_report();
    }

    static void before_input_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) {
            self->before_is_manifest_ = false;
            self->before_caption_->copy_label("Before folder");
            self->invalidate_report();
        }
    }

    static void after_input_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) {
            self->after_is_manifest_ = false;
            self->after_caption_->copy_label("After folder");
            self->invalidate_report();
        }
    }

    static void option_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) self->invalidate_report();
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
        const int margin = 18;
        const int full = std::max(260, width - margin * 2);
        const int browse_width = 88;

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Folder Snapshot & Manifest");
        page_->begin();

        auto* intro = new Fl_Box(x + margin, y + 20, full, 37,
            "Create reproducible local directory inventories or compare live folders and saved manifests. Scanning is read-only; symlinks are recorded but never followed. File contents are read only for optional bounded SHA-256.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(11);

        const int row1 = y + 61;
        make_caption(x + margin, row1, 100, "Snapshot root");
        root_input_ = new Fl_Input(x + margin + 100, row1 - 2, full - 100 - browse_width - 10, 25);
        root_input_->tooltip("Local directory to inventory. The scan does not modify its contents.");
        browse_root_ = make_button(x + margin + full - browse_width, row1 - 3, browse_width, "Folder…");
        bind(browse_root_, Action::choose_root, 0U);
        root_input_->callback(input_callback, this);

        const int row2 = y + 91;
        make_caption(x + margin, row2, 100, "New manifest");
        manifest_output_input_ = new Fl_Input(x + margin + 100, row2 - 2, full - 100 - browse_width - 10, 25);
        manifest_output_input_->tooltip("Optional explicit new manifest destination. The core refuses existing paths and anything inside the source tree.");
        browse_manifest_output_ = make_button(x + margin + full - browse_width, row2 - 3, browse_width, "Save as…");
        bind(browse_manifest_output_, Action::choose_manifest_output, 1U);
        manifest_output_input_->callback(input_callback, this);

        const int compare_row1 = y + 123;
        before_caption_ = make_caption(x + margin, compare_row1, 100, "Before folder");
        const int compare_input_x = x + margin + 100;
        const int compare_button_width = 82;
        const int compare_input_width = std::max(100, full - 100 - compare_button_width * 2 - 20);
        before_input_ = new Fl_Input(compare_input_x, compare_row1 - 2, compare_input_width, 25);
        before_input_->tooltip("Directory path or saved manifest path; select its type using the adjacent chooser.");
        before_directory_button_ = make_button(compare_input_x + compare_input_width + 7, compare_row1 - 3,
                                               compare_button_width, "Folder…");
        before_manifest_button_ = make_button(compare_input_x + compare_input_width + compare_button_width + 14,
                                              compare_row1 - 3, compare_button_width, "Manifest…");
        bind(before_directory_button_, Action::choose_before_directory, 2U);
        bind(before_manifest_button_, Action::choose_before_manifest, 3U);
        before_input_->callback(before_input_callback, this);

        const int compare_row2 = y + 153;
        after_caption_ = make_caption(x + margin, compare_row2, 100, "After folder");
        after_input_ = new Fl_Input(compare_input_x, compare_row2 - 2, compare_input_width, 25);
        after_input_->tooltip("Directory path or saved manifest path; select its type using the adjacent chooser.");
        after_directory_button_ = make_button(compare_input_x + compare_input_width + 7, compare_row2 - 3,
                                              compare_button_width, "Folder…");
        after_manifest_button_ = make_button(compare_input_x + compare_input_width + compare_button_width + 14,
                                             compare_row2 - 3, compare_button_width, "Manifest…");
        bind(after_directory_button_, Action::choose_after_directory, 4U);
        bind(after_manifest_button_, Action::choose_after_manifest, 5U);
        after_input_->callback(after_input_callback, this);

        const int gap = 9;
        const int column_width = (full - gap * 3) / 4;
        const std::array<const char*, 7U> labels{{"Depth levels", "Entries", "Max file bytes",
                                                  "Checksum bytes", "Inventory bytes", "Manifest bytes",
                                                  "Compare report bytes"}};
        const std::array<std::uint64_t, 7U> defaults{{
            64U, 100'000U, 8ULL << 30U, 256ULL << 30U, 32ULL << 20U, 32ULL << 20U, 16ULL << 20U}};
        const std::array<std::uint64_t, 7U> maxima{{
            nudglet::diagnostics::kFolderSnapshotHardMaximumDepth,
            nudglet::diagnostics::kFolderSnapshotHardMaximumEntries,
            nudglet::diagnostics::kFolderSnapshotHardMaximumFileBytes,
            nudglet::diagnostics::kFolderSnapshotHardMaximumChecksumBytes,
            nudglet::diagnostics::kFolderSnapshotHardMaximumResultBytes,
            nudglet::diagnostics::kFolderSnapshotHardMaximumManifestBytes,
            nudglet::diagnostics::kFolderSnapshotHardMaximumResultBytes}};
        const int limit_rows[2] = {y + 190, y + 237};
        for (std::size_t index = 0U; index < limits_.size(); ++index) {
            const int col = static_cast<int>(index % 4U);
            const int row = static_cast<int>(index / 4U);
            const int control_x = x + margin + col * (column_width + gap);
            const int control_y = limit_rows[row];
            make_caption(control_x, control_y, column_width, labels[index]);
            limits_[index] = new Fl_Input(control_x, control_y + 18, column_width, 24);
            const auto value = std::to_string(defaults[index]);
            limits_[index]->value(value.c_str());
            limits_[index]->tooltip(index == 0U ? "Bounded directory traversal depth." :
                index == 1U ? "Maximum entries in one inventory or loaded manifest." :
                index == 2U ? "Maximum individual regular-file size; enforced for checksum scans." :
                index == 3U ? "Aggregate bytes streamed when checksums are enabled." :
                index == 4U ? "Maximum retained inventory result size." :
                index == 5U ? "Maximum serialized or loaded manifest bytes." :
                               "Maximum retained comparison result size.");
            limits_[index]->callback(input_callback, this);
            limit_maxima_[index] = maxima[index];
        }

        const int action_y = y + 282;
        include_sha256_ = new Fl_Check_Button(x + margin, action_y + 2, 240, 25,
                                               "Stream optional SHA-256 checksums");
        include_sha256_->tooltip("Reads file bytes incrementally within the individual-file and aggregate checksum limits.");
        include_sha256_->callback(option_callback, this);
        snapshot_button_ = make_button(x + margin + 250, action_y, 142, "Create snapshot", true);
        compare_button_ = make_button(x + margin + 402, action_y, 142, "Compare inputs", true);
        cancel_button_ = make_button(x + margin + 554, action_y, 88, "Cancel");
        bind(snapshot_button_, Action::create_snapshot, 6U);
        bind(compare_button_, Action::compare, 7U);
        bind(cancel_button_, Action::cancel, 8U);
        cancel_button_->deactivate();
        status_ = new Fl_Box(x + margin + 650, action_y - 1, std::max(100, full - 650), 32,
                             "Ready. No files have been changed.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(10);

        summary_ = new Fl_Box(x + margin, y + 318, full, 46,
            "Snapshot counts, checksum coverage, truncation limits, and operation errors appear here.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(11);

        const int review_y = y + 369;
        const int review_height = std::max(90, height - 423);
        const int browser_width = std::max(190, full * 47 / 100);
        browser_ = new Fl_Hold_Browser(x + margin, review_y, browser_width, review_height,
                                       "Paged inventory entries or changes");
        browser_->callback(browser_callback, this);
        details_ = new Fl_Multiline_Input(x + margin + browser_width + 12, review_y,
            std::max(160, full - browser_width - 12), review_height, "Selected metadata");
        details_->readonly(1);
        details_->value("Review is paged. Only relative paths and metadata are shown; file contents are never included.");

        const int pager_y = review_y + review_height + 7;
        previous_button_ = make_button(x + margin, pager_y, 100, "Previous page");
        page_status_ = new Fl_Box(x + margin + 108, pager_y, 230, 30, "No complete report");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_button_ = make_button(x + margin + 350, pager_y, 100, "Next page");
        bind(previous_button_, Action::previous_page, 9U);
        bind(next_button_, Action::next_page, 10U);
        previous_button_->deactivate();
        next_button_->deactivate();

        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string_view text) {
        const auto safe = safe_display(text, 512U);
        status_->copy_label(safe.c_str());
        page_->redraw();
    }

    void set_busy(bool busy) {
        busy_ = busy;
        const std::array<Fl_Widget*, 20U> controls{{root_input_, manifest_output_input_, before_input_, after_input_,
            browse_root_, browse_manifest_output_, before_directory_button_, before_manifest_button_,
            after_directory_button_, after_manifest_button_, include_sha256_, snapshot_button_, compare_button_,
            limits_[0], limits_[1], limits_[2], limits_[3], limits_[4], limits_[5], limits_[6]}};
        for (auto* control : controls) {
            if (busy) control->deactivate();
            else control->activate();
        }
        if (busy) {
            cancel_button_->activate();
            browser_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
            schedule_poll();
        } else {
            cancel_button_->deactivate();
            browser_->activate();
            update_page_controls();
        }
    }

    void choose_path(Fl_Input& input, int chooser_type, const char* title, bool manifest_input = false,
                     bool* comparison_manifest_mode = nullptr) {
        Fl_Native_File_Chooser chooser;
        chooser.title(title);
        chooser.type(chooser_type);
        chooser.options(0);
        if (manifest_input) chooser.filter("JSON manifests\t*.json\nAll files\t*");
        if (chooser.show() != 0) {
            if (chooser.errmsg() != nullptr) set_status("The local path chooser could not open.");
            return;
        }
        const char* selected = chooser.filename();
        if (selected == nullptr || selected[0] == '\0') return;
        const std::string path(selected);
        if (path.size() > kMaximumPathBytes) {
            set_status("That path exceeds the desktop's 16 KiB path limit.");
            return;
        }
        input.value(path.c_str());
        if (comparison_manifest_mode != nullptr) {
            *comparison_manifest_mode = manifest_input;
            if (comparison_manifest_mode == &before_is_manifest_)
                before_caption_->copy_label(manifest_input ? "Before manifest" : "Before folder");
            else if (comparison_manifest_mode == &after_is_manifest_)
                after_caption_->copy_label(manifest_input ? "After manifest" : "After folder");
        }
        invalidate_report();
        set_status("Local path selected. Start an inventory or comparison to review it.");
    }

    [[nodiscard]] bool parse_inputs(FolderSnapshotOptions& scan,
                                    FolderSnapshotManifestOptions& manifest,
                                    std::size_t& maximum_report_bytes) {
        std::array<std::uint64_t, 7U> values{};
        const std::array<std::uint64_t, 7U> minimums{{1U, 1U, 1U, 1U, 512U, 1U, 512U}};
        for (std::size_t i = 0U; i < values.size(); ++i) {
            if (!parse_limit(*limits_[i], minimums[i], limit_maxima_[i], values[i])) {
                set_status("Every limit must be a positive whole number within its supported bound. No operation was started.");
                return false;
            }
        }
        scan.maximum_depth = static_cast<std::size_t>(values[0]);
        scan.maximum_entries = static_cast<std::size_t>(values[1]);
        scan.maximum_file_bytes = values[2];
        scan.maximum_checksum_bytes = values[3];
        scan.maximum_result_bytes = static_cast<std::size_t>(values[4]);
        scan.include_sha256 = include_sha256_->value() != 0;
        manifest.maximum_entries = static_cast<std::size_t>(values[1]);
        manifest.maximum_result_bytes = static_cast<std::size_t>(values[4]);
        manifest.maximum_manifest_bytes = static_cast<std::size_t>(values[5]);
        maximum_report_bytes = static_cast<std::size_t>(values[6]);
        return true;
    }

    [[nodiscard]] bool read_path(const Fl_Input& input, std::filesystem::path& path, const char* label,
                                 bool optional = false) {
        const char* raw = input.value();
        if (raw == nullptr || raw[0] == '\0') {
            if (optional) { path.clear(); return true; }
            set_status(std::string("Choose the ") + label + " path before continuing.");
            return false;
        }
        const std::string value(raw);
        if (value.size() > kMaximumPathBytes) {
            set_status(std::string("The ") + label + " path exceeds the 16 KiB limit.");
            return false;
        }
        try { path = std::filesystem::u8path(value); }
        catch (const std::exception&) {
            set_status(std::string("The ") + label + " path could not be represented as UTF-8.");
            return false;
        }
        return true;
    }

    void clear_completion() {
        std::lock_guard lock(completion_mutex_);
        completion_.reset();
    }

    template <typename Work>
    void launch(Work work, std::string_view status) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        clear_completion();
        report_.reset();
        rows_.clear();
        page_index_ = 0U;
        browser_->clear();
        details_->value("The operation is in progress. No partial inventory or comparison will be presented as complete.");
        summary_->copy_label("Working within the configured traversal, result, manifest, and checksum bounds.");
        page_status_->copy_label("Operation in progress");
        set_busy(true);
        set_status(status);
        worker_ = std::jthread([this, token, work = std::move(work)](std::stop_token) mutable {
            Completion completed;
            try { completed = work(token); }
            catch (...) {
                completed.error = nudglet::OperationError{
                    nudglet::OperationErrorCode::internal_error,
                    "The operation stopped because of an unexpected internal error."};
            }
            std::lock_guard lock(completion_mutex_);
            completion_ = std::move(completed);
        });
    }

    void start_snapshot() {
        if (busy_) return;
        std::filesystem::path root;
        std::filesystem::path output;
        if (!read_path(*root_input_, root, "snapshot root") ||
            !read_path(*manifest_output_input_, output, "manifest output", true)) return;
        FolderSnapshotOptions scan;
        FolderSnapshotManifestOptions manifest;
        [[maybe_unused]] std::size_t maximum_report_bytes{};
        if (!parse_inputs(scan, manifest, maximum_report_bytes)) return;
        if (root.empty()) return;
        const bool write_manifest = !output.empty();
        launch([root = std::move(root), output = std::move(output), scan, manifest,
                write_manifest](std::stop_token token) mutable {
            Completion completed;
            auto result = nudglet::diagnostics::create_folder_snapshot(root, scan, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                completed.error = *error;
                return completed;
            }
            auto snapshot = std::get<FolderSnapshot>(std::move(result));
            if (write_manifest) {
                auto written = nudglet::diagnostics::write_folder_snapshot_manifest(
                    snapshot, output, manifest, token);
                if (const auto* error = std::get_if<nudglet::OperationError>(&written)) {
                    completed.error = *error;
                    return completed;
                }
                completed.manifest = std::get<FolderSnapshotManifestWriteReport>(std::move(written));
            }
            completed.snapshot = std::move(snapshot);
            return completed;
        }, write_manifest
            ? "Creating a bounded inventory, then writing only to the explicit new manifest path…"
            : "Creating a bounded read-only directory inventory…");
    }

    void start_comparison() {
        if (busy_) return;
        std::filesystem::path before;
        std::filesystem::path after;
        if (!read_path(*before_input_, before, "before input") ||
            !read_path(*after_input_, after, "after input")) return;
        FolderSnapshotOptions scan;
        FolderSnapshotManifestOptions manifest;
        std::size_t maximum_report_bytes{};
        if (!parse_inputs(scan, manifest, maximum_report_bytes)) return;
        const bool before_manifest = before_is_manifest_;
        const bool after_manifest = after_is_manifest_;
        launch([before = std::move(before), after = std::move(after), before_manifest,
                after_manifest, scan, manifest, maximum_report_bytes](std::stop_token token) mutable {
            Completion completed;
            auto before_result = before_manifest
                ? nudglet::diagnostics::load_folder_snapshot_manifest(before, manifest, token)
                : nudglet::diagnostics::create_folder_snapshot(before, scan, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&before_result)) {
                completed.error = *error;
                return completed;
            }
            if (token.stop_requested()) {
                completed.error = nudglet::OperationError{
                    nudglet::OperationErrorCode::cancelled, "The comparison was cancelled before the after input completed."};
                return completed;
            }
            auto after_result = after_manifest
                ? nudglet::diagnostics::load_folder_snapshot_manifest(after, manifest, token)
                : nudglet::diagnostics::create_folder_snapshot(after, scan, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&after_result)) {
                completed.error = *error;
                return completed;
            }
            auto comparison = nudglet::diagnostics::compare_folder_snapshots(
                std::get<FolderSnapshot>(before_result), std::get<FolderSnapshot>(after_result),
                maximum_report_bytes, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&comparison)) {
                completed.error = *error;
                return completed;
            }
            completed.comparison_report = std::get<FolderSnapshotComparisonReport>(std::move(comparison));
            return completed;
        }, "Comparing the selected local folders or saved manifests asynchronously…");
    }

    void cancel() {
        if (!busy_) return;
        cancellation_.request_stop();
        if (worker_.joinable()) worker_.request_stop();
        cancel_button_->deactivate();
        set_status("Cancellation requested. Any incomplete scan or comparison will be discarded; no partial result will be shown as complete.");
    }

    void handle_action(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_root:
            choose_path(*root_input_, Fl_Native_File_Chooser::BROWSE_DIRECTORY, "Choose a folder to snapshot"); break;
        case Action::choose_manifest_output:
            choose_path(*manifest_output_input_, Fl_Native_File_Chooser::BROWSE_SAVE_FILE,
                        "Choose a new snapshot manifest path", true); break;
        case Action::choose_before_directory:
            choose_path(*before_input_, Fl_Native_File_Chooser::BROWSE_DIRECTORY, "Choose the before folder",
                        false, &before_is_manifest_); break;
        case Action::choose_before_manifest:
            choose_path(*before_input_, Fl_Native_File_Chooser::BROWSE_FILE, "Choose the before manifest",
                        true, &before_is_manifest_); break;
        case Action::choose_after_directory:
            choose_path(*after_input_, Fl_Native_File_Chooser::BROWSE_DIRECTORY, "Choose the after folder",
                        false, &after_is_manifest_); break;
        case Action::choose_after_manifest:
            choose_path(*after_input_, Fl_Native_File_Chooser::BROWSE_FILE, "Choose the after manifest",
                        true, &after_is_manifest_); break;
        case Action::create_snapshot: start_snapshot(); break;
        case Action::compare: start_comparison(); break;
        case Action::cancel: cancel(); break;
        case Action::previous_page:
            if (page_index_ > 0U) { --page_index_; render_page(); }
            break;
        case Action::next_page:
            if (page_index_ + 1U < page_count()) { ++page_index_; render_page(); }
            break;
        }
    }

    void invalidate_report() {
        report_.reset();
        rows_.clear();
        page_index_ = 0U;
        browser_->clear();
        details_->value("Inputs or limits changed. Start a new operation to create a fresh, complete report.");
        summary_->copy_label("No current result. Coverage and truncation state will appear after a successful operation.");
        page_status_->copy_label("No complete report");
        update_page_controls();
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        return rows_.empty() ? 0U : (rows_.size() + kReviewPageSize - 1U) / kReviewPageSize;
    }

    void update_page_controls() {
        const bool available = !busy_ && !rows_.empty();
        if (available && page_index_ > 0U) previous_button_->activate();
        else previous_button_->deactivate();
        if (available && page_index_ + 1U < page_count()) next_button_->activate();
        else next_button_->deactivate();
    }

    [[nodiscard]] std::string row_detail(const ReviewRow& row) const {
        if (!report_) return "No complete report is available.";
        std::string result;
        if (row.change && report_->comparison_report) {
            const auto& report = *report_->comparison_report;
            if (row.index >= report.changes.size()) return "No selected comparison change.";
            const auto& change = report.changes[row.index];
            result = "Change " + std::to_string(row.index + 1U) + " of " +
                std::to_string(report.changes.size()) + "\nKind: " +
                std::string(nudglet::diagnostics::to_string(change.kind)) + "\nRelative path: " +
                safe_display(change.relative_path, 4096U) + "\nChanged fields:";
            if (change.changed_fields.empty()) result.append(" none listed");
            for (const auto field : change.changed_fields) {
                result.append("\n  • ").append(nudglet::diagnostics::to_string(field));
            }
            result.append("\n\nNo file contents are shown.");
        } else if (row.index < report_->snapshot->entries.size()) {
            const auto& entry = report_->snapshot->entries[row.index];
            result = "Entry " + std::to_string(row.index + 1U) + " of " +
                std::to_string(report_->snapshot->entries.size()) + "\nType: " +
                std::string(nudglet::diagnostics::to_string(entry.type)) + "\nRelative path: " +
                safe_display(entry.relative_path, 4096U) + "\nSize: ";
            result += entry.size_bytes ? std::to_string(*entry.size_bytes) + " bytes" : "not available";
            result.append("\nModified (UTC Unix ns): ");
            result += entry.modified_time_unix_ns ? std::to_string(*entry.modified_time_unix_ns) : "not available";
            result.append("\nSHA-256: ");
            result += entry.sha256 ? *entry.sha256 : "not requested / not applicable";
            result.append("\n\nOnly path and metadata are shown. File contents are never included.");
        }
        if (result.size() > kMaximumDetailBytes) result.resize(kMaximumDetailBytes);
        return result;
    }

    void select_row() {
        if (busy_ || browser_->value() <= 0) return;
        const std::size_t row_index = page_index_ * kReviewPageSize +
            static_cast<std::size_t>(browser_->value() - 1);
        if (row_index >= rows_.size()) return;
        const auto detail = row_detail(rows_[row_index]);
        details_->value(detail.c_str());
    }

    void render_page() {
        browser_->clear();
        if (!report_) { page_status_->copy_label("No complete report"); update_page_controls(); return; }
        if (rows_.empty()) {
            page_status_->copy_label("Complete report: no entries");
            details_->value(report_->comparison_report
                ? "Comparison completed successfully with no reported differences."
                : "The inventory completed successfully and contains no entries.");
            update_page_controls();
            return;
        }
        const std::size_t first = page_index_ * kReviewPageSize;
        const std::size_t last = std::min(rows_.size(), first + kReviewPageSize);
        for (std::size_t i = first; i < last; ++i) {
            const auto& row = rows_[i];
            std::string label;
            if (row.change) label = change_label(report_->comparison_report->changes[row.index], row.index);
            else label = entry_label(report_->snapshot->entries[row.index], row.index);
            browser_->add(label.c_str());
        }
        browser_->value(1);
        const auto status = "Items " + std::to_string(first + 1U) + "–" +
            std::to_string(last) + " of " + std::to_string(rows_.size());
        page_status_->copy_label(status.c_str());
        select_row();
        update_page_controls();
    }

    [[nodiscard]] std::string snapshot_summary(const FolderSnapshot& snapshot,
                                               const std::optional<FolderSnapshotManifestWriteReport>& manifest) const {
        std::string text = "Complete inventory: " + std::to_string(snapshot.entries.size()) + " entries; " +
            std::to_string(snapshot.regular_files_seen) + " files, " +
            std::to_string(snapshot.directories_seen) + " directories, " +
            std::to_string(snapshot.symbolic_links_seen) + " symbolic links/reparse points, " +
            std::to_string(snapshot.other_entries_seen) + " other entries. Checksums streamed " +
            std::to_string(snapshot.checksum_bytes_read) + " bytes; retained result " +
            std::to_string(snapshot.result_bytes) + " bytes. Core returned a complete bounded result; no truncation was applied.";
        if (manifest) text.append(" Manifest bytes: ").append(std::to_string(manifest->bytes_written))
            .append("; SHA-256: ").append(manifest->sha256).append(".");
        else text.append(" No manifest was written.");
        return text;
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
            rows_.clear();
            browser_->clear();
            const auto error = "Operation incomplete — " +
                std::string(nudglet::to_string(completed->error->code)) + ": " +
                safe_display(completed->error->message, 3000U) +
                "\n\nNo partial inventory or comparison is presented as complete."
                " Review the configured limits and the selected local inputs.";
            details_->value(error.c_str());
            summary_->copy_label("Operation incomplete. Coverage may be partial; no result is presented as complete.");
            page_status_->copy_label("No complete report available");
            set_status("Operation did not complete. Review the error and limits; no partial report is shown as complete.");
            update_page_controls();
            return;
        }
        if (completed->snapshot) {
            report_ = std::move(*completed);
            const auto& snapshot = *report_->snapshot;
            for (std::size_t i = 0U; i < snapshot.entries.size(); ++i) rows_.push_back({false, i});
            const auto summary = snapshot_summary(snapshot, report_->manifest);
            summary_->copy_label(summary.c_str());
            set_status("Snapshot complete. Browse paged metadata. The scanned directory was not modified.");
        } else if (completed->comparison_report) {
            report_ = std::move(*completed);
            const auto& comparison = *report_->comparison_report;
            for (std::size_t i = 0U; i < comparison.changes.size(); ++i) rows_.push_back({true, i});
            const std::string summary = "Complete comparison: " + std::to_string(comparison.added_count) +
                " added, " + std::to_string(comparison.removed_count) + " removed, and " +
                std::to_string(comparison.changed_count) + " changed. Report size " +
                std::to_string(comparison.result_bytes) + " bytes. Both inputs completed within configured limits; no truncation was applied.";
            summary_->copy_label(summary.c_str());
            set_status("Comparison complete. Review paged relative-path and metadata changes.");
        } else {
            report_.reset();
            rows_.clear();
            details_->value("No complete result was produced.");
            summary_->copy_label("No complete result is available.");
            set_status("No complete result was produced.");
        }
        page_index_ = 0U;
        render_page();
        page_->redraw();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Input* root_input_{};
    Fl_Input* manifest_output_input_{};
    Fl_Input* before_input_{};
    Fl_Input* after_input_{};
    Fl_Box* before_caption_{};
    Fl_Box* after_caption_{};
    std::array<Fl_Input*, 7U> limits_{};
    std::array<std::uint64_t, 7U> limit_maxima_{};
    Fl_Button* browse_root_{};
    Fl_Button* browse_manifest_output_{};
    Fl_Button* before_directory_button_{};
    Fl_Button* before_manifest_button_{};
    Fl_Button* after_directory_button_{};
    Fl_Button* after_manifest_button_{};
    Fl_Check_Button* include_sha256_{};
    Fl_Button* snapshot_button_{};
    Fl_Button* compare_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Box* page_status_{};
    Fl_Hold_Browser* browser_{};
    Fl_Multiline_Input* details_{};
    std::array<ActionContext, 11U> contexts_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::optional<Completion> report_;
    std::vector<ReviewRow> rows_;
    std::size_t page_index_{};
    bool before_is_manifest_{};
    bool after_is_manifest_{};
    bool busy_{};
    bool poll_scheduled_{};
};

FolderSnapshotWorkspace::FolderSnapshotWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

FolderSnapshotWorkspace::~FolderSnapshotWorkspace() = default;

} // namespace nudglet::desktop
