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

#include "loudness_clipping_auditor_workspace.h"

#include "nudglet/diagnostics/loudness_clipping_auditor.h"
#include "nudglet/diagnostics/loudness_media_decoder.h"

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
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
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

namespace loudness = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kPageSize = 14U;

enum class SourceKind { wave, raw_pcm, ffmpeg_media };
enum class Action { choose_file, analyze, cancel, previous_page, next_page };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct AnalysisSettings {
    SourceKind source{SourceKind::wave};
    loudness::LoudnessSampleFormat sample_format{loudness::LoudnessSampleFormat::pcm_s16_le};
    loudness::LoudnessChannelLayout channel_layout{loudness::LoudnessChannelLayout::stereo};
    std::uint32_t sample_rate_hz{48'000U};
};

struct PcmMetadata {
    loudness::LoudnessSampleFormat sample_format{loudness::LoudnessSampleFormat::pcm_s16_le};
    loudness::LoudnessChannelLayout channel_layout{loudness::LoudnessChannelLayout::stereo};
    std::uint32_t sample_rate_hz{};
    std::size_t data_offset{};
    std::size_t data_bytes{};
    std::uint64_t frame_count{};
};

struct Completion {
    std::optional<loudness::LoudnessClippingAuditorReport> report;
    std::optional<nudglet::OperationError> error;
    bool was_wave{};
    bool was_media{};
    std::string media_container;
    std::string media_codec;
    std::size_t media_packet_count{};
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return nudglet::OperationError{code, std::move(message)};
}

[[nodiscard]] std::size_t sample_width(loudness::LoudnessSampleFormat format) noexcept {
    switch (format) {
    case loudness::LoudnessSampleFormat::pcm_u8: return 1U;
    case loudness::LoudnessSampleFormat::pcm_s16_le: return 2U;
    case loudness::LoudnessSampleFormat::pcm_s24_le: return 3U;
    case loudness::LoudnessSampleFormat::pcm_s32_le:
    case loudness::LoudnessSampleFormat::float32_le: return 4U;
    case loudness::LoudnessSampleFormat::float64_le: return 8U;
    }
    return 0U;
}

[[nodiscard]] std::size_t layout_channels(loudness::LoudnessChannelLayout layout) noexcept {
    switch (layout) {
    case loudness::LoudnessChannelLayout::mono: return 1U;
    case loudness::LoudnessChannelLayout::stereo: return 2U;
    case loudness::LoudnessChannelLayout::surround_3_0: return 3U;
    case loudness::LoudnessChannelLayout::surround_3_1:
    case loudness::LoudnessChannelLayout::quad: return 4U;
    case loudness::LoudnessChannelLayout::surround_5_0: return 5U;
    case loudness::LoudnessChannelLayout::surround_5_1: return 6U;
    }
    return 0U;
}

[[nodiscard]] std::optional<loudness::LoudnessSampleFormat> format_from_index(int value) noexcept {
    switch (value) {
    case 0: return loudness::LoudnessSampleFormat::pcm_u8;
    case 1: return loudness::LoudnessSampleFormat::pcm_s16_le;
    case 2: return loudness::LoudnessSampleFormat::pcm_s24_le;
    case 3: return loudness::LoudnessSampleFormat::pcm_s32_le;
    case 4: return loudness::LoudnessSampleFormat::float32_le;
    case 5: return loudness::LoudnessSampleFormat::float64_le;
    default: return std::nullopt;
    }
}

[[nodiscard]] std::optional<loudness::LoudnessChannelLayout> layout_from_index(int value) noexcept {
    switch (value) {
    case 0: return loudness::LoudnessChannelLayout::mono;
    case 1: return loudness::LoudnessChannelLayout::stereo;
    case 2: return loudness::LoudnessChannelLayout::surround_3_0;
    case 3: return loudness::LoudnessChannelLayout::surround_3_1;
    case 4: return loudness::LoudnessChannelLayout::quad;
    case 5: return loudness::LoudnessChannelLayout::surround_5_0;
    case 6: return loudness::LoudnessChannelLayout::surround_5_1;
    default: return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path> path_from_utf8(std::string_view value) {
    if (value.empty() || value.size() > kMaximumPathBytes) return std::nullopt;
    try {
        auto path = std::filesystem::u8path(value.begin(), value.end());
        if (path.empty() || path.filename().empty()) return std::nullopt;
        return path;
    } catch (const std::exception&) {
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

[[nodiscard]] std::variant<std::vector<std::byte>, nudglet::OperationError>
read_bounded_file(const std::filesystem::path& path, std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled, "Audio analysis was cancelled.");
    }
    if (is_remote_path(path)) {
        return make_error(nudglet::OperationErrorCode::unsupported,
                          "Network paths are not opened by this workspace.");
    }

    std::error_code file_error;
    const auto link_status = std::filesystem::symlink_status(path, file_error);
    if (file_error || !std::filesystem::exists(link_status)) {
        return make_error(file_error == std::errc::permission_denied
                              ? nudglet::OperationErrorCode::permission_denied
                              : nudglet::OperationErrorCode::not_found,
                          "The selected audio file could not be inspected.");
    }
    if (std::filesystem::is_symlink(link_status)) {
        return make_error(nudglet::OperationErrorCode::unsupported,
                          "Symbolic links are not opened by this workspace.");
    }
    if (!std::filesystem::is_regular_file(link_status)) {
        return make_error(nudglet::OperationErrorCode::unsupported,
                          "Choose a regular local audio file.");
    }

    const auto size = std::filesystem::file_size(path, file_error);
    if (file_error) {
        return make_error(file_error == std::errc::permission_denied
                              ? nudglet::OperationErrorCode::permission_denied
                              : nudglet::OperationErrorCode::io_error,
                          "The selected audio file size could not be read.");
    }
    if (size == 0U || size > loudness::kLoudnessClippingAuditorMaximumInputBytes) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "Audio files must contain data and be no larger than 64 MiB.");
    }

    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "The selected audio file could not be opened.");
    }
    std::vector<std::byte> bytes(static_cast<std::size_t>(size));
    input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    const auto read_count = input.gcount();
    if (read_count < 0 || static_cast<std::size_t>(read_count) != bytes.size() ||
        (!input.eof() && input.fail())) {
        return make_error(nudglet::OperationErrorCode::io_error,
                          "The selected audio file changed or could not be read completely.");
    }
    if (cancellation.stop_requested()) {
        return make_error(nudglet::OperationErrorCode::cancelled, "Audio analysis was cancelled.");
    }
    return bytes;
}

