// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <wchar.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "audio_gap_inspector_workspace.h"

#include "audio_gap_inspector_trim.h"
#include "nudglet/diagnostics/audio_gap_inspector.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <locale>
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

namespace audio = nudglet::diagnostics;

void set_active(Fl_Widget* widget, bool active) {
    if (active) {
        widget->activate();
    } else {
        widget->deactivate();
    }
}

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumSelectedPathBytes = 16U << 10U;
constexpr std::size_t kMaximumJsonReportBytes = 4U << 20U;
constexpr std::size_t kMaximumExportBytes = (32U << 20U) + (1U << 20U);
constexpr std::size_t kFindingsPerPage = 100U;
constexpr std::size_t kRepeatedGroupsPerPage = 100U;
constexpr std::size_t kMaximumReadChunk = 64U << 10U;

enum class Action {
    choose_audio,
    clear_audio,
    analyze,
    cancel,
    previous_findings,
    next_findings,
    previous_repeats,
    next_repeats,
    export_trim,
    export_report
};

enum class CompletionKind { load, analyze, export_trim, export_report };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    CompletionKind kind{CompletionKind::analyze};
    std::string status;
    std::filesystem::path path;
    std::string loaded_bytes;
    std::optional<audio::AudioGapInspectorReport> report;
    std::optional<nudglet::OperationError> error;
};

struct DisplayField {
    const char* label{};
    Fl_Input* input{};
};

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] std::string safe_display(std::string_view value) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 11U> hidden_sequences{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string output;
    output.reserve(value.size());
    for (std::size_t offset = 0U; offset < value.size();) {
        bool escaped = false;
        for (const auto& [sequence, replacement] : hidden_sequences) {
            if (offset + sequence.size() <= value.size() &&
                value.substr(offset, sequence.size()) == sequence) {
                output.append(replacement);
                offset += sequence.size();
                escaped = true;
                break;
            }
        }
        if (escaped) continue;
        const auto byte = static_cast<unsigned char>(value[offset]);
        if (byte < 0x20U || byte == 0x7fU) {
            output.append("\\x");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0fU]);
        } else {
            output.push_back(value[offset]);
        }
        ++offset;
    }
    return output;
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text,
                                     bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 34, text);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

void make_caption(int x, int y, int width, const char* text) {
    auto* caption = new Fl_Box(x, y, width, 19, text);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(11);
}

[[nodiscard]] std::optional<std::filesystem::path> choose_audio_path(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Open a local audio or media file");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("Audio and media\t*.{wav,wave,rf64,mp3,flac,m4a,m4b,aac,ogg,oga,opus,mp4,mov,mkv,webm,wma,aiff,aif,caf}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local audio file picker could not open.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string path_text(selected);
    if (path_text.size() > kMaximumSelectedPathBytes) {
        error = "The selected path exceeds the supported path limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(path_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a local file path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path> choose_output_path(bool report,
                                                                       std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title(report ? "Save the analysis report as a new JSON file"
                         : "Export a trimmed WAVE copy to a new file");
    chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
    chooser.options(0);
    chooser.filter(report ? "JSON report\t*.json\nAll files\t*"
                          : "WAVE audio\t*.{wav,wave}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local output file picker could not open.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string path_text(selected);
    if (path_text.size() > kMaximumSelectedPathBytes) {
        error = "The selected output path exceeds the supported path limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(path_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose an output path with a filename.";
            return std::nullopt;
        }
        if (path.extension().empty()) path += report ? ".json" : ".wav";
        return path;
    } catch (const std::exception&) {
        error = "The selected output path could not be represented as UTF-8.";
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

[[nodiscard]] std::variant<std::string, nudglet::OperationError> read_local_audio(
    const std::filesystem::path& path, std::size_t maximum_bytes, std::stop_token cancellation) {
    using nudglet::OperationError;
    using nudglet::OperationErrorCode;
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Audio loading was canceled."};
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
                              "Could not read the selected audio file size."};
    }
    if (file_size > maximum_bytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The selected audio file exceeds the configured byte limit."};
    }

    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return OperationError{OperationErrorCode::io_error,
                              "Could not open the selected audio file."};
    }
    std::string bytes;
    bytes.reserve(static_cast<std::size_t>(file_size));
    std::array<char, kMaximumReadChunk> chunk{};
    std::uintmax_t remaining = file_size;
    while (remaining > 0U) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Audio loading was canceled."};
        }
        const auto amount = static_cast<std::streamsize>(
            std::min<std::uintmax_t>(remaining, static_cast<std::uintmax_t>(chunk.size())));
        input.read(chunk.data(), amount);
        if (input.gcount() != amount) {
            return OperationError{OperationErrorCode::io_error,
                                  "The selected audio file changed or could not be read completely."};
        }
        bytes.append(chunk.data(), static_cast<std::size_t>(amount));
        remaining -= static_cast<std::uintmax_t>(amount);
    }
    char extra{};
    if (input.get(extra)) {
        return OperationError{OperationErrorCode::io_error,
                              "The selected audio file changed while it was being read."};
    }
    if (!input.eof() && input.fail()) {
        return OperationError{OperationErrorCode::io_error,
                              "Could not finish reading the selected audio file."};
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Audio loading was canceled."};
    }
    return bytes;
}

