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

#include "media_compatibility_doctor_workspace.h"

#include "nudglet/diagnostics/media_compatibility_doctor.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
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
#include <fstream>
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

namespace nudglet::desktop {
namespace {

namespace media = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kMaximumDetailBytes = 64U << 10U;
constexpr std::size_t kTracksPerPage = 20U;

enum class Action { choose_and_analyze, cancel, previous_page, next_page };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<media::MediaCompatibilityReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] std::string safe_display(std::string_view value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 11U> hidden_sequences{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    std::string result;
    result.reserve(std::min(value.size(), kMaximumDetailBytes));
    for (std::size_t offset = 0U; offset < value.size() && result.size() < kMaximumDetailBytes;) {
        bool hidden = false;
        for (const auto& [sequence, escaped] : hidden_sequences) {
            if (sequence.size() <= value.size() - offset &&
                value.substr(offset, sequence.size()) == sequence) {
                result.append(escaped);
                offset += sequence.size();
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
        } else if (value[offset] == '@') {
            // FLTK browsers interpret @ markup in labels; external text must remain inert.
            result.append("\\x40");
            ++offset;
        } else {
            result.push_back(value[offset++]);
        }
    }
    if (result.size() >= kMaximumDetailBytes) {
        constexpr std::string_view marker = "\n[Display limit reached.]";
        result.resize(kMaximumDetailBytes - marker.size());
        result.append(marker);
    }
    return result;
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label,
                                     bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 34, label);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

void make_caption(int x, int y, int width, const char* label) {
    auto* caption = new Fl_Box(x, y, width, 20, label);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(11);
}

[[nodiscard]] std::optional<std::filesystem::path> choose_media_file(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a local video or audio file to inspect");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("Media files\t*.{mp4,m4v,mov,avi,wav,wave,mkv,webm,ts,mts,m2ts}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local media file picker could not open.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the supported path limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a local media file path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] bool is_network_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) {
        return true;
    }
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::variant<std::string, nudglet::OperationError> read_bounded_media_file(
    const std::filesystem::path& path, std::size_t maximum_bytes, std::stop_token cancellation) {
    using nudglet::OperationError;
    using nudglet::OperationErrorCode;
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Media inspection was canceled."};
    }
    if (is_network_path(path)) {
        return OperationError{OperationErrorCode::unsupported,
                              "Network paths are not opened by this workspace."};
    }
    std::error_code size_error;
    const std::uintmax_t file_size = std::filesystem::file_size(path, size_error);
    if (size_error) {
        return OperationError{size_error == std::errc::permission_denied
                                  ? OperationErrorCode::permission_denied
                                  : OperationErrorCode::io_error,
                              "Could not read the selected media file size."};
    }
    if (file_size > maximum_bytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The selected media file exceeds the configured byte limit."};
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return OperationError{OperationErrorCode::io_error, "Could not open the selected media file."};
    }
    std::string bytes;
    bytes.reserve(static_cast<std::size_t>(file_size));
    std::array<char, kReadChunkBytes> chunk{};
    std::uintmax_t remaining = file_size;
    while (remaining > 0U) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Media inspection was canceled."};
        }
        const auto amount = static_cast<std::streamsize>(std::min<std::uintmax_t>(
            remaining, static_cast<std::uintmax_t>(chunk.size())));
        input.read(chunk.data(), amount);
        if (input.gcount() != amount) {
            return OperationError{OperationErrorCode::io_error,
                                  "The selected media file changed or could not be read completely."};
        }
        bytes.append(chunk.data(), static_cast<std::size_t>(amount));
        remaining -= static_cast<std::uintmax_t>(amount);
    }
    char extra{};
    if (input.get(extra)) {
        return OperationError{OperationErrorCode::io_error,
                              "The selected media file changed while it was being read."};
    }
    if (!input.eof() && input.fail()) {
        return OperationError{OperationErrorCode::io_error,
                              "Could not finish reading the selected media file."};
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Media inspection was canceled."};
    }
    return bytes;
}

