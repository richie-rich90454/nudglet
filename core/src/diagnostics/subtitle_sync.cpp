// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/subtitle_sync.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::uint64_t kPartsPerMillion = 1'000'000U;
constexpr std::size_t kDefaultDurationToleranceMs = 250U;

struct Block {
    std::vector<std::string> lines;
    std::optional<std::size_t> timing_line;
    std::optional<std::string> adjusted_timing_line;
    std::int64_t start_ms{};
    std::int64_t end_ms{};
    std::size_t cue_index{};
    bool is_cue{};
    bool malformed_cue{};
};

struct ParsedTimestamp {
    std::int64_t milliseconds{};
    std::size_t begin{};
    std::size_t length{};
};

struct ParsedTimingLine {
    bool contains_arrow{};
    bool valid{};
    ParsedTimestamp start;
    ParsedTimestamp end;
};

struct DivMod {
    std::uint64_t quotient{};
    std::uint64_t remainder{};
};

struct OffsetSample {
    std::int64_t subtitle_ms{};
    std::int64_t target_ms{};
};

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] bool starts_with(std::string_view value, std::string_view prefix) noexcept {
    return value.size() >= prefix.size() && value.substr(0U, prefix.size()) == prefix;
}

[[nodiscard]] bool valid_utf8(std::string_view value) noexcept {
    std::size_t index = 0U;
    while (index < value.size()) {
        const auto lead = static_cast<unsigned char>(value[index]);
        if (lead <= 0x7fU) {
            ++index;
            continue;
        }
        std::size_t count = 0U;
        std::uint32_t code_point = 0U;
        if (lead >= 0xc2U && lead <= 0xdfU) {
            count = 2U;
            code_point = static_cast<std::uint32_t>(lead & 0x1fU);
        } else if (lead >= 0xe0U && lead <= 0xefU) {
            count = 3U;
            code_point = static_cast<std::uint32_t>(lead & 0x0fU);
        } else if (lead >= 0xf0U && lead <= 0xf4U) {
            count = 4U;
            code_point = static_cast<std::uint32_t>(lead & 0x07U);
        } else {
            return false;
        }
        if (count > value.size() - index) return false;
        for (std::size_t offset = 1U; offset < count; ++offset) {
            const auto continuation = static_cast<unsigned char>(value[index + offset]);
            if ((continuation & 0xc0U) != 0x80U) return false;
            code_point = (code_point << 6U) | static_cast<std::uint32_t>(continuation & 0x3fU);
        }
        if ((count == 3U && code_point < 0x800U) || (count == 4U && code_point < 0x10000U) ||
            (code_point >= 0xd800U && code_point <= 0xdfffU) || code_point > 0x10ffffU) {
            return false;
        }
        index += count;
    }
    return true;
}

[[nodiscard]] std::string_view trim_ascii(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1U);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1U);
    return value;
}

[[nodiscard]] bool parse_unsigned(std::string_view value, std::uint64_t& parsed) noexcept {
    if (value.empty()) return false;
    const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed);
    return result.ec == std::errc{} && result.ptr == value.data() + value.size();
}

