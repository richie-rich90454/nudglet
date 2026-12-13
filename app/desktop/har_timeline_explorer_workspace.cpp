// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "har_timeline_explorer_workspace.h"

#include "nudglet/diagnostics/har_timeline_explorer.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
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

namespace har = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kTimelinePageSize = 24U;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumRowDisplayBytes = 2U << 10U;
constexpr std::size_t kMaximumDetailDisplayBytes = 12U << 10U;
constexpr std::size_t kReadBufferBytes = 64U << 10U;

enum class Action { choose_file, analyze, cancel, clear, previous_page, next_page };
enum class ReportSection { timeline, request_order, status, resources, timings, redirects, repeated, transfers };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<har::HarTimelineReport> report;
    std::optional<nudglet::OperationError> error;
    bool included_source_metadata{};
    bool included_query_values{};
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return nudglet::OperationError{code, std::move(message)};
}

[[nodiscard]] std::string safe_display(std::string_view value, std::size_t maximum_bytes,
                                       bool preserve_newlines = false) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(std::min(maximum_bytes, value.size()));
    for (const unsigned char byte : value) {
        if (result.size() + 4U > maximum_bytes) break;
        if (byte == '\n' && preserve_newlines) {
            result.push_back('\n');
        } else if (byte == '@' || byte < 0x20U || byte >= 0x7FU) {
            result.append("\\x");
            result.push_back(hex[byte >> 4U]);
            result.push_back(hex[byte & 0x0FU]);
        } else {
            result.push_back(static_cast<char>(byte));
        }
    }
    if (result.size() < value.size() && maximum_bytes >= 28U) {
        constexpr std::string_view marker = " [display limit reached]";
        if (result.size() + marker.size() > maximum_bytes) result.resize(maximum_bytes - marker.size());
        result.append(marker);
    }
    return result;
}

[[nodiscard]] std::string format_count(std::size_t value) {
    return std::to_string(value);
}

[[nodiscard]] std::string format_bytes(std::uint64_t value) {
    std::ostringstream output;
    output << value << " bytes";
    if (value >= (1U << 20U)) {
        output << " (" << std::fixed << std::setprecision(1)
               << static_cast<long double>(value) / static_cast<long double>(1U << 20U) << " MiB)";
    } else if (value >= (1U << 10U)) {
        output << " (" << std::fixed << std::setprecision(1)
               << static_cast<long double>(value) / static_cast<long double>(1U << 10U) << " KiB)";
    }
    return output.str();
}

[[nodiscard]] std::string format_signed_bytes(std::int64_t value) {
    std::ostringstream output;
    output << value << " bytes";
    return output.str();
}

[[nodiscard]] std::string format_ms(double value) {
    std::ostringstream output;
    output << std::fixed << std::setprecision(1) << value << " ms";
    return output.str();
}

[[nodiscard]] std::string format_optional_ms(const std::optional<double>& value) {
    return value ? format_ms(*value) : "unavailable";
}

[[nodiscard]] std::string format_start_offset(long double value) {
    std::ostringstream output;
    output << "+" << std::fixed << std::setprecision(3) << value << " ms";
    return output.str();
}

[[nodiscard]] std::string format_status_code(int value) {
    return value == 0 ? "No response (0)" : "HTTP " + std::to_string(value);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label,
                                     bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 34, label);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

void make_caption(int x, int y, int width, const char* label) {
    auto* caption = new Fl_Box(x, y, width, 19, label);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(11);
}

[[nodiscard]] bool is_network_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto& native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) {
        return true;
    }
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    return path.native().starts_with("//");
#endif
}

