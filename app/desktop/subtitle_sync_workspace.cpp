// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "subtitle_sync_workspace.h"

#include "nudglet/diagnostics/subtitle_sync.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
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
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {
void set_active(Fl_Widget* widget, bool active) {
    if (active) {
        widget->activate();
    } else {
        widget->deactivate();
    }
}
} // namespace
namespace nudglet::desktop {
namespace {

namespace subtitle = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumReportBytes = 1U << 20U;
constexpr std::size_t kMaximumMetadataBytes = 128U << 10U;
constexpr std::size_t kMaximumInputBytes = 8U << 20U;
constexpr std::size_t kMaximumPreviewBytes = 16U << 20U;

enum class Action { load, analyze, cancel, export_file };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::string status;
    std::string report;
    std::string preview;
    std::string loaded_input;
    std::optional<subtitle::SubtitleSyncReport> analysis;
    bool loaded{};
    bool succeeded{};
};

struct ParsedTimingInputs {
    subtitle::SubtitleSyncOptions options;
};

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return std::string(reinterpret_cast<const char*>(encoded.data()), encoded.size());
}

[[nodiscard]] std::optional<std::filesystem::path> choose_subtitle_file(bool output,
                                                                         std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title(output ? "Export corrected subtitle to a new file"
                         : "Open a local SRT or WebVTT file");
    chooser.type(output ? Fl_Native_File_Chooser::BROWSE_SAVE_FILE
                        : Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("Subtitles\t*.{srt,vtt}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local file picker could not open.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string selected(filename);
    if (selected.size() > 16U * 1024U) {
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
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::variant<std::string, nudglet::OperationError>
read_bounded_subtitle(const std::filesystem::path& path, std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                       "Subtitle loading was canceled."};
    }
    if (is_remote_path(path)) {
        return nudglet::OperationError{nudglet::OperationErrorCode::unsupported,
                                       "Network paths are not opened by this workspace."};
    }
    std::error_code file_error;
    const auto size = std::filesystem::file_size(path, file_error);
    if (file_error) {
        return nudglet::OperationError{file_error == std::errc::permission_denied
                                           ? nudglet::OperationErrorCode::permission_denied
                                           : nudglet::OperationErrorCode::io_error,
                                       "Could not read the selected subtitle file size."};
    }
    if (size > kMaximumInputBytes) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "Selected subtitle files are limited to 8 MiB."};
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                       "Could not open the selected subtitle file."};
    }
    const auto expected_size = static_cast<std::size_t>(size);
    std::string bytes;
    bytes.resize(expected_size + 1U);
    input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    const auto read_count = input.gcount();
    if (read_count < 0) {
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                       "Could not read the selected subtitle file."};
    }
    const auto count = static_cast<std::size_t>(read_count);
    if (count != expected_size || (!input.eof() && input.fail())) {
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                       "The selected subtitle file changed or could not be read completely."};
    }
    bytes.resize(count);
    if (cancellation.stop_requested()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                       "Subtitle loading was canceled."};
    }
    return bytes;
}

