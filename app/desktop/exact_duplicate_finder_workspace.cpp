// SPDX-License-Identifier: GPL-3.0-only
#include "exact_duplicate_finder_workspace.h"

#include "nudglet/diagnostics/exact_duplicate_finder.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <climits>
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

using nudglet::diagnostics::ExactDuplicateFinderOptions;
using nudglet::diagnostics::ExactDuplicateFinderReport;
using nudglet::diagnostics::ExactDuplicateGroupReview;
using nudglet::diagnostics::ExactDuplicateFileReview;
using json = nlohmann::json;

constexpr std::size_t kMaximumRootPathBytes = 16U << 10U;
constexpr std::size_t kMaximumOutputPathBytes = 16U << 10U;
constexpr std::size_t kGroupPageSize = 18U;
constexpr std::size_t kFilePageSize = 24U;
constexpr std::size_t kMaximumDetailBytes = 1U << 20U;
constexpr double kPollIntervalSeconds = 0.10;

enum class Action {
    choose_directory,
    scan,
    cancel,
    export_report,
    previous_group_page,
    next_group_page,
    previous_file_page,
    next_file_page
};

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<ExactDuplicateFinderReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] bool parse_size(const Fl_Input& input, std::size_t minimum,
                              std::size_t maximum, std::size_t& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::size_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed < minimum ||
        parsed > maximum) {
        return false;
    }
    value = parsed;
    return true;
}

[[nodiscard]] bool parse_uint64(const Fl_Input& input, std::uint64_t minimum,
                                std::uint64_t maximum, std::uint64_t& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::uint64_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed < minimum ||
        parsed > maximum) {
        return false;
    }
    value = parsed;
    return true;
}

[[nodiscard]] std::string safe_display(std::string_view text) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string display;
    display.reserve(text.size());
    for (const char character : text) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x20U || byte == 0x7fU || byte == '@') {
            display.append("\\x");
            display.push_back(hex[byte >> 4U]);
            display.push_back(hex[byte & 0x0fU]);
        } else {
            display.push_back(character);
        }
    }
    return display;
}

[[nodiscard]] std::string safe_error_description(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return "The directory or configured limits could not be scanned safely.";
    case nudglet::OperationErrorCode::not_found:
        return "The selected directory or an entry is no longer available.";
    case nudglet::OperationErrorCode::permission_denied:
        return "Access to part of the selected directory was denied.";
    case nudglet::OperationErrorCode::io_error:
        return "A directory or file could not be read completely, or its type changed during scanning.";
    case nudglet::OperationErrorCode::cancelled:
        return "The scan was cancelled.";
    case nudglet::OperationErrorCode::unsupported:
        return "This directory or file type is not supported by the scan.";
    case nudglet::OperationErrorCode::internal_error:
        return "The local duplicate analysis stopped after an internal processing error.";
    }
    return "The local duplicate analysis could not be completed.";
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

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, int height,
                                     const char* label, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, height, label);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] std::string file_label(const ExactDuplicateFileReview& file,
                                     std::size_t sequence_number) {
    return shorten_utf8("#" + std::to_string(sequence_number) + "  " +
                            safe_display(file.relative_path) + "  (" +
                            std::to_string(file.size_bytes) + " bytes)",
                        220U);
}

[[nodiscard]] std::string group_label(const ExactDuplicateGroupReview& group,
                                      std::size_t sequence_number) {
    return "Group " + std::to_string(sequence_number) + "  |  " +
        std::to_string(group.files.size()) + " files  |  " +
        std::to_string(group.size_bytes) + " bytes each  |  SHA-256 " + group.sha256.substr(0U, 16U) + "…";
}

[[nodiscard]] std::string selected_file_detail(const ExactDuplicateGroupReview& group,
                                               const ExactDuplicateFileReview& file,
                                               std::size_t file_number,
                                               std::size_t group_number) {
    std::string text = "Exact duplicate group " + std::to_string(group_number) + " of the report\n";
    text.append("SHA-256 (digest evidence; exact bytes also confirmed):\n").append(group.sha256);
    text.append("\nFile ").append(std::to_string(file_number)).append(" of ")
        .append(std::to_string(group.files.size())).append("\nSize: ")
        .append(std::to_string(file.size_bytes)).append(" bytes\n\nRelative path:\n")
        .append(safe_display(file.relative_path));
    text.append("\n\nReview only. This tool never deletes, moves, or modifies files.");
    if (text.size() > kMaximumDetailBytes) {
        static constexpr std::string_view marker = "\n[Detail display reached its 1 MiB cap.]\n";
        text.resize(kMaximumDetailBytes - marker.size());
        text.append(marker);
    }
    return text;
}

