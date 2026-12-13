// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/subtitle_repair.h"

#include <unicode/ucnv.h>
#include <unicode/ucnv_err.h>
#include <unicode/ustring.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

struct DecodedText {
    std::string utf8;
    SubtitleEncoding encoding{SubtitleEncoding::utf8};
};

struct ParsedTime {
    std::int64_t milliseconds{};
    std::string normalized;
};

struct TimeRange {
    ParsedTime start;
    ParsedTime end;
};

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] bool starts_with_bytes(std::string_view bytes, std::string_view prefix) noexcept {
    return bytes.size() >= prefix.size() && bytes.substr(0U, prefix.size()) == prefix;
}

[[nodiscard]] const char* converter_name(SubtitleEncoding encoding) noexcept {
    switch (encoding) {
    case SubtitleEncoding::automatic:
        return "UTF-8";
    case SubtitleEncoding::utf8:
        return "UTF-8";
    case SubtitleEncoding::utf16_little_endian:
        return "UTF-16LE";
    case SubtitleEncoding::utf16_big_endian:
        return "UTF-16BE";
    case SubtitleEncoding::windows_1252:
        return "windows-1252";
    case SubtitleEncoding::iso_8859_1:
        return "ISO-8859-1";
    }
    return "UTF-8";
}

[[nodiscard]] OperationResult<DecodedText> decode_text(std::string_view bytes, SubtitleEncoding requested) {
    SubtitleEncoding encoding = requested;
    std::size_t offset = 0U;
    if (starts_with_bytes(bytes, "\xEF\xBB\xBF")) {
        if (requested != SubtitleEncoding::automatic && requested != SubtitleEncoding::utf8) {
            return error(OperationErrorCode::invalid_input, "The UTF-8 byte-order mark conflicts with the selected encoding.");
        }
        encoding = SubtitleEncoding::utf8;
        offset = 3U;
    } else if (starts_with_bytes(bytes, "\xFF\xFE")) {
        if (requested != SubtitleEncoding::automatic && requested != SubtitleEncoding::utf16_little_endian) {
            return error(OperationErrorCode::invalid_input, "The UTF-16LE byte-order mark conflicts with the selected encoding.");
        }
        encoding = SubtitleEncoding::utf16_little_endian;
        offset = 2U;
    } else if (starts_with_bytes(bytes, "\xFE\xFF")) {
        if (requested != SubtitleEncoding::automatic && requested != SubtitleEncoding::utf16_big_endian) {
            return error(OperationErrorCode::invalid_input, "The UTF-16BE byte-order mark conflicts with the selected encoding.");
        }
        encoding = SubtitleEncoding::utf16_big_endian;
        offset = 2U;
    } else if (encoding == SubtitleEncoding::automatic) {
        encoding = SubtitleEncoding::utf8;
    }

    if (encoding == SubtitleEncoding::utf16_little_endian && ((bytes.size() - offset) % 2U) != 0U) {
        return error(OperationErrorCode::invalid_input, "The UTF-16LE input ends with an incomplete code unit.");
    }
    if (encoding == SubtitleEncoding::utf16_big_endian && ((bytes.size() - offset) % 2U) != 0U) {
        return error(OperationErrorCode::invalid_input, "The UTF-16BE input ends with an incomplete code unit.");
    }

    UErrorCode status = U_ZERO_ERROR;
    using Converter = std::unique_ptr<UConverter, decltype(&ucnv_close)>;
    Converter converter{ucnv_open(converter_name(encoding), &status), &ucnv_close};
    if (U_FAILURE(status) || !converter) {
        return error(OperationErrorCode::unsupported, "The selected subtitle text encoding is unavailable.");
    }
    UConverterToUCallback previous_callback = nullptr;
    const void* previous_context = nullptr;
    ucnv_setToUCallBack(converter.get(), UCNV_TO_U_CALLBACK_STOP, nullptr, &previous_callback,
                        &previous_context, &status);
    if (U_FAILURE(status)) {
        return error(OperationErrorCode::internal_error, "The strict subtitle decoder could not be configured.");
    }
    if (bytes.size() - offset > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        return error(OperationErrorCode::invalid_input, "The subtitle input exceeds the decoder's bounded range.");
    }
    const auto* source = bytes.data() + static_cast<std::ptrdiff_t>(offset);
    const auto source_length = static_cast<std::int32_t>(bytes.size() - offset);
    status = U_ZERO_ERROR;
    const std::int32_t required = ucnv_toUChars(converter.get(), nullptr, 0, source, source_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return error(OperationErrorCode::invalid_input,
                     "The subtitle bytes are invalid for the selected encoding; choose the correct source encoding.");
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> utf16(static_cast<std::size_t>(required) + 1U);
    const std::int32_t utf16_length = ucnv_toUChars(converter.get(), utf16.data(), required + 1, source,
                                                    source_length, &status);
    if (U_FAILURE(status)) {
        return error(OperationErrorCode::invalid_input, "The selected subtitle encoding could not be decoded completely.");
    }

    status = U_ZERO_ERROR;
    std::int32_t utf8_required = 0;
    u_strToUTF8(nullptr, 0, &utf8_required, utf16.data(), utf16_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        return error(OperationErrorCode::invalid_input, "Decoded subtitle text could not be represented as UTF-8.");
    }
    status = U_ZERO_ERROR;
    std::string utf8(static_cast<std::size_t>(utf8_required), '\0');
    std::int32_t utf8_length = 0;
    u_strToUTF8(utf8.data(), utf8_required, &utf8_length, utf16.data(), utf16_length, &status);
    if (U_FAILURE(status)) {
        return error(OperationErrorCode::internal_error, "Decoded subtitle text could not be encoded as UTF-8.");
    }
    utf8.resize(static_cast<std::size_t>(utf8_length));
    return DecodedText{std::move(utf8), encoding};
}

[[nodiscard]] std::string trim_ascii(std::string_view value) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1U);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1U);
    return std::string{value};
}