[[nodiscard]] std::uint8_t byte_at(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    return std::to_integer<std::uint8_t>(bytes[offset]);
}

[[nodiscard]] std::uint16_t read_u16_le(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>(byte_at(bytes, offset)) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(byte_at(bytes, offset + 1U)) << 8U);
}

[[nodiscard]] std::uint32_t read_u32_le(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(byte_at(bytes, offset)) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 1U)) << 8U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 2U)) << 16U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 3U)) << 24U);
}

[[nodiscard]] bool has_fourcc(std::span<const std::byte> bytes, std::size_t offset,
                              std::string_view expected) noexcept {
    if (expected.size() != 4U || offset > bytes.size() || bytes.size() - offset < 4U) return false;
    for (std::size_t index = 0U; index < 4U; ++index) {
        if (static_cast<char>(byte_at(bytes, offset + index)) != expected[index]) return false;
    }
    return true;
}

[[nodiscard]] std::variant<PcmMetadata, nudglet::OperationError>
parse_wave(std::span<const std::byte> bytes, loudness::LoudnessChannelLayout selected_layout) {
    if (bytes.size() < 12U || !has_fourcc(bytes, 0U, "RIFF") || !has_fourcc(bytes, 8U, "WAVE")) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The selected WAVE file has an invalid RIFF/WAVE header.");
    }
    const auto riff_size = static_cast<std::size_t>(read_u32_le(bytes, 4U));
    if (riff_size < 4U || riff_size > bytes.size() - 8U) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The selected WAVE file declares an incomplete RIFF container.");
    }
    const auto riff_end = 8U + riff_size;
    std::optional<PcmMetadata> format;
    std::optional<std::pair<std::size_t, std::size_t>> audio_data;
    std::size_t position = 12U;
    while (position < riff_end) {
        if (riff_end - position < 8U) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "The selected WAVE file contains an incomplete chunk header.");
        }
        const auto chunk_size = static_cast<std::size_t>(read_u32_le(bytes, position + 4U));
        const auto payload = position + 8U;
        if (chunk_size > riff_end - payload) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "The selected WAVE file contains a chunk outside its RIFF bounds.");
        }
        const auto next = payload + chunk_size;
        const auto padded_next = next + (chunk_size & 1U);
        if (padded_next > riff_end) {
            return make_error(nudglet::OperationErrorCode::invalid_input,
                              "The selected WAVE file is missing a required chunk padding byte.");
        }
        if (has_fourcc(bytes, position, "fmt ")) {
            if (format || chunk_size < 16U) {
                return make_error(nudglet::OperationErrorCode::invalid_input,
                                  "The selected WAVE file has a duplicate or incomplete format chunk.");
            }
            const auto encoding = read_u16_le(bytes, payload);
            const auto channel_count = read_u16_le(bytes, payload + 2U);
            const auto sample_rate = read_u32_le(bytes, payload + 4U);
            const auto byte_rate = read_u32_le(bytes, payload + 8U);
            const auto block_alignment = read_u16_le(bytes, payload + 12U);
            const auto bits_per_sample = read_u16_le(bytes, payload + 14U);
            if (channel_count == 0U || channel_count > 6U || sample_rate < 8'000U || sample_rate > 192'000U) {
                return make_error(nudglet::OperationErrorCode::unsupported,
                                  "WAVE channel counts or sample rates must be supported by the auditor.");
            }
            if (layout_channels(selected_layout) != channel_count) {
                return make_error(nudglet::OperationErrorCode::invalid_input,
                                  "Select the channel layout whose channel count matches this WAVE file.");
            }
            std::optional<loudness::LoudnessSampleFormat> sample_format;
            if (encoding == 1U) {
                if (bits_per_sample == 8U) sample_format = loudness::LoudnessSampleFormat::pcm_u8;
                else if (bits_per_sample == 16U) sample_format = loudness::LoudnessSampleFormat::pcm_s16_le;
                else if (bits_per_sample == 24U) sample_format = loudness::LoudnessSampleFormat::pcm_s24_le;
                else if (bits_per_sample == 32U) sample_format = loudness::LoudnessSampleFormat::pcm_s32_le;
            } else if (encoding == 3U) {
                if (bits_per_sample == 32U) sample_format = loudness::LoudnessSampleFormat::float32_le;
                else if (bits_per_sample == 64U) sample_format = loudness::LoudnessSampleFormat::float64_le;
            } else {
                return make_error(nudglet::OperationErrorCode::unsupported,
                                  "Only integer PCM and IEEE float WAVE encoding are supported; compressed and extensible WAVE formats are unavailable.");
            }
            if (!sample_format) {
                return make_error(nudglet::OperationErrorCode::unsupported,
                                  "This WAVE sample format is not supported by the auditor.");
            }
            const auto expected_alignment = static_cast<std::uint64_t>(channel_count) * sample_width(*sample_format);
            const auto expected_byte_rate = static_cast<std::uint64_t>(sample_rate) * expected_alignment;
            if (expected_alignment != block_alignment || expected_byte_rate != byte_rate ||
                expected_alignment > std::numeric_limits<std::uint16_t>::max()) {
                return make_error(nudglet::OperationErrorCode::invalid_input,
                                  "The WAVE format chunk has inconsistent sample and frame sizes.");
            }
            PcmMetadata parsed;
            parsed.sample_format = *sample_format;
            parsed.channel_layout = selected_layout;
            parsed.sample_rate_hz = sample_rate;
            parsed.data_offset = 0U;
            parsed.data_bytes = block_alignment;
            parsed.frame_count = 0U;
            format = parsed;
        } else if (has_fourcc(bytes, position, "data")) {
            if (audio_data) {
                return make_error(nudglet::OperationErrorCode::unsupported,
                                  "WAVE files with multiple data chunks are not supported.");
            }
            audio_data = std::pair{payload, chunk_size};
        }
        position = padded_next;
    }
    if (!format || !audio_data) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The WAVE file must contain one format chunk and one audio data chunk.");
    }
    const auto block_alignment = format->data_bytes;
    if (block_alignment == 0U || audio_data->second == 0U || audio_data->second % block_alignment != 0U) {
        return make_error(nudglet::OperationErrorCode::invalid_input,
                          "The WAVE data must contain complete interleaved PCM frames.");
    }
    format->data_offset = audio_data->first;
    format->data_bytes = audio_data->second;
    format->frame_count = audio_data->second / block_alignment;
    return *format;
}