[[nodiscard]] bool parse_unsigned(std::string_view text, std::uint64_t& value) {
    if (text.empty()) return false;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

[[nodiscard]] std::optional<std::size_t> parse_input_limit(const Fl_Input* input,
                                                            std::string& error) {
    const char* raw = input == nullptr ? nullptr : input->value();
    const std::string_view text = raw == nullptr ? std::string_view{} : std::string_view(raw);
    std::uint64_t mib{};
    constexpr auto maximum_mib = media::kMediaCompatibilityDoctorMaximumInputBytes >> 20U;
    if (!parse_unsigned(text, mib) || mib == 0U || mib > maximum_mib) {
        error = "Maximum source size must be a whole number from 1 to 256 MiB.";
        return std::nullopt;
    }
    return static_cast<std::size_t>(mib) << 20U;
}

[[nodiscard]] std::string rational_text(const media::MediaRational& rate) {
    std::ostringstream stream;
    stream << rate.numerator << '/' << rate.denominator << " fps";
    if (rate.denominator != 0U) {
        stream << " (" << rate.value() << " fps approximate)";
    }
    return stream.str();
}

[[nodiscard]] std::string property_value(const media::MediaProperty<std::string>& property) {
    return property.value.value_or("not reported");
}

[[nodiscard]] std::string property_value(const media::MediaProperty<std::uint32_t>& property) {
    return property.value ? std::to_string(*property.value) : "not reported";
}

[[nodiscard]] std::string property_value(const media::MediaProperty<media::MediaRational>& property) {
    return property.value ? rational_text(*property.value) : "not reported";
}

[[nodiscard]] std::string property_value(const media::MediaProperty<bool>& property) {
    if (!property.value) return "not reported";
    return *property.value ? "available" : "unavailable";
}

template <typename Value>
void append_property(std::ostringstream& output, std::string_view label,
                     const media::MediaProperty<Value>& property) {
    output << label << ": " << media::to_string(property.status);
    if (property.status == media::MediaFieldStatus::available && property.value) {
        output << " — " << property_value(property);
    }
    if (!property.explanation.empty()) output << "\n  " << property.explanation;
    output << '\n';
}

[[nodiscard]] std::string track_summary(const media::MediaTrackReport& track) {
    std::ostringstream output;
    output << "Track " << track.index << "  |  " << media::to_string(track.kind) << "  |  ";
    if (track.transport_stream_program_number && track.transport_stream_pid) {
        output << "Program " << *track.transport_stream_program_number << " / PID "
               << *track.transport_stream_pid << "  |  ";
    }
    if (track.codec.status == media::MediaFieldStatus::available && track.codec.value) {
        output << *track.codec.value;
    } else {
        output << media::to_string(track.codec.status) << " codec";
    }
    if (track.width.value && track.height.value) {
        output << "  |  " << *track.width.value << 'x' << *track.height.value;
    }
    return output.str();
}

[[nodiscard]] std::string recommendation_text(const media::MediaRecommendation& recommendation) {
    std::ostringstream output;
    output << "Least-destructive recommendation: " << media::to_string(recommendation.kind) << '\n';
    if (!recommendation.target_container.empty()) {
        output << "Target container: " << recommendation.target_container << '\n';
    }
    if (recommendation.affected_track_indexes.empty()) {
        output << "Tracks selected for conversion: none\n";
    } else {
        output << "Tracks selected for conversion: ";
        for (std::size_t index = 0U; index < recommendation.affected_track_indexes.size(); ++index) {
            if (index != 0U) output << ", ";
            output << recommendation.affected_track_indexes[index];
        }
        output << '\n';
    }
    output << "Container remux also required: "
           << (recommendation.container_remux_also_required ? "yes" : "no") << '\n';
    if (!recommendation.explanation.empty()) output << recommendation.explanation << '\n';
    output << "No conversion or remux is performed by this inspector. The source media is read-only.\n";
    return output.str();
}

[[nodiscard]] std::string track_detail(const media::MediaTrackReport& track) {
    std::ostringstream output;
    output << "Track " << track.index << " — " << media::to_string(track.kind) << "\n\n";
    if (track.transport_stream_program_number && track.transport_stream_pid) {
        output << "Program: " << *track.transport_stream_program_number << "\n"
               << "Transport stream PID: " << *track.transport_stream_pid << "\n\n";
    }
    append_property(output, "Codec", track.codec);
    append_property(output, "Profile", track.profile);
    append_property(output, "Level", track.level);
    append_property(output, "Bit depth", track.bit_depth);
    append_property(output, "Chroma subsampling", track.chroma_subsampling);
    append_property(output, "Average frame rate", track.frame_rate);
    append_property(output, "Audio layout", track.audio_layout);
    append_property(output, "Subtitle format", track.subtitle_format);
    append_property(output, "Width", track.width);
    append_property(output, "Height", track.height);
    append_property(output, "Sample rate", track.sample_rate_hz);
    append_property(output, "Channel count", track.channel_count);
    return output.str();
}

[[nodiscard]] std::string report_summary(const media::MediaCompatibilityReport& report) {
    std::ostringstream output;
    output << "Container: " << media::to_string(report.container_kind)
           << " | " << report.input_bytes << " bytes | " << report.tracks.size() << " reported track(s)\n";
    output << "Container field: " << media::to_string(report.container.status);
    if (report.container.value) output << " — " << *report.container.value;
    if (!report.container.explanation.empty()) output << " — " << report.container.explanation;
    output << "\nStream inventory: " << media::to_string(report.stream_inventory.status);
    if (report.stream_inventory.value) {
        output << " — " << (*report.stream_inventory.value ? "available" : "unavailable");
    }
    if (!report.stream_inventory.explanation.empty()) output << " — " << report.stream_inventory.explanation;
    output << "\nStructure entries examined: " << report.boxes_or_chunks_examined;
    if (report.track_scan_truncated) output << "\nTrack scan reached its configured bound; later tracks may be omitted.";
    if (report.structure_scan_truncated) output << "\nStructure scan reached its configured bound; later entries were not inspected.";
    output << "\n\n" << recommendation_text(report.recommendation);
    return output.str();
}

} // namespace