[[nodiscard]] bool parse_integer(std::string_view text, std::int64_t& value) {
    if (text.empty()) return false;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

[[nodiscard]] bool parse_optional_integer(const Fl_Input* input,
                                          std::optional<std::int64_t>& value) {
    const char* text = input->value();
    if (text == nullptr || text[0] == '\0') {
        value.reset();
        return true;
    }
    std::int64_t parsed{};
    if (!parse_integer(text, parsed)) return false;
    value = parsed;
    return true;
}

[[nodiscard]] bool parse_rate(std::string_view text, subtitle::SubtitleSyncFrameRate& rate) {
    const auto separator = text.find('/');
    if (separator == std::string_view::npos ||
        text.find('/', separator + 1U) != std::string_view::npos) return false;
    std::uint32_t numerator{};
    std::uint32_t denominator{};
    const auto first = text.substr(0U, separator);
    const auto second = text.substr(separator + 1U);
    const auto parsed_first = std::from_chars(first.data(), first.data() + first.size(), numerator);
    const auto parsed_second = std::from_chars(second.data(), second.data() + second.size(), denominator);
    if (first.empty() || second.empty() || parsed_first.ec != std::errc{} ||
        parsed_first.ptr != first.data() + first.size() || parsed_second.ec != std::errc{} ||
        parsed_second.ptr != second.data() + second.size() || numerator == 0U || denominator == 0U) {
        return false;
    }
    rate = {numerator, denominator};
    return true;
}

[[nodiscard]] std::vector<std::string_view> nonempty_lines(std::string_view text,
                                                           std::size_t maximum_lines,
                                                           bool& valid) {
    std::vector<std::string_view> result;
    std::size_t start = 0U;
    valid = true;
    while (start <= text.size()) {
        const auto end = text.find('\n', start);
        const auto length = end == std::string_view::npos ? text.size() - start : end - start;
        auto line = text.substr(start, length);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1U);
        if (!line.empty()) {
            if (line.size() > 4096U || result.size() == maximum_lines) {
                valid = false;
                return {};
            }
            result.push_back(line);
        }
        if (end == std::string_view::npos) break;
        start = end + 1U;
    }
    return result;
}

