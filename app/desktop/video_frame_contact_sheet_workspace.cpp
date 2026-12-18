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

#include "video_frame_contact_sheet_workspace.h"

#include "nudglet/diagnostics/ffmpeg_video_frame_decoder.h"
#include "nudglet/diagnostics/video_frame_extractor.h"
#include "nudglet/platform/private_temporary_workspace.h"
#include "nudglet/platform/user_directories.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_RGB_Image.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Window.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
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

namespace media = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumTimestampTextBytes = 64U << 10U;
constexpr std::size_t kMaximumExplicitTimestamps = 2'000U;
constexpr std::size_t kReviewItemsPerPage = 24U;
constexpr std::size_t kMaximumPreviewSourceBytes = 16U << 20U;
constexpr std::uint64_t kMaximumInputMiB = 65'536U;
constexpr std::uint64_t kMaximumDecodedMiB = 1'024U;
constexpr std::size_t kMaximumUiFrames = 2'000U;
constexpr std::size_t kMaximumUiSceneSamples = 10'000U;
constexpr std::uint32_t kMaximumTileDimension = 4'096U;
enum class Action {
    choose_video,
    choose_output_directory,
    probe,
    extract,
    cancel,
    previous_page,
    next_page,
    preview,
};

struct ActionContext {
    void* owner{};
    Action action{};
};

enum class CompletionKind { probe, extraction };

struct Completion {
    CompletionKind kind{CompletionKind::probe};
    std::optional<media::VideoFrameMetadata> metadata;
    std::optional<media::VideoFrameExtractionReport> report;
    std::optional<nudglet::OperationError> error;
    std::string warning;
};

struct ReviewItem {
    enum class Kind { frame, scene };
    Kind kind{Kind::frame};
    std::size_t index{};
};

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label,
                                     bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 34, label);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

void make_caption(int x, int y, int width, const char* label) {
    auto* caption = new Fl_Box(x, y, width, 18, label);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(11);
}

[[nodiscard]] bool valid_utf8_sequence(std::string_view text, std::size_t offset,
                                       std::size_t& length) noexcept {
    const auto first = static_cast<unsigned char>(text[offset]);
    if (first >= 0xC2U && first <= 0xDFU) length = 2U;
    else if (first >= 0xE0U && first <= 0xEFU) length = 3U;
    else if (first >= 0xF0U && first <= 0xF4U) length = 4U;
    else return false;
    if (length > text.size() - offset) return false;
    const auto second = static_cast<unsigned char>(text[offset + 1U]);
    if (second < 0x80U || second > 0xBFU) return false;
    if ((first == 0xE0U && second < 0xA0U) || (first == 0xEDU && second > 0x9FU) ||
        (first == 0xF0U && second < 0x90U) || (first == 0xF4U && second > 0x8FU)) {
        return false;
    }
    for (std::size_t index = 2U; index < length; ++index) {
        const auto continuation = static_cast<unsigned char>(text[offset + index]);
        if (continuation < 0x80U || continuation > 0xBFU) return false;
    }
    return true;
}

[[nodiscard]] std::string safe_display(std::string_view value, bool preserve_newlines = true,
                                      std::size_t maximum_bytes = 64U << 10U) {
    static constexpr char hex[] = "0123456789ABCDEF";
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 16U> hidden_sequences{{
        {"\xC2\xAD", "\\u00AD"}, {"\xCD\x8F", "\\u034F"},
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x80\xA8", "\\u2028"}, {"\xE2\x80\xA9", "\\u2029"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    std::string result;
    result.reserve(std::min(value.size(), maximum_bytes));
    for (std::size_t offset = 0U; offset < value.size() && result.size() < maximum_bytes;) {
        bool hidden = false;
        for (const auto& [sequence, escaped] : hidden_sequences) {
            if (sequence.size() <= value.size() - offset && value.substr(offset, sequence.size()) == sequence) {
                result.append(escaped);
                offset += sequence.size();
                hidden = true;
                break;
            }
        }
        if (hidden) continue;
        const auto byte = static_cast<unsigned char>(value[offset]);
        if (byte == '@') {
            result.append("\\x40"); // Keep external labels inert in FLTK's browser markup.
            ++offset;
        } else if (byte < 0x20U || byte == 0x7FU) {
            if (byte == '\n' && preserve_newlines) result.push_back('\n');
            else if (byte == '\t' && preserve_newlines) result.append("  ");
            else {
                result.append("\\x");
                result.push_back(hex[byte >> 4U]);
                result.push_back(hex[byte & 0x0FU]);
            }
            ++offset;
        } else if (byte == 0xC2U && offset + 1U < value.size() &&
                   static_cast<unsigned char>(value[offset + 1U]) >= 0x80U &&
                   static_cast<unsigned char>(value[offset + 1U]) <= 0x9FU) {
            const auto control = static_cast<unsigned char>(value[offset + 1U]);
            result.append("\\u00");
            result.push_back(hex[control >> 4U]);
            result.push_back(hex[control & 0x0FU]);
            offset += 2U;
        } else if (byte < 0x80U) {
            result.push_back(static_cast<char>(byte));
            ++offset;
        } else {
            std::size_t sequence_length{};
            if (valid_utf8_sequence(value, offset, sequence_length)) {
                result.append(value.substr(offset, sequence_length));
                offset += sequence_length;
            } else {
                result.append("\\x");
                result.push_back(hex[byte >> 4U]);
                result.push_back(hex[byte & 0x0FU]);
                ++offset;
            }
        }
    }
    if (result.size() < value.size() && result.size() >= maximum_bytes) {
        constexpr std::string_view marker = "\n[Display limit reached.]";
        if (maximum_bytes >= marker.size()) {
            result.resize(maximum_bytes - marker.size());
            result.append(marker);
        }
    }
    return result;
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] std::optional<std::filesystem::path> choose_path(
    Fl_Native_File_Chooser::Type type, std::string_view title, const char* filter,
    std::string& error) {
    Fl_Native_File_Chooser chooser;
    const std::string title_copy(title);
    chooser.title(title_copy.c_str());
    chooser.type(type);
    chooser.options(0);
    if (filter != nullptr) chooser.filter(filter);
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local file picker could not open.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the supported path length.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected_text);
        if (path.empty()) {
            error = "Choose a valid local filesystem path.";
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

[[nodiscard]] bool is_ordinary_file(const std::filesystem::path& path, std::string& error) {
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || !std::filesystem::is_regular_file(status) || std::filesystem::is_symlink(status)) {
        error = "Choose an existing ordinary video file; symlinks and special files are not accepted.";
        return false;
    }
    if (is_network_path(path)) {
        error = "This workspace does not open Windows network shares. Choose a local video file.";
        return false;
    }
    return true;
}

[[nodiscard]] bool is_playlist_or_reference_file(const std::filesystem::path& path) {
    auto extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
        return static_cast<char>(std::tolower(value));
    });
    static constexpr std::array<std::string_view, 11U> playlist_extensions{{
        ".m3u", ".m3u8", ".pls", ".asx", ".xspf", ".ram", ".wax", ".wvx",
        ".mpd", ".strm", ".ffconcat",
    }};
    if (std::find(playlist_extensions.begin(), playlist_extensions.end(), std::string_view(extension)) !=
        playlist_extensions.end()) {
        return true;
    }

    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    std::array<char, 4U << 10U> prefix{};
    input.read(prefix.data(), static_cast<std::streamsize>(prefix.size()));
    std::string sample(prefix.data(), static_cast<std::size_t>(input.gcount()));
    std::transform(sample.begin(), sample.end(), sample.begin(), [](unsigned char value) {
        return static_cast<char>(std::tolower(value));
    });
    std::size_t first = 0U;
    if (sample.starts_with("\xEF\xBB\xBF")) first = 3U;
    while (first < sample.size() && std::isspace(static_cast<unsigned char>(sample[first])) != 0) ++first;
    const std::string_view trimmed(sample.data() + first, sample.size() - first);
    static constexpr std::array<std::string_view, 7U> manifest_markers{{
        "#extm3u", "[playlist]", "<asx", "<smil", "<mpd", "<playlist", "ffconcat version",
    }};
    return std::any_of(manifest_markers.begin(), manifest_markers.end(), [&](std::string_view marker) {
        return trimmed.starts_with(marker) || sample.find(marker) != std::string::npos;
    });
}

