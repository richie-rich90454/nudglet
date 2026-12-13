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

#include "corrupt_media_triage_workspace.h"

#include "nudglet/diagnostics/corrupt_media_triage.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <charconv>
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

namespace nudglet::desktop {
namespace {

namespace media = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kPageSize = 32U;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kDefaultInputBytes = 64U << 20U;

enum class Action { choose_and_analyze, cancel, previous_page, next_page };
enum class Section : int { findings = 0, tracks = 1 };

struct ActionContext { void* owner{}; Action action{}; };

struct Completion {
    std::optional<media::CorruptMediaTriageReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return nudglet::OperationError{code, std::move(message)};
}

[[nodiscard]] bool parse_limit(const Fl_Input& input, std::size_t maximum, std::size_t& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::size_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed == 0U || parsed > maximum) {
        return false;
    }
    value = parsed;
    return true;
}

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::variant<std::string, nudglet::OperationError>
read_bounded_media_file(const std::filesystem::path& path, std::size_t maximum_bytes,
                        std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled, "Media analysis was cancelled.");
    }
    if (is_remote_path(path)) {
        return make_error(nudglet::OperationErrorCode::unsupported,
                          "Network locations are not opened by this workspace.");
    }

    std::error_code file_error;
    const auto link_status = std::filesystem::symlink_status(path, file_error);
    if (file_error || std::filesystem::is_symlink(link_status) || !std::filesystem::is_regular_file(link_status)) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Choose a regular local file, not a link or directory.");
    }
    const auto expected_size = std::filesystem::file_size(path, file_error);
    if (file_error) {
        return make_error(file_error == std::errc::permission_denied
                              ? nudglet::OperationErrorCode::permission_denied
                              : nudglet::OperationErrorCode::io_error,
                          "The selected local media file could not be inspected.");
    }
    if (expected_size == 0U) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The selected file is empty.");
    }
    if (expected_size > maximum_bytes || expected_size > media::kCorruptMediaTriageMaximumInputBytes) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The selected file exceeds the configured input byte limit.");
    }

    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "The selected local media file could not be opened for reading.");
    }
    std::string contents;
    contents.reserve(static_cast<std::size_t>(expected_size));
    std::array<char, 64U << 10U> buffer{};
    while (true) {
        if (cancellation.stop_requested()) {
            return make_error(nudglet::OperationErrorCode::cancelled, "Media analysis was cancelled.");
        }
        const auto remaining = maximum_bytes - contents.size();
        const auto request = std::min(buffer.size(), remaining + (remaining < buffer.size() ? 1U : 0U));
        if (request == 0U) break;
        input.read(buffer.data(), static_cast<std::streamsize>(request));
        const auto count = input.gcount();
        if (count > 0) {
            const auto amount = static_cast<std::size_t>(count);
            if (amount > remaining) {
                return make_error(nudglet::OperationErrorCode::invalid_input,
                                  "The file grew beyond the configured input byte limit while being read.");
            }
            contents.append(buffer.data(), amount);
        }
        if (input.bad() || (input.fail() && !input.eof())) {
            return make_error(nudglet::OperationErrorCode::io_error,
                              "The selected local media file could not be read completely.");
        }
        if (input.eof()) break;
    }
    if (contents.size() != static_cast<std::size_t>(expected_size)) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "The selected file changed while it was being read.");
    }
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled, "Media analysis was cancelled.");
    }
    return contents;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_media_file(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a local MP4 or QuickTime media file");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("MP4 and QuickTime media\t*.{mp4,m4v,mov,qt}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The native file picker could not be opened.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string selected(filename);
    if (selected.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the supported path limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a file path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

void make_caption(int x, int y, int width, const char* text) {
    auto* caption = new Fl_Box(x, y, width, 21, text);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(12);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 34, text);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] Fl_Input* make_limit_input(int x, int y, int width, const char* label,
                                         std::size_t value) {
    make_caption(x, y, width, label);
    auto* input = new Fl_Input(x, y + 22, width, 27);
    const auto text = std::to_string(value);
    input->value(text.c_str());
    input->maximum_size(16);
    input->when(FL_WHEN_NEVER);
    return input;
}

} // namespace