[[nodiscard]] std::string number(double value, int precision = 2) {
    if (!std::isfinite(value)) return "unavailable";
    std::ostringstream text;
    text << std::fixed << std::setprecision(precision) << value;
    return text.str();
}

[[nodiscard]] std::string optional_number(const std::optional<double>& value, int precision = 2) {
    return value ? number(*value, precision) : "unavailable for this signal/window coverage";
}

void make_caption(int x, int y, int width, const char* text) {
    auto* caption = new Fl_Box(x, y, width, 22, text);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(13);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text,
                                     bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 34, text);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

} // namespace

class LoudnessClippingAuditorWorkspace::Impl final {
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

    static void source_changed(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->update_source_controls();
    }

    void bind(Fl_Widget* widget, Action action, std::size_t index) {
        contexts_[index] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[index]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 22;
        const int full = std::max(100, width - 44);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Loudness & Clipping Auditor");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 28, full, 66,
            "Measure local PCM or decode the selected audio stream of a bounded media file through FFmpeg, then apply ITU-R BS.1770-5 and EBU Tech 3342 methods. Supported channel order is preserved exactly; no downmix is performed. These signal measurements cannot prove that an analog or encoded source clipped.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(13);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        make_caption(left, y + 100, full, "Local audio source — maximum file size 64 MiB");
        path_input_ = new Fl_Input(left, y + 124, std::max(120, full - 142), 32);
        path_input_->maximum_size(static_cast<int>(kMaximumPathBytes));
        browse_button_ = make_button(left + full - 132, y + 123, 132, "Choose audio file");

        make_caption(left, y + 164, full, "Input interpretation");
        source_choice_ = new Fl_Choice(left, y + 189, 142, 31);
        source_choice_->add("WAVE file");
        source_choice_->add("Raw PCM");
        source_choice_->add("FFmpeg media");
        source_choice_->value(0);
        source_choice_->callback(source_changed, this);

        format_choice_ = new Fl_Choice(left + 154, y + 189, 174, 31);
        format_choice_->add("Unsigned 8-bit PCM");
        format_choice_->add("Signed 16-bit LE PCM");
        format_choice_->add("Signed 24-bit LE PCM");
        format_choice_->add("Signed 32-bit LE PCM");
        format_choice_->add("32-bit float LE");
        format_choice_->add("64-bit float LE");
        format_choice_->value(1);

        layout_choice_ = new Fl_Choice(left + 340, y + 189, 138, 31);
        layout_choice_->add("Mono (C)");
        layout_choice_->add("Stereo (L,R)");
        layout_choice_->add("3.0 (L,R,C)");
        layout_choice_->add("3.1 (L,R,C,LFE)");
        layout_choice_->add("Quad (L,R,Ls,Rs)");
        layout_choice_->add("5.0 (L,R,C,Ls,Rs)");
        layout_choice_->add("5.1 (L,R,C,LFE,Ls,Rs)");
        layout_choice_->value(1);

        sample_rate_input_ = new Fl_Input(left + 490, y + 189, 106, 31, "Rate Hz:");
        sample_rate_input_->value("48000");
        sample_rate_input_->maximum_size(6);
        analyze_button_ = make_button(left + 608, y + 188, 112, "Analyze", true);
        cancel_button_ = make_button(left + 730, y + 188, 112, "Cancel");
        cancel_button_->deactivate();

        note_ = new Fl_Box(left, y + 228, full, 45,
            "WAVE and raw PCM require a caller-selected channel order. FFmpeg media uses the exact decoded mono/stereo/3.0/3.1/quad/5.0/5.1 channel IDs and rejects other or ambiguous layouts. Decoding is memory-backed and selected-file-only, capped at 64 MiB input, 192 MiB PCM output, 8 million frames, and 10 minutes (whichever limit comes first).");
        note_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        note_->labelsize(12);
        note_->labelcolor(fl_rgb_color(92U, 93U, 91U));

        status_ = new Fl_Box(left, y + 278, full, 28,
                             "Choose a local WAVE/FFmpeg media file or provide raw PCM and its format.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        summary_ = new Fl_Box(left, y + 310, full, 82,
            "No measurement is available yet. Short inputs may not contain complete loudness windows; unavailable values and exact coverage are reported explicitly.");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_->labelsize(12);

        make_caption(left, y + 396, full,
                     "Measured values and coverage — select pages to review all results and channel measurements");
        results_ = new Fl_Hold_Browser(left, y + 422, full, std::max(90, height - 548));
        results_->textsize(12);

        previous_button_ = make_button(left, y + height - 112, 126, "Previous page");
        next_button_ = make_button(left + 136, y + height - 112, 126, "Next page");
        previous_button_->deactivate();
        next_button_->deactivate();
        page_status_ = new Fl_Box(left + 276, y + height - 112, std::max(100, full - 276), 34,
                                  "No report pages.");
        page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_status_->labelsize(12);

        bind(browse_button_, Action::choose_file, 0U);
        bind(analyze_button_, Action::analyze, 1U);
        bind(cancel_button_, Action::cancel, 2U);
        bind(previous_button_, Action::previous_page, 3U);
        bind(next_button_, Action::next_page, 4U);
        page_->end();
        parent_tabs_->end();
        update_source_controls();
    }