class MediaCompatibilityDoctorWorkspace::Impl final {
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

    static void track_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->render_selected_track();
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
        page_ = new Fl_Group(x, y, width, height, "Media Compatibility");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 28, full, 56,
            "Inspect bounded local container and stream metadata for compatibility. The workspace never decodes or changes source media. Unsupported or unavailable fields remain explicitly labeled.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(13);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        choose_button_ = make_button(left, y + 92, 190, "Choose media and inspect", true);
        cancel_button_ = make_button(left + 200, y + 92, 104, "Cancel");
        cancel_button_->deactivate();
        make_caption(left + 316, y + 92, 112, "Target preset");
        target_choice_ = new Fl_Choice(left + 426, y + 92, 160, 34);
        target_choice_->add("Broad MP4 / QuickTime");
        target_choice_->add("WebM");
        target_choice_->value(0);
        make_caption(left + 598, y + 92, 120, "Maximum size MiB");
        maximum_size_input_ = new Fl_Input(left + 718, y + 92, 72, 34);
        maximum_size_input_->value("256");
        maximum_size_input_->tooltip("The core inspector accepts files up to 256 MiB.");
        status_ = new Fl_Box(left, y + 133, full, 31,
                             "Choose a local media file. The source is inspected read-only.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        summary_ = new Fl_Box(left, y + 166, full, 143,
            "Container and recommendation summary will appear here. MP4/QuickTime, AVI, WAVE, bounded Matroska/WebM track metadata, and MPEG-TS program/stream tables are inspected within core limits. Encoded packets are not decoded.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(12);

        const int content_y = y + 317;
        const int footer_y = y + height - 56;
        const int content_height = std::max(96, footer_y - content_y - 12);
        const int list_width = std::max(230, full / 3);
        make_caption(left, content_y - 22, list_width, "Reported streams");
        tracks_browser_ = new Fl_Browser(left, content_y, list_width, content_height);
        tracks_browser_->type(FL_HOLD_BROWSER);
        tracks_browser_->textsize(12);
        tracks_browser_->callback(track_callback, this);
        make_caption(left + list_width + 16, content_y - 22,
                     std::max(80, full - list_width - 16), "Stream properties and availability");
        detail_ = new Fl_Multiline_Input(left + list_width + 16, content_y,
                                         std::max(80, full - list_width - 16), content_height);
        detail_->readonly(1);
        detail_->textsize(12);
        detail_->wrap(1);
        detail_->value("No stream selected. Each reported track includes codec, profile, level, bit depth, chroma, frame rate, audio layout, subtitle format, dimensions, sample rate, and channel count with a field availability state.");

        previous_button_ = make_button(left, footer_y, 116, "Previous streams");
        next_button_ = make_button(left + 126, footer_y, 116, "Next streams");
        previous_button_->deactivate();
        next_button_->deactivate();
        page_status_ = new Fl_Box(left + 254, footer_y, std::max(100, full - 254), 34,
                                  "No report items to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_status_->labelsize(12);

        bind(choose_button_, Action::choose_and_analyze, 0U);
        bind(cancel_button_, Action::cancel, 1U);
        bind(previous_button_, Action::previous_page, 2U);
        bind(next_button_, Action::next_page, 3U);
        page_->end();
        parent_tabs_->end();
        page_->resizable(tracks_browser_);
        page_->init_sizes();
    }

    void set_status(std::string_view text) {
        const auto safe = safe_display(text);
        status_->copy_label(safe.c_str());
    }

    void set_detail(std::string text) {
        const auto safe = safe_display(text);
        detail_->value(safe.c_str());
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy) {
            choose_button_->deactivate();
            target_choice_->deactivate();
            maximum_size_input_->deactivate();
            tracks_browser_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
            cancel_button_->activate();
        } else {
            choose_button_->activate();
            target_choice_->activate();
            maximum_size_input_->activate();
            tracks_browser_->activate();
            cancel_button_->deactivate();
            update_page_controls();
        }
    }