[[nodiscard]] bool parse_unsigned(std::string_view text, std::uint64_t& value) {
    if (text.empty()) return false;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size();
}

[[nodiscard]] bool parse_decimal(std::string_view text, double& value) {
    if (text.empty()) return false;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value,
                                        std::chars_format::general);
    return parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() &&
           std::isfinite(value);
}

[[nodiscard]] std::string input_text(const Fl_Input* input) {
    const char* value = input == nullptr ? nullptr : input->value();
    return value == nullptr ? std::string{} : std::string(value);
}

[[nodiscard]] std::optional<std::size_t> parse_input_limit_mib(const Fl_Input* input,
                                                                std::string& error) {
    std::uint64_t mib{};
    if (!parse_unsigned(input_text(input), mib) || mib == 0U || mib > 32U) {
        error = "Maximum source size must be a whole number from 1 to 32 MiB.";
        return std::nullopt;
    }
    return static_cast<std::size_t>(mib) << 20U;
}

[[nodiscard]] std::optional<audio::AudioGapInspectorOptions> parse_options(
    const std::array<Fl_Input*, 13U>& inputs, const Fl_Check_Button* trim_checkbox,
    std::string& error) {
    audio::AudioGapInspectorOptions options;
    const auto input_limit = parse_input_limit_mib(inputs[0], error);
    if (!input_limit) return std::nullopt;
    options.maximum_input_bytes = *input_limit;

    std::uint64_t integer{};
    if (!parse_unsigned(input_text(inputs[1]), integer) || integer < 1U || integer > 1'000U) {
        error = "Analysis window must be a whole number from 1 to 1000 milliseconds.";
        return std::nullopt;
    }
    options.analysis_window_ms = static_cast<std::uint32_t>(integer);

    if (!parse_decimal(input_text(inputs[2]), options.silence_threshold_dbfs) ||
        options.silence_threshold_dbfs < -120.0 || options.silence_threshold_dbfs > 0.0) {
        error = "Silence threshold must be between -120 and 0 dBFS.";
        return std::nullopt;
    }
    if (!parse_decimal(input_text(inputs[3]), options.low_volume_threshold_dbfs) ||
        options.low_volume_threshold_dbfs <= options.silence_threshold_dbfs ||
        options.low_volume_threshold_dbfs > 0.0) {
        error = "Low-volume threshold must be above the silence threshold and at most 0 dBFS.";
        return std::nullopt;
    }
    if (!parse_decimal(input_text(inputs[4]), options.abrupt_transition_db) ||
        options.abrupt_transition_db <= 0.0 || options.abrupt_transition_db > 120.0) {
        error = "Abrupt transition must be greater than 0 and at most 120 dB.";
        return std::nullopt;
    }

    const std::array<std::size_t, 3U> duration_fields{5U, 6U, 7U};
    std::array<std::uint64_t, 3U> durations{};
    for (std::size_t index = 0U; index < duration_fields.size(); ++index) {
        if (!parse_unsigned(input_text(inputs[duration_fields[index]]), durations[index]) ||
            durations[index] > 24ULL * 60ULL * 60ULL * 1'000ULL) {
            error = "Minimum region durations must be whole milliseconds from 0 to 24 hours.";
            return std::nullopt;
        }
    }
    options.minimum_silence_ms = durations[0];
    options.minimum_gap_ms = durations[1];
    options.minimum_low_volume_ms = durations[2];

    if (!parse_unsigned(input_text(inputs[8]), integer) || integer < 1U || integer > 60'000U) {
        error = "Repeated segment length must be a whole number from 1 to 60000 milliseconds.";
        return std::nullopt;
    }
    options.repeated_segment_ms = static_cast<std::uint32_t>(integer);
    if (!parse_unsigned(input_text(inputs[9]), integer) || integer < options.repeated_segment_ms ||
        integer > 60'000U) {
        error = "Repeated-segment hop must be at least the segment length and at most 60000 milliseconds.";
        return std::nullopt;
    }
    options.repeated_segment_hop_ms = static_cast<std::uint32_t>(integer);

    if (!parse_unsigned(input_text(inputs[10]), integer) || integer < 1U || integer > 10'000U) {
        error = "Maximum findings must be a whole number from 1 to 10000.";
        return std::nullopt;
    }
    options.maximum_findings = static_cast<std::size_t>(integer);
    if (!parse_unsigned(input_text(inputs[11]), integer) || integer < 1U || integer > 4'096U) {
        error = "Maximum repeat candidates must be a whole number from 1 to 4096.";
        return std::nullopt;
    }
    options.maximum_repeat_candidates = static_cast<std::size_t>(integer);
    if (!parse_unsigned(input_text(inputs[12]), integer) || integer < 1U || integer > 4'096U) {
        error = "Maximum repeated groups must be a whole number from 1 to 4096.";
        return std::nullopt;
    }
    options.maximum_repeat_groups = static_cast<std::size_t>(integer);
    options.include_trim_preview = trim_checkbox->value() != 0;
    return options;
}

