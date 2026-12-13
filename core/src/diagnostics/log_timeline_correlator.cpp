// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/log_timeline_correlator.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kCancellationInterval = 4'096U;
constexpr std::int64_t kMillisecondsPerSecond = 1'000LL;
constexpr std::int64_t kMillisecondsPerMinute = 60LL * kMillisecondsPerSecond;
constexpr std::int64_t kMillisecondsPerDay = 24LL * 60LL * kMillisecondsPerMinute;

struct ParsedTimestamp {
    std::int64_t unix_milliseconds{};
    std::size_t raw_start{};
    std::size_t raw_end{};
    std::size_t message_start{};
};

struct ZoneParse {
    int offset_minutes{};
    std::size_t end{};
};

struct EventGroup {
    LogTimelineEvent event;
    std::string_view identity_message;
};

using EventKey = std::pair<std::optional<std::int64_t>, std::string_view>;

[[nodiscard]] bool is_ascii_digit(char value) noexcept { return value >= '0' && value <= '9'; }

[[nodiscard]] char ascii_lower(char value) noexcept {
    return value >= 'A' && value <= 'Z' ? static_cast<char>(value + ('a' - 'A')) : value;
}

[[nodiscard]] bool equals_ascii_case_insensitive(std::string_view value, std::string_view expected) noexcept {
    if (value.size() != expected.size()) {
        return false;
    }
    for (std::size_t index = 0U; index < value.size(); ++index) {
        if (ascii_lower(value[index]) != ascii_lower(expected[index])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool parse_number(std::string_view text, std::size_t& cursor, std::size_t minimum_digits,
                                std::size_t maximum_digits, int& value) noexcept {
    const auto start = cursor;
    value = 0;
    while (cursor < text.size() && cursor - start < maximum_digits && is_ascii_digit(text[cursor])) {
        value = value * 10 + (text[cursor] - '0');
        ++cursor;
    }
    return cursor - start >= minimum_digits;
}

[[nodiscard]] bool parse_fixed_number(std::string_view text, std::size_t& cursor, std::size_t digits,
                                      int& value) noexcept {
    return parse_number(text, cursor, digits, digits, value);
}

[[nodiscard]] bool is_space(char value) noexcept { return value == ' ' || value == '\t'; }

void skip_spaces(std::string_view text, std::size_t& cursor) noexcept {
    while (cursor < text.size() && is_space(text[cursor])) {
        ++cursor;
    }
}

[[nodiscard]] std::optional<int> month_number(std::string_view value) noexcept {
    constexpr std::array<std::string_view, 12U> months{"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                       "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    for (std::size_t index = 0U; index < months.size(); ++index) {
        if (equals_ascii_case_insensitive(value, months[index])) {
            return static_cast<int>(index + 1U);
        }
    }
    return std::nullopt;
}

[[nodiscard]] bool make_timestamp(int year_value, int month_value, int day_value, int hour_value,
                                  int minute_value, int second_value, int millisecond_value,
                                  int timezone_offset_minutes, std::int64_t& result) noexcept {
    if (year_value < 1 || year_value > 9999 || month_value < 1 || month_value > 12 || day_value < 1 ||
        day_value > 31 || hour_value < 0 || hour_value > 23 || minute_value < 0 || minute_value > 59 ||
        second_value < 0 || second_value > 60 || millisecond_value < 0 || millisecond_value > 999 ||
        timezone_offset_minutes < -1'439 || timezone_offset_minutes > 1'439) {
        return false;
    }
    const std::chrono::year_month_day date{std::chrono::year{year_value},
                                           std::chrono::month{static_cast<unsigned>(month_value)},
                                           std::chrono::day{static_cast<unsigned>(day_value)}};
    if (!date.ok()) {
        return false;
    }
    const auto day_milliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::sys_days{date}.time_since_epoch())
            .count();
    const auto local_milliseconds = day_milliseconds +
                                    (static_cast<std::int64_t>(hour_value) * 3'600LL +
                                     static_cast<std::int64_t>(minute_value) * 60LL + second_value) *
                                        kMillisecondsPerSecond +
                                    millisecond_value;
    result = local_milliseconds - static_cast<std::int64_t>(timezone_offset_minutes) * kMillisecondsPerMinute;
    return true;
}

[[nodiscard]] bool parse_fraction(std::string_view text, std::size_t& cursor, int& milliseconds) noexcept {
    milliseconds = 0;
    if (cursor >= text.size() || (text[cursor] != '.' && text[cursor] != ',')) {
        return true;
    }
    ++cursor;
    const auto start = cursor;
    int digit_count = 0;
    while (cursor < text.size() && is_ascii_digit(text[cursor])) {
        if (digit_count < 3) {
            milliseconds = milliseconds * 10 + (text[cursor] - '0');
        }
        ++digit_count;
        ++cursor;
    }
    if (digit_count == 0 || digit_count > 9) {
        return false;
    }
    while (digit_count < 3) {
        milliseconds *= 10;
        ++digit_count;
    }
    return cursor > start;
}

[[nodiscard]] std::optional<ZoneParse> parse_zone(std::string_view text, std::size_t cursor,
                                                  int default_offset_minutes,
                                                  bool allow_rfc_named_zones = false) noexcept {
    const auto no_zone_end = cursor;
    skip_spaces(text, cursor);
    if (cursor >= text.size()) {
        return ZoneParse{default_offset_minutes, no_zone_end};
    }
    if (text[cursor] == 'Z' || text[cursor] == 'z') {
        ++cursor;
        if (cursor < text.size() && std::isalnum(static_cast<unsigned char>(text[cursor])) != 0) {
            return std::nullopt;
        }
        return ZoneParse{0, cursor};
    }
    for (const auto zone : {std::string_view{"UTC"}, std::string_view{"GMT"}}) {
        if (cursor + zone.size() <= text.size() &&
            equals_ascii_case_insensitive(text.substr(cursor, zone.size()), zone)) {
            const auto end = cursor + zone.size();
            if (end < text.size() && std::isalnum(static_cast<unsigned char>(text[end])) != 0) {
                return std::nullopt;
            }
            return ZoneParse{0, end};
        }
    }
    if (allow_rfc_named_zones &&
        ((text[cursor] >= 'A' && text[cursor] <= 'Z') || (text[cursor] >= 'a' && text[cursor] <= 'z'))) {
        auto end = cursor;
        while (end < text.size() &&
               ((text[end] >= 'A' && text[end] <= 'Z') || (text[end] >= 'a' && text[end] <= 'z'))) {
            ++end;
        }
        const auto abbreviation = text.substr(cursor, end - cursor);
        constexpr std::array<std::pair<std::string_view, int>, 8U> obsolete_zones{
            std::pair<std::string_view, int>{"EST", -300}, std::pair<std::string_view, int>{"EDT", -240},
            std::pair<std::string_view, int>{"CST", -360}, std::pair<std::string_view, int>{"CDT", -300},
            std::pair<std::string_view, int>{"MST", -420}, std::pair<std::string_view, int>{"MDT", -360},
            std::pair<std::string_view, int>{"PST", -480}, std::pair<std::string_view, int>{"PDT", -420}};
        for (const auto& [name, offset_minutes] : obsolete_zones) {
            if (equals_ascii_case_insensitive(abbreviation, name)) {
                return ZoneParse{offset_minutes, end};
            }
        }
        if (abbreviation.size() == 1U) {
            const char zone = abbreviation.front() >= 'a' && abbreviation.front() <= 'z'
                                  ? static_cast<char>(abbreviation.front() - ('a' - 'A'))
                                  : abbreviation.front();
            if (zone >= 'A' && zone <= 'I') {
                return ZoneParse{(zone - 'A' + 1) * 60, end};
            }
            if (zone >= 'K' && zone <= 'M') {
                return ZoneParse{(zone - 'A') * 60, end};
            }
            if (zone >= 'N' && zone <= 'Y') {
                return ZoneParse{-(zone - 'N' + 1) * 60, end};
            }
        }
        // UT and military Z are recognized UTC aliases. Z is handled above.
        if (equals_ascii_case_insensitive(abbreviation, "UT")) {
            return ZoneParse{0, end};
        }
    }
    if (text[cursor] != '+' && text[cursor] != '-') {
        return ZoneParse{default_offset_minutes, no_zone_end};
    }
    const auto sign = text[cursor] == '+' ? 1 : -1;
    ++cursor;
    int hours = 0;
    int minutes = 0;
    if (!parse_fixed_number(text, cursor, 2U, hours)) {
        return std::nullopt;
    }
    if (cursor < text.size() && text[cursor] == ':') {
        ++cursor;
    }
    if (!parse_fixed_number(text, cursor, 2U, minutes) || hours > 23 || minutes > 59 ||
        (cursor < text.size() && is_ascii_digit(text[cursor]))) {
        return std::nullopt;
    }
    return ZoneParse{sign * (hours * 60 + minutes), cursor};
}

[[nodiscard]] std::size_t message_after_timestamp(std::string_view line, std::size_t cursor) noexcept {
    skip_spaces(line, cursor);
    if (cursor < line.size() && (line[cursor] == '|' || line[cursor] == ':' || line[cursor] == '>')) {
        ++cursor;
        skip_spaces(line, cursor);
    } else if (cursor + 1U < line.size() && line[cursor] == '-' && is_space(line[cursor + 1U])) {
        ++cursor;
        skip_spaces(line, cursor);
    }
    return cursor;
}

[[nodiscard]] std::optional<ParsedTimestamp>
finish_parsed_timestamp(std::string_view line, std::size_t raw_start, std::size_t timestamp_end,
                        std::int64_t unix_milliseconds, bool bracketed) noexcept {
    auto raw_end = timestamp_end;
    auto message_start = timestamp_end;
    if (bracketed) {
        skip_spaces(line, message_start);
        if (message_start >= line.size() || line[message_start] != ']') {
            return std::nullopt;
        }
        raw_end = message_start + 1U;
        ++message_start;
    }
    message_start = message_after_timestamp(line, message_start);
    return ParsedTimestamp{unix_milliseconds, raw_start, raw_end, message_start};
}

[[nodiscard]] std::optional<ParsedTimestamp>
parse_iso_timestamp(std::string_view line, std::size_t start, int default_timezone_offset_minutes) noexcept {
    const bool bracketed = start < line.size() && line[start] == '[';
    const auto raw_start = start;
    auto cursor = start + (bracketed ? 1U : 0U);
    int year_value = 0;
    int month_value = 0;
    int day_value = 0;
    int hour_value = 0;
    int minute_value = 0;
    int second_value = 0;
    if (!parse_fixed_number(line, cursor, 4U, year_value) || cursor >= line.size() ||
        (line[cursor] != '-' && line[cursor] != '/')) {
        return std::nullopt;
    }
    const auto date_separator = line[cursor++];
    if (!parse_fixed_number(line, cursor, 2U, month_value) || cursor >= line.size() ||
        line[cursor++] != date_separator || !parse_fixed_number(line, cursor, 2U, day_value) ||
        cursor >= line.size()) {
        return std::nullopt;
    }
    if (line[cursor] == 'T' || line[cursor] == 't') {
        ++cursor;
    } else if (line[cursor] == ' ') {
        skip_spaces(line, cursor);
    } else {
        return std::nullopt;
    }
    if (!parse_fixed_number(line, cursor, 2U, hour_value) || cursor >= line.size() || line[cursor++] != ':' ||
        !parse_fixed_number(line, cursor, 2U, minute_value) || cursor >= line.size() ||
        line[cursor++] != ':' || !parse_fixed_number(line, cursor, 2U, second_value)) {
        return std::nullopt;
    }
    int milliseconds = 0;
    if (!parse_fraction(line, cursor, milliseconds)) {
        return std::nullopt;
    }
    const auto zone = parse_zone(line, cursor, default_timezone_offset_minutes);
    if (!zone) {
        return std::nullopt;
    }
    std::int64_t unix_milliseconds = 0;
    if (!make_timestamp(year_value, month_value, day_value, hour_value, minute_value, second_value,
                        milliseconds, zone->offset_minutes, unix_milliseconds)) {
        return std::nullopt;
    }
    return finish_parsed_timestamp(line, raw_start, zone->end, unix_milliseconds, bracketed);
}

[[nodiscard]] std::optional<ParsedTimestamp>
parse_apache_timestamp(std::string_view line, std::size_t start,
                       int default_timezone_offset_minutes) noexcept {
    if (start >= line.size() || line[start] != '[') {
        return std::nullopt;
    }
    auto cursor = start + 1U;
    int day_value = 0;
    if (!parse_number(line, cursor, 1U, 2U, day_value) || cursor >= line.size() || line[cursor++] != '/') {
        return std::nullopt;
    }
    if (cursor + 3U > line.size()) {
        return std::nullopt;
    }
    const auto month_value = month_number(line.substr(cursor, 3U));
    if (!month_value) {
        return std::nullopt;
    }
    cursor += 3U;
    if (cursor >= line.size() || line[cursor++] != '/') {
        return std::nullopt;
    }
    int year_value = 0;
    int hour_value = 0;
    int minute_value = 0;
    int second_value = 0;
    if (!parse_fixed_number(line, cursor, 4U, year_value) || cursor >= line.size() || line[cursor++] != ':' ||
        !parse_fixed_number(line, cursor, 2U, hour_value) || cursor >= line.size() || line[cursor++] != ':' ||
        !parse_fixed_number(line, cursor, 2U, minute_value) || cursor >= line.size() ||
        line[cursor++] != ':' || !parse_fixed_number(line, cursor, 2U, second_value)) {
        return std::nullopt;
    }
    int milliseconds = 0;
    if (!parse_fraction(line, cursor, milliseconds)) {
        return std::nullopt;
    }
    const auto zone = parse_zone(line, cursor, default_timezone_offset_minutes);
    if (!zone) {
        return std::nullopt;
    }
    std::int64_t unix_milliseconds = 0;
    if (!make_timestamp(year_value, *month_value, day_value, hour_value, minute_value, second_value,
                        milliseconds, zone->offset_minutes, unix_milliseconds)) {
        return std::nullopt;
    }
    return finish_parsed_timestamp(line, start, zone->end, unix_milliseconds, true);
}

[[nodiscard]] std::optional<ParsedTimestamp>
parse_rfc2822_timestamp(std::string_view line, std::size_t start,
                        int default_timezone_offset_minutes) noexcept {
    auto cursor = start;
    const auto comma = line.find(',', cursor);
    if (comma != std::string_view::npos && comma - cursor <= 3U) {
        cursor = comma + 1U;
        skip_spaces(line, cursor);
    }
    const auto raw_start = start;
    int day_value = 0;
    if (!parse_number(line, cursor, 1U, 2U, day_value) || cursor >= line.size() || !is_space(line[cursor])) {
        return std::nullopt;
    }
    skip_spaces(line, cursor);
    if (cursor + 3U > line.size()) {
        return std::nullopt;
    }
    const auto month_value = month_number(line.substr(cursor, 3U));
    if (!month_value) {
        return std::nullopt;
    }
    cursor += 3U;
    if (cursor >= line.size() || !is_space(line[cursor])) {
        return std::nullopt;
    }
    skip_spaces(line, cursor);
    int year_value = 0;
    if (!parse_fixed_number(line, cursor, 4U, year_value) || cursor >= line.size() ||
        !is_space(line[cursor])) {
        return std::nullopt;
    }
    skip_spaces(line, cursor);
    int hour_value = 0;
    int minute_value = 0;
    int second_value = 0;
    if (!parse_fixed_number(line, cursor, 2U, hour_value) || cursor >= line.size() || line[cursor++] != ':' ||
        !parse_fixed_number(line, cursor, 2U, minute_value) || cursor >= line.size() ||
        line[cursor++] != ':' || !parse_fixed_number(line, cursor, 2U, second_value)) {
        return std::nullopt;
    }
    int milliseconds = 0;
    if (!parse_fraction(line, cursor, milliseconds)) {
        return std::nullopt;
    }
    const auto zone = parse_zone(line, cursor, default_timezone_offset_minutes, true);
    if (!zone) {
        return std::nullopt;
    }
    std::int64_t unix_milliseconds = 0;
    if (!make_timestamp(year_value, *month_value, day_value, hour_value, minute_value, second_value,
                        milliseconds, zone->offset_minutes, unix_milliseconds)) {
        return std::nullopt;
    }
    return finish_parsed_timestamp(line, raw_start, zone->end, unix_milliseconds, false);
}

[[nodiscard]] std::optional<ParsedTimestamp> parse_syslog_timestamp(std::string_view line, std::size_t start,
                                                                    int default_timezone_offset_minutes,
                                                                    int default_year) noexcept {
    if (start + 3U > line.size()) {
        return std::nullopt;
    }
    const auto month_value = month_number(line.substr(start, 3U));
    if (!month_value) {
        return std::nullopt;
    }
    auto cursor = start + 3U;
    if (cursor >= line.size() || !is_space(line[cursor])) {
        return std::nullopt;
    }
    skip_spaces(line, cursor);
    const auto raw_start = start;
    int day_value = 0;
    if (!parse_number(line, cursor, 1U, 2U, day_value) || cursor >= line.size() || !is_space(line[cursor])) {
        return std::nullopt;
    }
    skip_spaces(line, cursor);
    int hour_value = 0;
    int minute_value = 0;
    int second_value = 0;
    if (!parse_fixed_number(line, cursor, 2U, hour_value) || cursor >= line.size() || line[cursor++] != ':' ||
        !parse_fixed_number(line, cursor, 2U, minute_value) || cursor >= line.size() ||
        line[cursor++] != ':' || !parse_fixed_number(line, cursor, 2U, second_value)) {
        return std::nullopt;
    }
    int milliseconds = 0;
    if (!parse_fraction(line, cursor, milliseconds)) {
        return std::nullopt;
    }
    const auto zone = parse_zone(line, cursor, default_timezone_offset_minutes);
    if (!zone) {
        return std::nullopt;
    }
    std::int64_t unix_milliseconds = 0;
    if (!make_timestamp(default_year, *month_value, day_value, hour_value, minute_value, second_value,
                        milliseconds, zone->offset_minutes, unix_milliseconds)) {
        return std::nullopt;
    }
    return finish_parsed_timestamp(line, raw_start, zone->end, unix_milliseconds, false);
}

[[nodiscard]] std::optional<ParsedTimestamp>
parse_us_timestamp(std::string_view line, std::size_t start, int default_timezone_offset_minutes) noexcept {
    auto cursor = start;
    const auto raw_start = start;
    int month_value = 0;
    int day_value = 0;
    int year_value = 0;
    if (!parse_number(line, cursor, 1U, 2U, month_value) || cursor >= line.size() || line[cursor++] != '/' ||
        !parse_number(line, cursor, 1U, 2U, day_value) || cursor >= line.size() || line[cursor++] != '/' ||
        !parse_fixed_number(line, cursor, 4U, year_value) || cursor >= line.size() ||
        !is_space(line[cursor])) {
        return std::nullopt;
    }
    skip_spaces(line, cursor);
    int hour_value = 0;
    int minute_value = 0;
    int second_value = 0;
    if (!parse_number(line, cursor, 1U, 2U, hour_value) || cursor >= line.size() || line[cursor++] != ':' ||
        !parse_fixed_number(line, cursor, 2U, minute_value) || cursor >= line.size() ||
        line[cursor++] != ':' || !parse_fixed_number(line, cursor, 2U, second_value)) {
        return std::nullopt;
    }
    int milliseconds = 0;
    if (!parse_fraction(line, cursor, milliseconds)) {
        return std::nullopt;
    }
    auto zone_cursor = cursor;
    skip_spaces(line, zone_cursor);
    if (zone_cursor + 2U <= line.size() &&
        (equals_ascii_case_insensitive(line.substr(zone_cursor, 2U), "AM") ||
         equals_ascii_case_insensitive(line.substr(zone_cursor, 2U), "PM"))) {
        const bool afternoon = ascii_lower(line[zone_cursor]) == 'p';
        if (hour_value < 1 || hour_value > 12) {
            return std::nullopt;
        }
        hour_value = hour_value % 12 + (afternoon ? 12 : 0);
        cursor = zone_cursor + 2U;
    }
    const auto zone = parse_zone(line, cursor, default_timezone_offset_minutes);
    if (!zone) {
        return std::nullopt;
    }
    std::int64_t unix_milliseconds = 0;
    if (!make_timestamp(year_value, month_value, day_value, hour_value, minute_value, second_value,
                        milliseconds, zone->offset_minutes, unix_milliseconds)) {
        return std::nullopt;
    }
    return finish_parsed_timestamp(line, raw_start, zone->end, unix_milliseconds, false);
}

[[nodiscard]] std::optional<ParsedTimestamp> parse_epoch_timestamp(std::string_view line,
                                                                   std::size_t start) noexcept {
    auto cursor = start;
    const auto raw_start = start;
    if (line.substr(cursor).starts_with("epoch:")) {
        cursor += 6U;
    } else if (line.substr(cursor).starts_with("ts=")) {
        cursor += 3U;
    } else if (cursor < line.size() && line[cursor] == '@') {
        ++cursor;
    }
    const auto digits_start = cursor;
    std::uint64_t value = 0U;
    while (cursor < line.size() && is_ascii_digit(line[cursor])) {
        const auto digit = static_cast<std::uint64_t>(line[cursor] - '0');
        if (value > (static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) - digit) / 10U) {
            return std::nullopt;
        }
        value = value * 10U + digit;
        ++cursor;
    }
    const auto digit_count = cursor - digits_start;
    std::int64_t milliseconds = 0;
    if (digit_count == 10U) {
        milliseconds = static_cast<std::int64_t>(value) * kMillisecondsPerSecond;
        if (cursor < line.size() && (line[cursor] == '.' || line[cursor] == ',')) {
            int fractional_milliseconds = 0;
            if (!parse_fraction(line, cursor, fractional_milliseconds)) {
                return std::nullopt;
            }
            milliseconds += fractional_milliseconds;
        }
    } else if (digit_count == 13U) {
        milliseconds = static_cast<std::int64_t>(value);
    } else if (digit_count == 16U) {
        milliseconds = static_cast<std::int64_t>(value / 1'000U);
    } else {
        return std::nullopt;
    }
    if (cursor < line.size() && (is_ascii_digit(line[cursor]) || line[cursor] == '.')) {
        return std::nullopt;
    }
    const auto raw_end = cursor;
    const auto message_start = message_after_timestamp(line, cursor);
    return ParsedTimestamp{milliseconds, raw_start, raw_end, message_start};
}

[[nodiscard]] std::optional<ParsedTimestamp> parse_timestamp(std::string_view line,
                                                             const LogTimelineOptions& options) noexcept {
    auto start = std::size_t{0U};
    skip_spaces(line, start);
    if (start >= line.size()) {
        return std::nullopt;
    }
    if (auto timestamp = parse_iso_timestamp(line, start, options.default_timezone_offset_minutes)) {
        return timestamp;
    }
    if (line[start] == '[') {
        if (auto timestamp = parse_apache_timestamp(line, start, options.default_timezone_offset_minutes)) {
            return timestamp;
        }
    }
    if (auto timestamp = parse_rfc2822_timestamp(line, start, options.default_timezone_offset_minutes)) {
        return timestamp;
    }
    if (auto timestamp = parse_syslog_timestamp(line, start, options.default_timezone_offset_minutes,
                                                options.syslog_default_year)) {
        return timestamp;
    }
    if (auto timestamp = parse_us_timestamp(line, start, options.default_timezone_offset_minutes)) {
        return timestamp;
    }
    return parse_epoch_timestamp(line, start);
}

[[nodiscard]] bool is_utf8_continuation(unsigned char value) noexcept { return (value & 0xC0U) == 0x80U; }

[[nodiscard]] bool is_valid_utf8(std::string_view text, std::stop_token cancellation) noexcept {
    std::size_t cursor = 0U;
    while (cursor < text.size()) {
        if ((cursor & (kCancellationInterval - 1U)) == 0U && cancellation.stop_requested()) {
            return false;
        }
        const auto first = static_cast<unsigned char>(text[cursor]);
        if (first <= 0x7FU) {
            ++cursor;
            continue;
        }
        std::size_t width = 0U;
        unsigned char minimum_second = 0x80U;
        unsigned char maximum_second = 0xBFU;
        if (first >= 0xC2U && first <= 0xDFU) {
            width = 2U;
        } else if (first == 0xE0U) {
            width = 3U;
            minimum_second = 0xA0U;
        } else if ((first >= 0xE1U && first <= 0xECU) || (first >= 0xEEU && first <= 0xEFU)) {
            width = 3U;
        } else if (first == 0xEDU) {
            width = 3U;
            maximum_second = 0x9FU;
        } else if (first == 0xF0U) {
            width = 4U;
            minimum_second = 0x90U;
        } else if (first >= 0xF1U && first <= 0xF3U) {
            width = 4U;
        } else if (first == 0xF4U) {
            width = 4U;
            maximum_second = 0x8FU;
        } else {
            return false;
        }
        if (width > text.size() - cursor) {
            return false;
        }
        const auto second = static_cast<unsigned char>(text[cursor + 1U]);
        if (second < minimum_second || second > maximum_second) {
            return false;
        }
        for (std::size_t offset = 2U; offset < width; ++offset) {
            if (!is_utf8_continuation(static_cast<unsigned char>(text[cursor + offset]))) {
                return false;
            }
        }
        cursor += width;
    }
    return true;
}

[[nodiscard]] bool is_valid_source_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > kLogTimelineMaximumSourceNameBytes) {
        return false;
    }
    for (const auto value : name) {
        const auto byte = static_cast<unsigned char>(value);
        if (byte < 0x20U || byte == 0x7FU) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string_view trim_line(std::string_view line) noexcept {
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t' || line.front() == '\r')) {
        line.remove_prefix(1U);
    }
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) {
        line.remove_suffix(1U);
    }
    return line;
}

[[nodiscard]] std::string_view event_message(std::string_view line,
                                             const std::optional<ParsedTimestamp>& timestamp) noexcept {
    if (!timestamp) {
        return trim_line(line);
    }
    return trim_line(line.substr(timestamp->message_start));
}

[[nodiscard]] bool add_clock_offset(std::int64_t timestamp, std::int64_t offset,
                                    std::int64_t& result) noexcept {
    if ((offset > 0 && timestamp > std::numeric_limits<std::int64_t>::max() - offset) ||
        (offset < 0 && timestamp < std::numeric_limits<std::int64_t>::min() - offset)) {
        return false;
    }
    result = timestamp + offset;
    return true;
}

[[nodiscard]] bool validate_options(const LogTimelineOptions& options, std::string& message) {
    if (options.maximum_sources == 0U || options.maximum_sources > kLogTimelineMaximumSources ||
        options.maximum_input_bytes == 0U || options.maximum_input_bytes > kLogTimelineMaximumInputBytes ||
        options.maximum_events == 0U || options.maximum_events > kLogTimelineMaximumEvents ||
        options.maximum_line_bytes == 0U || options.maximum_line_bytes > kLogTimelineMaximumLineBytes ||
        options.maximum_result_bytes == 0U || options.maximum_result_bytes > kLogTimelineMaximumResultBytes) {
        message = "One or more Log Timeline limits are zero or exceed their hard maximum.";
        return false;
    }
    if (options.default_timezone_offset_minutes < -1'439 || options.default_timezone_offset_minutes > 1'439 ||
        options.syslog_default_year < 1 || options.syslog_default_year > 9999) {
        message = "The default timezone offset or syslog year is outside its supported range.";
        return false;
    }
    return true;
}

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled_error() {
    return OperationError{OperationErrorCode::cancelled, "Log Timeline operation was cancelled."};
}

[[nodiscard]] std::size_t occurrence_result_cost(const LogTimelineSourceView& source,
                                                 std::string_view raw_timestamp) noexcept {
    return sizeof(LogTimelineOccurrence) + source.name.size() + raw_timestamp.size();
}

} // namespace