[[nodiscard]] bool parse_unsigned(std::string_view value, unsigned& result) noexcept {
    if (value.empty()) return false;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    return parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size();
}

[[nodiscard]] std::optional<ParsedTime> parse_subrip_or_vtt_time(std::string_view value, bool vtt) {
    const auto separator = value.find_last_of(vtt ? ".," : ",.");
    if (separator == std::string_view::npos) return std::nullopt;
    const auto fraction_text = value.substr(separator + 1U);
    if (fraction_text.empty() || fraction_text.size() > 3U) return std::nullopt;
    unsigned fraction = 0U;
    if (!parse_unsigned(fraction_text, fraction)) return std::nullopt;
    if (fraction_text.size() == 1U) fraction *= 100U;
    if (fraction_text.size() == 2U) fraction *= 10U;

    const auto clock = value.substr(0U, separator);
    std::array<std::string_view, 3U> fields{};
    std::size_t field_count = 0U;
    std::size_t start = 0U;
    while (start <= clock.size()) {
        if (field_count >= fields.size()) return std::nullopt;
        const auto colon = clock.find(':', start);
        fields[field_count++] = clock.substr(start, colon == std::string_view::npos ? clock.size() - start
                                                                                   : colon - start);
        if (colon == std::string_view::npos) break;
        start = colon + 1U;
    }
    if (field_count != 2U && field_count != 3U) return std::nullopt;
    unsigned hours = 0U;
    unsigned minutes = 0U;
    unsigned seconds = 0U;
    if (field_count == 3U) {
        if (!parse_unsigned(fields[0], hours) || fields[0].size() > 2U ||
            !parse_unsigned(fields[1], minutes) || fields[1].size() != 2U || minutes > 59U) return std::nullopt;
        if (!parse_unsigned(fields[2], seconds) || fields[2].size() != 2U || seconds > 59U) return std::nullopt;
    } else {
        if (!parse_unsigned(fields[0], minutes) || fields[0].size() > 3U ||
            !parse_unsigned(fields[1], seconds) || fields[1].size() != 2U || seconds > 59U) return std::nullopt;
    }
    const std::uint64_t total_seconds = static_cast<std::uint64_t>(hours) * 3600U +
                                        static_cast<std::uint64_t>(minutes) * 60U + seconds;
    if (total_seconds > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max() / 1000)) {
        return std::nullopt;
    }
    const auto millis = static_cast<std::int64_t>(total_seconds * 1000U + fraction);
    const auto hours_out = static_cast<unsigned>(total_seconds / 3600U);
    const auto minutes_out = static_cast<unsigned>((total_seconds / 60U) % 60U);
    const auto seconds_out = static_cast<unsigned>(total_seconds % 60U);
    std::string normalized;
    if (hours_out < 10U) normalized.push_back('0');
    normalized += std::to_string(hours_out);
    normalized.push_back(':');
    if (minutes_out < 10U) normalized.push_back('0');
    normalized += std::to_string(minutes_out);
    normalized.push_back(':');
    if (seconds_out < 10U) normalized.push_back('0');
    normalized += std::to_string(seconds_out);
    normalized.push_back(vtt ? '.' : ',');
    if (fraction < 100U) normalized.push_back('0');
    if (fraction < 10U) normalized.push_back('0');
    normalized += std::to_string(fraction);
    return ParsedTime{millis, std::move(normalized)};
}