    void update_source_controls() {
        const bool raw = source_choice_->value() == 1;
        const bool media = source_choice_->value() == 2;
        if (raw) {
            format_choice_->activate();
            sample_rate_input_->activate();
        } else {
            format_choice_->deactivate();
            sample_rate_input_->deactivate();
        }
        if (media) layout_choice_->deactivate();
        else layout_choice_->activate();
    }

    void set_status(std::string_view message) {
        status_->copy_label(std::string(message).c_str());
    }

    void choose_file() {
        if (busy_) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose a local WAVE, compressed media, or raw PCM file");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.options(0);
        chooser.filter("Media files\t*.{wav,wave,mp3,m4a,aac,flac,ogg,opus,mp4,mkv,mov,webm,pcm,raw}\nAll files\t*");
        if (chooser.show() != 0) {
            if (chooser.errmsg() != nullptr) set_status("The local file picker could not open.");
            return;
        }
        const char* filename = chooser.filename();
        if (filename == nullptr || filename[0] == '\0') return;
        const std::string selected(filename);
        if (selected.size() > kMaximumPathBytes) {
            set_status("The selected path exceeds the supported path limit.");
            return;
        }
        if (!path_from_utf8(selected)) {
            set_status("The selected path could not be represented as a local file path.");
            return;
        }
        path_input_->value(selected.c_str());
        set_status("Local audio file selected. Choose its interpretation and analyze.");
    }