[[nodiscard]] bool write_new_local_file(const std::filesystem::path& output_path,
                                        std::string_view bytes, std::stop_token cancellation,
                                        std::string& error) {
    if (bytes.size() > kMaximumExportBytes) {
        error = "The generated output exceeds the workspace export limit.";
        return false;
    }
    if (is_network_path(output_path)) {
        error = "Network paths are not used for exports by this workspace.";
        return false;
    }
#if defined(_WIN32)
    const int descriptor = _wopen(output_path.c_str(), _O_WRONLY | _O_CREAT | _O_EXCL | _O_BINARY,
                                  _S_IREAD | _S_IWRITE);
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
        const auto amount = std::min(kMaximumReadChunk, bytes.size() - position);
        const int written = _write(descriptor, bytes.data() + position,
                                   static_cast<unsigned int>(amount));
        if (written <= 0) {
            error = "Could not write the complete output file.";
            succeeded = false;
            break;
        }
        position += static_cast<std::size_t>(written);
    }
    if (succeeded && cancellation.stop_requested()) {
        error = "Export was canceled; the incomplete new file will be removed.";
        succeeded = false;
    }
    if (succeeded && _commit(descriptor) != 0) {
        error = "Could not flush the new output file to disk.";
        succeeded = false;
    }
    if (_close(descriptor) != 0 && succeeded) {
        error = "Could not close the new output file cleanly.";
        succeeded = false;
    }
    if (!succeeded) (void)_wunlink(output_path.c_str());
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
        const auto amount = std::min(kMaximumReadChunk, bytes.size() - position);
        const auto written = ::write(descriptor, bytes.data() + position, amount);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            error = "Could not write the complete output file.";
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
        error = "Could not flush the new output file to disk.";
        succeeded = false;
    }
    if (::close(descriptor) != 0 && succeeded) {
        error = "Could not close the new output file cleanly.";
        succeeded = false;
    }
    if (!succeeded) (void)::unlink(output_path.c_str());
    return succeeded;
#endif
}

void append_json_string(std::ostringstream& output, std::string_view value) {
    output.put('"');
    static constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char byte : value) {
        switch (byte) {
        case '"': output << "\\\""; break;
        case '\\': output << "\\\\"; break;
        case '\b': output << "\\b"; break;
        case '\f': output << "\\f"; break;
        case '\n': output << "\\n"; break;
        case '\r': output << "\\r"; break;
        case '\t': output << "\\t"; break;
        default:
            if (byte < 0x20U) {
                output << "\\u00" << hex[byte >> 4U] << hex[byte & 0x0fU];
            } else {
                output.put(static_cast<char>(byte));
            }
        }
    }
    output.put('"');
}

[[nodiscard]] std::string make_report_json(const audio::AudioGapInspectorReport& report) {
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output.precision(8);
    output << "{\n  \"container\": ";
    append_json_string(output, report.container_format);
    output << ",\n  \"source_codec\": ";
    append_json_string(output, report.source_codec);
    output << ",\n  \"decoded_from_media\": " << (report.decoded_from_media ? "true" : "false")
           << ",\n  \"trim_output_supported\": " << (report.trim_output_supported ? "true" : "false");
    output << ",\n  \"sample_encoding\": ";
    append_json_string(output, audio::to_string(report.sample_encoding));
    output << ",\n  \"bits_per_sample\": " << report.bits_per_sample
           << ",\n  \"channels\": " << report.channels
           << ",\n  \"sample_rate_hz\": " << report.sample_rate_hz
           << ",\n  \"frame_count\": " << report.frame_count
           << ",\n  \"duration_ms\": " << report.duration_ms
           << ",\n  \"input_bytes\": " << report.input_bytes
           << ",\n  \"sample_data_bytes\": " << report.sample_data_bytes
           << ",\n  \"overall_rms_dbfs\": " << report.overall_rms_dbfs
           << ",\n  \"overall_peak_dbfs\": " << report.overall_peak_dbfs
           << ",\n  \"findings_truncated\": " << (report.findings_truncated ? "true" : "false")
           << ",\n  \"repeated_scan_truncated\": "
           << (report.repeated_scan_truncated ? "true" : "false")
           << ",\n  \"findings\": [";
    for (std::size_t index = 0U; index < report.findings.size(); ++index) {
        const auto& finding = report.findings[index];
        output << (index == 0U ? "\n" : ",\n") << "    {\"kind\": ";
        append_json_string(output, audio::to_string(finding.kind));
        output << ", \"start_frame\": " << finding.start_frame
               << ", \"end_frame\": " << finding.end_frame
               << ", \"start_ms\": " << finding.start_ms
               << ", \"end_ms\": " << finding.end_ms
               << ", \"rms_dbfs\": " << finding.rms_dbfs
               << ", \"peak_dbfs\": " << finding.peak_dbfs
               << ", \"long_silence\": " << (finding.long_silence ? "true" : "false")
               << ", \"unexpected_gap\": " << (finding.unexpected_gap ? "true" : "false")
               << ", \"level_change_db\": " << finding.level_change_db << "}";
    }
    if (!report.findings.empty()) output << '\n' << "  ";
    output << "],\n  \"repeated_segments\": [";
    for (std::size_t group_index = 0U; group_index < report.repeated_segments.size(); ++group_index) {
        const auto& group = report.repeated_segments[group_index];
        output << (group_index == 0U ? "\n" : ",\n") << "    {\"frame_count\": "
               << group.frame_count << ", \"duration_ms\": " << group.duration_ms
               << ", \"occurrences\": [";
        for (std::size_t position_index = 0U; position_index < group.occurrences.size(); ++position_index) {
            const auto& position = group.occurrences[position_index];
            output << (position_index == 0U ? "" : ", ") << "{\"start_frame\": "
                   << position.start_frame << ", \"start_ms\": " << position.start_ms << "}";
        }
        output << "]}";
    }
    if (!report.repeated_segments.empty()) output << '\n' << "  ";
    output << "],\n  \"trim_preview\": ";
    if (report.trim_preview) {
        const auto& trim = *report.trim_preview;
        output << "{\"retained_start_frame\": " << trim.retained_start_frame
               << ", \"retained_end_frame\": " << trim.retained_end_frame
               << ", \"retained_start_ms\": " << trim.retained_start_ms
               << ", \"retained_end_ms\": " << trim.retained_end_ms
               << ", \"leading_frames_suggested_for_trim\": "
               << trim.leading_frames_suggested_for_trim
               << ", \"trailing_frames_suggested_for_trim\": "
               << trim.trailing_frames_suggested_for_trim << "}";
    } else {
        output << "null";
    }
    output << "\n}\n";
    return output.str();
}