[[nodiscard]] std::optional<ParsedTime> parse_ass_time(std::string_view value) {
    const auto dot = value.find('.');
    if (dot == std::string_view::npos || value.size() - dot - 1U != 2U) return std::nullopt;
    const auto clock = value.substr(0U, dot);
    const auto first = clock.find(':');
    const auto second = first == std::string_view::npos ? first : clock.find(':', first + 1U);
    if (first == std::string_view::npos || second == std::string_view::npos ||
        clock.find(':', second + 1U) != std::string_view::npos) return std::nullopt;
    unsigned hours = 0U;
    unsigned minutes = 0U;
    unsigned seconds = 0U;
    unsigned centiseconds = 0U;
    if (!parse_unsigned(clock.substr(0U, first), hours) ||
        !parse_unsigned(clock.substr(first + 1U, second - first - 1U), minutes) || minutes > 59U ||
        !parse_unsigned(clock.substr(second + 1U), seconds) || seconds > 59U ||
        !parse_unsigned(value.substr(dot + 1U), centiseconds) || centiseconds > 99U) return std::nullopt;
    const std::uint64_t millis = ((static_cast<std::uint64_t>(hours) * 3600U +
                                   static_cast<std::uint64_t>(minutes) * 60U + seconds) * 1000U) +
                                  centiseconds * 10U;
    if (millis > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) return std::nullopt;
    const std::string normalized = std::to_string(hours) + ":" +
        (minutes < 10U ? "0" : "") + std::to_string(minutes) + ":" +
        (seconds < 10U ? "0" : "") + std::to_string(seconds) + "." +
        (centiseconds < 10U ? "0" : "") + std::to_string(centiseconds);
    return ParsedTime{static_cast<std::int64_t>(millis), normalized};
}

[[nodiscard]] std::optional<TimeRange> parse_timing_line(std::string_view line, SubtitleFormat format,
                                                           std::string& normalized_line) {
    const auto arrow = line.find("-->");
    if (arrow == std::string_view::npos) return std::nullopt;
    const auto left_text = trim_ascii(line.substr(0U, arrow));
    const auto right_full = line.substr(arrow + 3U);
    const auto right_trimmed = trim_ascii(right_full);
    const auto setting = right_trimmed.find_first_of(" \t");
    const auto right_text = std::string_view{right_trimmed}.substr(0U, setting);
    const bool is_vtt = format == SubtitleFormat::vtt;
    const auto start = parse_subrip_or_vtt_time(left_text, is_vtt);
    const auto end = parse_subrip_or_vtt_time(right_text, is_vtt);
    if (!start.has_value() || !end.has_value()) return std::nullopt;
    normalized_line = start->normalized + " --> " + end->normalized;
    if (setting != std::string::npos) normalized_line += right_trimmed.substr(setting);
    return TimeRange{*start, *end};
}