[[nodiscard]] std::optional<ParsedTimestamp> parse_timestamp(std::string_view line, std::size_t begin,
                                                              std::size_t end, bool webvtt) noexcept {
    if (begin >= end) return std::nullopt;
    const std::string_view value = line.substr(begin, end - begin);
    const char fraction_separator = webvtt ? '.' : ',';
    const auto fraction_pos = value.find(fraction_separator);
    if (fraction_pos == std::string_view::npos || value.find(fraction_separator, fraction_pos + 1U) !=
                                                     std::string_view::npos) {
        return std::nullopt;
    }
    const auto fraction_text = value.substr(fraction_pos + 1U);
    if (fraction_text.size() != 3U) return std::nullopt;
    std::uint64_t millis_fraction = 0U;
    if (!parse_unsigned(fraction_text, millis_fraction) || millis_fraction > 999U) return std::nullopt;

    const auto clock = value.substr(0U, fraction_pos);
    std::array<std::string_view, 3U> fields{};
    std::size_t field_count = 0U;
    std::size_t field_start = 0U;
    while (field_start <= clock.size()) {
        if (field_count == fields.size()) return std::nullopt;
        const auto colon = clock.find(':', field_start);
        fields[field_count++] = clock.substr(field_start, colon == std::string_view::npos
                                                            ? clock.size() - field_start
                                                            : colon - field_start);
        if (colon == std::string_view::npos) break;
        field_start = colon + 1U;
    }
    if ((webvtt && field_count != 2U && field_count != 3U) || (!webvtt && field_count != 3U)) {
        return std::nullopt;
    }

    std::uint64_t hours = 0U;
    std::uint64_t minutes = 0U;
    std::uint64_t seconds = 0U;
    if (field_count == 3U) {
        if (!parse_unsigned(fields[0], hours) || fields[0].size() < 2U ||
            !parse_unsigned(fields[1], minutes) || fields[1].size() != 2U || minutes > 59U ||
            !parse_unsigned(fields[2], seconds) || fields[2].size() != 2U || seconds > 59U) {
            return std::nullopt;
        }
    } else {
        if (!parse_unsigned(fields[0], minutes) || fields[0].size() != 2U ||
            !parse_unsigned(fields[1], seconds) || fields[1].size() != 2U || seconds > 59U) {
            return std::nullopt;
        }
    }
    if (minutes > 59U) return std::nullopt;
    const auto max_seconds = static_cast<std::uint64_t>(kSubtitleSyncHardMaximumTimestampMs / 1'000LL);
    if (hours > max_seconds / 3'600U) return std::nullopt;
    const std::uint64_t total_seconds = hours * 3'600U + minutes * 60U + seconds;
    if (total_seconds > max_seconds ||
        total_seconds * 1'000U + millis_fraction >
            static_cast<std::uint64_t>(kSubtitleSyncHardMaximumTimestampMs)) {
        return std::nullopt;
    }
    return ParsedTimestamp{static_cast<std::int64_t>(total_seconds * 1'000U + millis_fraction), begin,
                           end - begin};
}

[[nodiscard]] ParsedTimingLine parse_timing_line(std::string_view line, bool webvtt) noexcept {
    ParsedTimingLine result;
    const auto arrow = line.find("-->");
    if (arrow == std::string_view::npos) return result;
    result.contains_arrow = true;
    if (line.find("-->", arrow + 3U) != std::string_view::npos) return result;

    std::size_t start_begin = 0U;
    std::size_t start_end = arrow;
    while (start_begin < start_end && (line[start_begin] == ' ' || line[start_begin] == '\t')) ++start_begin;
    while (start_end > start_begin && (line[start_end - 1U] == ' ' || line[start_end - 1U] == '\t')) --start_end;

    std::size_t end_begin = arrow + 3U;
    while (end_begin < line.size() && (line[end_begin] == ' ' || line[end_begin] == '\t')) ++end_begin;
    std::size_t end_end = end_begin;
    while (end_end < line.size() && line[end_end] != ' ' && line[end_end] != '\t') ++end_end;
    if (!webvtt) {
        std::size_t tail = end_end;
        while (tail < line.size() && (line[tail] == ' ' || line[tail] == '\t')) ++tail;
        if (tail != line.size()) return result;
    }
    const auto parsed_start = parse_timestamp(line, start_begin, start_end, webvtt);
    const auto parsed_end = parse_timestamp(line, end_begin, end_end, webvtt);
    if (!parsed_start.has_value() || !parsed_end.has_value()) return result;
    result.valid = true;
    result.start = *parsed_start;
    result.end = *parsed_end;
    return result;
}

[[nodiscard]] bool is_blank(std::string_view line) noexcept { return trim_ascii(line).empty(); }

[[nodiscard]] bool is_vtt_non_cue_block(const Block& block) noexcept {
    if (block.lines.empty()) return true;
    const std::string_view first = trim_ascii(block.lines.front());
    return starts_with(first, "WEBVTT") || first == "NOTE" || starts_with(first, "NOTE ") ||
           starts_with(first, "NOTE\t") || first == "STYLE" || first == "REGION";
}

[[nodiscard]] bool looks_like_number(std::string_view value) noexcept {
    if (value.empty()) return false;
    for (const char character : value) {
        if (character < '0' || character > '9') return false;
    }
    return true;
}

[[nodiscard]] bool add_divmod(const DivMod& left, const DivMod& right, std::uint64_t denominator,
                              DivMod& result) noexcept {
    if (left.quotient > std::numeric_limits<std::uint64_t>::max() - right.quotient) return false;
    result.quotient = left.quotient + right.quotient;
    if (left.remainder >= denominator - right.remainder) {
        result.remainder = left.remainder - (denominator - right.remainder);
        if (result.quotient == std::numeric_limits<std::uint64_t>::max()) return false;
        ++result.quotient;
    } else {
        result.remainder = left.remainder + right.remainder;
    }
    return true;
}

// Computes round(a*b/denominator) without forming the potentially overflowing product.
[[nodiscard]] bool multiply_divide_round(std::uint64_t a, std::uint64_t b, std::uint64_t denominator,
                                         std::uint64_t& result) noexcept {
    if (denominator == 0U) return false;
    DivMod accumulator{};
    DivMod term{b / denominator, b % denominator};
    while (a != 0U) {
        if ((a & 1U) != 0U) {
            DivMod combined;
            if (!add_divmod(accumulator, term, denominator, combined)) return false;
            accumulator = combined;
        }
        a >>= 1U;
        if (a != 0U) {
            DivMod doubled;
            if (!add_divmod(term, term, denominator, doubled)) return false;
            term = doubled;
        }
    }
    if (accumulator.remainder >= denominator - accumulator.remainder) {
        if (accumulator.quotient == std::numeric_limits<std::uint64_t>::max()) return false;
        ++accumulator.quotient;
    }
    result = accumulator.quotient;
    return true;
}

[[nodiscard]] bool checked_add(std::int64_t left, std::int64_t right, std::int64_t& result) noexcept {
    if ((right > 0 && left > std::numeric_limits<std::int64_t>::max() - right) ||
        (right < 0 && left < std::numeric_limits<std::int64_t>::min() - right)) {
        return false;
    }
    result = left + right;
    return true;
}

[[nodiscard]] std::uint64_t absolute_difference(std::int64_t left, std::int64_t right) noexcept {
    return left >= right ? static_cast<std::uint64_t>(left - right)
                         : static_cast<std::uint64_t>(right - left);
}

[[nodiscard]] bool multiply_sign_magnitude(std::uint64_t a, std::uint64_t b, std::uint64_t denominator,
                                           bool negative, std::int64_t& result) noexcept {
    std::uint64_t magnitude = 0U;
    if (!multiply_divide_round(a, b, denominator, magnitude) ||
        magnitude > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return false;
    }
    const auto signed_magnitude = static_cast<std::int64_t>(magnitude);
    result = negative ? -signed_magnitude : signed_magnitude;
    return true;
}

[[nodiscard]] bool reduced_frame_rate_ratio(const SubtitleSyncOptions& options, std::uint64_t& numerator,
                                           std::uint64_t& denominator) noexcept {
    const auto source_numerator = options.source_frame_rate.numerator;
    const auto source_denominator = options.source_frame_rate.denominator;
    const auto target_numerator = options.target_frame_rate.numerator;
    const auto target_denominator = options.target_frame_rate.denominator;
    if (source_numerator == 0U || source_denominator == 0U || target_numerator == 0U || target_denominator == 0U ||
        source_numerator > kSubtitleSyncHardMaximumFrameRateComponent ||
        source_denominator > kSubtitleSyncHardMaximumFrameRateComponent ||
        target_numerator > kSubtitleSyncHardMaximumFrameRateComponent ||
        target_denominator > kSubtitleSyncHardMaximumFrameRateComponent) {
        return false;
    }
    std::uint64_t top_left = source_numerator;
    std::uint64_t top_right = target_denominator;
    std::uint64_t bottom_left = source_denominator;
    std::uint64_t bottom_right = target_numerator;
    auto divisor = std::gcd(top_left, bottom_left);
    top_left /= divisor;
    bottom_left /= divisor;
    divisor = std::gcd(top_left, bottom_right);
    top_left /= divisor;
    bottom_right /= divisor;
    divisor = std::gcd(top_right, bottom_left);
    top_right /= divisor;
    bottom_left /= divisor;
    divisor = std::gcd(top_right, bottom_right);
    top_right /= divisor;
    bottom_right /= divisor;
    numerator = top_left * top_right;
    denominator = bottom_left * bottom_right;
    const auto final_divisor = std::gcd(numerator, denominator);
    numerator /= final_divisor;
    denominator /= final_divisor;
    return numerator <= kSubtitleSyncHardMaximumFrameRateComponent &&
           denominator <= kSubtitleSyncHardMaximumFrameRateComponent;
}

[[nodiscard]] bool map_anchor_time(std::int64_t value, const std::vector<SubtitleSyncAnchorPoint>& anchors,
                                   std::int64_t& result) noexcept {
    std::size_t segment = 0U;
    if (value >= anchors.back().source_time_ms) {
        segment = anchors.size() - 2U;
    } else if (value > anchors.front().source_time_ms) {
        const auto upper = std::upper_bound(anchors.begin(), anchors.end(), value,
                                            [](std::int64_t time, const SubtitleSyncAnchorPoint& anchor) {
                                                return time < anchor.source_time_ms;
                                            });
        segment = static_cast<std::size_t>(std::distance(anchors.begin(), upper) - 1);
    }
    const auto& left = anchors[segment];
    const auto& right = anchors[segment + 1U];
    const auto source_span = static_cast<std::uint64_t>(right.source_time_ms - left.source_time_ms);
    const auto target_span = static_cast<std::uint64_t>(right.target_time_ms - left.target_time_ms);
    const auto source_delta = absolute_difference(value, left.source_time_ms);
    std::uint64_t target_delta = 0U;
    if (!multiply_divide_round(source_delta, target_span, source_span, target_delta) ||
        target_delta > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return false;
    }
    const auto signed_delta = static_cast<std::int64_t>(target_delta);
    if (value < left.source_time_ms) {
        if (left.target_time_ms < std::numeric_limits<std::int64_t>::min() + signed_delta) return false;
        result = left.target_time_ms - signed_delta;
    } else {
        if (left.target_time_ms > std::numeric_limits<std::int64_t>::max() - signed_delta) return false;
        result = left.target_time_ms + signed_delta;
    }
    return true;
}

[[nodiscard]] bool transform_timestamp(std::int64_t value, const SubtitleSyncOptions& options,
                                       std::uint64_t frame_numerator, std::uint64_t frame_denominator,
                                       std::int64_t& result) noexcept {
    std::int64_t mapped = value;
    switch (options.transform) {
    case SubtitleSyncTransform::none:
        result = value;
        return true;
    case SubtitleSyncTransform::constant_offset:
        return checked_add(value, options.offset_ms, result);
    case SubtitleSyncTransform::progressive_drift: {
        const auto absolute_ppm = static_cast<std::uint64_t>(options.drift_ppm < 0
                                                                 ? -options.drift_ppm
                                                                 : options.drift_ppm);
        std::uint64_t change = 0U;
        if (!multiply_divide_round(static_cast<std::uint64_t>(value), absolute_ppm, kPartsPerMillion, change) ||
            change > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return false;
        }
        const auto signed_change = static_cast<std::int64_t>(change);
        if (options.drift_ppm < 0) {
            if (value < signed_change) return false;
            mapped = value - signed_change;
        } else if (!checked_add(value, signed_change, mapped)) {
            return false;
        }
        return checked_add(mapped, options.offset_ms, result);
    }
    case SubtitleSyncTransform::anchor_points:
        return map_anchor_time(value, options.anchor_points, result);
    case SubtitleSyncTransform::frame_rate_conversion: {
        std::uint64_t converted = 0U;
        if (!multiply_divide_round(static_cast<std::uint64_t>(value), frame_numerator, frame_denominator,
                                   converted) ||
            converted > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return false;
        }
        return checked_add(static_cast<std::int64_t>(converted), options.offset_ms, result);
    }
    }
    return false;
}

[[nodiscard]] std::string format_timestamp(std::int64_t milliseconds, bool webvtt) {
    const auto value = static_cast<std::uint64_t>(milliseconds);
    const auto total_seconds = value / 1'000U;
    const auto fraction = static_cast<unsigned>(value % 1'000U);
    const auto hours = total_seconds / 3'600U;
    const auto minutes = (total_seconds / 60U) % 60U;
    const auto seconds = total_seconds % 60U;
    std::string result;
    if (hours < 10U) result.push_back('0');
    result += std::to_string(hours);
    result.push_back(':');
    if (minutes < 10U) result.push_back('0');
    result += std::to_string(minutes);
    result.push_back(':');
    if (seconds < 10U) result.push_back('0');
    result += std::to_string(seconds);
    result.push_back(webvtt ? '.' : ',');
    if (fraction < 100U) result.push_back('0');
    if (fraction < 10U) result.push_back('0');
    result += std::to_string(fraction);
    return result;
}

[[nodiscard]] std::string replace_timing_tokens(std::string_view original, const ParsedTimingLine& timing,
                                                 std::string_view new_start, std::string_view new_end) {
    std::string result;
    result.reserve(original.size() + new_start.size() + new_end.size());
    result.append(original.substr(0U, timing.start.begin));
    result.append(new_start);
    const auto start_end = timing.start.begin + timing.start.length;
    result.append(original.substr(start_end, timing.end.begin - start_end));
    result.append(new_end);
    result.append(original.substr(timing.end.begin + timing.end.length));
    return result;
}

void add_finding(SubtitleSyncReport& report, const SubtitleSyncOptions& options, SubtitleSyncFindingKind kind,
                 SubtitleSyncFindingSeverity severity, std::size_t cue_index, std::string explanation) {
    if (report.findings.size() < options.maximum_findings) {
        report.findings.push_back(SubtitleSyncFinding{kind, severity, cue_index, std::move(explanation)});
    } else {
        ++report.findings_omitted;
    }
}

[[nodiscard]] bool split_lines(std::string_view text, std::size_t maximum_lines, std::size_t maximum_line_bytes,
                               std::vector<std::string>& lines) {
    std::size_t start = 0U;
    while (start < text.size()) {
        std::size_t end = start;
        while (end < text.size() && text[end] != '\r' && text[end] != '\n') ++end;
        if (end - start > maximum_line_bytes || lines.size() >= maximum_lines) return false;
        lines.emplace_back(text.substr(start, end - start));
        if (end == text.size()) break;
        if (text[end] == '\r' && end + 1U < text.size() && text[end + 1U] == '\n') {
            start = end + 2U;
        } else {
            start = end + 1U;
        }
    }
    if (text.empty()) {
        if (maximum_lines == 0U) return false;
        lines.emplace_back();
    }
    return true;
}

[[nodiscard]] std::vector<Block> group_blocks(const std::vector<std::string>& lines) {
    std::vector<Block> blocks;
    Block current;
    for (const auto& line : lines) {
        if (is_blank(line)) {
            if (!current.lines.empty()) {
                blocks.push_back(std::move(current));
                current = Block{};
            }
        } else {
            current.lines.push_back(line);
        }
    }
    if (!current.lines.empty()) blocks.push_back(std::move(current));
    return blocks;
}

[[nodiscard]] std::optional<std::int64_t> median(std::vector<std::int64_t>& values) {
    if (values.empty()) return std::nullopt;
    std::sort(values.begin(), values.end());
    const std::size_t middle = values.size() / 2U;
    if ((values.size() & 1U) != 0U) return values[middle];
    return (values[middle - 1U] + values[middle]) / 2;
}

[[nodiscard]] bool collect_stream_samples(const SubtitleSyncMediaTiming& evidence, SubtitleTimingStream stream,
                                          std::vector<OffsetSample>& samples) {
    samples.clear();
    for (const auto& sample : evidence.alignment_samples) {
        const auto& target = stream == SubtitleTimingStream::audio ? sample.audio_event_time_ms
                                                                   : sample.video_event_time_ms;
        if (target.has_value()) samples.push_back(OffsetSample{sample.subtitle_time_ms, *target});
    }
    std::sort(samples.begin(), samples.end(), [](const OffsetSample& left, const OffsetSample& right) {
        if (left.subtitle_ms != right.subtitle_ms) return left.subtitle_ms < right.subtitle_ms;
        return left.target_ms < right.target_ms;
    });
    return std::adjacent_find(samples.begin(), samples.end(), [](const OffsetSample& left, const OffsetSample& right) {
               return left.subtitle_ms < right.subtitle_ms && left.target_ms > right.target_ms;
           }) == samples.end();
}

[[nodiscard]] std::optional<std::int64_t> estimate_drift_ppm(const std::vector<OffsetSample>& samples) noexcept {
    if (samples.size() < 2U) return std::nullopt;
    const auto& first = samples.front();
    const auto& last = samples.back();
    const auto subtitle_span = last.subtitle_ms - first.subtitle_ms;
    const auto target_span = last.target_ms - first.target_ms;
    if (subtitle_span <= 0 || target_span < 0) return std::nullopt;
    const auto offset_change = target_span - subtitle_span;
    const auto magnitude = offset_change < 0 ? static_cast<std::uint64_t>(-offset_change)
                                             : static_cast<std::uint64_t>(offset_change);
    std::int64_t drift = 0;
    if (!multiply_sign_magnitude(magnitude, kPartsPerMillion,
                                 static_cast<std::uint64_t>(subtitle_span), offset_change < 0, drift)) {
        return std::nullopt;
    }
    return drift;
}

void analyze_media_timing(SubtitleSyncReport& report, const SubtitleSyncOptions& options) {
    if (!options.media_timing.has_value()) return;
    const auto& evidence = *options.media_timing;
    if (evidence.audio_duration_ms.has_value() && evidence.video_duration_ms.has_value()) {
        const auto difference = *evidence.audio_duration_ms - *evidence.video_duration_ms;
        report.audio_video_duration_difference_ms = difference;
        if (absolute_difference(*evidence.audio_duration_ms, *evidence.video_duration_ms) >
            kDefaultDurationToleranceMs) {
            add_finding(report, options, SubtitleSyncFindingKind::media_duration_mismatch,
                        SubtitleSyncFindingSeverity::information, 0U,
                        "Supplied audio and video durations differ by more than the 250 ms review tolerance.");
        }
    }

    std::vector<OffsetSample> audio_samples;
    std::vector<OffsetSample> video_samples;
    const bool audio_monotonic = collect_stream_samples(evidence, SubtitleTimingStream::audio, audio_samples);
    const bool video_monotonic = collect_stream_samples(evidence, SubtitleTimingStream::video, video_samples);
    if (!audio_monotonic || !video_monotonic) {
        add_finding(report, options, SubtitleSyncFindingKind::non_monotonic_media_samples,
                    SubtitleSyncFindingSeverity::warning, 0U,
                    "Supplied alignment samples reverse event order; drift estimates are omitted for that stream.");
    }

    const auto make_suggestion = [&](SubtitleTimingStream stream, const std::vector<OffsetSample>& samples,
                                     bool monotonic) {
        std::vector<std::int64_t> offsets;
        offsets.reserve(samples.size());
        for (const auto& sample : samples) offsets.push_back(sample.target_ms - sample.subtitle_ms);
        const auto median_offset = median(offsets);
        if (!median_offset.has_value()) return;
        const auto drift = monotonic ? estimate_drift_ppm(samples) : std::nullopt;
        report.timing_suggestions.push_back(
            SubtitleSyncStreamSuggestion{stream, *median_offset, drift, samples.size()});
    };
    make_suggestion(SubtitleTimingStream::audio, audio_samples, audio_monotonic);
    make_suggestion(SubtitleTimingStream::video, video_samples, video_monotonic);

    std::vector<std::int64_t> stream_differences;
    stream_differences.reserve(evidence.alignment_samples.size());
    for (const auto& sample : evidence.alignment_samples) {
        if (sample.audio_event_time_ms.has_value() && sample.video_event_time_ms.has_value()) {
            stream_differences.push_back(*sample.audio_event_time_ms - *sample.video_event_time_ms);
        }
    }
    report.median_audio_video_offset_difference_ms = median(stream_differences);
}

[[nodiscard]] OperationResult<SubtitleSyncReport> validate_and_build(std::string_view input_bytes,
                                                                     const SubtitleSyncOptions& options,
                                                                     std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return error(OperationErrorCode::cancelled, "Subtitle synchronization was cancelled before parsing.");
    }
    if (input_bytes.empty()) return error(OperationErrorCode::invalid_input, "Subtitle input is empty.");
    if (options.maximum_input_bytes == 0U || options.maximum_input_bytes > kSubtitleSyncHardMaximumInputBytes ||
        options.maximum_output_bytes == 0U || options.maximum_output_bytes > kSubtitleSyncHardMaximumOutputBytes ||
        options.maximum_cues == 0U || options.maximum_cues > kSubtitleSyncHardMaximumCues ||
        options.maximum_lines == 0U || options.maximum_lines > kSubtitleSyncHardMaximumLines ||
        options.maximum_line_bytes == 0U || options.maximum_line_bytes > kSubtitleSyncHardMaximumLineBytes ||
        options.maximum_findings == 0U || options.maximum_findings > kSubtitleSyncHardMaximumFindings ||
        options.maximum_anchor_points == 0U ||
        options.maximum_anchor_points > kSubtitleSyncHardMaximumAnchorPoints ||
        options.maximum_timing_samples == 0U ||
        options.maximum_timing_samples > kSubtitleSyncHardMaximumTimingSamples) {
        return error(OperationErrorCode::invalid_input, "A subtitle synchronization limit is outside its hard bounds.");
    }
    if (input_bytes.size() > options.maximum_input_bytes) {
        return error(OperationErrorCode::invalid_input, "Subtitle input exceeds the configured byte limit.");
    }
    if (options.format != SubtitleSyncFormat::automatic && options.format != SubtitleSyncFormat::srt &&
        options.format != SubtitleSyncFormat::webvtt) {
        return error(OperationErrorCode::invalid_input, "The selected subtitle format is not supported.");
    }
    if (options.transform != SubtitleSyncTransform::none &&
        options.transform != SubtitleSyncTransform::constant_offset &&
        options.transform != SubtitleSyncTransform::progressive_drift &&
        options.transform != SubtitleSyncTransform::anchor_points &&
        options.transform != SubtitleSyncTransform::frame_rate_conversion) {
        return error(OperationErrorCode::invalid_input, "The selected subtitle timing transform is not supported.");
    }
    if (options.offset_ms < -kSubtitleSyncHardMaximumTimestampMs ||
        options.offset_ms > kSubtitleSyncHardMaximumTimestampMs) {
        return error(OperationErrorCode::invalid_input, "The selected subtitle offset exceeds its hard bound.");
    }
    if (options.transform == SubtitleSyncTransform::progressive_drift &&
        (options.drift_ppm < -kSubtitleSyncHardMaximumDriftPpm ||
         options.drift_ppm > kSubtitleSyncHardMaximumDriftPpm)) {
        return error(OperationErrorCode::invalid_input, "Progressive drift must be within plus or minus 500,000 ppm.");
    }
    if (options.transform == SubtitleSyncTransform::anchor_points) {
        if (options.anchor_points.size() < 2U || options.anchor_points.size() > options.maximum_anchor_points) {
            return error(OperationErrorCode::invalid_input,
                         "Anchor correction requires two or more points within the configured limit.");
        }
        for (std::size_t index = 0U; index < options.anchor_points.size(); ++index) {
            const auto& anchor = options.anchor_points[index];
            if (anchor.source_time_ms < 0 || anchor.target_time_ms < 0 ||
                anchor.source_time_ms > kSubtitleSyncHardMaximumTimestampMs ||
                anchor.target_time_ms > kSubtitleSyncHardMaximumTimestampMs ||
                (index != 0U &&
                 (anchor.source_time_ms <= options.anchor_points[index - 1U].source_time_ms ||
                  anchor.target_time_ms <= options.anchor_points[index - 1U].target_time_ms))) {
                return error(OperationErrorCode::invalid_input,
                             "Anchor points must have bounded, strictly increasing source and target times.");
            }
        }
    }
    std::uint64_t frame_numerator = 1U;
    std::uint64_t frame_denominator = 1U;
    if (options.transform == SubtitleSyncTransform::frame_rate_conversion &&
        !reduced_frame_rate_ratio(options, frame_numerator, frame_denominator)) {
        return error(OperationErrorCode::invalid_input,
                     "Frame rates must be positive bounded rationals with a bounded conversion ratio.");
    }
    if (options.media_timing.has_value()) {
        const auto& timing = *options.media_timing;
        if (timing.alignment_samples.size() > options.maximum_timing_samples) {
            return error(OperationErrorCode::invalid_input, "Audio/video alignment samples exceed the configured limit.");
        }
        const auto valid_optional_time = [](const std::optional<std::int64_t>& value) {
            return !value.has_value() ||
                   (*value >= 0 && *value <= kSubtitleSyncHardMaximumTimestampMs);
        };
        if (!valid_optional_time(timing.audio_duration_ms) || !valid_optional_time(timing.video_duration_ms)) {
            return error(OperationErrorCode::invalid_input, "Supplied audio/video durations exceed their valid range.");
        }
        for (const auto& sample : timing.alignment_samples) {
            if (sample.subtitle_time_ms < 0 || sample.subtitle_time_ms > kSubtitleSyncHardMaximumTimestampMs ||
                !valid_optional_time(sample.audio_event_time_ms) ||
                !valid_optional_time(sample.video_event_time_ms)) {
                return error(OperationErrorCode::invalid_input, "A supplied audio/video timing sample is out of range.");
            }
        }
    }

    std::string_view decoded = input_bytes;
    // Explicit lengths: a C-string literal with an embedded NUL truncates to an empty prefix.
    constexpr std::string_view kUtf8Bom("\xEF\xBB\xBF", 3U);
    constexpr std::string_view kUtf16LeBom("\xFF\xFE", 2U);
    constexpr std::string_view kUtf16BeBom("\xFE\xFF", 2U);
    constexpr std::string_view kUtf32BeBom("\x00\x00\xFE\xFF", 4U);
    constexpr std::string_view kUtf32LeBom("\xFF\xFE\x00\x00", 4U);
    if (starts_with(decoded, kUtf8Bom)) decoded.remove_prefix(kUtf8Bom.size());
    else if (starts_with(decoded, kUtf16LeBom) || starts_with(decoded, kUtf16BeBom) ||
             starts_with(decoded, kUtf32BeBom) || starts_with(decoded, kUtf32LeBom)) {
        return error(OperationErrorCode::unsupported,
                     "Subtitle Synchronizer accepts UTF-8 input, optionally with a UTF-8 byte-order mark.");
    }
    if (decoded.empty()) {
        return error(OperationErrorCode::invalid_input, "Subtitle input contains only a UTF-8 byte-order mark.");
    }
    if (!valid_utf8(decoded) || decoded.find('\0') != std::string_view::npos) {
        return error(OperationErrorCode::invalid_input, "Subtitle input must be valid UTF-8 text without NUL bytes.");
    }
    if (cancellation.stop_requested()) {
        return error(OperationErrorCode::cancelled, "Subtitle synchronization was cancelled before parsing.");
    }

    std::vector<std::string> lines;
    lines.reserve(std::min(options.maximum_lines, decoded.size()));
    if (!split_lines(decoded, options.maximum_lines, options.maximum_line_bytes, lines)) {
        return error(OperationErrorCode::invalid_input,
                     "Subtitle input exceeds the configured physical line count or line size limit.");
    }
    auto blocks = group_blocks(lines);
    const bool vtt_header = !blocks.empty() && !blocks.front().lines.empty() &&
                            starts_with(trim_ascii(blocks.front().lines.front()), "WEBVTT");
    SubtitleSyncFormat format = options.format;
    if (format == SubtitleSyncFormat::automatic) format = vtt_header ? SubtitleSyncFormat::webvtt : SubtitleSyncFormat::srt;

    SubtitleSyncReport report;
    report.format = format;
    report.transform = options.transform;
    report.input_bytes = input_bytes.size();
    if (format == SubtitleSyncFormat::webvtt && !vtt_header) {
        add_finding(report, options, SubtitleSyncFindingKind::missing_webvtt_header,
                    SubtitleSyncFindingSeverity::warning, 0U,
                    "The selected WebVTT input does not begin with a WEBVTT header; content is preserved for review.");
        report.correction_complete = false;
    }

    std::size_t next_cue_index = 0U;
    for (auto& block : blocks) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "Subtitle synchronization was cancelled while parsing cues.");
        }
        if (format == SubtitleSyncFormat::webvtt && is_vtt_non_cue_block(block)) continue;
        std::optional<std::size_t> arrow_line;
        bool malformed_timing = false;
        ParsedTimingLine parsed;
        const auto candidate_line_count = std::min<std::size_t>(block.lines.size(), 2U);
        for (std::size_t line_index = 0U; line_index < candidate_line_count; ++line_index) {
            const auto timing = parse_timing_line(block.lines[line_index], format == SubtitleSyncFormat::webvtt);
            if (!timing.contains_arrow) continue;
            if (arrow_line.has_value() || !timing.valid) {
                malformed_timing = true;
                continue;
            }
            arrow_line = line_index;
            parsed = timing;
        }
        if (!arrow_line.has_value()) {
            for (std::size_t line_index = candidate_line_count; line_index < block.lines.size(); ++line_index) {
                if (block.lines[line_index].find("-->") != std::string::npos) {
                    malformed_timing = true;
                    break;
                }
            }
        }
        if (malformed_timing || !arrow_line.has_value()) {
            const bool likely_cue = malformed_timing ||
                                    (format == SubtitleSyncFormat::srt && !block.lines.empty() &&
                                     looks_like_number(trim_ascii(block.lines.front())));
            if (likely_cue) {
                block.malformed_cue = true;
                report.correction_complete = false;
                add_finding(report, options, SubtitleSyncFindingKind::malformed_block,
                            SubtitleSyncFindingSeverity::warning, next_cue_index + 1U,
                            "A cue block has a malformed or unsupported timing line; its text and timing are preserved.");
            }
            continue;
        }
        if (*arrow_line > 1U) {
            block.malformed_cue = true;
            report.correction_complete = false;
            add_finding(report, options, SubtitleSyncFindingKind::malformed_block,
                        SubtitleSyncFindingSeverity::warning, next_cue_index + 1U,
                        "A timing line occurs after more than one cue identifier line; the block is preserved unchanged.");
            continue;
        }
        if (parsed.end.milliseconds < parsed.start.milliseconds) {
            block.malformed_cue = true;
            report.correction_complete = false;
            add_finding(report, options, SubtitleSyncFindingKind::invalid_time_range,
                        SubtitleSyncFindingSeverity::warning, next_cue_index + 1U,
                        "Cue end precedes cue start; the block is preserved unchanged.");
            continue;
        }
        if (next_cue_index >= options.maximum_cues) {
            return error(OperationErrorCode::invalid_input, "Subtitle cue count exceeds the configured limit.");
        }
        ++next_cue_index;
        block.is_cue = true;
        block.cue_index = next_cue_index;
        block.timing_line = *arrow_line;
        block.start_ms = parsed.start.milliseconds;
        block.end_ms = parsed.end.milliseconds;
        ++report.cue_count;

        std::int64_t adjusted_start = block.start_ms;
        std::int64_t adjusted_end = block.end_ms;
        bool correction_applied = options.transform != SubtitleSyncTransform::none;
        if (!transform_timestamp(block.start_ms, options, frame_numerator, frame_denominator, adjusted_start) ||
            !transform_timestamp(block.end_ms, options, frame_numerator, frame_denominator, adjusted_end)) {
            correction_applied = false;
            report.correction_complete = false;
            add_finding(report, options, SubtitleSyncFindingKind::corrected_time_out_of_range,
                        SubtitleSyncFindingSeverity::warning, block.cue_index,
                        "The selected timing transform overflowed; this cue remains at its original timestamps.");
            adjusted_start = block.start_ms;
            adjusted_end = block.end_ms;
        } else if (adjusted_start < 0 || adjusted_end < 0) {
            correction_applied = false;
            report.correction_complete = false;
            add_finding(report, options, SubtitleSyncFindingKind::negative_corrected_time,
                        SubtitleSyncFindingSeverity::warning, block.cue_index,
                        "The selected correction would produce a negative timestamp; this cue remains unchanged.");
            adjusted_start = block.start_ms;
            adjusted_end = block.end_ms;
        } else if (adjusted_start > kSubtitleSyncHardMaximumTimestampMs ||
                   adjusted_end > kSubtitleSyncHardMaximumTimestampMs || adjusted_end < adjusted_start) {
            correction_applied = false;
            report.correction_complete = false;
            add_finding(report, options, SubtitleSyncFindingKind::corrected_time_out_of_range,
                        SubtitleSyncFindingSeverity::warning, block.cue_index,
                        "The selected timing transform produced an invalid timestamp range; this cue remains unchanged.");
            adjusted_start = block.start_ms;
            adjusted_end = block.end_ms;
        }
        const bool changed = adjusted_start != block.start_ms || adjusted_end != block.end_ms;
        if (changed) {
            block.adjusted_timing_line = replace_timing_tokens(
                block.lines[*arrow_line], parsed,
                format_timestamp(adjusted_start, format == SubtitleSyncFormat::webvtt),
                format_timestamp(adjusted_end, format == SubtitleSyncFormat::webvtt));
            ++report.cues_modified;
        }
        report.cue_timings.push_back(SubtitleSyncCueTiming{block.cue_index, block.start_ms, block.end_ms,
                                                          adjusted_start, adjusted_end, correction_applied, changed});
    }

    std::optional<std::int64_t> previous_start;
    std::optional<std::int64_t> maximum_previous_end;
    for (const auto& cue : report.cue_timings) {
        if (previous_start.has_value() && cue.adjusted_start_ms < *previous_start) {
            add_finding(report, options, SubtitleSyncFindingKind::cue_out_of_order,
                        SubtitleSyncFindingSeverity::warning, cue.cue_index,
                        "Adjusted timestamps are out of chronological order in source cue order; cues were not reordered.");
        }
        if (maximum_previous_end.has_value() && cue.adjusted_start_ms < *maximum_previous_end) {
            add_finding(report, options, SubtitleSyncFindingKind::cue_overlap,
                        SubtitleSyncFindingSeverity::information, cue.cue_index,
                        "Adjusted timestamps overlap the preceding cue in source order; cue order and text are retained.");
        }
        previous_start = cue.adjusted_start_ms;
        if (!maximum_previous_end.has_value() || cue.adjusted_end_ms > *maximum_previous_end) {
            maximum_previous_end = cue.adjusted_end_ms;
        }
    }

    analyze_media_timing(report, options);
    if (cancellation.stop_requested()) {
        return error(OperationErrorCode::cancelled, "Subtitle synchronization was cancelled before preview creation.");
    }

    std::string preview;
    const auto append_bounded = [&](std::string_view part) {
        if (part.size() > options.maximum_output_bytes - preview.size()) return false;
        preview.append(part);
        return true;
    };
    bool output_ok = true;
    for (std::size_t block_index = 0U; block_index < blocks.size() && output_ok; ++block_index) {
        if (cancellation.stop_requested()) {
            return error(OperationErrorCode::cancelled, "Subtitle synchronization was cancelled while building the preview.");
        }
        const auto& block = blocks[block_index];
        if (block_index != 0U) output_ok = append_bounded("\r\n\r\n");
        for (std::size_t line_index = 0U; line_index < block.lines.size() && output_ok; ++line_index) {
            if (line_index != 0U) output_ok = append_bounded("\r\n");
            if (!output_ok) break;
            if (block.timing_line == line_index && block.adjusted_timing_line.has_value()) {
                output_ok = append_bounded(*block.adjusted_timing_line);
            } else {
                output_ok = append_bounded(block.lines[line_index]);
            }
        }
    }
    const bool has_final_newline = !decoded.empty() && (decoded.back() == '\r' || decoded.back() == '\n');
    if (output_ok && has_final_newline && !blocks.empty()) output_ok = append_bounded("\r\n");
    if (!output_ok) {
        report.preview_available = false;
        report.preview_utf8.clear();
        report.output_bytes = 0U;
    } else {
        report.output_bytes = preview.size();
        report.preview_utf8 = std::move(preview);
    }
    return report;
}

} // namespace