OperationResult<LogTimelineReport> correlate_log_timeline(std::span<const LogTimelineSourceView> sources,
                                                          const LogTimelineOptions& options,
                                                          std::stop_token cancellation) {
    std::string options_error;
    if (!validate_options(options, options_error)) {
        return invalid_input(std::move(options_error));
    }
    if (sources.size() > options.maximum_sources) {
        return invalid_input("The log source count exceeds its configured limit.");
    }
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }

    std::size_t total_input_bytes = 0U;
    std::set<std::string_view, std::less<>> source_names;
    for (const auto& source : sources) {
        if (!is_valid_source_name(source.name) ||
            source.clock_offset_milliseconds < -kLogTimelineMaximumClockOffsetMilliseconds ||
            source.clock_offset_milliseconds > kLogTimelineMaximumClockOffsetMilliseconds) {
            return invalid_input("A source name or clock offset is outside its supported range.");
        }
        if (!source_names.insert(source.name).second) {
            return invalid_input("Log source names must be unique.");
        }
        if (source.text.size() > options.maximum_input_bytes - total_input_bytes) {
            return invalid_input("The total log input exceeds its configured byte limit.");
        }
        total_input_bytes += source.text.size();
    }

    for (const auto& source : sources) {
        if (cancellation.stop_requested()) {
            return cancelled_error();
        }
        if (!is_valid_utf8(source.name, cancellation) || !is_valid_utf8(source.text, cancellation)) {
            if (cancellation.stop_requested()) {
                return cancelled_error();
            }
            return invalid_input("Log source names and contents must be valid UTF-8.");
        }
    }

    LogTimelineReport report;
    report.source_count = sources.size();
    report.input_bytes = total_input_bytes;
    std::vector<EventGroup> groups;
    std::map<EventKey, std::size_t> group_index;
    bool stop_processing = false;

    for (const auto& source : sources) {
        std::size_t line_number = 1U;
        std::size_t line_start = 0U;
        while (line_start < source.text.size()) {
            if (cancellation.stop_requested()) {
                return cancelled_error();
            }
            const auto newline = source.text.find('\n', line_start);
            const auto line_end = newline == std::string_view::npos ? source.text.size() : newline;
            auto line = source.text.substr(line_start, line_end - line_start);
            if (!line.empty() && line.back() == '\r') {
                line.remove_suffix(1U);
            }
            const auto trimmed = trim_line(line);
            if (trimmed.empty()) {
                ++report.ignored_blank_line_count;
            } else {
                if (report.input_event_line_count >= options.maximum_events) {
                    report.events_truncated = true;
                    stop_processing = true;
                    break;
                }
                ++report.input_event_line_count;
                if (line.size() > options.maximum_line_bytes) {
                    ++report.oversized_line_count;
                } else {
                    const auto parsed_timestamp = parse_timestamp(line, options);
                    const auto message = event_message(line, parsed_timestamp);
                    std::optional<std::int64_t> normalized_timestamp;
                    std::string_view raw_timestamp;
                    if (parsed_timestamp) {
                        raw_timestamp = line.substr(parsed_timestamp->raw_start,
                                                    parsed_timestamp->raw_end - parsed_timestamp->raw_start);
                        std::int64_t normalized_value = 0;
                        if (!add_clock_offset(parsed_timestamp->unix_milliseconds,
                                              source.clock_offset_milliseconds, normalized_value)) {
                            return invalid_input(
                                "A timestamp plus its clock offset exceeds the supported range.");
                        }
                        normalized_timestamp = normalized_value;
                        ++report.timestamped_occurrence_count;
                    } else {
                        ++report.missing_timestamp_occurrence_count;
                    }

                    const EventKey key{normalized_timestamp, message};
                    const auto existing = group_index.find(key);
                    const auto occurrence_cost = occurrence_result_cost(source, raw_timestamp);
                    const auto new_group_cost =
                        sizeof(LogTimelineEvent) + (options.include_message_content ? message.size() : 0U);
                    const auto additional_cost =
                        occurrence_cost + (existing == group_index.end() ? new_group_cost : 0U);
                    if (report.result_bytes > options.maximum_result_bytes ||
                        additional_cost > options.maximum_result_bytes - report.result_bytes) {
                        report.result_truncated = true;
                        report.events_truncated = true;
                        stop_processing = true;
                        break;
                    }
                    report.result_bytes += additional_cost;

                    LogTimelineOccurrence occurrence{
                        std::string(source.name), line_number,
                        parsed_timestamp ? std::optional<std::int64_t>{parsed_timestamp->unix_milliseconds}
                                         : std::nullopt,
                        source.clock_offset_milliseconds, std::string(raw_timestamp)};
                    if (existing == group_index.end()) {
                        LogTimelineEvent event;
                        event.normalized_timestamp_unix_milliseconds = normalized_timestamp;
                        if (options.include_message_content) {
                            event.message = std::string(message);
                        }
                        event.occurrences.push_back(std::move(occurrence));
                        group_index.emplace(key, groups.size());
                        groups.push_back({std::move(event), message});
                    } else {
                        auto& event = groups[existing->second].event;
                        event.occurrences.push_back(std::move(occurrence));
                        ++event.duplicate_count;
                        ++report.duplicate_occurrence_count;
                    }
                }
            }
            if (newline == std::string_view::npos) {
                break;
            }
            line_start = newline + 1U;
            ++line_number;
        }
        if (stop_processing) {
            break;
        }
    }

    for (auto& group : groups) {
        if (cancellation.stop_requested()) {
            return cancelled_error();
        }
        std::sort(group.event.occurrences.begin(), group.event.occurrences.end(),
                  [](const LogTimelineOccurrence& left, const LogTimelineOccurrence& right) {
                      if (left.source_name != right.source_name) {
                          return left.source_name < right.source_name;
                      }
                      return left.line_number < right.line_number;
                  });
    }
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    std::sort(groups.begin(), groups.end(), [](const EventGroup& left, const EventGroup& right) {
        const auto& left_time = left.event.normalized_timestamp_unix_milliseconds;
        const auto& right_time = right.event.normalized_timestamp_unix_milliseconds;
        if (left_time.has_value() != right_time.has_value()) {
            return left_time.has_value();
        }
        if (left_time && right_time && *left_time != *right_time) {
            return *left_time < *right_time;
        }
        if (left.identity_message != right.identity_message) {
            return left.identity_message < right.identity_message;
        }
        if (left.event.occurrences.empty() || right.event.occurrences.empty()) {
            return left.event.occurrences.size() < right.event.occurrences.size();
        }
        if (left.event.occurrences.front().source_name != right.event.occurrences.front().source_name) {
            return left.event.occurrences.front().source_name < right.event.occurrences.front().source_name;
        }
        return left.event.occurrences.front().line_number < right.event.occurrences.front().line_number;
    });
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    report.events.reserve(groups.size());
    for (auto& group : groups) {
        report.events.push_back(std::move(group.event));
    }
    return report;
}

} // namespace nudglet::diagnostics