void add_finding(SubtitleRepairReport& report, const SubtitleRepairOptions& options, std::string_view code,
                 std::string_view message, SubtitleFindingSeverity severity, std::size_t line,
                 std::size_t cue_index) {
    if (report.findings.size() >= options.maximum_findings) {
        ++report.findings_truncated;
        return;
    }
    report.findings.push_back(SubtitleFinding{std::string{code}, std::string{message}, severity, line, cue_index});
    report.contains_errors = report.contains_errors || severity == SubtitleFindingSeverity::error;
}

[[nodiscard]] std::vector<std::string> split_lines(std::string_view text) {
    std::vector<std::string> lines;
    std::size_t start = 0U;
    while (start <= text.size()) {
        const auto end = text.find('\n', start);
        lines.emplace_back(text.substr(start, end == std::string_view::npos ? text.size() - start : end - start));
        if (end == std::string_view::npos) break;
        start = end + 1U;
    }
    return lines;
}

[[nodiscard]] bool is_blank(std::string_view value) noexcept {
    return std::all_of(value.begin(), value.end(), [](char ch) { return ch == ' ' || ch == '\t'; });
}

[[nodiscard]] SubtitleFormat detect_format(std::string_view text) noexcept {
    if (text.starts_with("WEBVTT")) return SubtitleFormat::vtt;
    const auto upper_text = text.substr(0U, std::min<std::size_t>(text.size(), 4096U));
    if (upper_text.find("[Script Info]") != std::string_view::npos ||
        upper_text.find("[Events]") != std::string_view::npos) return SubtitleFormat::ass;
    return SubtitleFormat::srt;
}

[[nodiscard]] std::string join_lines(const std::vector<std::string>& lines) {
    std::size_t size = lines.empty() ? 0U : lines.size() - 1U;
    for (const auto& line : lines) size += line.size();
    std::string result;
    result.reserve(size);
    for (std::size_t index = 0U; index < lines.size(); ++index) {
        if (index != 0U) result.push_back('\n');
        result += lines[index];
    }
    return result;
}