OperationResult<SubtitleSyncReport> synchronize_subtitles(std::string_view input_bytes,
                                                           const SubtitleSyncOptions& options,
                                                           std::stop_token cancellation) {
    return validate_and_build(input_bytes, options, cancellation);
}

std::string_view to_string(SubtitleSyncFormat format) noexcept {
    switch (format) {
    case SubtitleSyncFormat::automatic: return "automatic";
    case SubtitleSyncFormat::srt: return "srt";
    case SubtitleSyncFormat::webvtt: return "webvtt";
    }
    return "unknown";
}

std::string_view to_string(SubtitleSyncTransform transform) noexcept {
    switch (transform) {
    case SubtitleSyncTransform::none: return "none";
    case SubtitleSyncTransform::constant_offset: return "constant_offset";
    case SubtitleSyncTransform::progressive_drift: return "progressive_drift";
    case SubtitleSyncTransform::anchor_points: return "anchor_points";
    case SubtitleSyncTransform::frame_rate_conversion: return "frame_rate_conversion";
    }
    return "unknown";
}

std::string_view to_string(SubtitleSyncFindingKind kind) noexcept {
    switch (kind) {
    case SubtitleSyncFindingKind::malformed_block: return "malformed_block";
    case SubtitleSyncFindingKind::invalid_time_range: return "invalid_time_range";
    case SubtitleSyncFindingKind::missing_webvtt_header: return "missing_webvtt_header";
    case SubtitleSyncFindingKind::cue_out_of_order: return "cue_out_of_order";
    case SubtitleSyncFindingKind::cue_overlap: return "cue_overlap";
    case SubtitleSyncFindingKind::negative_corrected_time: return "negative_corrected_time";
    case SubtitleSyncFindingKind::corrected_time_out_of_range: return "corrected_time_out_of_range";
    case SubtitleSyncFindingKind::media_duration_mismatch: return "media_duration_mismatch";
    case SubtitleSyncFindingKind::non_monotonic_media_samples: return "non_monotonic_media_samples";
    }
    return "unknown";
}

std::string_view to_string(SubtitleSyncFindingSeverity severity) noexcept {
    switch (severity) {
    case SubtitleSyncFindingSeverity::information: return "information";
    case SubtitleSyncFindingSeverity::warning: return "warning";
    case SubtitleSyncFindingSeverity::error: return "error";
    }
    return "unknown";
}

std::string_view to_string(SubtitleTimingStream stream) noexcept {
    switch (stream) {
    case SubtitleTimingStream::audio: return "audio";
    case SubtitleTimingStream::video: return "video";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