[[nodiscard]] std::optional<std::filesystem::path> choose_har_file(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a HAR 1.2 file");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("HAR and JSON files\t*.{har,json}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.error() != 0) error = "The native file picker could not open.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string selected(filename);
    if (selected.size() > kMaximumPathBytes) {
        error = "The selected file path exceeds the supported path limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a file path with a filename.";
            return std::nullopt;
        }
        if (is_network_path(path)) {
            error = "Choose a local file. Network paths are not opened by this workspace.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::variant<std::string, nudglet::OperationError>
read_bounded_har_file(const std::filesystem::path& path, std::size_t maximum_bytes,
                      std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled, "HAR analysis was cancelled.");
    }
    if (is_network_path(path)) {
        return make_error(nudglet::OperationErrorCode::unsupported,
                          "Network paths are not opened by this workspace.");
    }

    std::error_code file_error;
    const auto status = std::filesystem::symlink_status(path, file_error);
    if (file_error) {
        const auto code = file_error == std::errc::no_such_file_or_directory
            ? nudglet::OperationErrorCode::not_found
            : file_error == std::errc::permission_denied
                ? nudglet::OperationErrorCode::permission_denied
                : nudglet::OperationErrorCode::io_error;
        return make_error(code, "Could not inspect the selected HAR file.");
    }
    if (std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Choose an ordinary local file; symbolic links and devices are not opened.");
    }

    const auto expected_size = std::filesystem::file_size(path, file_error);
    if (file_error) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "Could not read the selected HAR file size.");
    }
    if (expected_size > maximum_bytes) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The selected HAR file exceeds the 16 MiB workspace limit.");
    }

    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "Could not open the selected HAR file.");
    }
    std::string contents;
    contents.reserve(static_cast<std::size_t>(expected_size));
    std::array<char, kReadBufferBytes> buffer{};
    while (contents.size() < maximum_bytes) {
        if (cancellation.stop_requested()) {
            return make_error(nudglet::OperationErrorCode::cancelled, "HAR analysis was cancelled.");
        }
        const auto remaining = maximum_bytes - contents.size();
        const auto request = std::min(buffer.size(), remaining);
        input.read(buffer.data(), static_cast<std::streamsize>(request));
        const auto count = input.gcount();
        if (count > 0) contents.append(buffer.data(), static_cast<std::size_t>(count));
        if (input.bad()) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "Could not read the selected HAR file completely.");
        }
        if (input.eof()) break;
        if (input.fail()) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "Could not read the selected HAR file completely.");
        }
    }
    if (contents.size() == maximum_bytes) {
        char extra{};
        input.read(&extra, 1);
        if (input.gcount() != 0) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "The selected HAR file exceeds the 16 MiB workspace limit.");
        }
        if (input.bad()) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "Could not finish reading the selected HAR file.");
        }
    }
    if (contents.size() != static_cast<std::size_t>(expected_size)) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "The selected HAR file changed while it was being read.");
    }
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled, "HAR analysis was cancelled.");
    }
    return contents;
}

[[nodiscard]] std::string error_summary(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return "The file is not a supported HAR 1.2 document or it exceeds a displayed input/result limit.";
    case nudglet::OperationErrorCode::cancelled:
        return "Analysis was cancelled. No partial report is shown.";
    case nudglet::OperationErrorCode::not_found:
        return "The selected local file could not be found.";
    case nudglet::OperationErrorCode::permission_denied:
        return "Permission was denied while reading the selected local file.";
    case nudglet::OperationErrorCode::io_error:
        return "The selected local file could not be read completely.";
    case nudglet::OperationErrorCode::unsupported:
        return "This input or filesystem location is not supported by the local-only workspace.";
    case nudglet::OperationErrorCode::internal_error:
        return "HAR analysis stopped after an internal processing error.";
    }
    return "HAR analysis could not produce a report for this file.";
}

enum class TransferMetric {
    request_headers,
    request_body,
    request_total,
    response_headers,
    response_body,
    response_wire,
    response_content,
    compression_delta
};

struct TransferRow {
    std::string_view label;
    std::uint64_t known_bytes{};
    std::size_t available_count{};
    std::size_t unavailable_count{};
    std::int64_t signed_total{};
    bool signed_value{};
};

[[nodiscard]] TransferRow transfer_row(const har::HarTimelineTransferSummary& summary,
                                       TransferMetric metric) {
    switch (metric) {
    case TransferMetric::request_headers:
        return {"Request header bytes", summary.known_request_header_bytes,
                summary.request_header_size_count, summary.request_header_size_unavailable_count};
    case TransferMetric::request_body:
        return {"Request body bytes", summary.known_request_body_bytes,
                summary.request_body_size_count, summary.request_body_size_unavailable_count};
    case TransferMetric::request_total:
        return {"Total request bytes", summary.known_request_bytes,
                summary.request_size_count, summary.request_size_unavailable_count};
    case TransferMetric::response_headers:
        return {"Response header bytes", summary.known_header_bytes,
                summary.header_size_count, summary.header_size_unavailable_count};
    case TransferMetric::response_body:
        return {"Transferred response body bytes", summary.known_body_bytes,
                summary.body_size_count, summary.body_size_unavailable_count};
    case TransferMetric::response_wire:
        return {"Response wire bytes", summary.known_wire_bytes,
                summary.wire_size_count, summary.wire_size_unavailable_count};
    case TransferMetric::response_content:
        return {"Represented response content bytes", summary.known_content_bytes,
                summary.content_size_count, summary.content_size_unavailable_count};
    case TransferMetric::compression_delta:
        return {"Compression delta", 0U, summary.compression_delta_count,
                summary.compression_delta_unavailable_count,
                summary.known_compression_delta_bytes, true};
    }
    return {};
}

} // namespace

class HarTimelineExplorerWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs, HarTimelineExplorerWorkspaceDependencies dependencies)
        : parent_tabs_(&parent_tabs), dependencies_(std::move(dependencies)) {
        if (!dependencies_.choose_file) {
            dependencies_.choose_file = [](std::string& error) { return choose_har_file(error); };
        }
        if (!dependencies_.read_file) {
            dependencies_.read_file = [](const std::filesystem::path& path, std::size_t maximum_bytes,
                                         std::stop_token cancellation) -> OperationResult<std::string> {
                return read_bounded_har_file(path, maximum_bytes, cancellation);
            };
        }
        if (!dependencies_.analyze) {
            dependencies_.analyze = [](std::string_view input, const har::HarTimelineOptions& options,
                                       std::stop_token cancellation)
                -> OperationResult<har::HarTimelineReport> {
                return har::analyze_har_timeline(input, options, cancellation);
            };
        }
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
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->handle_action(context->action);
        }
    }

    static void section_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        const auto choice = self->section_choice_->value();
        if (choice < 0 || choice > static_cast<int>(ReportSection::transfers)) return;
        self->section_ = static_cast<ReportSection>(choice);
        self->page_number_ = 0U;
        self->render_page();
    }

    static void privacy_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->privacy_options_changed();
    }

    static void item_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) self->render_selected_detail();
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        action_contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &action_contexts_[slot]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 20;
        const int full = std::max(120, width - 40);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "HAR Timeline Explorer");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 18, full, 52,
            "Analyze a selected local HAR 1.2 file. The file is read only; HAR URLs are never contacted. URLs, methods, MIME types, query values, headers, cookies, and bodies stay hidden by default. Query values require a separate opt-in. Bounds: 16 MiB input, 50,000 entries, 256 KiB strings, 48 JSON levels, and 16 MiB report.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        const int controls_y = y + 76;
        choose_button_ = make_button(left, controls_y, 154, "Choose local HAR", true);
        analyze_button_ = make_button(left + 164, controls_y, 150, "Analyze selected file");
        cancel_button_ = make_button(left + 324, controls_y, 92, "Cancel");
        clear_button_ = make_button(left + 426, controls_y, 92, "Clear");
        selected_file_ = new Fl_Box(left + 530, controls_y, std::max(120, full - 530), 34,
                                    "No file selected.");
        selected_file_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        selected_file_->labelsize(11);
        analyze_button_->deactivate();
        cancel_button_->deactivate();

        status_ = new Fl_Box(left, y + 112, full, 20, "Choose a local HAR file to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        status_->labelsize(11);

        const int privacy_y = y + 136;
        include_source_metadata_ = new Fl_Check_Button(left, privacy_y, std::max(280, full - 300), 22,
            "Show request URLs, methods, and MIME types in the review");
        include_source_metadata_->value(0);
        include_query_values_ = new Fl_Check_Button(left + std::max(290, full - 290), privacy_y,
            280, 22, "Also show URL query values");
        include_query_values_->value(0);
        include_query_values_->deactivate();

        summary_ = new Fl_Multiline_Input(left, y + 164, full, 92);
        summary_->readonly(1);
        summary_->textsize(11);
        summary_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        summary_->value("No report yet. Choose a local HAR file and analyze it. The workspace limit is 16 MiB; analysis makes no network requests and writes no files.");

        make_caption(left, y + 258, 130, "Review section");
        section_choice_ = new Fl_Choice(left, y + 278, 244, 28);
        section_choice_->add("Chronological timeline");
        section_choice_->add("HAR request order");
        section_choice_->add("HTTP status summary");
        section_choice_->add("Resource type summary");
        section_choice_->add("Timing bottlenecks");
        section_choice_->add("Redirect chains");
        section_choice_->add("Repeated requests");
        section_choice_->add("Transfer accounting");
        section_choice_->value(static_cast<int>(section_));
        section_choice_->callback(section_callback, this);

        const int detail_height = std::max(56, std::min(92, height / 9));
        const int detail_y = y + height - detail_height - 8;
        const int detail_caption_y = detail_y - 22;
        const int pager_y = detail_caption_y - 40;
        const int browser_y = y + 310;
        const int browser_height = std::max(84, pager_y - browser_y - 8);

        items_ = new Fl_Hold_Browser(left, browser_y, full, browser_height);
        items_->textsize(11);
        items_->callback(item_callback, this);

        previous_button_ = make_button(left, pager_y, 126, "Previous page");
        next_button_ = make_button(left + 136, pager_y, 112, "Next page");
        previous_button_->deactivate();
        next_button_->deactivate();
        page_status_ = new Fl_Box(left + 260, pager_y, std::max(100, full - 260), 34,
                                  "No report items to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_status_->labelsize(11);

        make_caption(left, detail_caption_y, full, "Selected item detail");
        detail_ = new Fl_Multiline_Input(left, detail_y, full, detail_height);
        detail_->readonly(1);
        detail_->textsize(11);
        detail_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        detail_->value("No source URL, header, cookie, or body is shown unless its matching source option is enabled.");

        page_->end();
        parent_tabs_->end();

        bind(choose_button_, Action::choose_file, 0U);
        bind(analyze_button_, Action::analyze, 1U);
        bind(cancel_button_, Action::cancel, 2U);
        bind(clear_button_, Action::clear, 3U);
        bind(previous_button_, Action::previous_page, 4U);
        bind(next_button_, Action::next_page, 5U);
        include_source_metadata_->callback(privacy_callback, this);
        include_query_values_->callback(privacy_callback, this);
    }

    void set_status(std::string_view text) {
        const auto safe = safe_display(text, 1U << 10U);
        status_->copy_label(safe.c_str());
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy) {
            choose_button_->deactivate();
            analyze_button_->deactivate();
            clear_button_->deactivate();
            include_source_metadata_->deactivate();
            include_query_values_->deactivate();
            section_choice_->deactivate();
            items_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
            cancel_button_->activate();
            return;
        }
        choose_button_->activate();
        clear_button_->activate();
        include_source_metadata_->activate();
        if (include_source_metadata_->value() != 0) include_query_values_->activate();
        else include_query_values_->deactivate();
        section_choice_->activate();
        items_->activate();
        cancel_button_->deactivate();
        analyze_button_->activate();
        if (!selected_path_) analyze_button_->deactivate();
        update_page_controls();
    }

    void choose_file() {
        if (busy_) return;
        std::string error;
        auto selected = dependencies_.choose_file(error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!selected) return;
        selected_path_ = std::move(*selected);
        clear_report();
        const auto filename = selected_path_->filename().u8string();
        const std::string filename_utf8(reinterpret_cast<const char*>(filename.data()), filename.size());
        const auto safe = safe_display(filename_utf8, 512U);
        const auto label = "Selected local file: " + safe;
        selected_file_->copy_label(label.c_str());
        analyze_button_->activate();
        set_status("Ready to analyze. The selected file will not be changed.");
    }

    void analyze() {
        if (busy_) return;
        if (!selected_path_) {
            set_status("Choose a local HAR file first.");
            return;
        }
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        const auto path = *selected_path_;
        const bool include_source = include_source_metadata_->value() != 0;
        const bool include_query = include_source && include_query_values_->value() != 0;
        const auto dependencies = dependencies_;
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        clear_report();
        summary_->value("Reading the selected file locally. No HAR URL will be contacted and no output file will be created.");
        detail_->value("Analysis is cancellable during file reading and JSON parsing.");
        set_status("Reading the selected local HAR file.");
        set_busy(true);
        try {
            worker_ = std::jthread([this, path, include_source, include_query, token, dependencies](std::stop_token thread_stop) {
                Completion completion;
                completion.included_source_metadata = include_source;
                completion.included_query_values = include_query;
                try {
                    if (thread_stop.stop_requested() || token.stop_requested()) {
                        completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                      "HAR analysis was cancelled.");
                    } else {
                        har::HarTimelineOptions options;
                        auto input = dependencies.read_file(path, options.maximum_input_bytes, token);
                        if (const auto* error = std::get_if<nudglet::OperationError>(&input)) {
                            completion.error = *error;
                        } else if (thread_stop.stop_requested() || token.stop_requested()) {
                            completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                          "HAR analysis was cancelled.");
                        } else {
                            options.include_source_metadata = include_source;
                            options.include_query_values = include_query;
                            auto result = dependencies.analyze(std::get<std::string>(input), options, token);
                            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                                completion.error = *error;
                            } else {
                                completion.report = std::get<har::HarTimelineReport>(std::move(result));
                            }
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "HAR analysis stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                                  "HAR analysis stopped after an internal processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                                                  "HAR analysis was cancelled. No partial report is shown.");
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local analysis worker could not be started.");
        }
    }

    void cancel() {
        if (!busy_) return;
        cancellation_.request_stop();
        if (worker_.joinable()) worker_.request_stop();
        set_status("Cancellation requested. Waiting for local file processing to stop.");
    }

    void clear() {
        if (busy_) return;
        selected_path_.reset();
        include_source_metadata_->value(0);
        include_query_values_->value(0);
        include_query_values_->deactivate();
        clear_report();
        selected_file_->copy_label("No file selected.");
        analyze_button_->deactivate();
        set_status("The selected file and report were cleared from the workspace.");
    }

    void clear_report() {
        report_.reset();
        report_includes_source_metadata_ = false;
        report_includes_query_values_ = false;
        page_number_ = 0U;
        section_ = ReportSection::timeline;
        section_choice_->value(static_cast<int>(section_));
        items_->clear();
        summary_->value("No report yet. Analyze a local HAR file to review request order, durations, status, redirects, resources, timings, repetitions, and transfer accounting.");
        detail_->value("Source metadata, query values, headers, cookies, and bodies are hidden unless their supported opt-in is selected.");
        update_page_controls();
    }

    void privacy_options_changed() {
        if (busy_) return;
        if (include_source_metadata_->value() == 0) {
            include_query_values_->value(0);
            include_query_values_->deactivate();
        } else {
            include_query_values_->activate();
        }
        if (report_) {
            clear_report();
            set_status("Privacy options changed. The old report was cleared; analyze again to apply the new choices.");
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_file: choose_file(); break;
        case Action::analyze: analyze(); break;
        case Action::cancel: cancel(); break;
        case Action::clear: clear(); break;
        case Action::previous_page:
            if (!busy_ && page_number_ > 0U) {
                --page_number_;
                render_page();
            }
            break;
        case Action::next_page:
            if (!busy_ && page_number_ + 1U < page_count()) {
                ++page_number_;
                render_page();
            }
            break;
        }
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(completion_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        if (worker_.joinable()) worker_.join();
        if (cancellation_.stop_requested()) {
            completed->report.reset();
            completed->error = make_error(nudglet::OperationErrorCode::cancelled,
                                          "HAR analysis was cancelled. No partial report is shown.");
        }
        set_busy(false);
        if (!completed->report) {
            const auto code = completed->error ? completed->error->code
                                               : nudglet::OperationErrorCode::internal_error;
            summary_->value(error_summary(code).c_str());
            detail_->value("No partial analysis is retained after a failure or cancellation.");
            set_status(error_summary(code));
            return;
        }
        report_ = std::move(completed->report);
        report_includes_source_metadata_ = completed->included_source_metadata;
        report_includes_query_values_ = completed->included_query_values;
        page_number_ = 0U;
        section_ = ReportSection::timeline;
        section_choice_->value(static_cast<int>(section_));
        render_summary();
        render_page();
        set_status("Analysis complete. No network requests were made and no files were changed.");
    }

    [[nodiscard]] std::size_t section_item_count() const {
        if (!report_) return 0U;
        switch (section_) {
        case ReportSection::timeline: return report_->chronological_request_order.size();
        case ReportSection::request_order: return report_->entries.size();
        case ReportSection::status: return report_->status_summary.size();
        case ReportSection::resources: return report_->resource_summary.size();
        case ReportSection::timings: return report_->timing_summary.size();
        case ReportSection::redirects: return report_->redirect_chains.size();
        case ReportSection::repeated: return report_->repeated_request_groups.size();
        case ReportSection::transfers: return 8U;
        }
        return 0U;
    }

    [[nodiscard]] std::size_t page_count() const {
        const auto count = section_item_count();
        return count == 0U ? 0U : 1U + ((count - 1U) / kTimelinePageSize);
    }

    [[nodiscard]] long double start_offset_ms(const har::HarTimelineEntry& entry) const {
        if (!report_ || report_->chronological_request_order.empty()) return 0.0L;
        const auto first_index = report_->chronological_request_order.front();
        if (first_index >= report_->entries.size()) return 0.0L;
        const auto first_start = report_->entries[first_index].started_at_unix_milliseconds;
        return static_cast<long double>(entry.started_at_unix_milliseconds) -
               static_cast<long double>(first_start);
    }

    [[nodiscard]] std::string section_item(std::size_t item_index) const {
        if (!report_ || item_index >= section_item_count()) return {};
        std::ostringstream line;
        switch (section_) {
        case ReportSection::timeline:
        case ReportSection::request_order: {
            const auto request_index = section_ == ReportSection::timeline
                ? report_->chronological_request_order[item_index]
                : item_index;
            if (request_index >= report_->entries.size()) return "Request index unavailable.";
            const auto& entry = report_->entries[request_index];
            line << "#" << (entry.request_index + 1U) << "  " << format_start_offset(start_offset_ms(entry))
                 << "  " << format_optional_ms(entry.total_duration_ms)
                 << "  " << format_status_code(entry.status_code)
                 << "  " << har::to_string(entry.resource_type);
            if (entry.dominant_timing_phase) line << "  bottleneck " << har::to_string(*entry.dominant_timing_phase);
            if (entry.redirect_chain_id) line << "  redirect chain " << *entry.redirect_chain_id;
            if (entry.repeated_request_count > 1U) line << "  repeats " << entry.repeated_request_count;
            if (report_includes_source_metadata_ && entry.request_method) line << "  " << *entry.request_method;
            break;
        }
        case ReportSection::status: {
            const auto& item = report_->status_summary[item_index];
            line << format_status_code(item.status_code) << ": " << item.request_count << " requests";
            break;
        }
        case ReportSection::resources: {
            const auto& item = report_->resource_summary[item_index];
            line << har::to_string(item.resource_type) << ": " << item.request_count << " requests";
            break;
        }
        case ReportSection::timings: {
            const auto& item = report_->timing_summary[item_index];
            line << har::to_string(item.phase) << ": " << format_ms(item.total_ms)
                 << " across " << item.available_count << " requests; "
                 << item.unavailable_count << " unavailable; max "
                 << (item.maximum_ms ? format_ms(*item.maximum_ms) : "unavailable")
                 << "; dominant bottleneck " << item.dominant_bottleneck_count;
            break;
        }
        case ReportSection::redirects: {
            const auto& chain = report_->redirect_chains[item_index];
            line << "Chain " << chain.id << ": request " << (chain.first_request_index + 1U)
                 << " -> request " << (chain.final_request_index + 1U) << ", "
                 << chain.hop_count << " redirects, total "
                 << format_optional_ms(chain.summed_duration_ms);
            break;
        }
        case ReportSection::repeated: {
            const auto& group = report_->repeated_request_groups[item_index];
            line << "Group " << group.id << ": " << group.request_count << " requests; first request #"
                 << (group.first_request_index + 1U);
            break;
        }
        case ReportSection::transfers: {
            const auto metric = static_cast<TransferMetric>(item_index);
            const auto item = transfer_row(report_->transfer_summary, metric);
            line << item.label << ": ";
            if (item.signed_value) line << format_signed_bytes(item.signed_total);
            else line << format_bytes(item.known_bytes);
            line << " across " << item.available_count << " requests; "
                 << item.unavailable_count << " unavailable";
            break;
        }
        }
        return line.str();
    }

    void render_page() {
        items_->clear();
        const auto item_count = section_item_count();
        const auto page_total = page_count();
        if (page_total == 0U) page_number_ = 0U;
        else if (page_number_ >= page_total) page_number_ = page_total - 1U;
        const auto begin = page_number_ * kTimelinePageSize;
        const auto end = std::min(item_count, begin + kTimelinePageSize);
        for (std::size_t index = begin; index < end; ++index) {
            const auto row = safe_display(section_item(index), kMaximumRowDisplayBytes);
            items_->add(row.c_str());
        }
        if (end > begin) {
            items_->value(1);
            render_selected_detail();
        } else {
            detail_->value(report_ ? "No rows are available in this section."
                                   : "Analyze a local HAR file to populate this review.");
        }
        update_page_controls();
    }

    void update_page_controls() {
        const auto total_items = section_item_count();
        const auto total_pages = page_count();
        if (total_items == 0U || total_pages == 0U) {
            previous_button_->deactivate();
            next_button_->deactivate();
            page_status_->copy_label("No report items to review.");
            return;
        }
        if (busy_ || page_number_ == 0U) previous_button_->deactivate();
        else previous_button_->activate();
        if (busy_ || page_number_ + 1U >= total_pages) next_button_->deactivate();
        else next_button_->activate();
        const auto first = page_number_ * kTimelinePageSize + 1U;
        const auto last = std::min(total_items, first + kTimelinePageSize - 1U);
        const auto text = "Rows " + format_count(first) + "-" + format_count(last) + " of " +
                          format_count(total_items) + "  |  Page " + format_count(page_number_ + 1U) +
                          " of " + format_count(total_pages);
        page_status_->copy_label(text.c_str());
    }

    void render_summary() {
        if (!report_) return;
        std::ostringstream text;
        text << "Requests: " << report_->entry_count << "  |  Selected file size: "
             << format_bytes(static_cast<std::uint64_t>(report_->input_bytes))
             << "  |  Analysis result: " << format_bytes(static_cast<std::uint64_t>(report_->result_bytes)) << '\n';
        text << "HAR time available: " << report_->available_duration_count << ", unavailable: "
             << report_->unavailable_duration_count << ", sum: " << format_ms(report_->known_duration_sum_ms)
             << ", mean: " << format_optional_ms(report_->mean_duration_ms)
             << ", median: " << format_optional_ms(report_->median_duration_ms)
             << ", p95: " << format_optional_ms(report_->p95_duration_ms)
             << ", max: " << format_optional_ms(report_->maximum_duration_ms) << '\n';
        text << "Redirect responses: " << report_->redirect_response_count << " in "
             << report_->redirect_chain_count << " chains  |  Repeated request groups: "
             << report_->repeated_request_group_count << " ("
             << report_->repeated_request_count << " additional requests)  |  "
             << "Source URLs/methods/MIME: "
             << (report_includes_source_metadata_ ? "included by opt-in" : "hidden")
             << "  |  Query values: "
             << (report_includes_query_values_ ? "included by opt-in" : "hidden");
        const auto safe = safe_display(text.str(), 4U << 10U, true);
        summary_->value(safe.c_str());
    }

    [[nodiscard]] std::string transfer_detail(std::size_t item_index) const {
        const auto item = transfer_row(report_->transfer_summary,
                                       static_cast<TransferMetric>(item_index));
        std::ostringstream text;
        text << item.label << '\n';
        if (item.signed_value) text << "Known signed compression delta: " << format_signed_bytes(item.signed_total) << '\n';
        else text << "Known total: " << format_bytes(item.known_bytes) << '\n';
        text << "Available requests: " << item.available_count
             << "; unavailable requests: " << item.unavailable_count << '\n';
        switch (static_cast<TransferMetric>(item_index)) {
        case TransferMetric::request_headers:
        case TransferMetric::request_body:
        case TransferMetric::request_total:
            text << "Request totals use HAR request headersSize and bodySize; a total is available only when both are known.";
            break;
        case TransferMetric::response_headers:
        case TransferMetric::response_body:
        case TransferMetric::response_wire:
            text << "Response bodySize is reported as transferred body bytes. Wire bytes require both headersSize and bodySize; protocol framing is excluded.";
            break;
        case TransferMetric::response_content:
            text << "Represented content bytes come from response.content.size and can differ from transferred bytes when compression is involved.";
            break;
        case TransferMetric::compression_delta:
            text << "Signed compression delta is the HAR-reported difference between represented content and transferred response body sizes.";
            break;
        }
        return text.str();
    }

    void render_selected_detail() {
        if (!report_ || items_->value() <= 0) return;
        const auto page_start = page_number_ * kTimelinePageSize;
        const auto item_index = page_start + static_cast<std::size_t>(items_->value() - 1);
        if (item_index >= section_item_count()) return;
        std::ostringstream text;
        switch (section_) {
        case ReportSection::timeline:
        case ReportSection::request_order: {
            const auto request_index = section_ == ReportSection::timeline
                ? report_->chronological_request_order[item_index]
                : item_index;
            if (request_index >= report_->entries.size()) return;
            const auto& entry = report_->entries[request_index];
            text << "Request #" << (entry.request_index + 1U) << "\n"
                 << "Start offset in the HAR chronology: " << format_start_offset(start_offset_ms(entry)) << "\n"
                 << "Total HAR duration: " << format_optional_ms(entry.total_duration_ms) << "\n"
                 << "Status: " << format_status_code(entry.status_code) << "  |  Resource: "
                 << har::to_string(entry.resource_type) << "  |  Dominant timing phase: ";
            if (entry.dominant_timing_phase) text << har::to_string(*entry.dominant_timing_phase);
            else text << "unavailable";
            text << "\nTimings (ms): blocked " << format_optional_ms(entry.timings.blocked_ms)
                 << ", DNS " << format_optional_ms(entry.timings.dns_ms)
                 << ", connect " << format_optional_ms(entry.timings.connect_ms)
                 << ", SSL " << format_optional_ms(entry.timings.ssl_ms)
                 << ", send " << format_optional_ms(entry.timings.send_ms)
                 << ", wait " << format_optional_ms(entry.timings.wait_ms)
                 << ", receive " << format_optional_ms(entry.timings.receive_ms)
                 << "; available phase sum " << format_optional_ms(entry.timings.available_phase_sum_ms)
                 << "\nTransfer: request headers "
                 << (entry.request_header_size_bytes ? format_bytes(*entry.request_header_size_bytes) : "unavailable")
                 << ", request body "
                 << (entry.request_body_size_bytes ? format_bytes(*entry.request_body_size_bytes) : "unavailable")
                 << ", request total "
                 << (entry.request_size_bytes ? format_bytes(*entry.request_size_bytes) : "unavailable")
                 << ", response headers "
                 << (entry.header_size_bytes ? format_bytes(*entry.header_size_bytes) : "unavailable")
                 << ", transferred body "
                 << (entry.body_size_bytes ? format_bytes(*entry.body_size_bytes) : "unavailable")
                 << ", response wire "
                 << (entry.wire_size_bytes ? format_bytes(*entry.wire_size_bytes) : "unavailable")
                 << ", represented content "
                 << (entry.content_size_bytes ? format_bytes(*entry.content_size_bytes) : "unavailable")
                 << ", compression delta "
                 << (entry.compression_delta_bytes ? format_signed_bytes(*entry.compression_delta_bytes) : "unavailable");
            if (entry.redirect_chain_id) {
                text << "\nRedirect chain " << *entry.redirect_chain_id;
                if (entry.redirect_hop_index) text << ", hop " << *entry.redirect_hop_index;
                if (entry.redirect_target_request_index) {
                    text << ", target request #" << (*entry.redirect_target_request_index + 1U);
                }
            }
            if (entry.repeated_request_group_id) {
                text << "\nRepeated request group " << *entry.repeated_request_group_id
                     << ": " << entry.repeated_request_count << " requests";
            }
            if (report_includes_source_metadata_) {
                if (entry.request_method) text << "\nMethod: " << safe_display(*entry.request_method, 256U);
                if (entry.mime_type) text << "\nMIME type: " << safe_display(*entry.mime_type, 512U);
                if (entry.request_url) text << "\nRequest URL: " << safe_display(*entry.request_url, 3U << 10U);
                if (!report_includes_query_values_) text << "\nQuery values remain omitted.";
            } else {
                text << "\nRequest URL, method, and MIME type are hidden. Enable source metadata to include them.";
            }
            break;
        }
        case ReportSection::status: {
            const auto& item = report_->status_summary[item_index];
            text << format_status_code(item.status_code) << "\nRequests with this status: " << item.request_count;
            break;
        }
        case ReportSection::resources: {
            const auto& item = report_->resource_summary[item_index];
            text << "Resource type: " << har::to_string(item.resource_type)
                 << "\nRequests: " << item.request_count;
            break;
        }
        case ReportSection::timings: {
            const auto& item = report_->timing_summary[item_index];
            text << "Timing phase: " << har::to_string(item.phase)
                 << "\nAvailable samples: " << item.available_count
                 << "\nUnavailable samples: " << item.unavailable_count
                 << "\nTotal: " << format_ms(item.total_ms)
                 << "\nMaximum: " << (item.maximum_ms ? format_ms(*item.maximum_ms) : "unavailable")
                 << "\nRequests where this was the dominant bottleneck: " << item.dominant_bottleneck_count;
            break;
        }
        case ReportSection::redirects: {
            const auto& chain = report_->redirect_chains[item_index];
            text << "Redirect chain " << chain.id
                 << "\nFirst request: #" << (chain.first_request_index + 1U)
                 << "\nFinal landing request: #" << (chain.final_request_index + 1U)
                 << "\nRedirect responses: " << chain.hop_count
                 << "\nCombined redirect-response time: " << format_optional_ms(chain.summed_duration_ms)
                 << "\nOnly the chain's request indices and aggregate timing are displayed.";
            break;
        }
        case ReportSection::repeated: {
            const auto& group = report_->repeated_request_groups[item_index];
            text << "Repeated-request group " << group.id
                 << "\nRequests in group: " << group.request_count
                 << "\nFirst request: #" << (group.first_request_index + 1U);
            if (report_includes_source_metadata_ && group.first_request_index < report_->entries.size()) {
                const auto& entry = report_->entries[group.first_request_index];
                if (entry.request_method) text << "\nMethod: " << safe_display(*entry.request_method, 256U);
                if (entry.request_url) text << "\nRequest URL: " << safe_display(*entry.request_url, 3U << 10U);
                if (!report_includes_query_values_) text << "\nQuery values remain omitted.";
            } else {
                text << "\nRequest keys are hidden unless source metadata is enabled.";
            }
            break;
        }
        case ReportSection::transfers:
            text << transfer_detail(item_index);
            break;
        }
        const auto safe = safe_display(text.str(), kMaximumDetailDisplayBytes, true);
        detail_->value(safe.c_str());
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* choose_button_{};
    Fl_Button* analyze_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Check_Button* include_source_metadata_{};
    Fl_Check_Button* include_query_values_{};
    Fl_Choice* section_choice_{};
    Fl_Hold_Browser* items_{};
    Fl_Multiline_Input* summary_{};
    Fl_Multiline_Input* detail_{};
    Fl_Box* selected_file_{};
    Fl_Box* status_{};
    Fl_Box* page_status_{};
    HarTimelineExplorerWorkspaceDependencies dependencies_;
    std::array<ActionContext, 6U> action_contexts_{};
    std::optional<std::filesystem::path> selected_path_;
    std::optional<har::HarTimelineReport> report_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    ReportSection section_{ReportSection::timeline};
    std::size_t page_number_{};
    bool report_includes_source_metadata_{};
    bool report_includes_query_values_{};
    bool busy_{};
};

HarTimelineExplorerWorkspace::HarTimelineExplorerWorkspace(
    Fl_Tabs& parent_tabs, HarTimelineExplorerWorkspaceDependencies dependencies)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(dependencies))) {}

HarTimelineExplorerWorkspace::~HarTimelineExplorerWorkspace() = default;

} // namespace nudglet::desktop