[[nodiscard]] OperationResult<bool> repair_srt_or_vtt(SubtitleRepairReport& report,
                                                       const SubtitleRepairOptions& options,
                                                       std::vector<std::string>& lines,
                                                       std::stop_token cancellation) {
    if (report.format == SubtitleFormat::vtt && (lines.empty() || !lines.front().starts_with("WEBVTT"))) {
        lines.insert(lines.begin(), "WEBVTT");
        lines.insert(lines.begin() + 1, "");
        add_finding(report, options, "missing_vtt_header", "Added the required WEBVTT file header.",
                    SubtitleFindingSeverity::warning, 1U, 0U);
    }
    struct Block { std::size_t first{}; std::size_t last{}; };
    std::vector<Block> blocks;
    std::size_t cursor = 0U;
    while (cursor < lines.size()) {
        while (cursor < lines.size() && is_blank(lines[cursor])) ++cursor;
        if (cursor >= lines.size()) break;
        const std::size_t first = cursor;
        while (cursor < lines.size() && !is_blank(lines[cursor])) ++cursor;
        blocks.push_back(Block{first, cursor});
    }
    std::vector<std::string> output;
    output.reserve(lines.size() + 8U);
    std::size_t cue_index = 0U;
    std::optional<std::int64_t> previous_end;
    for (std::size_t block_index = 0U; block_index < blocks.size(); ++block_index) {
        if (cancellation.stop_requested()) return error(OperationErrorCode::cancelled, "Subtitle repair was cancelled.");
        const auto block = blocks[block_index];
        if (report.format == SubtitleFormat::vtt && block.first == 0U && lines[0].starts_with("WEBVTT")) {
            for (std::size_t line = block.first; line < block.last; ++line) output.push_back(lines[line]);
            if (block_index + 1U < blocks.size()) output.emplace_back();
            continue;
        }
        std::optional<std::size_t> timing_line;
        for (std::size_t line = block.first; line < block.last; ++line) {
            if (lines[line].find("-->") != std::string::npos) { timing_line = line; break; }
        }
        if (!timing_line.has_value()) {
            if (report.format == SubtitleFormat::srt) {
                add_finding(report, options, "cue_timing_missing", "A cue block has no recognizable timestamp line.",
                            SubtitleFindingSeverity::error, block.first + 1U, cue_index + 1U);
            }
            for (std::size_t line = block.first; line < block.last; ++line) output.push_back(lines[line]);
        } else {
            ++cue_index;
            if (cue_index > options.maximum_cues) {
                return error(OperationErrorCode::invalid_input, "The subtitle exceeds the configured cue limit.");
            }
            std::string normalized_timing;
            const auto timing = parse_timing_line(lines[*timing_line], report.format, normalized_timing);
            if (!timing.has_value()) {
                add_finding(report, options, "invalid_timestamp", "A cue timestamp is malformed and was preserved.",
                            SubtitleFindingSeverity::error, *timing_line + 1U, cue_index);
                for (std::size_t line = block.first; line < block.last; ++line) output.push_back(lines[line]);
            } else {
                if (timing->start.milliseconds > timing->end.milliseconds) {
                    add_finding(report, options, "negative_cue_duration", "The cue ends before it starts.",
                                SubtitleFindingSeverity::error, *timing_line + 1U, cue_index);
                }
                if (previous_end.has_value() && timing->start.milliseconds < *previous_end) {
                    add_finding(report, options, "overlapping_cue", "This cue starts before the previous cue ends.",
                                SubtitleFindingSeverity::warning, *timing_line + 1U, cue_index);
                }
                previous_end = std::max(previous_end.value_or(0), timing->end.milliseconds);
                const bool timing_changed = normalized_timing != lines[*timing_line];
                const bool srt_numbering_changed = report.format == SubtitleFormat::srt && options.renumber_srt_cues &&
                    (block.first == *timing_line || lines[block.first] != std::to_string(cue_index));
                if (timing_changed || srt_numbering_changed) {
                    ++report.repaired_cue_count;
                    add_finding(report, options, "cue_normalized", "Normalized the cue number or timestamp formatting.",
                                SubtitleFindingSeverity::warning, *timing_line + 1U, cue_index);
                }
                if (report.format == SubtitleFormat::srt && options.renumber_srt_cues) {
                    output.push_back(std::to_string(cue_index));
                    output.push_back(std::move(normalized_timing));
                    for (std::size_t line = *timing_line + 1U; line < block.last; ++line) output.push_back(lines[line]);
                } else {
                    for (std::size_t line = block.first; line < block.last; ++line) {
                        output.push_back(line == *timing_line ? std::move(normalized_timing) : lines[line]);
                    }
                }
            }
        }
        if (block_index + 1U < blocks.size()) output.emplace_back();
    }
    lines = std::move(output);
    report.cue_count = cue_index;
    return true;
}

[[nodiscard]] std::string lowercase_ascii(std::string_view value) {
    std::string result{value};
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char ch) {
        return static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch);
    });
    return result;
}