[[nodiscard]] std::optional<ParsedTimingInputs> parse_options(
    int format_choice, int transform_choice, const Fl_Input* offset_input,
    const Fl_Input* drift_input, const Fl_Input* source_rate_input,
    const Fl_Input* target_rate_input, const Fl_Input* audio_duration_input,
    const Fl_Input* video_duration_input, const Fl_Multiline_Input* anchor_input,
    const Fl_Multiline_Input* sample_input, std::string& error) {
    ParsedTimingInputs parsed;
    auto& options = parsed.options;
    options.maximum_input_bytes = kMaximumInputBytes;
    options.maximum_output_bytes = kMaximumPreviewBytes;
    options.maximum_findings = 1'000U;
    options.maximum_anchor_points = 1'000U;
    options.maximum_timing_samples = 1'000U;
    if (format_choice == 1) options.format = subtitle::SubtitleSyncFormat::srt;
    else if (format_choice == 2) options.format = subtitle::SubtitleSyncFormat::webvtt;
    switch (transform_choice) {
    case 1: options.transform = subtitle::SubtitleSyncTransform::constant_offset; break;
    case 2: options.transform = subtitle::SubtitleSyncTransform::progressive_drift; break;
    case 3: options.transform = subtitle::SubtitleSyncTransform::anchor_points; break;
    case 4: options.transform = subtitle::SubtitleSyncTransform::frame_rate_conversion; break;
    default: options.transform = subtitle::SubtitleSyncTransform::none; break;
    }

    const auto read_integer = [](const Fl_Input* input, std::int64_t& output) {
        const char* text = input->value();
        return text != nullptr && parse_integer(text, output);
    };
    if (!read_integer(offset_input, options.offset_ms)) {
        error = "Enter the offset as a signed whole number of milliseconds.";
        return std::nullopt;
    }
    if (!read_integer(drift_input, options.drift_ppm)) {
        error = "Enter progressive drift as a signed whole number of ppm.";
        return std::nullopt;
    }
    const char* source_rate = source_rate_input->value();
    const char* target_rate = target_rate_input->value();
    if (source_rate == nullptr || target_rate == nullptr ||
        !parse_rate(source_rate, options.source_frame_rate) ||
        !parse_rate(target_rate, options.target_frame_rate)) {
        error = "Enter source and target frame rates as positive NUMERATOR/DENOMINATOR values.";
        return std::nullopt;
    }

    subtitle::SubtitleSyncMediaTiming timing;
    if (!parse_optional_integer(audio_duration_input, timing.audio_duration_ms) ||
        !parse_optional_integer(video_duration_input, timing.video_duration_ms)) {
        error = "Enter optional audio and video durations as whole milliseconds.";
        return std::nullopt;
    }
    const char* anchor_text = anchor_input->value();
    bool anchors_valid = true;
    const auto anchor_lines = nonempty_lines(anchor_text == nullptr ? "" : anchor_text,
                                             1'000U, anchors_valid);
    if (!anchors_valid) {
        error = "Anchor input is limited to 1,000 lines of at most 4,096 bytes each.";
        return std::nullopt;
    }
    for (const auto line : anchor_lines) {
        const auto separator = line.find(':');
        subtitle::SubtitleSyncAnchorPoint anchor;
        if (separator == std::string_view::npos ||
            line.find(':', separator + 1U) != std::string_view::npos ||
            !parse_integer(line.substr(0U, separator), anchor.source_time_ms) ||
            !parse_integer(line.substr(separator + 1U), anchor.target_time_ms)) {
            error = "Each anchor must be SOURCE_MS:TARGET_MS, one per line.";
            return std::nullopt;
        }
        options.anchor_points.push_back(anchor);
    }
    const char* sample_text = sample_input->value();
    bool samples_valid = true;
    const auto sample_lines = nonempty_lines(sample_text == nullptr ? "" : sample_text,
                                             1'000U, samples_valid);
    if (!samples_valid) {
        error = "Timing samples are limited to 1,000 lines of at most 4,096 bytes each.";
        return std::nullopt;
    }
    for (const auto line : sample_lines) {
        std::array<std::string_view, 3U> fields{};
        std::size_t field_start = 0U;
        bool valid = true;
        for (std::size_t index = 0U; index < fields.size(); ++index) {
            const auto separator = line.find(':', field_start);
            if ((index + 1U < fields.size() && separator == std::string_view::npos) ||
                (index + 1U == fields.size() && separator != std::string_view::npos)) {
                valid = false;
                break;
            }
            fields[index] = line.substr(field_start,
                separator == std::string_view::npos ? line.size() - field_start : separator - field_start);
            field_start = separator == std::string_view::npos ? line.size() : separator + 1U;
        }
        subtitle::SubtitleSyncTimingSample sample;
        if (!valid || !parse_integer(fields[0], sample.subtitle_time_ms)) {
            error = "Each timing sample must be SUBTITLE_MS:AUDIO_MS:VIDEO_MS, one per line.";
            return std::nullopt;
        }
        if (fields[1] != "-") {
            std::int64_t value{};
            if (!parse_integer(fields[1], value)) {
                error = "Sample stream times must be milliseconds or a single - for unavailable data.";
                return std::nullopt;
            }
            sample.audio_event_time_ms = value;
        }
        if (fields[2] != "-") {
            std::int64_t value{};
            if (!parse_integer(fields[2], value)) {
                error = "Sample stream times must be milliseconds or a single - for unavailable data.";
                return std::nullopt;
            }
            sample.video_event_time_ms = value;
        }
        timing.alignment_samples.push_back(sample);
    }
    if (timing.audio_duration_ms || timing.video_duration_ms || !timing.alignment_samples.empty()) {
        options.media_timing = std::move(timing);
    }
    return parsed;
}

[[nodiscard]] std::string format_report(const subtitle::SubtitleSyncReport& report) {
    std::ostringstream output;
    output << "Format: " << subtitle::to_string(report.format)
           << "\nTransform: " << subtitle::to_string(report.transform)
           << "\nCues: " << report.cue_count << "\nTimestamp changes: " << report.cues_modified
           << "\nCorrection complete: " << (report.correction_complete ? "yes" : "no")
           << "\nPreview available: " << (report.preview_available ? "yes" : "no")
           << "\nInput: " << report.input_bytes << " bytes; preview: " << report.output_bytes << " bytes"
           << "\n\nFindings are value-free; cue text remains only in the separate local preview.\n";
    for (const auto& finding : report.findings) {
        output << "\n[" << subtitle::to_string(finding.severity) << "/"
               << subtitle::to_string(finding.kind) << "] cue " << finding.cue_index
               << ": " << finding.explanation << "\n";
    }
    if (report.findings_omitted != 0U) {
        output << "\nAdditional findings omitted: " << report.findings_omitted << ".\n";
    }
    if (report.audio_video_duration_difference_ms) {
        output << "\nAudio/video duration difference: "
               << *report.audio_video_duration_difference_ms << " ms.\n";
    }
    if (report.median_audio_video_offset_difference_ms) {
        output << "Median audio/video alignment offset difference: "
               << *report.median_audio_video_offset_difference_ms << " ms.\n";
    }
    for (const auto& suggestion : report.timing_suggestions) {
        output << subtitle::to_string(suggestion.stream) << " suggestion: offset "
               << suggestion.suggested_offset_ms << " ms from " << suggestion.sample_count
               << " caller-supplied sample(s)";
        if (suggestion.suggested_drift_ppm) {
            output << ", drift " << *suggestion.suggested_drift_ppm << " ppm";
        }
        output << ". Suggestions do not change the preview unless a transform is selected.\n";
    }
    return output.str();
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label,
                                     bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 36, label);
    button->labelsize(13);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

Fl_Box* make_caption(int x, int y, int width, const char* label) {
    auto* caption = new Fl_Box(x, y, width, 22, label);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(13);
    return caption;
}

Fl_Multiline_Input* make_multiline(int x, int y, int width, int height,
                                   std::size_t maximum_bytes, bool read_only = false) {
    auto* input = new Fl_Multiline_Input(x, y, width, height);
    input->textsize(12);
    input->maximum_size(static_cast<int>(maximum_bytes));
    input->readonly(read_only ? 1 : 0);
    input->wrap(1);
    return input;
}

[[nodiscard]] bool write_new_subtitle_file(const std::filesystem::path& input_path,
                                           const std::filesystem::path& output_path,
                                           std::string_view bytes,
                                           std::stop_token cancellation,
                                           std::string& error) {
    if (cancellation.stop_requested()) {
        error = "Export was canceled before a new file was created.";
        return false;
    }
    if (output_path.filename().empty() || is_remote_path(output_path)) {
        error = "Choose a local output filename; network paths are not supported.";
        return false;
    }
    std::error_code filesystem_error;
    if (std::filesystem::equivalent(input_path, output_path, filesystem_error)) {
        error = "The output must not replace the selected input file.";
        return false;
    }
    if (filesystem_error && filesystem_error != std::errc::no_such_file_or_directory) {
        error = "Could not safely compare the input and output paths.";
        return false;
    }
    filesystem_error.clear();
    const auto parent = output_path.parent_path().empty()
        ? std::filesystem::path(".") : output_path.parent_path();
    if (!std::filesystem::is_directory(parent, filesystem_error) || filesystem_error) {
        error = "The output directory must already exist.";
        return false;
    }

#if defined(_WIN32)
    HANDLE file = CreateFileW(output_path.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS
            ? "The output path already exists; choose a new filename."
            : "Could not create the new output file.";
        return false;
    }
    bool succeeded = true;
    std::size_t position = 0U;
    while (succeeded && position < bytes.size()) {
        if (cancellation.stop_requested()) {
            error = "Export was canceled; the incomplete new file will be removed.";
            succeeded = false;
            break;
        }
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - position,
                                                                     1U << 20U));
        DWORD written = 0U;
        if (WriteFile(file, bytes.data() + position, amount, &written, nullptr) == 0 ||
            written != amount || written == 0U) {
            error = "Could not write the complete corrected subtitle.";
            succeeded = false;
            break;
        }
        position += static_cast<std::size_t>(written);
    }
    if (succeeded && cancellation.stop_requested()) {
        error = "Export was canceled; the incomplete new file will be removed.";
        succeeded = false;
    }
    if (succeeded && FlushFileBuffers(file) == 0) {
        error = "Could not flush the new subtitle file to disk.";
        succeeded = false;
    }
    if (CloseHandle(file) == 0 && succeeded) {
        error = "Could not close the new subtitle file cleanly.";
        succeeded = false;
    }
    if (!succeeded) (void)DeleteFileW(output_path.c_str());
    return succeeded;
#else
    int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(output_path.c_str(), flags, S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        error = errno == EEXIST ? "The output path already exists; choose a new filename."
                                : "Could not create the new output file.";
        return false;
    }
    bool succeeded = true;
    std::size_t position = 0U;
    while (succeeded && position < bytes.size()) {
        if (cancellation.stop_requested()) {
            error = "Export was canceled; the incomplete new file will be removed.";
            succeeded = false;
            break;
        }
        const auto written = ::write(descriptor, bytes.data() + position, bytes.size() - position);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            error = "Could not write the complete corrected subtitle.";
            succeeded = false;
            break;
        }
        position += static_cast<std::size_t>(written);
    }
    if (succeeded && cancellation.stop_requested()) {
        error = "Export was canceled; the incomplete new file will be removed.";
        succeeded = false;
    }
    if (succeeded && ::fsync(descriptor) != 0) {
        error = "Could not flush the new subtitle file to disk.";
        succeeded = false;
    }
    if (::close(descriptor) != 0 && succeeded) {
        error = "Could not close the new subtitle file cleanly.";
        succeeded = false;
    }
    if (!succeeded) (void)::unlink(output_path.c_str());
    return succeeded;