[[nodiscard]] bool is_ordinary_directory(const std::filesystem::path& path, std::string& error) {
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || !std::filesystem::is_directory(status) || std::filesystem::is_symlink(status)) {
        error = "Choose an existing ordinary output directory; symlinks are not accepted.";
        return false;
    }
    if (is_network_path(path)) {
        error = "This workspace writes to local folders only. Choose a folder on a local drive.";
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_unsigned(std::string_view text, std::uint64_t& value) {
    if (text.empty()) return false;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

[[nodiscard]] bool parse_mib(const Fl_Input& input, std::uint64_t maximum_mib,
                             std::uint64_t& bytes, bool allow_zero = false) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    std::uint64_t mib{};
    if (!parse_unsigned(raw, mib) || mib > maximum_mib || (!allow_zero && mib == 0U) ||
        mib > std::numeric_limits<std::uint64_t>::max() / (1ULL << 20U)) {
        return false;
    }
    bytes = mib << 20U;
    return true;
}

[[nodiscard]] bool parse_size_value(const Fl_Input& input, std::uint64_t minimum,
                                    std::uint64_t maximum, std::uint64_t& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    std::uint64_t parsed{};
    if (!parse_unsigned(raw, parsed) || parsed < minimum || parsed > maximum) return false;
    value = parsed;
    return true;
}

[[nodiscard]] bool parse_decimal(const Fl_Input& input, double minimum, double maximum,
                                 double& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    double parsed{};
    const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed,
                                        std::chars_format::general);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() ||
        !std::isfinite(parsed) || parsed < minimum || parsed > maximum) {
        return false;
    }
    value = parsed;
    return true;
}

[[nodiscard]] bool parse_timestamp_list(std::string_view text,
                                        std::vector<std::uint64_t>& timestamps,
                                        std::string& error) {
    timestamps.clear();
    if (text.size() > kMaximumTimestampTextBytes) {
        error = "The timestamp list exceeds the 64 KiB input limit.";
        return false;
    }
    auto last_non_space = text.size();
    while (last_non_space > 0U &&
           std::isspace(static_cast<unsigned char>(text[last_non_space - 1U])) != 0) {
        --last_non_space;
    }
    if (last_non_space > 0U && text[last_non_space - 1U] == ',') {
        error = "A timestamp value is missing after the final comma.";
        return false;
    }
    std::size_t segment_start = 0U;
    while (segment_start < text.size()) {
        const auto comma = text.find(',', segment_start);
        const auto segment_end = comma == std::string_view::npos ? text.size() : comma;
        auto segment = text.substr(segment_start, segment_end - segment_start);
        std::size_t first = 0U;
        while (first < segment.size() && std::isspace(static_cast<unsigned char>(segment[first])) != 0) ++first;
        std::size_t last = segment.size();
        while (last > first && std::isspace(static_cast<unsigned char>(segment[last - 1U])) != 0) --last;
        segment = segment.substr(first, last - first);
        if (segment.empty()) {
            if (comma == std::string_view::npos && timestamps.empty()) break;
            error = "Separate timestamp groups with commas and provide a value in each group.";
            return false;
        }
        std::size_t offset = 0U;
        while (offset < segment.size()) {
            while (offset < segment.size() && std::isspace(static_cast<unsigned char>(segment[offset])) != 0) ++offset;
            if (offset == segment.size()) break;
            const auto token_start = offset;
            while (offset < segment.size() && std::isspace(static_cast<unsigned char>(segment[offset])) == 0) ++offset;
            std::uint64_t timestamp{};
            if (!parse_unsigned(segment.substr(token_start, offset - token_start), timestamp)) {
                error = "Enter timestamps as whole milliseconds, separated by commas or whitespace.";
                return false;
            }
            if (timestamps.size() >= kMaximumExplicitTimestamps) {
                error = "At most 2,000 explicit timestamps are allowed.";
                return false;
            }
            timestamps.push_back(timestamp);
        }
        if (comma == std::string_view::npos) break;
        segment_start = comma + 1U;
    }
    return true;
}

struct PrivateStagingDirectory final {
    std::filesystem::path directory;
    nudglet::platform::PrivateTemporaryWorkspace workspace;
};

[[nodiscard]] std::optional<PrivateStagingDirectory>
make_private_staging_directory(std::string& error) {
    auto root = nudglet::platform::ensure_user_application_directory(
        nudglet::platform::ApplicationDirectoryKind::cache);
    if (const auto* failure = std::get_if<nudglet::OperationError>(&root)) {
        error = failure->message;
        return std::nullopt;
    }
    auto workspace_result = nudglet::platform::PrivateTemporaryWorkspace::create(
        std::get<std::filesystem::path>(std::move(root)));
    if (const auto* failure = std::get_if<nudglet::OperationError>(&workspace_result)) {
        error = failure->message;
        return std::nullopt;
    }
    auto workspace = std::get<nudglet::platform::PrivateTemporaryWorkspace>(std::move(workspace_result));
    auto child = workspace.create_child_directory();
    if (const auto* failure = std::get_if<nudglet::OperationError>(&child)) {
        error = failure->message;
        return std::nullopt;
    }
    return PrivateStagingDirectory{
        std::get<std::filesystem::path>(std::move(child)), std::move(workspace)};
}