[[nodiscard]] OperationResult<bool> repair_ass(SubtitleRepairReport& report, const SubtitleRepairOptions& options,
                                                std::vector<std::string>& lines,
                                                std::stop_token cancellation) {
    std::vector<std::string> event_fields;
    bool in_events = false;
    std::size_t cue_index = 0U;
    for (std::size_t line_index = 0U; line_index < lines.size(); ++line_index) {
        if (cancellation.stop_requested()) return error(OperationErrorCode::cancelled, "Subtitle repair was cancelled.");
        const auto lowered = lowercase_ascii(lines[line_index]);
        if (lowered == "[events]") { in_events = true; continue; }
        if (!lowered.empty() && lowered.front() == '[' && lowered.back() == ']') in_events = false;
        if (!in_events) continue;
        if (lowered.starts_with("format:")) {
            event_fields.clear();
            std::string_view fields{lines[line_index]};
            fields.remove_prefix(std::min<std::size_t>(fields.size(), 7U));
            std::size_t start = 0U;
            while (start <= fields.size()) {
                const auto end = fields.find(',', start);
                event_fields.push_back(lowercase_ascii(trim_ascii(fields.substr(
                    start, end == std::string_view::npos ? fields.size() - start : end - start))));
                if (end == std::string_view::npos) break;
                start = end + 1U;
            }
            continue;
        }
        if (!lowered.starts_with("dialogue:")) continue;
        ++cue_index;
        if (cue_index > options.maximum_cues) {
            return error(OperationErrorCode::invalid_input, "The subtitle exceeds the configured cue limit.");
        }
        if (event_fields.empty()) {
            add_finding(report, options, "ass_event_format_missing", "Dialogue fields cannot be parsed without an Events Format line.",
                        SubtitleFindingSeverity::error, line_index + 1U, cue_index);
            continue;
        }
        auto start_field = std::find(event_fields.begin(), event_fields.end(), "start");
        auto end_field = std::find(event_fields.begin(), event_fields.end(), "end");
        if (start_field == event_fields.end() || end_field == event_fields.end()) {
            add_finding(report, options, "ass_timing_fields_missing", "The Events Format line has no Start/End fields.",
                        SubtitleFindingSeverity::error, line_index + 1U, cue_index);
            continue;
        }
        std::vector<std::string> fields;
        std::string_view body{lines[line_index]};
        const auto colon = body.find(':');
        body.remove_prefix(colon == std::string_view::npos ? body.size() : colon + 1U);
        const auto expected = event_fields.size();
        std::size_t start = 0U;
        while (start <= body.size() && fields.size() + 1U < expected) {
            const auto comma = body.find(',', start);
            if (comma == std::string_view::npos) break;
            fields.emplace_back(trim_ascii(body.substr(start, comma - start)));
            start = comma + 1U;
        }
        if (start <= body.size()) fields.emplace_back(body.substr(start));
        const auto start_index = static_cast<std::size_t>(std::distance(event_fields.begin(), start_field));
        const auto end_index = static_cast<std::size_t>(std::distance(event_fields.begin(), end_field));
        if (fields.size() != expected || start_index >= fields.size() || end_index >= fields.size()) {
            add_finding(report, options, "ass_dialogue_field_count", "A Dialogue line does not match its declared field count.",
                        SubtitleFindingSeverity::error, line_index + 1U, cue_index);
            continue;
        }
        const auto parsed_start = parse_ass_time(trim_ascii(fields[start_index]));
        const auto parsed_end = parse_ass_time(trim_ascii(fields[end_index]));
        if (!parsed_start.has_value() || !parsed_end.has_value()) {
            add_finding(report, options, "invalid_timestamp", "An ASS Dialogue timestamp is malformed and was preserved.",
                        SubtitleFindingSeverity::error, line_index + 1U, cue_index);
            continue;
        }
        if (parsed_start->milliseconds > parsed_end->milliseconds) {
            add_finding(report, options, "negative_cue_duration", "The Dialogue event ends before it starts.",
                        SubtitleFindingSeverity::error, line_index + 1U, cue_index);
        }
        if (fields[start_index] != parsed_start->normalized || fields[end_index] != parsed_end->normalized) {
            fields[start_index] = parsed_start->normalized;
            fields[end_index] = parsed_end->normalized;
            std::string repaired = "Dialogue: ";
            for (std::size_t index = 0U; index < fields.size(); ++index) {
                if (index != 0U) repaired.push_back(',');
                repaired += fields[index];
            }
            lines[line_index] = std::move(repaired);
            ++report.repaired_cue_count;
            add_finding(report, options, "cue_normalized", "Normalized the ASS Dialogue timestamp formatting.",
                        SubtitleFindingSeverity::warning, line_index + 1U, cue_index);
        }
    }
    report.cue_count = cue_index;
    return true;
}

} // namespace