[[nodiscard]] json report_json(const ExactDuplicateFinderReport& report) {
    json groups = json::array();
    for (const auto& group : report.groups) {
        json files = json::array();
        for (const auto& file : group.files) {
            files.push_back({{"relative_path", file.relative_path}, {"size_bytes", file.size_bytes}});
        }
        groups.push_back({{"sha256", group.sha256}, {"size_bytes", group.size_bytes},
                          {"files", std::move(files)}});
    }
    return {{"schema_version", report.schema_version},
            {"verification", "SHA-256 followed by streaming byte-for-byte confirmation"},
            {"review_only", true},
            {"automatic_deletion", false},
            {"files_modified", false},
            {"directory_entries_visited", report.directory_entries_visited},
            {"directories_seen", report.directories_seen},
            {"regular_files_seen", report.regular_files_seen},
            {"candidate_files_hashed", report.candidate_files_hashed},
            {"duplicate_file_count", report.duplicate_file_count},
            {"excluded_symlink_or_reparse_count", report.excluded_symlink_or_reparse_count},
            {"excluded_non_regular_count", report.excluded_non_regular_count},
            {"exact_comparisons", report.exact_comparisons},
            {"content_bytes_read", report.content_bytes_read},
            {"duplicate_bytes_reclaimable", report.duplicate_bytes_reclaimable},
            {"result_bytes", report.result_bytes},
            {"groups", std::move(groups)}};
}