[[nodiscard]] std::string duration_text(std::uint64_t milliseconds) {
    const auto hours = milliseconds / 3'600'000U;
    const auto minutes = (milliseconds / 60'000U) % 60U;
    const auto seconds = (milliseconds / 1'000U) % 60U;
    const auto millis = milliseconds % 1'000U;
    std::ostringstream output;
    output << hours << ':';
    if (minutes < 10U) output << '0';
    output << minutes << ':';
    if (seconds < 10U) output << '0';
    output << seconds << '.';
    if (millis < 100U) output << '0';
    if (millis < 10U) output << '0';
    output << millis;
    return output.str();
}

[[nodiscard]] std::string metadata_summary(const media::VideoFrameMetadata& metadata,
                                           std::string_view backend) {
    std::ostringstream output;
    output << "Duration: " << duration_text(metadata.duration_ms)
           << "  |  Frame size: " << metadata.width << 'x' << metadata.height
           << "\nContainer: " << (metadata.container_format.empty() ? "not reported" : metadata.container_format)
           << "  |  Video codec: " << (metadata.video_codec.empty() ? "not reported" : metadata.video_codec)
           << "\nDecoder: " << backend
           << "\nFrame timestamps are best-effort decoder results. Variable-frame-rate seeking can land on a nearby decoded frame.";
    return output.str();
}

[[nodiscard]] std::string extraction_summary(const media::VideoFrameExtractionReport& report) {
    std::ostringstream output;
    output << "Extracted frames: " << report.extracted_frames.size()
           << "  |  Scene-change suggestions: " << report.scene_change_suggestions.size()
           << "\nVideo: " << report.metadata.width << 'x' << report.metadata.height
           << "  |  " << duration_text(report.metadata.duration_ms)
           << "  |  " << report.metadata.container_format << " / " << report.metadata.video_codec
           << "\nContact sheet: " << report.contact_sheet_filename << " (" << report.contact_sheet_width
           << 'x' << report.contact_sheet_height << ", " << report.contact_sheet_byte_size << " bytes)"
           << "\nFrames and the contact sheet are binary PPM (P6) files. Scene changes are luminance heuristics, not semantic cut detection.";
    return output.str();
}

} // namespace

class VideoFrameContactSheetWorkspace::Impl final {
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
        if (preview_window_ != nullptr) {
            preview_window_->hide();
            if (preview_box_ != nullptr) preview_box_->image(nullptr);
            preview_image_.reset();
            delete preview_window_;
        }
        preview_pixels_.clear();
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

    static void review_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->render_selected_item();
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
        const int gap = 14;
        const int left_column = std::max(200, (full - gap) / 2);
        const int right_x = left + left_column + gap;
        const int right_column = std::max(160, full - left_column - gap);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Video Contact Sheet");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 18, full, 42,
            "Extract frames by timestamps, interval, or optional scene-change suggestions, then create a timestamped contact sheet. Processing uses local FFmpeg; no content is uploaded or sent to a network service.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        choose_video_button_ = make_button(left, y + 64, 174, "Choose local video");
        probe_button_ = make_button(left + 184, y + 64, 138, "Probe duration", true);
        probe_button_->deactivate();
        selected_video_label_ = new Fl_Box(left + 330, y + 64, std::max(100, full - 330), 34,
                                           "No video selected.");
        selected_video_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        selected_video_label_->labelsize(11);

        make_caption(left, y + 103, 124, "Output directory");
        output_directory_input_ = new Fl_Input(left + 125, y + 101, std::max(120, full - 287), 34);
        output_directory_input_->tooltip("Choose an existing ordinary directory. Every output is created exclusively; existing files are never replaced.");
        choose_output_button_ = make_button(left + full - 152, y + 101, 152, "Choose folder...");

        make_caption(left, y + 143, left_column, "Explicit frame timestamps (milliseconds; commas or whitespace)");
        timestamps_input_ = new Fl_Multiline_Input(left, y + 162, left_column, 58);
        timestamps_input_->value("");
        timestamps_input_->tooltip("Enter up to 2,000 non-negative whole millisecond values. Values must be before the probed video duration.");

        const int compact_label_width = 118;
        make_caption(left, y + 226, compact_label_width, "Interval (ms)");
        interval_input_ = new Fl_Input(left, y + 244, 116, 30);
        interval_input_->value("");
        interval_input_->tooltip("Blank disables interval sampling. When set, frames are selected from zero at this interval.");
        make_caption(left + 124, y + 226, 96, "Max frames");
        maximum_frames_input_ = new Fl_Input(left + 124, y + 244, 92, 30);
        maximum_frames_input_->value("200");
        make_caption(left + 224, y + 226, 90, "Input MiB");
        maximum_input_mib_input_ = new Fl_Input(left + 224, y + 244, 88, 30);
        maximum_input_mib_input_->value("8192");
        make_caption(left, y + 279, 110, "Decoded MiB");
        maximum_decoded_mib_input_ = new Fl_Input(left, y + 297, 116, 30);
        maximum_decoded_mib_input_->value("512");
        maximum_decoded_mib_input_->tooltip("Aggregate RGB frame memory is bounded by this limit; the core hard limit is 1,024 MiB.");

        scene_check_ = new Fl_Check_Button(right_x, y + 141, right_column, 22,
                                            "Add scene-change suggestions (heuristic)");
        scene_check_->down_box(FL_DOWN_BOX);
        scene_check_->value(0);
        scene_check_->tooltip("Scene detection uses a bounded sample pass; suggested timestamps are decoded again in the final extraction pass. Suggestions require human review.");
        make_caption(right_x, y + 165, 96, "Sample every ms");
        scene_interval_input_ = new Fl_Input(right_x, y + 183, 100, 29);
        scene_interval_input_->value("1000");
        make_caption(right_x + 110, y + 165, 98, "Threshold 0–255");
        scene_threshold_input_ = new Fl_Input(right_x + 110, y + 183, 96, 29);
        scene_threshold_input_->value("32");
        make_caption(right_x + 214, y + 165, 84, "Min gap ms");
        scene_gap_input_ = new Fl_Input(right_x + 214, y + 183, 84, 29);
        scene_gap_input_->value("1000");
        make_caption(right_x, y + 215, 96, "Sample cap");
        maximum_scene_samples_input_ = new Fl_Input(right_x, y + 233, 100, 29);
        maximum_scene_samples_input_->value("1000");
        make_caption(right_x + 110, y + 215, 68, "Columns");
        columns_input_ = new Fl_Input(right_x + 110, y + 233, 62, 29);
        columns_input_->value("4");
        make_caption(right_x + 182, y + 215, 68, "Tile W");
        tile_width_input_ = new Fl_Input(right_x + 182, y + 233, 62, 29);
        tile_width_input_->value("160");
        make_caption(right_x + 254, y + 215, 68, "Tile H");
        tile_height_input_ = new Fl_Input(right_x + 254, y + 233, 62, 29);
        tile_height_input_->value("90");
        make_caption(right_x, y + 267, 116, "Sheet limit MiB");
        maximum_sheet_mib_input_ = new Fl_Input(right_x, y + 285, 100, 29);
        maximum_sheet_mib_input_->value("64");
        maximum_sheet_mib_input_->tooltip("The contact sheet is capped at 64 MiB in this workspace, below the core hard limit.");
        set_scene_controls_enabled(false);

        extract_button_ = make_button(left, y + 333, 154, "Extract frames & sheet", true);
        extract_button_->deactivate();
        cancel_button_ = make_button(left + 164, y + 333, 92, "Cancel");
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 266, y + 333, std::max(100, full - 266), 34,
            "Choose a local video, probe duration, choose an existing output folder, and select timestamps, interval, or scene suggestions.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        summary_ = new Fl_Multiline_Input(left, y + 370, full, 72);
        summary_->readonly(1);
        summary_->wrap(1);
        summary_->textsize(11);
        summary_->value("Probe metadata and completed extraction results appear here. The source video is read-only. Scene suggestions are a luminance-difference heuristic and require human review.");

        const int footer_y = y + height - 48;
        const int review_y = y + 468;
        const int review_height = std::max(92, footer_y - review_y - 8);
        const int browser_width = std::max(200, full / 3);
        make_caption(left, review_y - 20, browser_width, "Frames and scene suggestions");
        make_caption(left + browser_width + 14, review_y - 20,
                     std::max(100, full - browser_width - 14 - 184), "Selected result");
        preview_button_ = make_button(left + full - 174, review_y - 25, 174, "Preview contact sheet");
        preview_button_->deactivate();
        review_browser_ = new Fl_Browser(left, review_y, browser_width, review_height);
        review_browser_->type(FL_HOLD_BROWSER);
        review_browser_->textsize(11);
        review_browser_->callback(review_callback, this);
        review_detail_ = new Fl_Multiline_Input(left + browser_width + 14, review_y,
                                                std::max(100, full - browser_width - 14), review_height);
        review_detail_->readonly(1);
        review_detail_->wrap(1);
        review_detail_->textsize(11);
        review_detail_->value("A completed extraction lists each timestamped PPM frame and every scene-change suggestion for review.");

        previous_button_ = make_button(left, footer_y, 112, "Previous results");
        previous_button_->deactivate();
        next_button_ = make_button(left + 122, footer_y, 112, "Next results");
        next_button_->deactivate();
        page_status_ = new Fl_Box(left + 244, footer_y, std::max(100, full - 244), 34,
                                  "No extraction results to review.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_status_->labelsize(11);

        bind(choose_video_button_, Action::choose_video, 0U);
        bind(choose_output_button_, Action::choose_output_directory, 1U);
        bind(probe_button_, Action::probe, 2U);
        bind(extract_button_, Action::extract, 3U);
        bind(cancel_button_, Action::cancel, 4U);
        bind(previous_button_, Action::previous_page, 5U);
        bind(next_button_, Action::next_page, 6U);
        bind(preview_button_, Action::preview, 7U);
        scene_check_->callback([](Fl_Widget*, void* data) {
            auto* self = static_cast<Impl*>(data);
            if (self != nullptr && !self->busy_) self->set_scene_controls_enabled(self->scene_check_->value() != 0);
        }, this);

        page_->end();
        parent_tabs_->end();
    }

    void set_scene_controls_enabled(bool enabled) {
        if (scene_interval_input_ == nullptr) return;
        auto set = [enabled](Fl_Widget* widget) {
            if (enabled) widget->activate();
            else widget->deactivate();
        };
        set(scene_interval_input_);
        set(scene_threshold_input_);
        set(scene_gap_input_);
        set(maximum_scene_samples_input_);
    }

    void set_status(std::string_view text) {
        const auto safe = safe_display(text, false, 4U << 10U);
        status_->copy_label(safe.c_str());
    }

    void set_summary(std::string_view text) {
        const auto safe = safe_display(text, true, 64U << 10U);
        summary_->value(safe.c_str());
    }

    void set_review_detail(std::string_view text) {
        const auto safe = safe_display(text, true, 64U << 10U);
        review_detail_->value(safe.c_str());
    }

    void clear_report() {
        report_.reset();
        report_output_directory_.reset();
        review_items_.clear();
        review_page_ = 0U;
        review_browser_->clear();
        review_detail_->value("No extraction results are available.");
        previous_button_->deactivate();
        next_button_->deactivate();
        preview_button_->deactivate();
        page_status_->copy_label("No extraction results to review.");
        if (preview_window_ != nullptr) preview_window_->hide();
        clear_preview_image();
    }

    void clear_preview_image() {
        if (preview_box_ != nullptr) preview_box_->image(nullptr);
        preview_image_.reset();
        preview_pixels_.clear();
    }

    void choose_video() {
        if (busy_) return;
        std::string error;
        const auto selected = choose_path(Fl_Native_File_Chooser::BROWSE_FILE,
                                          "Choose a local video file",
                                          "Video files\t*.{mp4,m4v,mov,avi,mkv,webm,ts,mts,m2ts,mpg,mpeg}",
                                          error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!selected) return;
        if (!is_ordinary_file(*selected, error)) {
            set_status(error);
            return;
        }
        if (is_playlist_or_reference_file(*selected)) {
            set_status("Choose a standalone local video file. Playlist and reference files are not opened because they may point to network media.");
            return;
        }
        video_path_ = *selected;
        metadata_.reset();
        clear_report();
        const auto filename = safe_display(path_to_utf8(video_path_->filename()), false, 512U);
        const std::string label = filename.empty() ? "Selected video file" : "Selected: " + filename;
        selected_video_label_->copy_label(label.c_str());
        probe_button_->activate();
        extract_button_->deactivate();
        set_summary("Video selected. Probe local container metadata to learn its duration and dimensions before choosing timestamps.");
        set_status("Selected video stays on this device. Probe the file before extracting frames.");
    }

    void choose_output_directory() {
        if (busy_) return;
        std::string error;
        const auto selected = choose_path(Fl_Native_File_Chooser::BROWSE_DIRECTORY,
                                          "Choose an existing output folder", nullptr, error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        if (!selected) return;
        if (!is_ordinary_directory(*selected, error)) {
            set_status(error);
            return;
        }
        const auto encoded = path_to_utf8(*selected);
        output_directory_input_->value(encoded.c_str());
        set_status("Output folder selected. Existing files will never be replaced.");
    }

    [[nodiscard]] std::optional<std::uint64_t> configured_input_limit(std::string& error) const {
        std::uint64_t bytes{};
        if (!parse_mib(*maximum_input_mib_input_, kMaximumInputMiB, bytes)) {
            error = "Input limit must be a whole number from 1 to 65,536 MiB.";
            return std::nullopt;
        }
        return bytes;
    }

    void probe_selected_video() {
        if (busy_) return;
        if (!video_path_) {
            set_status("Choose a video file first.");
            return;
        }
        std::string error;
        const auto maximum_bytes = configured_input_limit(error);
        if (!maximum_bytes) {
            set_status(error);
            return;
        }
        if (!is_ordinary_file(*video_path_, error)) {
            metadata_.reset();
            extract_button_->deactivate();
            set_status(error);
            return;
        }
        if (is_playlist_or_reference_file(*video_path_)) {
            metadata_.reset();
            extract_button_->deactivate();
            set_status("The selected file appears to be a playlist or reference, which is not opened by this local-video workspace.");
            return;
        }
        std::error_code size_error;
        const auto size = std::filesystem::file_size(*video_path_, size_error);
        if (size_error || size > *maximum_bytes) {
            metadata_.reset();
            extract_button_->deactivate();
            set_status(size_error ? "Could not read the selected video size." :
                       "The selected video exceeds the configured input MiB limit.");
            return;
        }
        clear_report();
        metadata_.reset();
        start_probe(*video_path_, *maximum_bytes);
    }

    void prepare_worker(std::string_view status_text) {
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        set_busy(true);
        set_status(status_text);
    }

    void start_probe(const std::filesystem::path& path, std::uint64_t maximum_bytes) {
        prepare_worker("Probing local video metadata. You can cancel while FFmpeg is reading the container.");
        const auto token = cancellation_.get_token();
        try {
            worker_ = std::jthread([this, path, maximum_bytes, token](std::stop_token thread_stop) {
                Completion completion;
                completion.kind = CompletionKind::probe;
                try {
                    auto decoder = media::make_ffmpeg_video_frame_decoder();
                    auto result = decoder.probe(path, maximum_bytes, token);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                        completion.error = *error;
                    } else {
                        completion.metadata = std::get<media::VideoFrameMetadata>(std::move(result));
                    }
                } catch (const std::exception&) {
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "Video metadata probing stopped after an internal processing error."};
                } catch (...) {
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "Video metadata probing stopped after an internal processing error."};
                }
                if ((token.stop_requested() || thread_stop.stop_requested()) && !completion.metadata) {
                    completion.metadata.reset();
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::cancelled, "Video metadata probing was canceled."};
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local metadata worker could not be started.");
        }
    }

    [[nodiscard]] bool build_options(media::VideoFrameExtractionOptions& options,
                                     std::string& error) const {
        if (!video_path_ || !metadata_) {
            error = "Probe a selected video before extracting frames.";
            return false;
        }
        const char* output_text = output_directory_input_->value();
        const std::string_view output_view = output_text == nullptr ? std::string_view{} : std::string_view(output_text);
        if (output_view.empty() || output_view.size() > kMaximumPathBytes) {
            error = "Choose an existing output directory with a supported path length.";
            return false;
        }
        try {
            options.input_file = *video_path_;
            options.output_directory = std::filesystem::u8path(std::string(output_view));
        } catch (const std::exception&) {
            error = "The output path could not be represented as UTF-8.";
            return false;
        }
        if (!is_ordinary_directory(options.output_directory, error)) return false;

        const char* raw_timestamps = timestamps_input_->value();
        const std::string_view timestamp_text = raw_timestamps == nullptr ? std::string_view{} :
                                                std::string_view(raw_timestamps);
        if (!parse_timestamp_list(timestamp_text, options.timestamps_ms, error)) return false;

        const char* raw_interval = interval_input_->value();
        if (raw_interval != nullptr && raw_interval[0] != '\0') {
            std::uint64_t interval{};
            if (!parse_unsigned(raw_interval, interval) || interval == 0U ||
                interval > media::kVideoFrameHardMaximumDurationMs) {
                error = "Interval must be a positive whole millisecond value within the seven-day limit.";
                return false;
            }
            options.interval_ms = interval;
        }
        std::uint64_t limit_value{};
        if (!parse_size_value(*maximum_frames_input_, 1U, kMaximumUiFrames, limit_value)) {
            error = "Maximum frames must be a whole number from 1 to 2,000.";
            return false;
        }
        options.maximum_frames = static_cast<std::size_t>(limit_value);
        const auto input_bytes = configured_input_limit(error);
        if (!input_bytes) return false;
        options.maximum_input_file_bytes = *input_bytes;
        std::uint64_t decoded_bytes{};
        if (!parse_mib(*maximum_decoded_mib_input_, kMaximumDecodedMiB, decoded_bytes)) {
            error = "Decoded memory limit must be a whole number from 1 to 1,024 MiB.";
            return false;
        }
        options.maximum_total_decoded_bytes = static_cast<std::size_t>(decoded_bytes);

        if (scene_check_->value() != 0) {
            options.suggest_scene_changes = true;
            if (!parse_size_value(*scene_interval_input_, 1U, media::kVideoFrameHardMaximumDurationMs,
                                  options.scene_sample_interval_ms)) {
                error = "Scene sampling interval must be a positive whole millisecond value.";
                return false;
            }
            if (!parse_decimal(*scene_threshold_input_, 0.0, 255.0, options.scene_change_threshold)) {
                error = "Scene-change threshold must be a number from 0 through 255.";
                return false;
            }
            if (!parse_size_value(*scene_gap_input_, 0U, media::kVideoFrameHardMaximumDurationMs,
                                  options.minimum_scene_change_gap_ms)) {
                error = "Minimum scene gap must be a non-negative whole millisecond value.";
                return false;
            }
            if (!parse_size_value(*maximum_scene_samples_input_, 1U, kMaximumUiSceneSamples, limit_value)) {
                error = "Scene sample cap must be a whole number from 1 to 10,000.";
                return false;
            }
            options.maximum_scene_samples = static_cast<std::size_t>(limit_value);
            const auto sample_count = ((metadata_->duration_ms - 1U) / options.scene_sample_interval_ms) + 1U;
            if (sample_count > options.maximum_scene_samples) {
                error = "Scene sampling exceeds its configured sample cap. Increase the interval or sample cap.";
                return false;
            }
        }
        if (options.timestamps_ms.empty() && !options.interval_ms && !options.suggest_scene_changes) {
            error = "Enter at least one timestamp or interval, or enable scene-change suggestions.";
            return false;
        }

        if (!parse_size_value(*columns_input_, 1U, 64U, limit_value)) {
            error = "Contact sheet columns must be a whole number from 1 to 64.";
            return false;
        }
        options.contact_sheet_columns = static_cast<std::size_t>(limit_value);
        if (!parse_size_value(*tile_width_input_, 32U, kMaximumTileDimension, limit_value)) {
            error = "Contact sheet tile width must be a whole number from 32 to 4,096 pixels.";
            return false;
        }
        options.contact_sheet_tile_width = static_cast<std::uint32_t>(limit_value);
        if (!parse_size_value(*tile_height_input_, 32U, kMaximumTileDimension, limit_value)) {
            error = "Contact sheet tile height must be a whole number from 32 to 4,096 pixels.";
            return false;
        }
        options.contact_sheet_tile_height = static_cast<std::uint32_t>(limit_value);
        std::uint64_t maximum_sheet_bytes{};
        if (!parse_mib(*maximum_sheet_mib_input_, 64U, maximum_sheet_bytes)) {
            error = "Contact sheet limit must be a whole number from 1 to 64 MiB.";
            return false;
        }
        options.maximum_contact_sheet_bytes = static_cast<std::size_t>(maximum_sheet_bytes);

        if (!outputs_are_available(options, metadata_->duration_ms, error)) return false;
        return true;
    }

    [[nodiscard]] static bool outputs_are_available(const media::VideoFrameExtractionOptions& options,
                                                    std::uint64_t duration_ms,
                                                    std::string& error) {
        if (!options.timestamps_ms.empty() || options.interval_ms) {
            auto plan = media::plan_video_frame_timestamps(duration_ms, options.timestamps_ms,
                                                            options.interval_ms, options.maximum_frames);
            if (const auto* plan_error = std::get_if<nudglet::OperationError>(&plan)) {
                error = plan_error->message;
                return false;
            }
            const auto& timestamps = std::get<std::vector<std::uint64_t>>(plan);
            for (const auto timestamp : timestamps) {
                const auto name = "frame-" + std::to_string(timestamp) + "ms.ppm";
                if (!output_name_is_available(options.output_directory / name, error)) return false;
            }
        }
        return output_name_is_available(options.output_directory / "contact-sheet.ppm", error);
    }

    [[nodiscard]] static bool output_name_is_available(const std::filesystem::path& path,
                                                       std::string& error) {
        std::error_code filesystem_error;
        const auto status = std::filesystem::symlink_status(path, filesystem_error);
        if (!filesystem_error && std::filesystem::exists(status)) {
            error = "An output file already exists: " + path.filename().string() +
                    ". Choose another output folder; existing files are never replaced.";
            return false;
        }
        if (filesystem_error && filesystem_error != std::errc::no_such_file_or_directory) {
            error = "Could not inspect an expected output path.";
            return false;
        }
        return true;
    }

    void start_extraction(media::VideoFrameExtractionOptions options) {
        clear_report();
        report_output_directory_ = options.output_directory;
        set_summary("Decoding bounded RGB24 frames locally. Outputs are written as exclusive new PPM files; the source remains unchanged.");
        const bool includes_scene_suggestions = options.suggest_scene_changes;
        prepare_worker(includes_scene_suggestions
            ? "Sampling the video for scene changes, then extracting the selected timestamps to your output folder."
            : "Extracting frames locally. Cancel requests are passed to FFmpeg and no existing output is replaced.");
        const auto token = cancellation_.get_token();
        try {
            worker_ = std::jthread([this, options = std::move(options), token](std::stop_token thread_stop) mutable {
                Completion completion;
                completion.kind = CompletionKind::extraction;
                std::optional<PrivateStagingDirectory> staging_directory;
                std::optional<media::VideoFrameExtractionReport> staging_report;
                try {
                    auto decoder = media::make_ffmpeg_video_frame_decoder();
                    if (options.suggest_scene_changes) {
                        std::string staging_error;
                        staging_directory = make_private_staging_directory(staging_error);
                        if (!staging_directory) {
                            completion.error = nudglet::OperationError{
                                nudglet::OperationErrorCode::io_error, std::move(staging_error)};
                        } else {
                            auto sampling_options = options;
                            sampling_options.output_directory = staging_directory->directory;
                            // The core always writes selected frames as well as suggestions. Keep
                            // its private sampling pass to frame zero; the final pass uses the
                            // user's selected timestamps and every detected candidate.
                            sampling_options.timestamps_ms.assign(1U, 0U);
                            sampling_options.interval_ms.reset();
                            auto sampled = media::extract_video_frames(sampling_options, &decoder, token);
                            if (const auto* error = std::get_if<nudglet::OperationError>(&sampled)) {
                                completion.error = *error;
                            } else {
                                staging_report = std::get<media::VideoFrameExtractionReport>(std::move(sampled));
                                if (token.stop_requested() || thread_stop.stop_requested()) {
                                    completion.error = nudglet::OperationError{
                                        nudglet::OperationErrorCode::cancelled,
                                        "Scene sampling was canceled before final frame extraction."};
                                } else {
                                    auto final_options = options;
                                    final_options.suggest_scene_changes = false;
                                    for (const auto& suggestion : staging_report->scene_change_suggestions) {
                                        final_options.timestamps_ms.push_back(suggestion.timestamp_ms);
                                    }
                                    if (final_options.timestamps_ms.empty() && !final_options.interval_ms) {
                                        // Keep an inspectable sheet when the heuristic finds no
                                        // candidate cut in a scene-only request.
                                        final_options.timestamps_ms.push_back(0U);
                                    }
                                    std::string output_error;
                                    if (!outputs_are_available(final_options,
                                            staging_report->metadata.duration_ms, output_error)) {
                                        completion.error = nudglet::OperationError{
                                            nudglet::OperationErrorCode::io_error, std::move(output_error)};
                                    } else {
                                        auto extracted = media::extract_video_frames(final_options, &decoder, token);
                                        if (const auto* error = std::get_if<nudglet::OperationError>(&extracted)) {
                                            completion.error = *error;
                                        } else {
                                            auto report = std::get<media::VideoFrameExtractionReport>(std::move(extracted));
                                            report.scene_change_suggestions = staging_report->scene_change_suggestions;
                                            completion.report = std::move(report);
                                        }
                                    }
                                }
                            }
                        }
                    } else {
                        auto result = media::extract_video_frames(options, &decoder, token);
                        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                            completion.error = *error;
                        } else {
                            completion.report = std::get<media::VideoFrameExtractionReport>(std::move(result));
                        }
                    }
                } catch (const std::exception&) {
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "Frame extraction stopped after an internal processing error."};
                } catch (...) {
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "Frame extraction stopped after an internal processing error."};
                }
                if (staging_directory) {
                    const auto workspace_cleanup = staging_directory->workspace.cleanup();
                    if (std::holds_alternative<nudglet::OperationError>(workspace_cleanup)) {
                        completion.warning = "Temporary scene-sampling files could not be fully removed; check the local temporary folder.";
                    }
                }
                if ((token.stop_requested() || thread_stop.stop_requested()) && !completion.report) {
                    completion.report.reset();
                    completion.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::cancelled,
                        "Frame extraction was canceled. Any outputs created by this operation are removed."};
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completion);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local frame extraction worker could not be started.");
            set_summary("No frames or contact sheet were produced because the local worker could not be started.");
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_video:
            choose_video();
            break;
        case Action::choose_output_directory:
            choose_output_directory();
            break;
        case Action::probe:
            probe_selected_video();
            break;
        case Action::extract: {
            if (busy_) break;
            media::VideoFrameExtractionOptions options;
            std::string error;
            if (!build_options(options, error)) {
                set_status(error);
                return;
            }
            start_extraction(std::move(options));
            break;
        }
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. FFmpeg will stop at a safe decode boundary; the source video is unchanged.");
            }
            break;
        case Action::previous_page:
            if (!busy_ && review_page_ > 0U) {
                --review_page_;
                render_review_page();
            }
            break;
        case Action::next_page:
            if (!busy_ && (review_page_ + 1U) * kReviewItemsPerPage < review_items_.size()) {
                ++review_page_;
                render_review_page();
            }
            break;
        case Action::preview:
            show_preview();
            break;
        }
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (busy) {
            choose_video_button_->deactivate();
            choose_output_button_->deactivate();
            probe_button_->deactivate();
            extract_button_->deactivate();
            timestamps_input_->deactivate();
            interval_input_->deactivate();
            maximum_frames_input_->deactivate();
            maximum_input_mib_input_->deactivate();
            maximum_decoded_mib_input_->deactivate();
            scene_check_->deactivate();
            set_scene_controls_enabled(false);
            scene_check_->deactivate();
            scene_interval_input_->deactivate();
            scene_threshold_input_->deactivate();
            scene_gap_input_->deactivate();
            maximum_scene_samples_input_->deactivate();
            columns_input_->deactivate();
            tile_width_input_->deactivate();
            tile_height_input_->deactivate();
            maximum_sheet_mib_input_->deactivate();
            output_directory_input_->deactivate();
            review_browser_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
            preview_button_->deactivate();
            cancel_button_->activate();
        } else {
            choose_video_button_->activate();
            choose_output_button_->activate();
            output_directory_input_->activate();
            timestamps_input_->activate();
            interval_input_->activate();
            maximum_frames_input_->activate();
            maximum_input_mib_input_->activate();
            maximum_decoded_mib_input_->activate();
            scene_check_->activate();
            set_scene_controls_enabled(scene_check_->value() != 0);
            columns_input_->activate();
            tile_width_input_->activate();
            tile_height_input_->activate();
            maximum_sheet_mib_input_->activate();
            review_browser_->activate();
            cancel_button_->deactivate();
            if (video_path_) probe_button_->activate();
            else probe_button_->deactivate();
            if (metadata_) extract_button_->activate();
            else extract_button_->deactivate();
            update_review_controls();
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
            if (completion->kind == CompletionKind::probe) {
                metadata_.reset();
                extract_button_->deactivate();
                set_summary("Metadata probing did not complete. Choose a supported local video and retry. Decoder support depends on the FFmpeg build.");
            } else {
                clear_report();
                set_summary("Extraction did not complete. The core cleans up files created by a failed or canceled operation; source media is read-only.");
            }
            set_status(completion->error->message);
            if (!completion->warning.empty()) {
                set_summary(completion->warning + "\n" + "No successful extraction report is available.");
            }
            return;
        }
        if (completion->kind == CompletionKind::probe) {
            metadata_ = std::move(completion->metadata);
            if (!metadata_) {
                set_status("Metadata probing finished without a video report.");
                return;
            }
            const auto decoder_name = media::make_ffmpeg_video_frame_decoder().backend_name;
            set_summary(metadata_summary(*metadata_, decoder_name));
            extract_button_->activate();
            set_status("Video metadata is ready. Choose timestamps, an interval, or scene suggestions, then select an output folder.");
            return;
        }
        report_ = std::move(completion->report);
        if (!report_) {
            report_output_directory_.reset();
            set_summary("Extraction finished without a report.");
            set_status("No extraction report was produced.");
            return;
        }
        set_summary(extraction_summary(*report_));
        set_status(completion->warning.empty()
            ? "Extraction complete. Review the timestamped frame files and heuristic scene suggestions below."
            : completion->warning);
        build_review_items();
    }

    void build_review_items() {
        review_items_.clear();
        review_page_ = 0U;
        if (report_) {
            review_items_.reserve(report_->extracted_frames.size() + report_->scene_change_suggestions.size());
            for (std::size_t index = 0U; index < report_->extracted_frames.size(); ++index) {
                review_items_.push_back({ReviewItem::Kind::frame, index});
            }
            for (std::size_t index = 0U; index < report_->scene_change_suggestions.size(); ++index) {
                review_items_.push_back({ReviewItem::Kind::scene, index});
            }
        }
        if (report_) preview_button_->activate();
        else preview_button_->deactivate();
        render_review_page();
    }

    void render_review_page() {
        review_browser_->clear();
        if (!report_ || review_items_.empty()) {
            review_detail_->value("No frame or scene-change entries were returned.");
            update_review_controls();
            return;
        }
        const auto begin = review_page_ * kReviewItemsPerPage;
        const auto end = std::min(review_items_.size(), begin + kReviewItemsPerPage);
        for (std::size_t item_index = begin; item_index < end; ++item_index) {
            const auto& item = review_items_[item_index];
            std::string label;
            if (item.kind == ReviewItem::Kind::frame) {
                const auto& frame = report_->extracted_frames[item.index];
                label = "FRAME  " + duration_text(frame.requested_timestamp_ms) + "  " + frame.filename;
            } else {
                const auto& scene = report_->scene_change_suggestions[item.index];
                std::ostringstream entry;
                entry << "SCENE  " << duration_text(scene.timestamp_ms) << "  score "
                      << std::fixed << std::setprecision(1) << scene.difference_score;
                label = entry.str();
            }
            const auto safe = safe_display(label, false, 512U);
            review_browser_->add(safe.c_str());
        }
        review_browser_->value(1);
        render_selected_item();
        update_review_controls();
    }

    void render_selected_item() {
        if (!report_ || review_items_.empty()) {
            set_review_detail("No extraction result is selected.");
            return;
        }
        const int selected = review_browser_->value();
        const auto page_start = review_page_ * kReviewItemsPerPage;
        if (selected <= 0 || page_start + static_cast<std::size_t>(selected) > review_items_.size()) {
            set_review_detail("Choose a frame or scene-change entry to inspect its details.");
            return;
        }
        const auto& item = review_items_[page_start + static_cast<std::size_t>(selected - 1)];
        std::ostringstream detail;
        if (item.kind == ReviewItem::Kind::frame) {
            const auto& frame = report_->extracted_frames[item.index];
            detail << "Extracted frame\n\nRequested timestamp: " << duration_text(frame.requested_timestamp_ms)
                   << " (" << frame.requested_timestamp_ms << " ms)\nDecoder timestamp: "
                   << duration_text(frame.decoded_timestamp_ms) << " (" << frame.decoded_timestamp_ms << " ms)\n"
                   << "Dimensions: " << frame.width << 'x' << frame.height << "\n"
                   << "Output file: " << frame.filename << "\n"
                   << "File size: " << frame.byte_size << " bytes\n\n"
                   << "The decoder can return a nearby frame for variable-frame-rate or keyframe-limited seeking. The requested time is printed on the contact sheet.";
        } else {
            const auto& scene = report_->scene_change_suggestions[item.index];
            detail << "Scene-change suggestion\n\nCandidate timestamp: " << duration_text(scene.timestamp_ms)
                   << " (" << scene.timestamp_ms << " ms)\n"
                   << "Mean absolute luminance difference: " << std::fixed << std::setprecision(2)
                   << scene.difference_score << " / 255\n\n"
                   << "This bounded sample comparison is a heuristic. It can miss gradual transitions or flag flashes, camera motion, and large lighting changes. Review the surrounding frames before treating it as a scene cut.";
        }
        set_review_detail(detail.str());
    }

    void update_review_controls() {
        const auto total = review_items_.size();
        if (total == 0U) {
            previous_button_->deactivate();
            next_button_->deactivate();
            page_status_->copy_label("No extraction results to review.");
            return;
        }
        const auto pages = (total + kReviewItemsPerPage - 1U) / kReviewItemsPerPage;
        const auto first = review_page_ * kReviewItemsPerPage + 1U;
        const auto last = std::min(total, (review_page_ + 1U) * kReviewItemsPerPage);
        const auto label = "Entries " + std::to_string(first) + "-" + std::to_string(last) + " of " +
                           std::to_string(total) + " | page " + std::to_string(review_page_ + 1U) +
                           " of " + std::to_string(pages);
        page_status_->copy_label(label.c_str());
        if (busy_ || review_page_ == 0U) previous_button_->deactivate();
        else previous_button_->activate();
        if (busy_ || review_page_ + 1U >= pages) next_button_->deactivate();
        else next_button_->activate();
    }

    void show_preview() {
        if (busy_ || !report_ || !report_output_directory_) return;
        try {
        if (report_output_directory_->empty()) {
            set_status("The contact sheet output folder is no longer available.");
            return;
        }
        std::string directory_error;
        if (!is_ordinary_directory(*report_output_directory_, directory_error)) {
            set_status("The original output folder is no longer a local ordinary directory.");
            return;
        }
        const auto path = *report_output_directory_ / report_->contact_sheet_filename;
        std::error_code filesystem_error;
        const auto path_status = std::filesystem::symlink_status(path, filesystem_error);
        if (filesystem_error || !std::filesystem::is_regular_file(path_status) ||
            std::filesystem::is_symlink(path_status)) {
            set_status("The saved contact sheet is missing or is no longer an ordinary file.");
            return;
        }
        const auto byte_size = std::filesystem::file_size(path, filesystem_error);
        if (filesystem_error || byte_size != report_->contact_sheet_byte_size) {
            set_status("The contact sheet file is missing or changed; the saved output report remains available.");
            return;
        }
        if (byte_size > kMaximumPreviewSourceBytes) {
            set_status("The saved contact sheet exceeds the 16 MiB in-app preview limit. The full PPM file is still available in the selected output folder.");
            return;
        }
        std::ifstream input(path, std::ios::binary);
        if (!input) {
            set_status("Could not open the saved contact sheet for preview.");
            return;
        }
        std::string contents(static_cast<std::size_t>(byte_size), '\0');
        if (!contents.empty()) {
            input.read(contents.data(), static_cast<std::streamsize>(contents.size()));
        }
        if (!input || input.gcount() != static_cast<std::streamsize>(contents.size())) {
            set_status("Could not read the complete saved contact sheet for preview.");
            return;
        }
        const auto expected_header = "P6\n" + std::to_string(report_->contact_sheet_width) + " " +
                                     std::to_string(report_->contact_sheet_height) + "\n255\n";
        const auto pixel_count = static_cast<std::uint64_t>(report_->contact_sheet_width) *
                                 report_->contact_sheet_height;
        if (pixel_count > std::numeric_limits<std::size_t>::max() / 3U ||
            contents.size() != expected_header.size() + static_cast<std::size_t>(pixel_count * 3U) ||
            contents.compare(0U, expected_header.size(), expected_header) != 0) {
            set_status("The saved contact sheet does not match the bounded image dimensions in its report.");
            return;
        }

        constexpr std::uint32_t maximum_preview_width = 960U;
        constexpr std::uint32_t maximum_preview_height = 640U;
        const auto scale_x = static_cast<double>(maximum_preview_width) / report_->contact_sheet_width;
        const auto scale_y = static_cast<double>(maximum_preview_height) / report_->contact_sheet_height;
        const auto scale = std::min({1.0, scale_x, scale_y});
        const auto preview_width = std::max(1U, static_cast<std::uint32_t>(report_->contact_sheet_width * scale));
        const auto preview_height = std::max(1U, static_cast<std::uint32_t>(report_->contact_sheet_height * scale));
        std::vector<std::uint8_t> preview_pixels;
        preview_pixels.resize(static_cast<std::size_t>(preview_width) * preview_height * 3U);
        const auto pixel_start = expected_header.size();
        for (std::uint32_t y = 0U; y < preview_height; ++y) {
            const auto source_y = static_cast<std::uint32_t>(
                (static_cast<std::uint64_t>(y) * report_->contact_sheet_height) / preview_height);
            for (std::uint32_t x = 0U; x < preview_width; ++x) {
                const auto source_x = static_cast<std::uint32_t>(
                    (static_cast<std::uint64_t>(x) * report_->contact_sheet_width) / preview_width);
                const auto source_index = pixel_start +
                    (static_cast<std::size_t>(source_y) * report_->contact_sheet_width + source_x) * 3U;
                const auto destination_index =
                    (static_cast<std::size_t>(y) * preview_width + x) * 3U;
                preview_pixels[destination_index] = static_cast<std::uint8_t>(contents[source_index]);
                preview_pixels[destination_index + 1U] = static_cast<std::uint8_t>(contents[source_index + 1U]);
                preview_pixels[destination_index + 2U] = static_cast<std::uint8_t>(contents[source_index + 2U]);
            }
        }
        contents.clear();
        contents.shrink_to_fit();
        clear_preview_image();
        preview_pixels_ = std::move(preview_pixels);
        preview_image_ = std::make_unique<Fl_RGB_Image>(preview_pixels_.data(),
            static_cast<int>(preview_width), static_cast<int>(preview_height), 3);
        if (preview_image_->fail()) {
            clear_preview_image();
            set_status("FLTK could not prepare the contact sheet preview. The saved PPM file remains available.");
            return;
        }
        if (preview_window_ == nullptr) {
            preview_window_ = new Fl_Window(static_cast<int>(preview_width) + 24,
                                            static_cast<int>(preview_height) + 48,
                                            "Contact Sheet Preview");
            preview_window_->begin();
            preview_box_ = new Fl_Box(12, 12, static_cast<int>(preview_width),
                                      static_cast<int>(preview_height));
            preview_box_->box(FL_NO_BOX);
            preview_window_->end();
        } else {
            preview_window_->size(static_cast<int>(preview_width) + 24,
                                  static_cast<int>(preview_height) + 48);
            preview_box_->resize(12, 12, static_cast<int>(preview_width),
                                 static_cast<int>(preview_height));
        }
        preview_box_->image(preview_image_.get());
        preview_window_->copy_label("Contact Sheet Preview — timestamp labels use requested times");
        preview_window_->show();
        set_status("Contact sheet preview opened. It is downscaled to fit and reads only the saved local PPM output.");
        } catch (const std::exception&) {
            clear_preview_image();
            set_status("The contact sheet preview could not be prepared. The saved PPM file remains available.");
        } catch (...) {
            clear_preview_image();
            set_status("The contact sheet preview stopped after an internal error. The saved PPM file remains available.");
        }
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* choose_video_button_{};
    Fl_Button* choose_output_button_{};
    Fl_Button* probe_button_{};
    Fl_Button* extract_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Button* preview_button_{};
    Fl_Box* selected_video_label_{};
    Fl_Box* status_{};
    Fl_Box* page_status_{};
    Fl_Input* output_directory_input_{};
    Fl_Multiline_Input* timestamps_input_{};
    Fl_Input* interval_input_{};
    Fl_Input* maximum_frames_input_{};
    Fl_Input* maximum_input_mib_input_{};
    Fl_Input* maximum_decoded_mib_input_{};
    Fl_Check_Button* scene_check_{};
    Fl_Input* scene_interval_input_{};
    Fl_Input* scene_threshold_input_{};
    Fl_Input* scene_gap_input_{};
    Fl_Input* maximum_scene_samples_input_{};
    Fl_Input* columns_input_{};
    Fl_Input* tile_width_input_{};
    Fl_Input* tile_height_input_{};
    Fl_Input* maximum_sheet_mib_input_{};
    Fl_Multiline_Input* summary_{};
    Fl_Browser* review_browser_{};
    Fl_Multiline_Input* review_detail_{};
    Fl_Window* preview_window_{};
    Fl_Box* preview_box_{};
    std::vector<std::uint8_t> preview_pixels_;
    std::unique_ptr<Fl_RGB_Image> preview_image_;
    std::array<ActionContext, 8U> contexts_{};
    std::optional<std::filesystem::path> video_path_;
    std::optional<std::filesystem::path> report_output_directory_;
    std::optional<media::VideoFrameMetadata> metadata_;
    std::optional<media::VideoFrameExtractionReport> report_;
    std::vector<ReviewItem> review_items_;
    std::size_t review_page_{};
    bool busy_{};
    std::stop_source cancellation_;
    std::jthread worker_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
};

VideoFrameContactSheetWorkspace::VideoFrameContactSheetWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

VideoFrameContactSheetWorkspace::~VideoFrameContactSheetWorkspace() = default;

} // namespace nudglet::desktop