    [[nodiscard]] std::optional<AnalysisSettings> settings_from_controls() {
        AnalysisSettings settings;
        settings.source = source_choice_->value() == 1 ? SourceKind::raw_pcm :
            source_choice_->value() == 2 ? SourceKind::ffmpeg_media : SourceKind::wave;
        const auto layout = layout_from_index(layout_choice_->value());
        if (!layout) {
            set_status("Choose one of the supported channel layouts.");
            return std::nullopt;
        }
        settings.channel_layout = *layout;
        if (settings.source == SourceKind::raw_pcm) {
            const auto format = format_from_index(format_choice_->value());
            if (!format) {
                set_status("Choose one of the supported raw PCM sample formats.");
                return std::nullopt;
            }
            settings.sample_format = *format;
            const char* rate_text = sample_rate_input_->value();
            if (rate_text == nullptr || rate_text[0] == '\0') {
                set_status("Raw PCM requires a sample rate from 8,000 to 192,000 Hz.");
                return std::nullopt;
            }
            const std::string_view value(rate_text);
            std::uint32_t rate{};
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), rate);
            if (error != std::errc{} || end != value.data() + value.size() || rate < 8'000U || rate > 192'000U) {
                set_status("Raw PCM requires a sample rate from 8,000 to 192,000 Hz.");
                return std::nullopt;
            }
            settings.sample_rate_hz = rate;
        }
        return settings;
    }

    void start_analysis(const std::filesystem::path& path, AnalysisSettings settings) {
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        {
            std::lock_guard lock(result_mutex_);
            completion_.reset();
        }
        report_.reset();
        rows_.clear();
        page_index_ = 0U;
        results_->clear();
        summary_->copy_label("Reading local audio and measuring decoded PCM. The selected input is not changed.");
        set_busy(true);
        set_status("Analysis is running locally. Cancellation stops further measurement; no partial report will be presented.");

        try {
            worker_ = std::jthread([this, path, settings, token](std::stop_token thread_stop) {
                Completion completed;
                completed.was_wave = settings.source == SourceKind::wave;
                completed.was_media = settings.source == SourceKind::ffmpeg_media;
                try {
                    auto read = read_bounded_file(path, token);
                    if (const auto* failure = std::get_if<nudglet::OperationError>(&read)) {
                        completed.error = *failure;
                    } else {
                        auto bytes = std::get<std::vector<std::byte>>(std::move(read));
                        if (settings.source == SourceKind::ffmpeg_media) {
                            const auto decoded_result = loudness::decode_loudness_media_bytes(bytes, {}, token);
                            if (const auto* failure = std::get_if<nudglet::OperationError>(&decoded_result)) {
                                completed.error = *failure;
                            } else {
                                auto decoded = std::get<loudness::DecodedLoudnessMedia>(decoded_result);
                                if (!decoded.complete_decode || decoded.frame_count == 0U ||
                                    decoded.samples.size() > loudness::kLoudnessClippingAuditorMaximumDecodedInputBytes) {
                                    completed.error = make_error(nudglet::OperationErrorCode::invalid_input,
                                        "The selected media did not produce a complete bounded audio decode.");
                                } else if (token.stop_requested() || thread_stop.stop_requested()) {
                                    completed.error = make_error(nudglet::OperationErrorCode::cancelled,
                                        "Audio analysis was cancelled. No partial report is available.");
                                } else {
                                    loudness::LoudnessClippingAuditorOptions analysis_options;
                                    analysis_options.maximum_decoded_input_bytes = decoded.samples.size();
                                    const loudness::LoudnessPcmView view{
                                        decoded.samples, loudness::LoudnessSampleFormat::float32_le,
                                        decoded.channel_layout, decoded.sample_rate_hz, decoded.frame_count};
                                    auto measured = loudness::audit_loudness_and_clipping(view, analysis_options, token);
                                    if (const auto* failure = std::get_if<nudglet::OperationError>(&measured)) {
                                        completed.error = *failure;
                                    } else {
                                        completed.report = std::get<loudness::LoudnessClippingAuditorReport>(
                                            std::move(measured));
                                        completed.media_container = std::move(decoded.container_name);
                                        completed.media_codec = std::move(decoded.codec_name);
                                        completed.media_packet_count = decoded.packet_count;
                                    }
                                }
                            }
                        } else {
                        loudness::LoudnessSampleFormat sample_format = settings.sample_format;
                        loudness::LoudnessChannelLayout channel_layout = settings.channel_layout;
                        std::uint32_t sample_rate = settings.sample_rate_hz;
                        std::size_t pcm_offset = 0U;
                        std::size_t pcm_bytes = bytes.size();
                        std::uint64_t frame_count = 0U;
                        if (settings.source == SourceKind::wave) {
                            auto parsed = parse_wave(bytes, settings.channel_layout);
                            if (const auto* failure = std::get_if<nudglet::OperationError>(&parsed)) {
                                completed.error = *failure;
                            } else {
                                const auto& metadata = std::get<PcmMetadata>(parsed);
                                sample_format = metadata.sample_format;
                                channel_layout = metadata.channel_layout;
                                sample_rate = metadata.sample_rate_hz;
                                pcm_offset = metadata.data_offset;
                                pcm_bytes = metadata.data_bytes;
                                frame_count = metadata.frame_count;
                            }
                        } else {
                            const auto frame_bytes = sample_width(sample_format) * layout_channels(channel_layout);
                            if (frame_bytes == 0U || bytes.empty() || bytes.size() % frame_bytes != 0U) {
                                completed.error = make_error(nudglet::OperationErrorCode::invalid_input,
                                    "Raw PCM must contain one or more complete interleaved frames for the selected layout.");
                            } else {
                                frame_count = bytes.size() / frame_bytes;
                            }
                        }
                        if (!completed.error) {
                            if (token.stop_requested() || thread_stop.stop_requested()) {
                                completed.error = make_error(nudglet::OperationErrorCode::cancelled,
                                    "Audio analysis was cancelled. No partial report is available.");
                            } else {
                                const std::span<const std::byte> samples(bytes.data() + pcm_offset, pcm_bytes);
                                loudness::LoudnessPcmView view{samples, sample_format, channel_layout,
                                                               sample_rate, frame_count};
                                auto measured = loudness::audit_loudness_and_clipping(view, {}, token);
                                if (const auto* failure = std::get_if<nudglet::OperationError>(&measured)) {
                                    completed.error = *failure;
                                } else {
                                    completed.report = std::get<loudness::LoudnessClippingAuditorReport>(
                                        std::move(measured));
                                }
                            }
                        }
                        }
                    }
                } catch (const std::exception&) {
                    completed.report.reset();
                    completed.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Audio analysis stopped after an internal processing error.");
                } catch (...) {
                    completed.report.reset();
                    completed.error = make_error(nudglet::OperationErrorCode::internal_error,
                        "Audio analysis stopped after an internal processing error.");
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completed.report.reset();
                    completed.error = make_error(nudglet::OperationErrorCode::cancelled,
                        "Audio analysis was cancelled. No partial report is available.");
                }
                std::lock_guard lock(result_mutex_);
                completion_ = std::move(completed);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local audio analysis worker could not be started.");
            summary_->copy_label("No report was produced because the local worker could not be started.");
        }
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_file:
            choose_file();
            break;
        case Action::analyze: {
            if (busy_) return;
            const char* value = path_input_->value();
            const std::string_view path_text = value == nullptr ? std::string_view{} : std::string_view(value);
            const auto path = path_from_utf8(path_text);
            if (!path) {
                set_status("Choose a local audio path within the supported path limit.");
                return;
            }
            const auto settings = settings_from_controls();
            if (!settings) return;
            if (is_remote_path(*path)) {
                set_status("Network paths are not opened by this workspace.");
                return;
            }
            start_analysis(*path, *settings);
            break;
        }
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. The local audio measurement is stopping.");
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
        return rows_.empty() ? 0U : (rows_.size() + kPageSize - 1U) / kPageSize;
    }

    void update_page_controls() {
        const auto pages = page_count();
        if (busy_ || pages == 0U) {
            previous_button_->deactivate();
            next_button_->deactivate();
            page_status_->copy_label("No report pages.");
            return;
        }
        if (page_index_ == 0U) previous_button_->deactivate();
        else previous_button_->activate();
        if (page_index_ + 1U >= pages) next_button_->deactivate();
        else next_button_->activate();
        const auto first = page_index_ * kPageSize + 1U;
        const auto last = std::min(rows_.size(), first + kPageSize - 1U);
        const auto label = "Showing measurements " + std::to_string(first) + "–" +
            std::to_string(last) + " of " + std::to_string(rows_.size()) +
            " across " + std::to_string(pages) + " page(s)";
        page_status_->copy_label(label.c_str());
    }

    void render_page() {
        results_->clear();
        const auto first = page_index_ * kPageSize;
        const auto last = std::min(rows_.size(), first + kPageSize);
        for (std::size_t index = first; index < last; ++index) {
            results_->add(rows_[index].c_str());
        }
        results_->value(0);
        update_page_controls();
    }

    [[nodiscard]] std::vector<std::string> make_rows(
        const loudness::LoudnessClippingAuditorReport& report, bool was_wave, bool was_media,
        std::string_view media_container, std::string_view media_codec,
        std::size_t media_packet_count) const {
        std::vector<std::string> rows;
        rows.reserve(22U + report.channels.size() * 2U);
        rows.push_back(std::string("Source interpretation: ") + (was_media ? "FFmpeg-decoded selected media audio" :
            was_wave ? "WAVE PCM/float" : "caller-described raw PCM"));
        if (was_media) {
            rows.push_back("Container: " + std::string(media_container));
            rows.push_back("Audio codec: " + std::string(media_codec));
            rows.push_back("Compressed packets read: " + std::to_string(media_packet_count));
            rows.push_back("Decode coverage: complete selected audio stream; partial decodes are discarded");
        }
        rows.push_back("Sample format: " + std::string(loudness::to_string(report.sample_format)));
        rows.push_back("Channel layout: " + std::string(loudness::to_string(report.channel_layout)));
        rows.push_back("Sample rate: " + std::to_string(report.sample_rate_hz) + " Hz");
        rows.push_back("Frames measured: " + std::to_string(report.frame_count));
        rows.push_back("Duration: " + std::to_string(report.duration_ms) + " ms");
        rows.push_back("Sample peak: " + number(report.sample_peak_dbfs) + " dBFS");
        rows.push_back("Four-phase true-peak estimate: " + number(report.true_peak_dbtp) + " dBTP");
        rows.push_back(std::string("192 kHz true-peak reference grid reached: ") +
                       (report.true_peak_192khz_grid_met ? "yes" : "no; 4× estimate uses this sample rate"));
        rows.push_back("Integrated loudness (ITU-R BS.1770-5): " + optional_number(report.integrated_loudness_lufs) + " LUFS");
        rows.push_back("Loudness variation (EBU Tech 3342 LRA): " + optional_number(report.loudness_range_lu) + " LU");
        rows.push_back("Non-LFE channel RMS spread: " + optional_number(report.channel_rms_spread_db) + " dB");
        rows.push_back(std::string("Clipping likely (signal-level indicator): ") + (report.clipping_likely ? "yes" : "no"));
        rows.push_back("Full-scale sample count: " + std::to_string(report.full_scale_sample_count));
        rows.push_back("Over-full-scale sample count: " + std::to_string(report.over_full_scale_sample_count));
        rows.push_back("Runs of ≥3 consecutive full-scale samples: " + std::to_string(report.full_scale_plateau_count));
        rows.push_back("Integrated loudness windows / covered frames: " +
            std::to_string(report.integrated_loudness_block_count) + " / " +
            std::to_string(report.integrated_loudness_covered_frames) + " of " +
            std::to_string(report.frame_count));
        rows.push_back("Integrated loudness trailing uncovered frames: " +
                       std::to_string(report.integrated_loudness_trailing_uncovered_frames));
        rows.push_back(std::string("Integrated loudness window coverage complete: ") +
                       (report.integrated_loudness_coverage_complete ? "yes" : "no"));
        rows.push_back("Loudness range windows / covered frames: " +
            std::to_string(report.loudness_range_block_count) + " / " +
            std::to_string(report.loudness_range_covered_frames) + " of " +
            std::to_string(report.frame_count));
        rows.push_back("Loudness range trailing uncovered frames: " +
                       std::to_string(report.loudness_range_trailing_uncovered_frames));
        rows.push_back(std::string("Loudness range window coverage complete: ") +
                       (report.loudness_range_coverage_complete ? "yes" : "no"));
        for (const auto& channel : report.channels) {
            const std::string prefix = "Channel " + std::string(channel.channel_name) + ": ";
            rows.push_back(prefix + "RMS " + number(channel.rms_dbfs) + " dBFS; sample peak " +
                number(channel.sample_peak_dbfs) + " dBFS; true peak " + number(channel.true_peak_dbtp) + " dBTP");
            rows.push_back(prefix + "full-scale samples " + std::to_string(channel.full_scale_sample_count) +
                "; over-full-scale samples " + std::to_string(channel.over_full_scale_sample_count) +
                "; full-scale plateaus " + std::to_string(channel.full_scale_plateau_count));
        }
        return rows;
    }

    [[nodiscard]] std::string make_summary(const loudness::LoudnessClippingAuditorReport& report,
                                           bool was_wave, bool was_media,
                                           std::string_view media_container,
                                           std::string_view media_codec) const {
        std::string text = was_media ? "Decoded and analyzed the selected local media audio stream (" +
            std::string(media_container) + ", " + std::string(media_codec) + ")." :
            was_wave ? "Analyzed a selected local WAVE file." :
                       "Analyzed caller-described raw PCM samples.";
        text.append("\nIntegrated loudness: ").append(optional_number(report.integrated_loudness_lufs));
        text.append(" LUFS   True peak: ").append(number(report.true_peak_dbtp)).append(" dBTP");
        text.append("\nLoudness range: ").append(optional_number(report.loudness_range_lu));
        text.append(" LU   Channel RMS spread: ").append(optional_number(report.channel_rms_spread_db));
        text.append(" dB\n");
        text.append(report.clipping_likely ? "Clipping is likely from sample-level indicators." :
                                           "No clipping-likely pattern was detected from sample-level indicators.");
        text.append(" This does not establish whether upstream analog or encoded audio clipped.");
        text.append("\nIntegrated loudness covered ")
            .append(std::to_string(report.integrated_loudness_covered_frames)).append(" of ")
            .append(std::to_string(report.frame_count)).append(" frames; range covered ")
            .append(std::to_string(report.loudness_range_covered_frames)).append(" frames.");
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
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completed->error) {
            report_.reset();
            rows_.clear();
            results_->clear();
            summary_->copy_label(("Analysis incomplete (" + nudglet::to_string(completed->error->code) +
                "): " + completed->error->message +
                "\nNo partial measurements are shown. The selected file was not changed.").c_str());
            set_status("No complete report was produced.");
            render_page();
            return;
        }
        if (!completed->report) {
            set_status("No measurement report was returned.");
            summary_->copy_label("No report is available.");
            return;
        }
        report_ = std::move(completed->report);
        rows_ = make_rows(*report_, completed->was_wave, completed->was_media,
                          completed->media_container, completed->media_codec,
                          completed->media_packet_count);
        page_index_ = 0U;
        summary_->copy_label(make_summary(*report_, completed->was_wave, completed->was_media,
                                          completed->media_container, completed->media_codec).c_str());
        render_page();
        set_status("Measurement complete. The selected audio file was only read; no audio or report file was written.");
    }

    void set_busy(bool busy) {
        busy_ = busy;
        browse_button_->activate();
        analyze_button_->activate();
        source_choice_->activate();
        layout_choice_->activate();
        update_source_controls();
        if (busy) {
            browse_button_->deactivate();
            analyze_button_->deactivate();
            source_choice_->deactivate();
            format_choice_->deactivate();
            layout_choice_->deactivate();
            sample_rate_input_->deactivate();
            previous_button_->deactivate();
            next_button_->deactivate();
            cancel_button_->activate();
        } else {
            cancel_button_->deactivate();
            update_page_controls();
        }
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Input* path_input_{};
    Fl_Choice* source_choice_{};
    Fl_Choice* format_choice_{};
    Fl_Choice* layout_choice_{};
    Fl_Input* sample_rate_input_{};
    Fl_Button* browse_button_{};
    Fl_Button* analyze_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_button_{};
    Fl_Button* next_button_{};
    Fl_Box* status_{};
    Fl_Box* summary_{};
    Fl_Box* note_{};
    Fl_Box* page_status_{};
    Fl_Hold_Browser* results_{};
    std::array<ActionContext, 5U> contexts_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    std::optional<loudness::LoudnessClippingAuditorReport> report_;
    std::vector<std::string> rows_;
    std::size_t page_index_{};
    bool busy_{};
};

LoudnessClippingAuditorWorkspace::LoudnessClippingAuditorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

LoudnessClippingAuditorWorkspace::~LoudnessClippingAuditorWorkspace() = default;

} // namespace nudglet::desktop