[[nodiscard]] bool write_exclusive(const std::filesystem::path& path,
                                   std::string_view content, std::string& error) {
#if defined(_WIN32)
    const int descriptor = _wopen(path.c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY,
                                  _S_IREAD | _S_IWRITE);
#else
    const int descriptor = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
#endif
    if (descriptor < 0) {
        error = errno == EEXIST ? "That output already exists; choose a new filename."
                                : "The new report file could not be created.";
        return false;
    }
    std::size_t offset = 0U;
    bool succeeded = true;
    while (offset < content.size()) {
        const auto amount = std::min<std::size_t>(content.size() - offset,
                                                  static_cast<std::size_t>(INT_MAX));
#if defined(_WIN32)
        const int written = _write(descriptor, content.data() + offset,
                                   static_cast<unsigned>(amount));
#else
        const auto written = ::write(descriptor, content.data() + offset, amount);
#endif
        if (written < 0) {
            if (errno == EINTR) continue;
            succeeded = false;
            break;
        }
        if (written == 0) {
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
    error = "The report was not written completely; the partial new file was removed where possible.";
    return false;
}

[[nodiscard]] bool output_is_inside_root(const std::filesystem::path& output,
                                         const std::filesystem::path& root,
                                         std::string& error) {
    std::error_code filesystem_error;
    const auto canonical_root = std::filesystem::weakly_canonical(root, filesystem_error);
    if (filesystem_error) {
        error = "The scan root could not be resolved to validate the report destination.";
        return true;
    }
    const auto canonical_parent = std::filesystem::weakly_canonical(output.parent_path(), filesystem_error);
    if (filesystem_error) {
        error = "The report destination folder could not be resolved.";
        return true;
    }
    const auto relative = canonical_parent.lexically_relative(canonical_root);
    if (relative.empty() ||
        (!relative.empty() && *relative.begin() != std::filesystem::path(".."))) {
        error = "Choose a report destination outside the scanned directory so the export cannot become a new scan input.";
        return true;
    }
    return false;
}

} // namespace

class ExactDuplicateFinderWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs, ExactDuplicateFinderWorkspaceDependencies dependencies)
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

    static void group_browser_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->select_group();
    }

    static void file_browser_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->select_file();
    }

    static void configuration_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->invalidate_report();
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
        page_ = new Fl_Group(x, y, width, height, "Exact Duplicate Finder");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 34, full, 38,
            "Find exact copies with local streaming SHA-256 and byte-for-byte confirmation. The tool only prepares a review report: it never deletes, moves, or modifies source files.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        make_caption(left, y + 73, full, "Directory tree to inspect");
        root_input_ = new Fl_Input(left, y + 94, full - 170, 30);
        root_input_->textsize(12);
        root_input_->maximum_size(static_cast<int>(kMaximumRootPathBytes));
        root_input_->when(FL_WHEN_CHANGED);
        root_input_->callback(configuration_callback, this);
        browse_button_ = make_button(left + full - 158, y + 93, 158, 32, "Choose directory...");

        constexpr int gap = 12;
        const int column_width = (full - gap * 2) / 3;
        const int row1_y = y + 130;
        make_caption(left, row1_y, column_width, "Maximum directory depth");
        depth_input_ = new Fl_Input(left, row1_y + 20, column_width, 28);
        depth_input_->value("64");
        depth_input_->maximum_size(3);
        depth_input_->when(FL_WHEN_CHANGED);
        depth_input_->callback(configuration_callback, this);

        const int entries_x = left + column_width + gap;
        make_caption(entries_x, row1_y, column_width, "Maximum entries");
        entries_input_ = new Fl_Input(entries_x, row1_y + 20, column_width, 28);
        entries_input_->value("100000");
        entries_input_->maximum_size(6);
        entries_input_->when(FL_WHEN_CHANGED);
        entries_input_->callback(configuration_callback, this);

        const int file_bytes_x = entries_x + column_width + gap;
        make_caption(file_bytes_x, row1_y, column_width, "Maximum candidate file bytes");
        file_bytes_input_ = new Fl_Input(file_bytes_x, row1_y + 20, column_width, 28);
        file_bytes_input_->value("8589934592");
        file_bytes_input_->maximum_size(12);
        file_bytes_input_->when(FL_WHEN_CHANGED);
        file_bytes_input_->callback(configuration_callback, this);

        const int row2_y = y + 176;
        make_caption(left, row2_y, column_width, "Maximum bytes read");
        read_bytes_input_ = new Fl_Input(left, row2_y + 20, column_width, 28);
        read_bytes_input_->value("274877906944");
        read_bytes_input_->maximum_size(12);
        read_bytes_input_->when(FL_WHEN_CHANGED);
        read_bytes_input_->callback(configuration_callback, this);

        make_caption(entries_x, row2_y, column_width, "Maximum exact comparisons");
        comparisons_input_ = new Fl_Input(entries_x, row2_y + 20, column_width, 28);
        comparisons_input_->value("100000");
        comparisons_input_->maximum_size(7);
        comparisons_input_->when(FL_WHEN_CHANGED);
        comparisons_input_->callback(configuration_callback, this);

        make_caption(file_bytes_x, row2_y, column_width, "Maximum report bytes");
        result_bytes_input_ = new Fl_Input(file_bytes_x, row2_y + 20, column_width, 28);
        result_bytes_input_->value("33554432");
        result_bytes_input_->maximum_size(8);
        result_bytes_input_->when(FL_WHEN_CHANGED);
        result_bytes_input_->callback(configuration_callback, this);

        scan_button_ = make_button(left, y + 218, 184, 32, "Find exact duplicates", true);
        cancel_button_ = make_button(left + 194, y + 218, 102, 32, "Cancel scan");
        cancel_button_->deactivate();
        export_button_ = make_button(left + 308, y + 218, 148, 32, "Export JSON report...");
        export_button_->deactivate();
        status_ = new Fl_Box(left + 468, y + 218, std::max(100, full - 468), 34,
                             "Choose a directory to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        summary_ = new Fl_Box(left, y + 255, full, 40,
                              "No report yet. File contents stay in the local scan process and source files remain unchanged.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(11);

        make_caption(left, y + 297, full, "Duplicate groups — select a group to browse its complete member list");
        groups_browser_ = new Fl_Hold_Browser(left, y + 318, full, 126);
        groups_browser_->textsize(11);
        groups_browser_->callback(group_browser_callback, this);
        previous_group_button_ = make_button(left, y + 446, 106, 28, "Previous groups");
        previous_group_button_->deactivate();
        next_group_button_ = make_button(left + 116, y + 446, 106, 28, "Next groups");
        next_group_button_->deactivate();
        group_page_status_ = new Fl_Box(left + 234, y + 446, std::max(100, full - 234), 28,
                                        "No duplicate groups.");
        group_page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        group_page_status_->labelsize(11);

        make_caption(left, y + 477, full, "Files in selected group — browse each member; source files are never changed");
        files_browser_ = new Fl_Hold_Browser(left, y + 498, full, 122);
        files_browser_->textsize(11);
        files_browser_->callback(file_browser_callback, this);
        previous_file_button_ = make_button(left, y + 622, 106, 28, "Previous files");
        previous_file_button_->deactivate();
        next_file_button_ = make_button(left + 116, y + 622, 106, 28, "Next files");
        next_file_button_->deactivate();
        file_page_status_ = new Fl_Box(left + 234, y + 622, std::max(100, full - 234), 28,
                                       "Select a group to review its files.");
        file_page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        file_page_status_->labelsize(11);

        make_caption(left, y + 652, full, "Selected file details and exact-match evidence");
        details_ = new Fl_Multiline_Input(left, y + 673, full, std::max(100, height - 695));
        details_->textsize(11);
        details_->readonly(1);
        details_->maximum_size(static_cast<int>(kMaximumDetailBytes));
        details_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        details_->value("Review SHA-256 evidence, exact byte-for-byte confirmation, and every path in each group. No deletion is provided.");

        bind(browse_button_, Action::choose_directory, 0U);
        bind(scan_button_, Action::scan, 1U);
        bind(cancel_button_, Action::cancel, 2U);
        bind(export_button_, Action::export_report, 3U);
        bind(previous_group_button_, Action::previous_group_page, 4U);
        bind(next_group_button_, Action::next_group_page, 5U);
        bind(previous_file_button_, Action::previous_file_page, 6U);
        bind(next_file_button_, Action::next_file_page, 7U);
        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string_view value) {
        const std::string copy(value);
        status_->copy_label(copy.c_str());
    }

    void invalidate_report() {
        if (busy_ || !report_) return;
        report_.reset();
        groups_browser_->clear();
        files_browser_->clear();
        group_page_index_ = 0U;
        file_page_index_ = 0U;
        export_button_->deactivate();
        update_page_controls();
        summary_->copy_label("Directory or scan limits changed. Run a new analysis to produce a current report.");
        details_->value("The previous report was cleared because the directory or limits changed. No files were changed.");
        set_status("Report cleared. Run a new scan to inspect the updated selection.");
    }

    void set_busy(bool busy) {
        busy_ = busy;
        root_input_->activate();
        browse_button_->activate();
        depth_input_->activate();
        entries_input_->activate();
        file_bytes_input_->activate();
        read_bytes_input_->activate();
        comparisons_input_->activate();
        result_bytes_input_->activate();
        scan_button_->activate();
        groups_browser_->activate();
        files_browser_->activate();
        if (busy) {
            root_input_->deactivate();
            browse_button_->deactivate();
            depth_input_->deactivate();
            entries_input_->deactivate();
            file_bytes_input_->deactivate();
            read_bytes_input_->deactivate();
            comparisons_input_->deactivate();
            result_bytes_input_->deactivate();
            scan_button_->deactivate();
            export_button_->deactivate();
            groups_browser_->deactivate();
            files_browser_->deactivate();
            cancel_button_->activate();
            previous_group_button_->deactivate();
            next_group_button_->deactivate();
            previous_file_button_->deactivate();
            next_file_button_->deactivate();
            return;
        }
        cancel_button_->deactivate();
        if (report_) export_button_->activate();
        update_page_controls();
    }

    [[nodiscard]] std::optional<ExactDuplicateFinderOptions> read_options() {
        ExactDuplicateFinderOptions options;
        if (!parse_size(*depth_input_, 1U,
                        nudglet::diagnostics::kExactDuplicateFinderHardMaximumDepth,
                        options.maximum_depth)) {
            set_status("Maximum depth must be from 1 through 128.");
            return std::nullopt;
        }
        if (!parse_size(*entries_input_, 1U,
                        nudglet::diagnostics::kExactDuplicateFinderHardMaximumEntries,
                        options.maximum_entries)) {
            set_status("Maximum entries must be from 1 through 250,000.");
            return std::nullopt;
        }
        if (!parse_uint64(*file_bytes_input_, 1U,
                          nudglet::diagnostics::kExactDuplicateFinderHardMaximumFileBytes,
                          options.maximum_file_bytes)) {
            set_status("Candidate file bytes must be from 1 through 68,719,476,736.");
            return std::nullopt;
        }
        if (!parse_uint64(*read_bytes_input_, 1U,
                          nudglet::diagnostics::kExactDuplicateFinderHardMaximumReadBytes,
                          options.maximum_read_bytes)) {
            set_status("Maximum bytes read must be from 1 through 1,099,511,627,776.");
            return std::nullopt;
        }
        if (!parse_size(*comparisons_input_, 1U,
                        nudglet::diagnostics::kExactDuplicateFinderHardMaximumComparisons,
                        options.maximum_exact_comparisons)) {
            set_status("Exact comparisons must be from 1 through 1,000,000.");
            return std::nullopt;
        }
        if (!parse_size(*result_bytes_input_, 512U,
                        nudglet::diagnostics::kExactDuplicateFinderHardMaximumResultBytes,
                        options.maximum_result_bytes)) {
            set_status("Maximum report bytes must be from 512 through 67,108,864.");
            return std::nullopt;
        }
        return options;
    }

    [[nodiscard]] std::optional<std::filesystem::path> selected_root() {
        const char* raw = root_input_->value();
        if (raw == nullptr || raw[0] == '\0') {
            set_status("Choose or enter a directory before starting the duplicate scan.");
            return std::nullopt;
        }
        const std::string text(raw);
        if (text.size() > kMaximumRootPathBytes) {
            set_status("The selected directory path exceeds the desktop's 16 KiB path limit.");
            return std::nullopt;
        }
        try {
            return std::filesystem::u8path(text);
        } catch (const std::exception&) {
            set_status("The selected directory path could not be represented as UTF-8.");
            return std::nullopt;
        }
    }

    void choose_directory() {
        if (busy_) return;
        std::filesystem::path selected_path;
        if (dependencies_.choose_directory) {
            std::string chooser_error;
            try {
                const auto selected = dependencies_.choose_directory(chooser_error);
                if (!selected) {
                    if (!chooser_error.empty()) set_status("The local directory picker could not select a folder.");
                    return;
                }
                selected_path = *selected;
            } catch (...) {
                set_status("The local directory picker could not select a folder.");
                return;
            }
        } else {
            Fl_Native_File_Chooser chooser;
            chooser.title("Choose a directory for exact duplicate review");
            chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
            chooser.options(0);
            const int result = chooser.show();
            if (result != 0) {
                if (chooser.error() != 0) set_status("The native directory picker could not open.");
                return;
            }
            const char* selected = chooser.filename();
            if (selected == nullptr || selected[0] == '\0') return;
            try {
                selected_path = std::filesystem::u8path(selected);
            } catch (const std::exception&) {
                set_status("The selected directory path could not be represented as UTF-8.");
                return;
            }
        }
        std::u8string encoded_path;
        try {
            encoded_path = selected_path.u8string();
        } catch (const std::exception&) {
            set_status("The selected directory path could not be represented as UTF-8.");
            return;
        }
        const std::string path(reinterpret_cast<const char*>(encoded_path.data()), encoded_path.size());
        if (path.empty()) return;
        if (path.size() > kMaximumRootPathBytes) {
            set_status("The selected directory path exceeds the desktop's 16 KiB path limit.");
            return;
        }
        root_input_->value(path.c_str());
        invalidate_report();
        set_status("Directory selected. Review the scan limits, then find exact duplicates.");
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
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        report_.reset();
        scan_root_ = *root;
        options_ = *options;
        group_page_index_ = 0U;
        file_page_index_ = 0U;
        groups_browser_->clear();
        files_browser_->clear();
        group_page_status_->copy_label("Scanning…");
        file_page_status_->copy_label("Group members will be available after the scan.");
        summary_->copy_label("Scanning locally with streaming SHA-256 and byte-for-byte verification. Source files are untouched.");
        details_->value("The report will retain paths, sizes, hashes, and counts only; file contents are never included.");
        set_busy(true);
        set_status("Scan running in the background. Cancel is available; no source files will be changed.");
        try {
            worker_ = std::jthread([this, root = *root, options = *options, token](
                                       std::stop_token thread_stop) mutable {
                Completion completed;
                try {
                    auto result = dependencies_.analyze
                        ? dependencies_.analyze(root, options, token)
                        : nudglet::diagnostics::find_exact_duplicates(root, options, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                        completed.error = *error;
                    } else {
                        completed.report = std::get<ExactDuplicateFinderReport>(std::move(result));
                    }
                } catch (const std::exception&) {
                    completed.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "Exact duplicate analysis stopped after an internal processing error."};
                } catch (...) {
                    completed.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "Exact duplicate analysis stopped after an internal processing error."};
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completed.report.reset();
                    completed.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::cancelled,
                        "Exact duplicate analysis was cancelled. No partial report is shown."};
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(completed);
            });
            schedule_poll();
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local scan worker could not be started; no files were changed.");
            summary_->copy_label("No report was produced because the local scan worker could not be started.");
            group_page_status_->copy_label("No duplicate report available.");
            details_->value("No files were changed.");
        }
    }

    void export_report() {
        if (!report_) {
            set_status("Run a scan before exporting a duplicate report.");
            return;
        }
        std::string contents;
        try {
            contents = report_json(*report_).dump(2) + "\n";
        } catch (const std::exception&) {
            set_status("The bounded report could not be encoded as JSON.");
            return;
        }
        if (contents.size() > options_.maximum_result_bytes ||
            contents.size() > nudglet::diagnostics::kExactDuplicateFinderHardMaximumResultBytes) {
            set_status("The formatted JSON exceeds the configured report size limit; choose a larger limit and rescan.");
            return;
        }
        std::filesystem::path selected_output;
        if (dependencies_.choose_report_destination) {
            std::string chooser_error;
            try {
                const auto selected = dependencies_.choose_report_destination(chooser_error);
                if (!selected) {
                    if (!chooser_error.empty()) set_status("The local report save dialog could not select a destination.");
                    return;
                }
                selected_output = *selected;
            } catch (...) {
                set_status("The local report save dialog could not select a destination.");
                return;
            }
        } else {
            Fl_Native_File_Chooser chooser;
            chooser.title("Save exact duplicate review report as a new JSON file");
            chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
            chooser.options(0);
            chooser.filter("JSON report\t*.json");
            if (chooser.show() != 0) {
                if (chooser.error() != 0) set_status("The local report save dialog could not open.");
                return;
            }
            const char* selected = chooser.filename();
            if (selected == nullptr || selected[0] == '\0') return;
            try {
                selected_output = std::filesystem::u8path(selected);
            } catch (const std::exception&) {
                set_status("The report path could not be represented as UTF-8.");
                return;
            }
        }
        std::u8string encoded_output;
        try {
            encoded_output = selected_output.u8string();
        } catch (const std::exception&) {
            set_status("The report path could not be represented as UTF-8.");
            return;
        }
        const std::string path_text(reinterpret_cast<const char*>(encoded_output.data()),
                                    encoded_output.size());
        if (path_text.empty()) return;
        if (path_text.size() > kMaximumOutputPathBytes) {
            set_status("The report path exceeds the desktop's 16 KiB path limit.");
            return;
        }
        std::filesystem::path output_path;
        try {
            output_path = std::filesystem::u8path(path_text);
        } catch (const std::exception&) {
            set_status("The report path could not be represented as UTF-8.");
            return;
        }
        auto extension = output_path.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char ch) {
            return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : static_cast<char>(ch);
        });
        if (extension.empty()) output_path += ".json";
        else if (extension != ".json") {
            set_status("Choose a report path ending in .json.");
            return;
        }
        std::error_code error;
        output_path = std::filesystem::absolute(output_path, error).lexically_normal();
        if (error) {
            set_status("The report destination could not be resolved.");
            return;
        }
        std::string location_error;
        if (output_is_inside_root(output_path, scan_root_, location_error)) {
            set_status(location_error);
            return;
        }
        std::string write_error;
        if (!write_exclusive(output_path, contents, write_error)) {
            set_status(write_error);
            return;
        }
        set_status("Review report saved as a new JSON file outside the scanned folder. Existing files are never replaced.");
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
                set_status("Cancellation requested. The stream scan is stopping; files remain unchanged.");
            }
            break;
        case Action::export_report:
            if (!busy_) export_report();
            break;
        case Action::previous_group_page:
            if (!busy_ && group_page_index_ > 0U) {
                --group_page_index_;
                render_groups();
            }
            break;
        case Action::next_group_page:
            if (!busy_ && group_page_index_ + 1U < group_page_count()) {
                ++group_page_index_;
                render_groups();
            }
            break;
        case Action::previous_file_page:
            if (!busy_ && file_page_index_ > 0U) {
                --file_page_index_;
                render_files();
            }
            break;
        case Action::next_file_page:
            if (!busy_ && file_page_index_ + 1U < file_page_count()) {
                ++file_page_index_;
                render_files();
            }
            break;
        }
    }

    [[nodiscard]] std::size_t group_page_count() const noexcept {
        if (!report_ || report_->groups.empty()) return 0U;
        return (report_->groups.size() + kGroupPageSize - 1U) / kGroupPageSize;
    }

    [[nodiscard]] const ExactDuplicateGroupReview* selected_group() const noexcept {
        if (!report_ || groups_browser_->value() <= 0) return nullptr;
        const std::size_t index = group_page_index_ * kGroupPageSize +
                                  static_cast<std::size_t>(groups_browser_->value() - 1);
        return index < report_->groups.size() ? &report_->groups[index] : nullptr;
    }

    [[nodiscard]] std::size_t file_page_count() const noexcept {
        const auto* group = selected_group();
        if (group == nullptr || group->files.empty()) return 0U;
        return (group->files.size() + kFilePageSize - 1U) / kFilePageSize;
    }

    [[nodiscard]] std::size_t selected_group_index() const noexcept {
        if (groups_browser_->value() <= 0) return 0U;
        return group_page_index_ * kGroupPageSize +
               static_cast<std::size_t>(groups_browser_->value() - 1);
    }

    void update_page_controls() {
        const bool has_group_pages = !busy_ && group_page_count() > 0U;
        if (has_group_pages && group_page_index_ > 0U) previous_group_button_->activate();
        else previous_group_button_->deactivate();
        if (has_group_pages && group_page_index_ + 1U < group_page_count()) next_group_button_->activate();
        else next_group_button_->deactivate();
        const bool has_file_pages = !busy_ && file_page_count() > 0U;
        if (has_file_pages && file_page_index_ > 0U) previous_file_button_->activate();
        else previous_file_button_->deactivate();
        if (has_file_pages && file_page_index_ + 1U < file_page_count()) next_file_button_->activate();
        else next_file_button_->deactivate();
    }

    void render_groups() {
        groups_browser_->clear();
        files_browser_->clear();
        file_page_index_ = 0U;
        if (!report_ || report_->groups.empty()) {
            group_page_status_->copy_label("No exact duplicate groups were found.");
            file_page_status_->copy_label("No duplicate files to review.");
            details_->value("No exact duplicate groups were found. Source files remain unchanged.");
            update_page_controls();
            return;
        }
        const std::size_t first = group_page_index_ * kGroupPageSize;
        const std::size_t last = std::min(report_->groups.size(), first + kGroupPageSize);
        for (std::size_t index = first; index < last; ++index) {
            const auto label = group_label(report_->groups[index], index + 1U);
            groups_browser_->add(label.c_str());
        }
        groups_browser_->value(1);
        const std::string status = "Groups " + std::to_string(first + 1U) + "–" +
            std::to_string(last) + " of " + std::to_string(report_->groups.size());
        group_page_status_->copy_label(status.c_str());
        render_files();
        update_page_controls();
    }

    void select_group() {
        if (!report_ || busy_) return;
        file_page_index_ = 0U;
        render_files();
    }

    void render_files() {
        files_browser_->clear();
        const auto* group = selected_group();
        if (group == nullptr) {
            file_page_status_->copy_label("Select a duplicate group to review its members.");
            details_->value("Select a duplicate group to inspect its hash and file list.");
            update_page_controls();
            return;
        }
        const std::size_t first = file_page_index_ * kFilePageSize;
        const std::size_t last = std::min(group->files.size(), first + kFilePageSize);
        for (std::size_t index = first; index < last; ++index) {
            const auto label = file_label(group->files[index], index + 1U);
            files_browser_->add(label.c_str());
        }
        files_browser_->value(files_browser_->size() > 0 ? 1 : 0);
        const std::string status = "Files " + std::to_string(first + 1U) + "–" +
            std::to_string(last) + " of " + std::to_string(group->files.size()) +
            "  |  Each copy is " + std::to_string(group->size_bytes) + " bytes";
        file_page_status_->copy_label(status.c_str());
        if (files_browser_->size() == 0) {
            details_->value("The report contained a duplicate group without member paths; review the report export and contact support.");
        } else {
            select_file();
        }
        update_page_controls();
    }

    void select_file() {
        if (!report_ || busy_) return;
        const auto* group = selected_group();
        if (group == nullptr || files_browser_->value() <= 0) return;
        const std::size_t index = file_page_index_ * kFilePageSize +
                                  static_cast<std::size_t>(files_browser_->value() - 1);
        if (index >= group->files.size()) return;
        const auto detail = selected_file_detail(*group, group->files[index], index + 1U,
                                                 selected_group_index() + 1U);
        details_->value(detail.c_str());
    }

    [[nodiscard]] std::string report_summary() const {
        if (!report_) return "No complete report is available.";
        return "Visited " + std::to_string(report_->directory_entries_visited) + " entries; " +
            std::to_string(report_->regular_files_seen) + " regular files; hashed " +
            std::to_string(report_->candidate_files_hashed) + " same-size candidates. Found " +
            std::to_string(report_->groups.size()) + " groups / " +
            std::to_string(report_->duplicate_file_count) + " duplicate files. Up to " +
            std::to_string(report_->duplicate_bytes_reclaimable) +
            " bytes could be reclaimed by keeping one copy per group. Nothing was changed.";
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
            groups_browser_->clear();
            files_browser_->clear();
            export_button_->deactivate();
            const std::string message = "Duplicate analysis did not produce a complete report — " +
                nudglet::to_string(completed->error->code) + ": " +
                safe_error_description(completed->error->code) +
                "\n\nNo partial results are shown as a completed report. Source files were not changed.";
            details_->value(message.c_str());
            summary_->copy_label("Scan incomplete. No complete duplicate report is available.");
            group_page_status_->copy_label("No complete report available.");
            file_page_status_->copy_label("No partial report is shown.");
            set_status("Scan incomplete. Review the full error; no source files were changed.");
            update_page_controls();
            return;
        }
        if (!completed->report) {
            report_.reset();
            groups_browser_->clear();
            files_browser_->clear();
            export_button_->deactivate();
            summary_->copy_label("No complete report is available.");
            details_->value("No report was produced. Source files remain unchanged.");
            set_status("No report was produced; no source files were changed.");
            return;
        }
        report_ = std::move(completed->report);
        group_page_index_ = 0U;
        file_page_index_ = 0U;
        const std::string summary = report_summary();
        summary_->copy_label(summary.c_str());
        export_button_->activate();
        render_groups();
        if (report_->groups.empty()) {
            set_status("Scan complete. No exact duplicates found; the source directory is unchanged.");
        } else {
            set_status("Scan complete. Review every group and member; SHA-256 candidates were confirmed byte-for-byte. No files were changed.");
        }
        page_->redraw();
    }

    Fl_Tabs* parent_tabs_{};
    ExactDuplicateFinderWorkspaceDependencies dependencies_;
    Fl_Group* page_{};
    Fl_Input* root_input_{};
    Fl_Input* depth_input_{};
    Fl_Input* entries_input_{};
    Fl_Input* file_bytes_input_{};
    Fl_Input* read_bytes_input_{};
    Fl_Input* comparisons_input_{};
    Fl_Input* result_bytes_input_{};
    Fl_Button* browse_button_{};
    Fl_Button* scan_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* export_button_{};
    Fl_Button* previous_group_button_{};
    Fl_Button* next_group_button_{};
    Fl_Button* previous_file_button_{};
    Fl_Button* next_file_button_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Box* group_page_status_{};
    Fl_Box* file_page_status_{};
    Fl_Hold_Browser* groups_browser_{};
    Fl_Hold_Browser* files_browser_{};
    Fl_Multiline_Input* details_{};
    std::array<ActionContext, 8U> contexts_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::optional<ExactDuplicateFinderReport> report_;
    std::filesystem::path scan_root_;
    ExactDuplicateFinderOptions options_{};
    std::size_t group_page_index_{};
    std::size_t file_page_index_{};
    bool busy_{};
    bool poll_scheduled_{};
};

ExactDuplicateFinderWorkspace::ExactDuplicateFinderWorkspace(
    Fl_Tabs& parent_tabs, ExactDuplicateFinderWorkspaceDependencies dependencies)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(dependencies))) {}

ExactDuplicateFinderWorkspace::~ExactDuplicateFinderWorkspace() = default;

} // namespace nudglet::desktop