[[nodiscard]] std::string describe_report(const audio::AudioGapInspectorReport& report,
                                          std::string_view source_path) {
    std::ostringstream output;
    output << "Source: " << safe_display(source_path)
           << "\nContainer: " << report.container_format
           << (report.decoded_from_media ? " (decoded locally by FFmpeg)" : "")
           << (report.source_codec.empty() ? "" : "\nSource codec: " + report.source_codec)
           << "\nEncoding: " << audio::to_string(report.sample_encoding) << ", "
           << report.bits_per_sample << " bits, " << report.channels << " channel(s)"
           << "\nSample rate: " << report.sample_rate_hz << " Hz"
           << "\nDuration: " << report.duration_ms << " ms (" << report.frame_count << " frames)"
           << "\nInput: " << report.input_bytes << " bytes; sample data: " << report.sample_data_bytes
           << " bytes\nOverall RMS: " << report.overall_rms_dbfs << " dBFS; peak: "
           << report.overall_peak_dbfs << " dBFS"
           << "\nTimeline findings: " << report.findings.size()
           << (report.findings_truncated ? " (limit reached; more findings omitted)" : "")
           << "\nRepeated segment groups: " << report.repeated_segments.size()
           << (report.repeated_scan_truncated ? " (scan was bounded and truncated)" : "");
    if (report.trim_preview) {
        const auto& trim = *report.trim_preview;
        output << "\n\nTrim suggestion preview: retain " << trim.retained_start_ms << "–"
               << trim.retained_end_ms << " ms (" << trim.retained_start_frame << "–"
               << trim.retained_end_frame << " frames); leading trim suggestion "
               << trim.leading_frames_suggested_for_trim << " frames; trailing suggestion "
               << trim.trailing_frames_suggested_for_trim << " frames. No audio has been changed.";
    } else {
        output << "\n\nNo trim preview is available. No audio has been changed.";
    }
    if (!report.trim_output_supported) {
        output << " Trimmed WAVE export is unavailable for this source. Only validated native WAVE layouts are copied; no format conversion or re-encoding is performed.";
    }
    output << "\n\nAnalysis is local. PCM-like RIFF/RIFX/RF64 and extensible WAVE are parsed directly; "
              "repeated format chunks must match, RIFF/RIFX data chunks must be frame-aligned, and RF64 export supports one ds64-described data chunk. "
              "other media uses the linked bounded FFmpeg decoder. Codec support depends on this build.";
    return output.str();
}

[[nodiscard]] std::string finding_label(const audio::AudioRegionFinding& finding) {
    std::ostringstream output;
    output << finding.start_ms << "–" << finding.end_ms << " ms | "
           << audio::to_string(finding.kind);
    if (finding.long_silence) output << " | long silence";
    if (finding.unexpected_gap) output << " | unexpected gap";
    output << " | RMS " << finding.rms_dbfs << " dBFS | peak " << finding.peak_dbfs << " dBFS";
    if (finding.kind == audio::AudioRegionKind::abrupt_transition) {
        output << " | change " << finding.level_change_db << " dB";
    }
    return output.str();
}