OperationResult<SubtitleRepairReport> repair_subtitle(std::string_view input_bytes,
                                                       const SubtitleRepairOptions& options,
                                                       std::stop_token cancellation) {
    if (options.maximum_input_bytes == 0U || options.maximum_input_bytes > kSubtitleRepairMaximumInputBytes ||
        options.maximum_output_bytes == 0U || options.maximum_output_bytes > kSubtitleRepairMaximumOutputBytes ||
        options.maximum_cues == 0U || options.maximum_cues > kSubtitleRepairMaximumCues ||
        options.maximum_line_bytes == 0U || options.maximum_line_bytes > kSubtitleRepairMaximumLineBytes ||
        options.maximum_findings == 0U || options.maximum_findings > 200'000U) {
        return error(OperationErrorCode::invalid_input, "Subtitle repair limits are invalid or exceed hard bounds.");
    }
    if (input_bytes.size() > options.maximum_input_bytes) {
        return error(OperationErrorCode::invalid_input, "The subtitle input exceeds the configured byte limit.");
    }
    if (cancellation.stop_requested()) return error(OperationErrorCode::cancelled, "Subtitle repair was cancelled.");
    auto decoded_result = decode_text(input_bytes, options.source_encoding);
    if (const auto* failure = std::get_if<OperationError>(&decoded_result)) return *failure;
    auto decoded = std::get<DecodedText>(std::move(decoded_result));
    SubtitleRepairReport report;
    report.detected_encoding = decoded.encoding;
    report.format = options.format == SubtitleFormat::automatic ? detect_format(decoded.utf8) : options.format;

    std::string normalized;
    normalized.reserve(decoded.utf8.size());
    bool saw_carriage_return = false;
    for (std::size_t index = 0U; index < decoded.utf8.size(); ++index) {
        const char ch = decoded.utf8[index];
        if (ch == '\r') {
            if (index + 1U < decoded.utf8.size() && decoded.utf8[index + 1U] == '\n') ++index;
            normalized.push_back('\n');
            saw_carriage_return = true;
        } else if (ch == '\0') {
            normalized += "\xEF\xBF\xBD";
            add_finding(report, options, "nul_character_replaced", "Replaced an embedded NUL character with U+FFFD.",
                        SubtitleFindingSeverity::warning, 0U, 0U);
        } else {
            normalized.push_back(ch);
        }
    }
    if (saw_carriage_return) {
        add_finding(report, options, "line_endings_normalized", "Normalized CRLF/CR line endings to LF.",
                    SubtitleFindingSeverity::warning, 0U, 0U);
    }
    auto lines = split_lines(normalized);
    for (std::size_t index = 0U; index < lines.size(); ++index) {
        if (lines[index].size() > options.maximum_line_bytes) {
            return error(OperationErrorCode::invalid_input, "A subtitle line exceeds the configured byte limit.");
        }
    }
    if (report.format == SubtitleFormat::ass) {
        const auto repaired = repair_ass(report, options, lines, cancellation);
        if (const auto* failure = std::get_if<OperationError>(&repaired)) return *failure;
    } else {
        const auto repaired = repair_srt_or_vtt(report, options, lines, cancellation);
        if (const auto* failure = std::get_if<OperationError>(&repaired)) return *failure;
    }
    report.output_utf8 = join_lines(lines);
    if (report.output_utf8.size() > options.maximum_output_bytes) {
        return error(OperationErrorCode::invalid_input, "The repaired subtitle preview exceeds its output byte limit.");
    }
    report.output_changed = report.output_utf8 != decoded.utf8 || report.detected_encoding != SubtitleEncoding::utf8;
    return report;
}

std::string_view to_string(SubtitleFormat format) noexcept {
    switch (format) {
    case SubtitleFormat::automatic: return "auto";
    case SubtitleFormat::srt: return "srt";
    case SubtitleFormat::vtt: return "vtt";
    case SubtitleFormat::ass: return "ass";
    }
    return "unknown";
}

std::string_view to_string(SubtitleEncoding encoding) noexcept {
    switch (encoding) {
    case SubtitleEncoding::automatic: return "auto";
    case SubtitleEncoding::utf8: return "UTF-8";
    case SubtitleEncoding::utf16_little_endian: return "UTF-16LE";
    case SubtitleEncoding::utf16_big_endian: return "UTF-16BE";
    case SubtitleEncoding::windows_1252: return "Windows-1252";
    case SubtitleEncoding::iso_8859_1: return "ISO-8859-1";
    }
    return "unknown";
}

std::string_view to_string(SubtitleFindingSeverity severity) noexcept {
    switch (severity) {
    case SubtitleFindingSeverity::warning: return "warning";
    case SubtitleFindingSeverity::error: return "error";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