    void choose_and_analyze() {
        if (busy_) return;
        std::string error;
        const auto maximum_bytes = parse_input_limit(maximum_size_input_, error);
        if (!maximum_bytes) {
            set_status(error);
            return;
        }
        const auto selected = choose_media_file(error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!selected) return;
        start_analysis(*selected, *maximum_bytes);
    }

    void start_analysis(const std::filesystem::path& path, std::size_t maximum_bytes) {
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        report_.reset();
        page_index_ = 0U;
        tracks_browser_->clear();
        summary_->copy_label("Reading the selected file and inspecting only bounded container metadata. No audio or video decoding will occur.");
        set_detail("Inspection in progress. Source media is not modified.");
        set_busy(true);
        set_status("Inspecting the selected file locally; its path and name are not displayed.");

        media::MediaCompatibilityOptions options;
        options.maximum_input_bytes = maximum_bytes;
        options.target = target_choice_->value() == 1 ? media::MediaTargetPreset::webm
                                                       : media::MediaTargetPreset::broad_mp4;
        try {
            worker_ = std::jthread([this, path, maximum_bytes, options, token](std::stop_token thread_stop) {
                Completion completion;
                try {
                    auto read = read_bounded_media_file(path, maximum_bytes, token);
                    if (const auto* failure = std::get_if<nudglet::OperationError>(&read)) {
                        completion.error = *failure;
                    } else if (thread_stop.stop_requested() || token.stop_requested()) {
                        completion.error = nudglet::OperationError{
                            nudglet::OperationErrorCode::cancelled, "Media inspection was canceled."};
                    } else {
                        const auto& bytes = std::get<std::string>(read);
                        auto result = media::inspect_media_compatibility(bytes, options, token);
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&result)) {
                            completion.error = *failure;
                        } else {
                            completion.report = std::get<media::MediaCompatibilityReport>(std::move(result));
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "Media inspection stopped after an internal processing error."};
                } catch (...) {
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "Media inspection stopped after an internal processing error."};
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.report.reset();
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::cancelled,
                        "Media inspection was canceled. No partial report is shown."};
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local analysis worker could not be started.");
            set_detail("No report was produced because the local worker could not be started.");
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
                set_status("Cancellation requested. The source media remains unchanged.");
            }
            break;
        case Action::previous_page:
            if (!busy_ && page_index_ > 0U) {
                --page_index_;
                render_tracks();
            }
            break;
        case Action::next_page:
            if (!busy_ && report_ && (page_index_ + 1U) * kTracksPerPage < report_->tracks.size()) {
                ++page_index_;
                render_tracks();
            }
            break;
        }
    }

    void poll_completion() {
        std::optional<Completion> completion;
        {
            std::lock_guard lock(result_mutex_);
            if (completion_) {
                completion = std::move(completion_);
                completion_.reset();
            }
        }
        if (!completion) return;
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completion->error) {
            set_status(completion->error->message);
            summary_->copy_label("No compatibility report was produced. The selected source media remains unchanged.");
            set_detail("Inspection stopped. Choose a supported file and try again. Unsupported formats are reported explicitly when the core can safely recognize their container signature.");
            return;
        }
        report_ = std::move(completion->report);
        if (!report_) {
            set_status("Inspection finished without a report.");
            return;
        }
        const auto summary_text = safe_display(report_summary(*report_));
        summary_->copy_label(summary_text.c_str());
        set_status("Inspection complete. Metadata only; source media was not changed.");
        page_index_ = 0U;
        render_tracks();
    }

    void render_tracks() {
        tracks_browser_->clear();
        if (!report_) {
            page_status_->copy_label("No report items to review.");
            previous_button_->deactivate();
            next_button_->deactivate();
            return;
        }
        const auto first = page_index_ * kTracksPerPage;
        const auto end = std::min(report_->tracks.size(), first + kTracksPerPage);
        for (std::size_t index = first; index < end; ++index) {
            const auto text = safe_display(track_summary(report_->tracks[index]));
            tracks_browser_->add(text.c_str());
        }
        if (end > first) tracks_browser_->value(1);
        render_selected_track();
        update_page_controls();
    }

    void render_selected_track() {
        if (!report_) {
            set_detail("No stream selected.");
            return;
        }
        const int selected = tracks_browser_->value();
        const auto first = page_index_ * kTracksPerPage;
        if (selected <= 0 || first + static_cast<std::size_t>(selected) > report_->tracks.size()) {
            std::ostringstream empty;
            empty << "No stream entries were reported.\n\nStream inventory status: "
                  << media::to_string(report_->stream_inventory.status);
            if (!report_->stream_inventory.explanation.empty()) {
                empty << "\n" << report_->stream_inventory.explanation;
            }
            empty << "\n\nA container signature may be recognized even when this build cannot inspect its stream table.";
            set_detail(empty.str());
            return;
        }
        const auto index = first + static_cast<std::size_t>(selected - 1);
        set_detail(track_detail(report_->tracks[index]));
    }

    void update_page_controls() {
        if (!report_ || report_->tracks.empty()) {
            previous_button_->deactivate();
            next_button_->deactivate();
            page_status_->copy_label("No stream entries reported; see inventory availability above.");
            return;
        }
        const auto pages = (report_->tracks.size() + kTracksPerPage - 1U) / kTracksPerPage;
        std::ostringstream label;
        label << "Streams " << page_index_ + 1U << " of " << pages << " | "
              << report_->tracks.size() << " track(s) reported";
        const auto text = safe_display(label.str());
        page_status_->copy_label(text.c_str());
        if (busy_ || page_index_ == 0U) previous_button_->deactivate();
        else previous_button_->activate();
        if (busy_ || page_index_ + 1U >= pages) next_button_->deactivate();
        else next_button_->activate();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* choose_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Choice* target_choice_{};
    Fl_Input* maximum_size_input_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Browser* tracks_browser_{};
    Fl_Multiline_Input* detail_{};
    Fl_Box* page_status_{};
    std::array<ActionContext, 4U> contexts_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    std::optional<media::MediaCompatibilityReport> report_;
    std::size_t page_index_{};
    bool busy_{};
};

MediaCompatibilityDoctorWorkspace::MediaCompatibilityDoctorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

MediaCompatibilityDoctorWorkspace::~MediaCompatibilityDoctorWorkspace() = default;

} // namespace nudglet::desktop