class CorruptMediaTriageWorkspace::Impl final {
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
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->handle_action(context->action);
        }
    }

    static void section_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr && !self->busy_) {
            self->section_ = static_cast<Section>(self->section_choice_->value());
            self->page_index_ = 0U;
            self->render_page();
        }
    }

    static void item_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_item();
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
        page_ = new Fl_Group(x, y, width, height, "Corrupt Media Triage");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 28, full, 56,
            "Read-only structural triage for MP4 and QuickTime boxes and classic sample indexes. It never repairs or recovers media. Fragmented indexes, packet decoding, codec validity, and missing-byte recovery are outside this analyzer.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        choose_button_ = make_button(left, y + 91, 214, "Choose media and analyze", true);
        cancel_button_ = make_button(left + 224, y + 91, 104, "Cancel");
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 340, y + 91, std::max(100, full - 340), 36,
                             "Choose a local MP4 or QuickTime file.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        const int gap = 14;
        const int first_width = std::max(110, (full - 2 * gap) / 3);
        input_limit_ = make_limit_input(left, y + 135, first_width, "Input bytes (max 256 MiB)",
                                        kDefaultInputBytes);
        box_limit_ = make_limit_input(left + first_width + gap, y + 135, first_width,
                                      "Boxes (max 100,000)", media::kCorruptMediaTriageMaximumBoxes);
        track_limit_ = make_limit_input(left + 2 * (first_width + gap), y + 135, first_width,
                                        "Tracks (max 128)", media::kCorruptMediaTriageMaximumTracks);
        depth_limit_ = make_limit_input(left, y + 191, first_width, "Nesting depth (max 16)",
                                        media::kCorruptMediaTriageMaximumDepth);
        entry_limit_ = make_limit_input(left + first_width + gap, y + 191, first_width,
                                        "Table entries (max 1,000,000)",
                                        media::kCorruptMediaTriageMaximumTableEntries);

        summary_ = new Fl_Box(left, y + 249, full, 75,
            "No report yet. Default input limit: 64 MiB. The parser also enforces hard core limits.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(12);

        make_caption(left, y + 326, full, "Triage findings and track summaries");
        section_choice_ = new Fl_Choice(left, y + 349, 220, 30);
        section_choice_->add("Findings");
        section_choice_->add("Tracks");
        section_choice_->value(static_cast<int>(section_));
        section_choice_->callback(section_callback, this);

        items_ = new Fl_Hold_Browser(left, y + 385, full, std::max(80, height - 500));
        items_->textsize(12);
        items_->callback(item_callback, this);

        previous_button_ = make_button(left, y + height - 102, 120, "Previous page");
        next_button_ = make_button(left + 130, y + height - 102, 120, "Next page");
        previous_button_->deactivate();
        next_button_->deactivate();
        page_status_ = new Fl_Box(left + 262, y + height - 102, std::max(100, full - 262), 34,
                                  "No report items to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_status_->labelsize(12);

        detail_ = new Fl_Box(left, y + height - 63, full, 51,
            "Findings use fixed diagnostic text. No media payload, metadata string, or selected path is displayed.");
        detail_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        detail_->labelsize(12);

        bind(choose_button_, Action::choose_and_analyze, 0U);
        bind(cancel_button_, Action::cancel, 1U);
        bind(previous_button_, Action::previous_page, 2U);
        bind(next_button_, Action::next_page, 3U);
        page_->end();
        parent_tabs_->end();
    }

    [[nodiscard]] bool read_options(media::CorruptMediaTriageOptions& options) {
        if (!parse_limit(*input_limit_, media::kCorruptMediaTriageMaximumInputBytes,
                         options.maximum_input_bytes) ||
            !parse_limit(*box_limit_, media::kCorruptMediaTriageMaximumBoxes, options.maximum_boxes) ||
            !parse_limit(*track_limit_, media::kCorruptMediaTriageMaximumTracks, options.maximum_tracks) ||
            !parse_limit(*depth_limit_, media::kCorruptMediaTriageMaximumDepth, options.maximum_depth) ||
            !parse_limit(*entry_limit_, media::kCorruptMediaTriageMaximumTableEntries,
                         options.maximum_table_entries)) {
            set_status("Enter positive whole-number limits within the core maximums.");
            return false;
        }
        return true;
    }

    void choose_and_analyze() {
        if (busy_) return;
        std::string error;
        const auto selected = choose_media_file(error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!selected) return;
        media::CorruptMediaTriageOptions options;
        if (!read_options(options)) return;
        start_analysis(*selected, options);
    }

    void start_analysis(const std::filesystem::path& path, media::CorruptMediaTriageOptions options) {
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        report_.reset();
        section_ = Section::findings;
        section_choice_->value(static_cast<int>(section_));
        page_index_ = 0U;
        items_->clear();
        summary_->copy_label("Reading and inspecting bounded structural metadata. The selected file is never changed.");
        detail_->copy_label("Analysis in progress. No repair or recovery operation is performed.");
        set_status("Analyzing locally. The selected path and media payload are not displayed.");
        set_busy(true);
        try {
            worker_ = std::jthread([this, path, options, token](std::stop_token thread_stop) {
                Completion completion;
                try {
                    auto read = read_bounded_media_file(path, options.maximum_input_bytes, token);
                    if (const auto* failure = std::get_if<nudglet::OperationError>(&read)) {
                        completion.error = *failure;
                    } else {
                        const auto& bytes = std::get<std::string>(read);
                        auto result = media::triage_corrupt_media(bytes, options, token);
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&result)) {
                            completion.error = *failure;
                        } else {
                            completion.report = std::get<media::CorruptMediaTriageReport>(std::move(result));
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Media triage stopped after an internal processing error.");
                } catch (...) {
                    completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Media triage stopped after an internal processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled,
                        "Media triage was cancelled. No partial report is shown.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local analysis worker could not be started.");
            detail_->copy_label("No report was produced. The selected file was not changed.");
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_and_analyze:
            choose_and_analyze();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The local analysis is stopping.");
            }
            break;
        case Action::previous_page:
            if (!busy_ && page_index_ > 0U) { --page_index_; render_page(); }
            break;
        case Action::next_page:
            if (!busy_ && page_index_ + 1U < page_count()) { ++page_index_; render_page(); }
            break;
        }
    }

    [[nodiscard]] std::size_t item_count() const noexcept {
        if (!report_) return 0U;
        return section_ == Section::findings ? report_->findings.size() : report_->tracks.size();
    }

    [[nodiscard]] std::size_t page_count() const noexcept {
        const auto count = item_count();
        return count == 0U ? 0U : (count + kPageSize - 1U) / kPageSize;
    }

    [[nodiscard]] std::string item_label(std::size_t index) const {
        if (!report_ || index >= item_count()) return {};
        if (section_ == Section::findings) {
            const auto& finding = report_->findings[index];
            std::string label = "#" + std::to_string(index + 1U) + "  [" +
                std::string(media::to_string(finding.severity)) + "]  " +
                std::string(media::to_string(finding.code));
            if (finding.track_index) label.append("  track ").append(std::to_string(*finding.track_index));
            if (finding.byte_offset) label.append("  offset ").append(std::to_string(*finding.byte_offset));
            return label;
        }
        const auto& track = report_->tracks[index];
        std::string label = "Track #" + std::to_string(track.index) + "  ";
        label.append(track.sample_index_complete ? "sample index complete" : "sample index incomplete");
        if (track.track_id) label.append("  id=").append(std::to_string(*track.track_id));
        if (track.fragment_sample_count) {
            label.append(track.fragment_index_complete ? "  fragment index complete" : "  fragment index incomplete");
        }
        label.append("  samples=").append(track.sample_count ? std::to_string(*track.sample_count) : "unknown");
        label.append("  chunks=").append(track.chunk_count ? std::to_string(*track.chunk_count) : "unknown");
        if (track.fragment_sample_count) {
            label.append("  fragment samples=").append(std::to_string(*track.fragment_sample_count));
        }
        return label;
    }

    void update_page_controls() {
        const auto pages = page_count();
        if (busy_ || pages == 0U) {
            previous_button_->deactivate();
            next_button_->deactivate();
            page_status_->copy_label("No report items to review.");
            return;
        }
        if (page_index_ == 0U) previous_button_->deactivate(); else previous_button_->activate();
        if (page_index_ + 1U >= pages) next_button_->deactivate(); else next_button_->activate();
        const auto first = page_index_ * kPageSize + 1U;
        const auto last = std::min(item_count(), first + kPageSize - 1U);
        const std::string name = section_ == Section::findings ? "Findings" : "Tracks";
        const auto label = "Showing " + name + " " + std::to_string(first) + "–" +
            std::to_string(last) + " of " + std::to_string(item_count());
        page_status_->copy_label(label.c_str());
    }

    void render_page() {
        items_->clear();
        const auto first = page_index_ * kPageSize;
        const auto last = std::min(item_count(), first + kPageSize);
        for (std::size_t i = first; i < last; ++i) {
            const auto label = item_label(i);
            items_->add(label.c_str());
        }
        items_->value(0);
        if (item_count() == 0U) {
            detail_->copy_label(section_ == Section::findings
                ? "No structural findings were emitted for the inspected boxes. This does not certify playback or media integrity."
                : "No classic tracks were summarized. Fragmented indexes and packet decoding are not analyzed.");
        } else {
            detail_->copy_label(section_ == Section::findings
                ? "Select a fixed diagnostic finding for its code and byte offset. It does not include media payload."
                : "Select a classic track for sample and chunk counts, timescale, duration, and index coverage.");
        }
        update_page_controls();
    }

    void show_selected_item() {
        if (!report_ || busy_) return;
        const int selected = items_->value();
        if (selected <= 0) return;
        const auto index = page_index_ * kPageSize + static_cast<std::size_t>(selected - 1);
        if (index >= item_count()) return;
        std::string detail;
        if (section_ == Section::findings) {
            const auto& finding = report_->findings[index];
            detail = "Finding #" + std::to_string(index + 1U) + "\nSeverity: ";
            detail.append(media::to_string(finding.severity));
            detail.append("\nCode: ").append(media::to_string(finding.code));
            detail.append("\n").append(finding.explanation);
            detail.append("\nTrack: ").append(finding.track_index
                ? std::to_string(*finding.track_index) : "file-level");
            detail.append("\nByte offset: ").append(finding.byte_offset
                ? std::to_string(*finding.byte_offset) : "not applicable");
        } else {
            const auto& track = report_->tracks[index];
            detail = "Track #" + std::to_string(track.index);
            detail.append("\nTrack ID: ").append(track.track_id ? std::to_string(*track.track_id) : "unavailable");
            detail.append("\nSample count: ").append(track.sample_count
                ? std::to_string(*track.sample_count) : "unavailable");
            detail.append("\nChunk count: ").append(track.chunk_count
                ? std::to_string(*track.chunk_count) : "unavailable");
            detail.append("\nMedia timescale: ").append(track.media_time_scale
                ? std::to_string(*track.media_time_scale) : "unavailable");
            detail.append("\nMedia duration units: ").append(track.media_duration
                ? std::to_string(*track.media_duration) : "unavailable");
            detail.append("\nIndexed sample duration units: ").append(track.indexed_sample_duration
                ? std::to_string(*track.indexed_sample_duration) : "unavailable");
            detail.append("\nSample-index metadata complete: ").append(track.sample_index_complete ? "yes" : "no");
            detail.append("\nFragment sample count: ").append(track.fragment_sample_count
                ? std::to_string(*track.fragment_sample_count) : "not present");
            if (track.fragment_sample_count) {
                detail.append("\nFragment-index metadata complete: ").append(track.fragment_index_complete ? "yes" : "no");
            }
        }
        detail.append("\n\nThis report is diagnostic only. No repair, playback, codec validation, or byte recovery was attempted.");
        detail_->copy_label(detail.c_str());
    }

    [[nodiscard]] std::string summary_text(const media::CorruptMediaTriageReport& report) const {
        std::string text = "Format: ";
        text.append(media::to_string(report.format));
        text.append("   Recognized: ").append(report.recognized ? "yes" : "no");
        text.append("\nInput bytes: ").append(std::to_string(report.input_bytes));
        text.append("   Boxes examined: ").append(std::to_string(report.boxes_examined));
        text.append("   Tracks examined: ").append(std::to_string(report.tracks_examined));
        text.append("   Movie fragments examined: ").append(std::to_string(report.movie_fragments_examined));
        text.append("\nFindings: ").append(std::to_string(report.findings.size()));
        text.append("   Track summaries: ").append(std::to_string(report.tracks.size()));
        text.append("\nCoverage: ").append(report.coverage_complete
            ? "complete for the supported structural checks"
            : "INCOMPLETE — one or more structural or configured limits stopped a full scan");
        text.append("\n\nThis does not decode packets, validate codecs or playback, or establish recoverability. Fragment checks cover bounded movie-fragment indexes and media-data ranges.");
        return text;
    }

    void set_status(std::string_view text) { status_->copy_label(std::string(text).c_str()); }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy) {
            choose_button_->deactivate();
            section_choice_->deactivate();
            items_->deactivate();
            input_limit_->deactivate();
            box_limit_->deactivate();
            track_limit_->deactivate();
            depth_limit_->deactivate();
            entry_limit_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
            cancel_button_->activate();
        } else {
            choose_button_->activate();
            section_choice_->activate();
            items_->activate();
            input_limit_->activate();
            box_limit_->activate();
            track_limit_->activate();
            depth_limit_->activate();
            entry_limit_->activate();
            cancel_button_->deactivate();
            update_page_controls();
        }
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(result_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completed->error) {
            report_.reset();
            items_->clear();
            const auto message = "Analysis incomplete (" + nudglet::to_string(completed->error->code) +
                "): " + completed->error->message + "\n\nNo partial report is shown. The file was not changed.";
            detail_->copy_label(message.c_str());
            summary_->copy_label("No complete report is available.");
            set_status("Analysis incomplete. No file was changed.");
            update_page_controls();
            return;
        }
        if (!completed->report) {
            report_.reset();
            items_->clear();
            detail_->copy_label("No report was produced. The selected file was not changed.");
            summary_->copy_label("No complete report is available.");
            set_status("Analysis produced no report.");
            update_page_controls();
            return;
        }
        report_ = std::move(completed->report);
        page_index_ = 0U;
        const auto summary = summary_text(*report_);
        summary_->copy_label(summary.c_str());
        set_status(report_->coverage_complete
            ? "Structural triage complete within the supported checks. No repair was performed."
            : "Structural triage is incomplete because a configured or structural limit was reached.");
        render_page();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* choose_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Choice* section_choice_{};
    Fl_Hold_Browser* items_{};
    Fl_Input* input_limit_{};
    Fl_Input* box_limit_{};
    Fl_Input* track_limit_{};
    Fl_Input* depth_limit_{};
    Fl_Input* entry_limit_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Box* page_status_{};
    Fl_Box* detail_{};
    std::array<ActionContext, 4U> contexts_{};
    std::optional<media::CorruptMediaTriageReport> report_;
    Section section_{Section::findings};
    std::size_t page_index_{};
    bool busy_{};
    std::stop_source cancellation_;
    std::jthread worker_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
};

CorruptMediaTriageWorkspace::CorruptMediaTriageWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

CorruptMediaTriageWorkspace::~CorruptMediaTriageWorkspace() = default;

} // namespace nudglet::desktop