[[nodiscard]] std::string repeated_label(const audio::AudioRepeatedSegmentGroup& group) {
    std::ostringstream output;
    output << group.duration_ms << " ms repeated segment | " << group.frame_count << " frames | "
           << group.occurrences.size() << " occurrence(s): ";
    const std::size_t listed = std::min<std::size_t>(group.occurrences.size(), 4U);
    for (std::size_t index = 0U; index < listed; ++index) {
        if (index != 0U) output << ", ";
        output << group.occurrences[index].start_ms << " ms";
    }
    if (group.occurrences.size() > listed) output << ", …";
    return output.str();
}

} // namespace

class AudioGapInspectorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) {
        build_page();
    }

    ~Impl() {
        if (polling_) Fl::remove_timeout(poll_callback, this);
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
    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_completion();
        if (self->busy_) {
            Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
        } else {
            self->polling_ = false;
        }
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
        const int left = x + 18;
        const int full = std::max(120, width - 36);
        const int field_gap = 8;
        const int field_width = std::max(72, (full - 6 * field_gap) / 7);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Audio Silence & Gap Inspector");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 28, full, 45,
            "Review silence, low-volume regions, abrupt level transitions, repeated sample segments, and a trim preview. PCM-like RIFF, RIFX, RF64, and extensible WAVE variants are parsed directly; other selected media is decoded locally through the bounded FFmpeg audio decoder. The source is never changed.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        choose_button_ = make_button(left, y + 78, 170, "Open audio file...", true);
        clear_button_ = make_button(left + 178, y + 78, 100, "Clear");
        source_label_ = new Fl_Box(left + 288, y + 78, std::max(100, full - 288), 34,
                                   "No local audio or media file selected (maximum 32 MiB).");
        source_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        source_label_->labelsize(11);

        constexpr std::array<const char*, 7U> first_row_labels{{
            "Max source (MiB)", "Window (ms)", "Silence (dBFS)", "Low volume (dBFS)",
            "Abrupt change (dB)", "Min silence (ms)", "Min gap (ms)"}};
        constexpr std::array<const char*, 6U> second_row_labels{{
            "Min low volume (ms)", "Repeat length (ms)", "Repeat hop (ms)",
            "Max findings", "Max repeat candidates", "Max repeat groups"}};
        constexpr std::array<const char*, 13U> defaults{{
            "32", "20", "-55", "-35", "18", "250", "500", "500", "1000", "1000",
            "1000", "4096", "1000"}};
        for (std::size_t index = 0U; index < 7U; ++index) {
            const int field_x = left + static_cast<int>(index) * (field_width + field_gap);
            make_caption(field_x, y + 114, field_width, first_row_labels[index]);
            option_inputs_[index] = new Fl_Input(field_x, y + 133, field_width, 29);
            option_inputs_[index]->value(defaults[index]);
            option_inputs_[index]->maximum_size(20);
            option_inputs_[index]->textsize(12);
        }
        for (std::size_t index = 0U; index < second_row_labels.size(); ++index) {
            const int field_x = left + static_cast<int>(index) * (field_width + field_gap);
            make_caption(field_x, y + 169, field_width, second_row_labels[index]);
            option_inputs_[index + 7U] = new Fl_Input(field_x, y + 188, field_width, 29);
            option_inputs_[index + 7U]->value(defaults[index + 7U]);
            option_inputs_[index + 7U]->maximum_size(20);
            option_inputs_[index + 7U]->textsize(12);
        }
        const int trim_x = left + 6 * (field_width + field_gap);
        trim_checkbox_ = new Fl_Check_Button(trim_x, y + 188, field_width, 29,
                                             "Include trim preview");
        trim_checkbox_->value(1);
        trim_checkbox_->labelsize(11);
        trim_checkbox_->down_box(FL_DOWN_BOX);

        analyze_button_ = make_button(left, y + 226, 154, "Analyze audio", true);
        cancel_button_ = make_button(left + 162, y + 226, 94, "Cancel");
        export_trim_button_ = make_button(left + 264, y + 226, 182, "Export trim to new WAV...");
        export_report_button_ = make_button(left + 454, y + 226, 163, "Save report JSON...");
        status_ = new Fl_Box(left + 626, y + 226, std::max(100, full - 626), 34,
                             "Ready. Choose a file to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        summary_ = new Fl_Multiline_Input(left, y + 267, full, 88, "Analysis summary and trim preview");
        summary_->align(FL_ALIGN_LEFT | FL_ALIGN_TOP | FL_ALIGN_INSIDE);
        summary_->readonly(1);
        summary_->textsize(11);
        summary_->value("No analysis has been run. Files are processed locally; no media is uploaded or changed.");

        const int column_gap = 14;
        const int findings_width = (full * 3) / 5;
        const int repeats_x = left + findings_width + column_gap;
        const int repeats_width = std::max(100, full - findings_width - column_gap);
        make_caption(left, y + 362, findings_width, "Timeline findings (paged; all stored findings can be reviewed)");
        make_caption(repeats_x, y + 362, repeats_width,
                     "Repeated sample segments (byte-identical; no removal suggested)");
        const int browser_y = y + 382;
        const int controls_y = y + std::max(495, height - 88);
        const int browser_height = std::max(78, controls_y - browser_y - 8);
        findings_browser_ = new Fl_Browser(left, browser_y, findings_width, browser_height);
        findings_browser_->textsize(11);
        repeats_browser_ = new Fl_Browser(repeats_x, browser_y, repeats_width, browser_height);
        repeats_browser_->textsize(11);

        findings_previous_ = make_button(left, controls_y, 82, "Previous");
        findings_next_ = make_button(left + 88, controls_y, 82, "Next");
        findings_page_label_ = new Fl_Box(left + 178, controls_y, findings_width - 178, 30,
                                           "Page 0 of 0");
        findings_page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        findings_page_label_->labelsize(11);
        repeats_previous_ = make_button(repeats_x, controls_y, 82, "Previous");
        repeats_next_ = make_button(repeats_x + 88, controls_y, 82, "Next");
        repeats_page_label_ = new Fl_Box(repeats_x + 178, controls_y, repeats_width - 178, 30,
                                         "Page 0 of 0");
        repeats_page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        repeats_page_label_->labelsize(11);

        bind(choose_button_, Action::choose_audio, 0U);
        bind(clear_button_, Action::clear_audio, 1U);
        bind(analyze_button_, Action::analyze, 2U);
        bind(cancel_button_, Action::cancel, 3U);
        bind(findings_previous_, Action::previous_findings, 4U);
        bind(findings_next_, Action::next_findings, 5U);
        bind(repeats_previous_, Action::previous_repeats, 6U);
        bind(repeats_next_, Action::next_repeats, 7U);
        bind(export_trim_button_, Action::export_trim, 8U);
        bind(export_report_button_, Action::export_report, 9U);
        page_->end();
        parent_tabs_->end();
        update_controls();
    }

    void set_status(std::string_view message) {
        const std::string safe = safe_display(message);
        status_->copy_label(safe.c_str());
    }

    void update_controls() {
        const bool has_source = !source_bytes_.empty();
        const bool has_report = report_.has_value();
        const bool has_trim = has_report && report_->trim_preview.has_value() && report_->trim_output_supported;
        set_active(choose_button_, (busy_ ? 0 : 1) != 0);
        set_active(clear_button_, (!busy_ && has_source ? 1 : 0) != 0);
        for (auto* input : option_inputs_) set_active(input, (busy_ ? 0 : 1) != 0);
        set_active(trim_checkbox_, (busy_ ? 0 : 1) != 0);
        set_active(analyze_button_, (!busy_ && has_source ? 1 : 0) != 0);
        set_active(cancel_button_, (busy_ ? 1 : 0) != 0);
        set_active(export_trim_button_, (!busy_ && has_trim ? 1 : 0) != 0);
        set_active(export_report_button_, (!busy_ && has_report ? 1 : 0) != 0);
        set_active(findings_previous_, (!busy_ && findings_page_ > 0U ? 1 : 0) != 0);
        set_active(findings_next_, (!busy_ && has_report &&
            (findings_page_ + 1U) * kFindingsPerPage < report_->findings.size() ? 1 : 0) != 0);
        set_active(repeats_previous_, (!busy_ && repeats_page_ > 0U ? 1 : 0) != 0);
        set_active(repeats_next_, (!busy_ && has_report &&
            (repeats_page_ + 1U) * kRepeatedGroupsPerPage < report_->repeated_segments.size() ? 1 : 0) != 0);
    }

    using Job = std::function<Completion(std::stop_token)>;

    void launch(Job job, std::string status) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        busy_ = true;
        update_controls();
        set_status(status);
        try {
            worker_ = std::jthread([this, job = std::move(job)](std::stop_token cancellation) mutable {
                Completion result;
                try {
                    result = job(cancellation);
                } catch (...) {
                    result.status = "The bounded local operation stopped after a processing error.";
                    result.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "The local audio operation could not be completed."};
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(result);
            });
            polling_ = true;
            Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
        } catch (const std::exception&) {
            busy_ = false;
            polling_ = false;
            update_controls();
            set_status("The local audio operation worker could not be started.");
        }
    }

    void poll_completion() {
        std::optional<Completion> result;
        {
            std::lock_guard lock(completion_mutex_);
            if (completion_) {
                result = std::move(completion_);
                completion_.reset();
            }
        }
        if (!result) return;
        if (worker_.joinable()) worker_.join();
        busy_ = false;
        if (result->error) {
            set_status(result->error->message);
        } else {
            set_status(result->status);
            apply_success(std::move(*result));
        }
        update_controls();
    }

    void apply_success(Completion result) {
        switch (result.kind) {
        case CompletionKind::load:
            source_bytes_ = std::move(result.loaded_bytes);
            source_path_ = std::move(result.path);
            report_.reset();
            findings_page_ = 0U;
            repeats_page_ = 0U;
            source_label_->copy_label(safe_display(path_to_utf8(source_path_)).c_str());
            summary_->value("File loaded for local review. Choose Analyze audio to inspect supported sample data.");
            findings_browser_->clear();
            repeats_browser_->clear();
            render_pages();
            break;
        case CompletionKind::analyze:
            if (result.report) {
                report_ = std::move(result.report);
                findings_page_ = 0U;
                repeats_page_ = 0U;
                const auto summary = describe_report(*report_, path_to_utf8(source_path_));
                summary_->value(summary.c_str());
                render_pages();
            }
            break;
        case CompletionKind::export_trim:
        case CompletionKind::export_report:
            break;
        }
    }

    void render_pages() {
        findings_browser_->clear();
        repeats_browser_->clear();
        const std::size_t finding_count = report_ ? report_->findings.size() : 0U;
        const std::size_t finding_pages = (finding_count + kFindingsPerPage - 1U) / kFindingsPerPage;
        const std::size_t finding_begin = findings_page_ * kFindingsPerPage;
        const std::size_t finding_end = std::min(finding_count, finding_begin + kFindingsPerPage);
        for (std::size_t index = finding_begin; index < finding_end; ++index) {
            const auto label = finding_label(report_->findings[index]);
            findings_browser_->add(label.c_str());
        }
        if (finding_count == 0U) findings_browser_->add(report_ ? "No timeline findings." : "No analysis yet.");
        findings_page_label_->copy_label(("Page " + std::to_string(finding_pages == 0U ? 0U : findings_page_ + 1U) +
                                          " of " + std::to_string(finding_pages)).c_str());

        const std::size_t repeat_count = report_ ? report_->repeated_segments.size() : 0U;
        const std::size_t repeat_pages = (repeat_count + kRepeatedGroupsPerPage - 1U) / kRepeatedGroupsPerPage;
        const std::size_t repeat_begin = repeats_page_ * kRepeatedGroupsPerPage;
        const std::size_t repeat_end = std::min(repeat_count, repeat_begin + kRepeatedGroupsPerPage);
        for (std::size_t index = repeat_begin; index < repeat_end; ++index) {
            const auto label = repeated_label(report_->repeated_segments[index]);
            repeats_browser_->add(label.c_str());
        }
        if (repeat_count == 0U) repeats_browser_->add(report_ ? "No repeated sample segments." : "No analysis yet.");
        repeats_page_label_->copy_label(("Page " + std::to_string(repeat_pages == 0U ? 0U : repeats_page_ + 1U) +
                                         " of " + std::to_string(repeat_pages)).c_str());
        update_controls();
    }

    void handle_action(Action action) {
        if (action == Action::previous_findings) {
            if (findings_page_ > 0U) --findings_page_;
            render_pages();
            return;
        }
        if (action == Action::next_findings) {
            if (report_ && (findings_page_ + 1U) * kFindingsPerPage < report_->findings.size()) {
                ++findings_page_;
            }
            render_pages();
            return;
        }
        if (action == Action::previous_repeats) {
            if (repeats_page_ > 0U) --repeats_page_;
            render_pages();
            return;
        }
        if (action == Action::next_repeats) {
            if (report_ && (repeats_page_ + 1U) * kRepeatedGroupsPerPage < report_->repeated_segments.size()) {
                ++repeats_page_;
            }
            render_pages();
            return;
        }
        if (action == Action::cancel) {
            if (busy_ && worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested. The current bounded local operation is stopping...");
            }
            return;
        }
        if (busy_) return;

        switch (action) {
        case Action::choose_audio:
            begin_load();
            return;
        case Action::clear_audio:
            source_bytes_.clear();
            source_path_.clear();
            report_.reset();
            findings_page_ = 0U;
            repeats_page_ = 0U;
            source_label_->copy_label("No local audio or media file selected (maximum 32 MiB).");
            summary_->value("No analysis has been run. Files are processed locally; no media is uploaded or changed.");
            render_pages();
            set_status("Audio selection cleared.");
            return;
        case Action::analyze:
            begin_analysis();
            return;
        case Action::export_trim:
            begin_trim_export();
            return;
        case Action::export_report:
            begin_report_export();
            return;
        case Action::previous_findings:
        case Action::next_findings:
        case Action::previous_repeats:
        case Action::next_repeats:
        case Action::cancel:
            return;
        }
    }

    void begin_load() {
        std::string error;
        const auto maximum = parse_input_limit_mib(option_inputs_[0], error);
        if (!maximum) {
            set_status(error);
            return;
        }
        const auto path = choose_audio_path(error);
        if (!path) {
            if (!error.empty()) set_status(error);
            return;
        }
        launch([path = *path, maximum = *maximum](std::stop_token cancellation) {
            Completion completion;
            completion.kind = CompletionKind::load;
            completion.path = path;
            const auto loaded = read_local_audio(path, maximum, cancellation);
            if (const auto* failure = std::get_if<nudglet::OperationError>(&loaded)) {
                completion.error = *failure;
                return completion;
            }
            completion.loaded_bytes = std::get<std::string>(loaded);
            completion.status = "Audio file loaded. Analyze to review the local findings.";
            return completion;
        }, "Reading the selected local audio file...");
    }

    void begin_analysis() {
        if (source_bytes_.empty()) {
            set_status("Choose a non-empty local audio or media file first.");
            return;
        }
        std::string error;
        auto options = parse_options(option_inputs_, trim_checkbox_, error);
        if (!options) {
            set_status(error);
            return;
        }
        if (source_bytes_.size() > options->maximum_input_bytes) {
            set_status("This loaded file exceeds the currently configured maximum source size.");
            return;
        }
        report_.reset();
        findings_page_ = 0U;
        repeats_page_ = 0U;
        summary_->value("Analysis is running. You can cancel; no output is written during analysis.");
        render_pages();
        launch([this, options = *options](std::stop_token cancellation) {
            Completion completion;
            completion.kind = CompletionKind::analyze;
            const auto result = audio::inspect_audio_gaps(source_bytes_, options, cancellation);
            if (const auto* failure = std::get_if<nudglet::OperationError>(&result)) {
                completion.error = *failure;
                return completion;
            }
            completion.report = std::get<audio::AudioGapInspectorReport>(result);
            completion.status = "Analysis complete. Review the bounded findings pages and trim preview.";
            return completion;
        }, "Analyzing selected audio locally...");
    }

    void begin_trim_export() {
        if (!report_ || !report_->trim_preview || !report_->trim_output_supported) {
            set_status("A safe new WAVE trim requires a validated PCM or IEEE-float WAVE preview. Conflicting format chunks, unaligned RIFF/RIFX data chunks, and RF64 files with multiple data chunks are not exported.");
            return;
        }
        std::string error;
        const auto path = choose_output_path(false, error);
        if (!path) {
            if (!error.empty()) set_status(error);
            return;
        }
        launch([this, path = *path](std::stop_token cancellation) {
            Completion completion;
            completion.kind = CompletionKind::export_trim;
            completion.path = path;
            const auto trimmed = make_audio_gap_trimmed_wave(source_bytes_, *report_);
            if (const auto* failure = std::get_if<nudglet::OperationError>(&trimmed)) {
                completion.error = *failure;
                return completion;
            }
            std::string error;
            const auto& bytes = std::get<std::string>(trimmed);
            if (!write_new_local_file(path, bytes, cancellation, error)) {
                completion.error = nudglet::OperationError{
                    cancellation.stop_requested() ? nudglet::OperationErrorCode::cancelled
                                                  : nudglet::OperationErrorCode::io_error,
                    std::move(error)};
                return completion;
            }
            completion.status = "Trimmed WAVE copy exported to a new file: " + path_to_utf8(path);
            return completion;
        }, "Preparing and writing the reviewed trim to a new local file...");
    }

    void begin_report_export() {
        if (!report_) {
            set_status("Run an analysis before saving its report.");
            return;
        }
        std::string error;
        const auto path = choose_output_path(true, error);
        if (!path) {
            if (!error.empty()) set_status(error);
            return;
        }
        launch([this, path = *path](std::stop_token cancellation) {
            Completion completion;
            completion.kind = CompletionKind::export_report;
            completion.path = path;
            const std::string json = make_report_json(*report_);
            if (json.size() > kMaximumJsonReportBytes) {
                completion.error = nudglet::OperationError{
                    nudglet::OperationErrorCode::unsupported,
                    "The structured report exceeds its bounded export limit."};
                return completion;
            }
            std::string error;
            if (!write_new_local_file(path, json, cancellation, error)) {
                completion.error = nudglet::OperationError{
                    cancellation.stop_requested() ? nudglet::OperationErrorCode::cancelled
                                                  : nudglet::OperationErrorCode::io_error,
                    std::move(error)};
                return completion;
            }
            completion.status = "Analysis report saved as a new JSON file: " + path_to_utf8(path);
            return completion;
        }, "Saving the analysis report to a new local file...");
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* choose_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* analyze_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* findings_previous_{};
    Fl_Button* findings_next_{};
    Fl_Button* repeats_previous_{};
    Fl_Button* repeats_next_{};
    Fl_Button* export_trim_button_{};
    Fl_Button* export_report_button_{};
    Fl_Check_Button* trim_checkbox_{};
    Fl_Box* source_label_{};
    Fl_Box* status_{};
    Fl_Box* findings_page_label_{};
    Fl_Box* repeats_page_label_{};
    Fl_Multiline_Input* summary_{};
    Fl_Browser* findings_browser_{};
    Fl_Browser* repeats_browser_{};
    std::array<Fl_Input*, 13U> option_inputs_{};
    std::array<ActionContext, 10U> contexts_{};
    std::filesystem::path source_path_;
    std::string source_bytes_;
    std::optional<audio::AudioGapInspectorReport> report_;
    std::size_t findings_page_{};
    std::size_t repeats_page_{};
    std::jthread worker_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
    bool polling_{};
};

AudioGapInspectorWorkspace::AudioGapInspectorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

AudioGapInspectorWorkspace::~AudioGapInspectorWorkspace() = default;

} // namespace nudglet::desktop