#endif
}

} // namespace

class SubtitleSyncWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) {
        build_page();
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (page_ != nullptr) {
            parent_tabs_->remove(page_);
            delete page_;
        }
    }

private:
    using Job = std::function<Completion(std::stop_token)>;

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_completion();
        if (self->busy_) Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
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

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 22;
        const int full = std::max(100, width - 44);
        const int small_gap = 12;

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Subtitle Synchronizer");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 35, full, 42,
            "Adjust SRT or WebVTT timing locally. Results stay a review preview until you explicitly export to a new file; existing files are never replaced.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(13);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        load_button_ = make_button(left, y + 82, 180, "Open subtitle file...");
        status_ = new Fl_Box(left + 192, y + 82, std::max(100, full - 192), 36,
                             "No file selected. Input is limited to 8 MiB.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        const int format_width = 176;
        const int transform_width = 220;
        const int offset_width = 150;
        make_caption(left, y + 122, format_width, "Format");
        format_choice_ = new Fl_Choice(left, y + 144, format_width, 31);
        format_choice_->add("Detect automatically");
        format_choice_->add("SRT");
        format_choice_->add("WebVTT");
        format_choice_->value(0);

        make_caption(left + format_width + small_gap, y + 122, transform_width, "Timing transform");
        transform_choice_ = new Fl_Choice(left + format_width + small_gap, y + 144,
                                          transform_width, 31);
        transform_choice_->add("Preview only");
        transform_choice_->add("Constant offset");
        transform_choice_->add("Progressive drift");
        transform_choice_->add("Anchor points");
        transform_choice_->add("Frame-rate conversion");
        transform_choice_->value(0);

        const int offset_x = left + format_width + small_gap + transform_width + small_gap;
        make_caption(offset_x, y + 122, offset_width, "Offset (milliseconds)");
        offset_input_ = new Fl_Input(offset_x, y + 144, offset_width, 31);
        offset_input_->value("0");
        offset_input_->maximum_size(24);

        const int drift_x = offset_x + offset_width + small_gap;
        make_caption(drift_x, y + 122, std::max(100, full - (drift_x - left)), "Drift (ppm)");
        drift_input_ = new Fl_Input(drift_x, y + 144, std::max(100, full - (drift_x - left)), 31);
        drift_input_->value("0");
        drift_input_->maximum_size(24);

        const int rate_width = 190;
        const int duration_width = (full - 3 * small_gap - 2 * rate_width) / 2;
        const int source_rate_x = left;
        const int target_rate_x = source_rate_x + rate_width + small_gap;
        const int audio_x = target_rate_x + rate_width + small_gap;
        const int video_x = audio_x + duration_width + small_gap;
        make_caption(source_rate_x, y + 180, rate_width, "Source frame rate");
        source_rate_input_ = new Fl_Input(source_rate_x, y + 202, rate_width, 31);
        source_rate_input_->value("25/1");
        source_rate_input_->maximum_size(32);
        make_caption(target_rate_x, y + 180, rate_width, "Target frame rate");
        target_rate_input_ = new Fl_Input(target_rate_x, y + 202, rate_width, 31);
        target_rate_input_->value("24000/1001");
        target_rate_input_->maximum_size(32);
        make_caption(audio_x, y + 180, duration_width, "Audio duration (optional ms)");
        audio_duration_input_ = new Fl_Input(audio_x, y + 202, duration_width, 31);
        audio_duration_input_->maximum_size(24);
        make_caption(video_x, y + 180, duration_width, "Video duration (optional ms)");
        video_duration_input_ = new Fl_Input(video_x, y + 202, duration_width, 31);
        video_duration_input_->maximum_size(24);

        const int column_gap = 16;
        const int column_width = (full - column_gap) / 2;
        const int right_x = left + column_width + column_gap;
        make_caption(left, y + 238, column_width, "Anchor points: SOURCE_MS:TARGET_MS, one per line");
        anchors_input_ = make_multiline(left, y + 260, column_width, 72, kMaximumMetadataBytes);
        make_caption(right_x, y + 238, column_width,
                     "Caller-measured samples: SUBTITLE_MS:AUDIO_MS:VIDEO_MS; use - if missing");
        samples_input_ = make_multiline(right_x, y + 260, column_width, 72, kMaximumMetadataBytes);

        analyze_button_ = make_button(left, y + 342, 184, "Build timing preview", true);
        analyze_button_->deactivate();
        cancel_button_ = make_button(left + 196, y + 342, 112, "Cancel");
        cancel_button_->deactivate();
        export_button_ = make_button(left + 320, y + 342, 190, "Export preview to new file...");
        export_button_->deactivate();
        auto* timing_note = new Fl_Box(left + 522, y + 342, std::max(100, full - 522), 36,
            "Timing suggestions use only values you enter; no media is decoded.");
        timing_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        timing_note->labelsize(12);

        make_caption(left, y + 382, full, "Timing findings and caller-supplied suggestions");
        report_ = make_multiline(left, y + 404, full, 126, kMaximumReportBytes, true);
        report_->value("Load a subtitle, select an optional transform, and build a preview. Cue order and payload are preserved by the core parser.");
        make_caption(left, y + 536, full, "Corrected subtitle preview — review before exporting");
        preview_ = make_multiline(left, y + 558, full, std::max(100, height - 582),
                                  kMaximumPreviewBytes, true);
        preview_->value("No preview has been generated.");

        bind(load_button_, Action::load, 0U);
        bind(analyze_button_, Action::analyze, 1U);
        bind(cancel_button_, Action::cancel, 2U);
        bind(export_button_, Action::export_file, 3U);

        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string_view text) {
        status_->copy_label(std::string(text).c_str());
    }

    void set_busy(bool busy) {
        busy_ = busy;
        set_active(load_button_, (busy ? 0 : 1) != 0);
        set_active(format_choice_, (busy ? 0 : 1) != 0);
        set_active(transform_choice_, (busy ? 0 : 1) != 0);
        set_active(offset_input_, (busy ? 0 : 1) != 0);
        set_active(drift_input_, (busy ? 0 : 1) != 0);
        set_active(source_rate_input_, (busy ? 0 : 1) != 0);
        set_active(target_rate_input_, (busy ? 0 : 1) != 0);
        set_active(audio_duration_input_, (busy ? 0 : 1) != 0);
        set_active(video_duration_input_, (busy ? 0 : 1) != 0);
        set_active(anchors_input_, (busy ? 0 : 1) != 0);
        set_active(samples_input_, (busy ? 0 : 1) != 0);
        set_active(analyze_button_, (!busy && !source_contents_.empty() ? 1 : 0) != 0);
        set_active(cancel_button_, (busy ? 1 : 0) != 0);
        set_active(export_button_, (!busy && preview_available_ ? 1 : 0) != 0);
    }

    void launch(std::string status, Job job) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        set_busy(true);
        set_status(status);
        try {
            worker_ = std::jthread([this, token, job = std::move(job)](std::stop_token thread_stop) mutable {
                Completion result;
                try {
                    result = job(token);
                } catch (...) {
                    result.status = "The bounded local operation stopped after an internal processing error.";
                    result.report = "No source subtitle was changed.";
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    result = Completion{"Operation canceled. Its partial result was discarded.",
                                        "No partial output is applied or exported.", {}, {}, {}, false, false};
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(result);
            });
            Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local operation worker could not be started.");
        }
    }

    void begin_load() {
        if (busy_) return;
        std::string chooser_error;
        const auto selected = choose_subtitle_file(false, chooser_error);
        if (!selected) {
            if (!chooser_error.empty()) set_status(chooser_error);
            return;
        }
        const auto path = *selected;
        pending_input_path_ = path;
        preview_available_ = false;
        latest_analysis_.reset();
        preview_->value("No preview has been generated for the newly selected file.");
        report_->value("Reading the explicitly selected local subtitle file…");
        launch("Reading the selected subtitle file locally…", [path](std::stop_token token) {
            const auto loaded = read_bounded_subtitle(path, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&loaded)) {
                return Completion{"Could not load the selected subtitle file (" +
                                      nudglet::to_string(error->code) + ").",
                                  error->message};
            }
            Completion result;
            result.status = "Local subtitle loaded. Select a transform and build a review preview.";
            result.loaded_input = std::get<std::string>(loaded);
            result.loaded = true;
            result.succeeded = true;
            return result;
        });
    }

    void analyze() {
        if (busy_ || source_contents_.empty()) {
            if (source_contents_.empty()) set_status("Open a local subtitle file before analysis.");
            return;
        }
        std::string option_error;
        auto parsed = parse_options(format_choice_->value(), transform_choice_->value(),
                                    offset_input_, drift_input_, source_rate_input_,
                                    target_rate_input_, audio_duration_input_, video_duration_input_,
                                    anchors_input_, samples_input_, option_error);
        if (!parsed) {
            set_status(option_error);
            return;
        }
        auto source = source_contents_;
        auto options = std::move(parsed->options);
        preview_available_ = false;
        latest_analysis_.reset();
        export_button_->deactivate();
        preview_->value("Working locally…");
        report_->value("Analyzing bounded SRT/WebVTT timing locally…");
        launch("Building a local, review-only timing preview…",
               [source = std::move(source), options = std::move(options)](std::stop_token token) {
            auto result = subtitle::synchronize_subtitles(source, options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                return Completion{"Subtitle synchronization could not complete (" +
                                      nudglet::to_string(error->code) + ").",
                                  error->message};
            }
            auto report = std::get<subtitle::SubtitleSyncReport>(std::move(result));
            Completion completion;
            completion.status = report.preview_available
                ? "Preview ready. Review the corrected times, findings, and preserved cue order before exporting."
                : "The bounded preview is unavailable; no output can be exported.";
            completion.report = format_report(report);
            if (report.preview_available && report.preview_utf8.size() <= kMaximumPreviewBytes) {
                completion.analysis = std::move(report);
                completion.succeeded = true;
            } else {
                completion.preview = "No complete preview is available within the configured output limit.";
                completion.analysis = std::move(report);
            }
            return completion;
        });
    }

    void export_file() {
        if (busy_ || !preview_available_ || !latest_analysis_ || !latest_analysis_->preview_available) {
            set_status("Build and review a complete preview before exporting.");
            return;
        }
        std::string chooser_error;
        const auto selected = choose_subtitle_file(true, chooser_error);
        if (!selected) {
            if (!chooser_error.empty()) set_status(chooser_error);
            return;
        }
        const auto input_path = input_path_;
        const auto output_path = *selected;
        const auto preview = latest_analysis_->preview_utf8;
        launch("Creating a new local subtitle file without replacing existing files…",
               [input_path, output_path, preview](std::stop_token token) {
            std::string error;
            if (!write_new_subtitle_file(input_path, output_path, preview, token, error)) {
                return Completion{"The subtitle preview was not exported.", error};
            }
            Completion result;
            result.status = "Reviewed subtitle preview exported to a new file. The selected input remains unchanged.";
            result.report = "Exported bytes: " + std::to_string(preview.size()) +
                            ". Existing output paths are never replaced.";
            result.succeeded = true;
            return result;
        });
    }

    void cancel() {
        if (!busy_) return;
        cancellation_.request_stop();
        if (worker_.joinable()) worker_.request_stop();
        cancel_button_->deactivate();
        set_status("Cancellation requested. Any partial result will be discarded.");
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::load: begin_load(); break;
        case Action::analyze: analyze(); break;
        case Action::cancel: cancel(); break;
        case Action::export_file: export_file(); break;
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
        set_busy(false);
        if (completed->loaded) {
            source_contents_ = std::move(completed->loaded_input);
            input_path_ = pending_input_path_;
            preview_available_ = false;
            latest_analysis_.reset();
        } else if (completed->analysis) {
            latest_analysis_ = std::move(completed->analysis);
            preview_available_ = latest_analysis_->preview_available && completed->succeeded;
        }
        if (!completed->report.empty()) report_->value(completed->report.c_str());
        if (completed->analysis && completed->analysis->preview_available) {
            preview_->value(completed->analysis->preview_utf8.c_str());
        } else if (completed->analysis) {
            preview_->value("No complete preview is available within the configured output limit.");
        } else if (completed->loaded) {
            preview_->value("Subtitle loaded. Build a timing preview to inspect corrected timestamps.");
        }
        set_busy(false);
        set_status(completed->status);
        page_->redraw();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* load_button_{};
    Fl_Button* analyze_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* export_button_{};
    Fl_Box* status_{};
    Fl_Choice* format_choice_{};
    Fl_Choice* transform_choice_{};
    Fl_Input* offset_input_{};
    Fl_Input* drift_input_{};
    Fl_Input* source_rate_input_{};
    Fl_Input* target_rate_input_{};
    Fl_Input* audio_duration_input_{};
    Fl_Input* video_duration_input_{};
    Fl_Multiline_Input* anchors_input_{};
    Fl_Multiline_Input* samples_input_{};
    Fl_Multiline_Input* report_{};
    Fl_Multiline_Input* preview_{};
    std::filesystem::path pending_input_path_;
    std::filesystem::path input_path_;
    std::string source_contents_;
    std::optional<subtitle::SubtitleSyncReport> latest_analysis_;
    bool preview_available_{};
    bool busy_{};
    std::array<ActionContext, 4U> contexts_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
};

SubtitleSyncWorkspace::SubtitleSyncWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

SubtitleSyncWorkspace::~SubtitleSyncWorkspace() = default;

} // namespace nudglet::desktop
