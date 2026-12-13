// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/ics_calendar_repair.h"

#include <unicode/ucnv.h>
#include <unicode/ucnv_err.h>
#include <unicode/ustring.h>
#include <unicode/utypes.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] char upper_ascii(char value) noexcept {
    return value >= 'a' && value <= 'z' ? static_cast<char>(value - ('a' - 'A')) : value;
}

[[nodiscard]] std::string upper_ascii(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), [](char character) {
        return upper_ascii(character);
    });
    return result;
}

[[nodiscard]] bool is_valid_utf8(std::string_view value) {
    if (value.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) return false;
    UErrorCode status = U_ZERO_ERROR;
    std::int32_t length = 0;
    u_strFromUTF8(nullptr, 0, &length, value.data(), static_cast<std::int32_t>(value.size()), &status);
    return status == U_BUFFER_OVERFLOW_ERROR || U_SUCCESS(status);
}

[[nodiscard]] std::optional<std::string> decode_with_icu(std::string_view bytes, std::string_view encoding) {
    if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) return std::nullopt;
    const std::string name(encoding);
    UErrorCode status = U_ZERO_ERROR;
    UConverter* converter = ucnv_open(name.c_str(), &status);
    if (U_FAILURE(status) || converter == nullptr) {
        if (converter != nullptr) ucnv_close(converter);
        return std::nullopt;
    }
    UConverterToUCallback old_callback{};
    const void* old_context{};
    ucnv_setToUCallBack(converter, UCNV_TO_U_CALLBACK_STOP, nullptr, &old_callback, &old_context, &status);
    if (U_FAILURE(status)) {
        ucnv_close(converter);
        return std::nullopt;
    }
    status = U_ZERO_ERROR;
    const auto* source = reinterpret_cast<const char*>(bytes.data());
    const auto source_length = static_cast<std::int32_t>(bytes.size());
    std::int32_t utf16_length = ucnv_toUChars(converter, nullptr, 0, source, source_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) {
        ucnv_close(converter);
        return std::nullopt;
    }
    status = U_ZERO_ERROR;
    std::vector<UChar> utf16(static_cast<std::size_t>(utf16_length) + 1U);
    utf16_length = ucnv_toUChars(converter, utf16.data(), static_cast<std::int32_t>(utf16.size()), source,
                                 source_length, &status);
    ucnv_close(converter);
    if (U_FAILURE(status)) return std::nullopt;
    status = U_ZERO_ERROR;
    std::int32_t utf8_length = 0;
    u_strToUTF8(nullptr, 0, &utf8_length, utf16.data(), utf16_length, &status);
    if (status != U_BUFFER_OVERFLOW_ERROR && U_FAILURE(status)) return std::nullopt;
    status = U_ZERO_ERROR;
    std::string result(static_cast<std::size_t>(utf8_length), '\0');
    u_strToUTF8(result.data(), utf8_length, nullptr, utf16.data(), utf16_length, &status);
    if (U_FAILURE(status)) return std::nullopt;
    return result;
}

[[nodiscard]] bool icu_encoding_available(std::string_view encoding) {
    const std::string name(encoding);
    UErrorCode status = U_ZERO_ERROR;
    UConverter* converter = ucnv_open(name.c_str(), &status);
    if (converter != nullptr) ucnv_close(converter);
    return U_SUCCESS(status) && converter != nullptr;
}

struct DecodedInput {
    std::string text;
    std::string encoding;
    bool converted{};
};

[[nodiscard]] std::optional<DecodedInput> decode_input(std::string_view input, std::string_view explicit_encoding) {
    if (input.size() >= 3U && static_cast<unsigned char>(input[0]) == 0xefU &&
        static_cast<unsigned char>(input[1]) == 0xbbU && static_cast<unsigned char>(input[2]) == 0xbfU) {
        const auto text = input.substr(3U);
        if (!is_valid_utf8(text)) return std::nullopt;
        return DecodedInput{std::string(text), "UTF-8 BOM", false};
    }
    if (input.size() >= 2U && static_cast<unsigned char>(input[0]) == 0xffU &&
        static_cast<unsigned char>(input[1]) == 0xfeU) {
        auto text = decode_with_icu(input.substr(2U), "UTF-16LE");
        if (!text) return std::nullopt;
        return DecodedInput{std::move(*text), "UTF-16LE BOM", true};
    }
    if (input.size() >= 2U && static_cast<unsigned char>(input[0]) == 0xfeU &&
        static_cast<unsigned char>(input[1]) == 0xffU) {
        auto text = decode_with_icu(input.substr(2U), "UTF-16BE");
        if (!text) return std::nullopt;
        return DecodedInput{std::move(*text), "UTF-16BE BOM", true};
    }
    if (!explicit_encoding.empty()) {
        auto text = decode_with_icu(input, explicit_encoding);
        if (!text) return std::nullopt;
        return DecodedInput{std::move(*text), std::string(explicit_encoding), true};
    }
    if (!is_valid_utf8(input)) return std::nullopt;
    return DecodedInput{std::string(input), "UTF-8", false};
}

[[nodiscard]] std::string_view trim_ascii(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1U);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1U);
    return value;
}

[[nodiscard]] std::vector<std::string_view> split(std::string_view value, char delimiter) {
    std::vector<std::string_view> result;
    std::size_t start = 0U;
    bool quoted = false;
    for (std::size_t index = 0U; index < value.size(); ++index) {
        if (value[index] == '"') quoted = !quoted;
        if (value[index] == delimiter && !quoted) {
            result.push_back(value.substr(start, index - start));
            start = index + 1U;
        }
    }
    result.push_back(value.substr(start));
    return result;
}

struct LogicalLine {
    std::string text;
    std::size_t line{};
};

struct LineScan {
    std::vector<LogicalLine> lines;
    bool truncated{};
    bool saw_noncanonical_ending{};
    bool saw_fold{};
};

[[nodiscard]] LineScan scan_lines(std::string_view text, const IcsCalendarRepairOptions& options,
                                  IcsCalendarRepairReport& report, std::stop_token cancellation) {
    LineScan scan;
    std::size_t cursor = 0U;
    std::size_t physical_line = 0U;
    while (cursor < text.size()) {
        if ((physical_line & 0x3ffU) == 0U && cancellation.stop_requested()) {
            scan.truncated = true;
            break;
        }
        const std::size_t start = cursor;
        while (cursor < text.size() && text[cursor] != '\r' && text[cursor] != '\n') ++cursor;
        const auto physical = text.substr(start, cursor - start);
        bool canonical = false;
        if (cursor < text.size()) {
            if (text[cursor] == '\r' && cursor + 1U < text.size() && text[cursor + 1U] == '\n') {
                canonical = true;
                cursor += 2U;
            } else {
                ++cursor;
            }
        }
        ++physical_line;
        if (!canonical) scan.saw_noncanonical_ending = true;
        if (physical_line > options.maximum_physical_lines || physical.size() > options.maximum_line_bytes) {
            scan.truncated = true;
            break;
        }
        if (!physical.empty() && (physical.front() == ' ' || physical.front() == '\t')) {
            scan.saw_fold = true;
            if (!scan.lines.empty()) {
                scan.lines.back().text.append(physical.substr(1U));
            } else {
                scan.lines.push_back(LogicalLine{std::string(physical.substr(1U)), physical_line});
            }
        } else {
            scan.lines.push_back(LogicalLine{std::string(physical), physical_line});
        }
    }
    if (scan.truncated) {
        report.preview_available = false;
        report.event_scan_truncated = true;
    }
    return scan;
}

struct Parameter {
    std::string name;
    std::string value;
};

struct Property {
    std::string group;
    std::string name;
    std::vector<Parameter> parameters;
    std::string value;
    std::size_t line{};
    std::string canonical;
};

[[nodiscard]] std::optional<Property> parse_property(const LogicalLine& line) {
    bool quoted = false;
    std::size_t colon = std::string::npos;
    for (std::size_t index = 0U; index < line.text.size(); ++index) {
        if (line.text[index] == '"') quoted = !quoted;
        if (line.text[index] == ':' && !quoted) {
            colon = index;
            break;
        }
    }
    if (colon == std::string::npos || colon == 0U) return std::nullopt;
    const auto left_parts = split(std::string_view(line.text).substr(0U, colon), ';');
    if (left_parts.empty() || left_parts.front().empty()) return std::nullopt;
    Property property;
    property.line = line.line;
    const auto raw_name = left_parts.front();
    const auto dot = raw_name.rfind('.');
    const auto local_name = dot == std::string_view::npos ? raw_name : raw_name.substr(dot + 1U);
    if (local_name.empty()) return std::nullopt;
    for (const unsigned char value : raw_name) {
        if (!((value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') ||
              (value >= '0' && value <= '9') || value == '-' || value == '.')) return std::nullopt;
    }
    if (dot != std::string_view::npos) property.group = upper_ascii(raw_name.substr(0U, dot));
    property.name = upper_ascii(local_name);
    for (std::size_t index = 1U; index < left_parts.size(); ++index) {
        const auto equal = left_parts[index].find('=');
        if (equal == std::string_view::npos || equal == 0U) return std::nullopt;
        Parameter parameter{upper_ascii(trim_ascii(left_parts[index].substr(0U, equal))),
                            std::string(trim_ascii(left_parts[index].substr(equal + 1U)))};
        if (parameter.value.size() >= 2U && parameter.value.front() == '"' && parameter.value.back() == '"') {
            parameter.value = parameter.value.substr(1U, parameter.value.size() - 2U);
        }
        property.parameters.push_back(std::move(parameter));
    }
    property.value = line.text.substr(colon + 1U);
    std::sort(property.parameters.begin(), property.parameters.end(), [](const Parameter& left, const Parameter& right) {
        return left.name == right.name ? left.value < right.value : left.name < right.name;
    });
    property.canonical = property.group.empty() ? property.name : property.group + "." + property.name;
    for (const auto& parameter : property.parameters) {
        property.canonical += ";" + parameter.name + "=" + parameter.value;
    }
    property.canonical += ":" + property.value;
    return property;
}

[[nodiscard]] std::optional<std::string_view> parameter_value(const Property& property, std::string_view name) {
    const auto wanted = upper_ascii(name);
    for (const auto& parameter : property.parameters) {
        if (parameter.name == wanted) return parameter.value;
    }
    return std::nullopt;
}

[[nodiscard]] unsigned int digits(std::string_view text, std::size_t start, std::size_t count) noexcept {
    unsigned int value = 0U;
    for (std::size_t index = 0U; index < count; ++index) {
        const char digit = text[start + index];
        if (digit < '0' || digit > '9') return std::numeric_limits<unsigned int>::max();
        value = value * 10U + static_cast<unsigned int>(digit - '0');
    }
    return value;
}

[[nodiscard]] bool leap_year(unsigned int year) noexcept {
    return year % 4U == 0U && (year % 100U != 0U || year % 400U == 0U);
}

enum class TemporalKind { date, floating_datetime, utc_datetime, invalid };

[[nodiscard]] TemporalKind parse_temporal(std::string_view value) noexcept {
    if (value.size() == 8U) {
        const auto year = digits(value, 0U, 4U);
        const auto month = digits(value, 4U, 2U);
        const auto day = digits(value, 6U, 2U);
        if (year == 0U || year == std::numeric_limits<unsigned int>::max() || month < 1U || month > 12U ||
            day < 1U || day == std::numeric_limits<unsigned int>::max()) return TemporalKind::invalid;
        constexpr unsigned int month_days[]{31U, 28U, 31U, 30U, 31U, 30U, 31U, 31U, 30U, 31U, 30U, 31U};
        const unsigned int maximum = month == 2U && leap_year(year) ? 29U : month_days[month - 1U];
        return day <= maximum ? TemporalKind::date : TemporalKind::invalid;
    }
    if ((value.size() != 15U && value.size() != 16U) || value[8] != 'T' ||
        (value.size() == 16U && value[15] != 'Z')) return TemporalKind::invalid;
    const auto year = digits(value, 0U, 4U);
    const auto month = digits(value, 4U, 2U);
    const auto day = digits(value, 6U, 2U);
    const auto hour = digits(value, 9U, 2U);
    const auto minute = digits(value, 11U, 2U);
    const auto second = digits(value, 13U, 2U);
    if (year == 0U || year == std::numeric_limits<unsigned int>::max() || month < 1U || month > 12U ||
        day < 1U || day == std::numeric_limits<unsigned int>::max() || hour > 23U || minute > 59U ||
        second > 60U || second == std::numeric_limits<unsigned int>::max()) return TemporalKind::invalid;
    constexpr unsigned int month_days[]{31U, 28U, 31U, 30U, 31U, 30U, 31U, 31U, 30U, 31U, 30U, 31U};
    const unsigned int maximum = month == 2U && leap_year(year) ? 29U : month_days[month - 1U];
    if (day > maximum) return TemporalKind::invalid;
    return value.size() == 16U ? TemporalKind::utc_datetime : TemporalKind::floating_datetime;
}

[[nodiscard]] std::optional<std::string> value_type(const Property& property) {
    if (const auto type = parameter_value(property, "VALUE")) return upper_ascii(*type);
    return std::nullopt;
}

[[nodiscard]] std::optional<std::string> validate_recurrence_rule(std::string_view value,
                                                                    TemporalKind start_kind) {
    const auto parts = split(value, ';');
    std::map<std::string, std::string> fields;
    for (const auto part : parts) {
        const auto equal = part.find('=');
        if (equal == std::string_view::npos || equal == 0U || equal + 1U == part.size())
            return "The recurrence rule has a malformed or empty part.";
        const std::string name = upper_ascii(part.substr(0U, equal));
        if (!fields.emplace(name, std::string(part.substr(equal + 1U))).second)
            return "The recurrence rule repeats a part.";
    }
    const auto frequency = fields.find("FREQ");
    static const std::set<std::string> frequencies{"SECONDLY", "MINUTELY", "HOURLY", "DAILY", "WEEKLY",
                                                    "MONTHLY", "YEARLY"};
    if (frequency == fields.end() || frequencies.find(upper_ascii(frequency->second)) == frequencies.end())
        return "The recurrence rule is missing a supported FREQ value.";
    if (fields.contains("COUNT") && fields.contains("UNTIL"))
        return "COUNT and UNTIL cannot appear together in a recurrence rule.";
    const auto integer_range = [](std::string_view text, int minimum, int maximum, bool allow_zero) {
        if (text.empty()) return false;
        int value = 0;
        for (const char character : text) {
            if (character < '0' || character > '9') return false;
            if (value > (maximum - (character - '0')) / 10) return false;
            value = value * 10 + (character - '0');
        }
        return value >= minimum && value <= maximum && (allow_zero || value != 0);
    };
    if (const auto interval = fields.find("INTERVAL"); interval != fields.end() &&
        !integer_range(interval->second, 1, 2'147'483'647, false))
        return "INTERVAL must be a positive integer.";
    if (const auto count = fields.find("COUNT"); count != fields.end() &&
        !integer_range(count->second, 1, 2'147'483'647, false))
        return "COUNT must be a positive integer.";
    if (const auto until = fields.find("UNTIL"); until != fields.end()) {
        const auto kind = parse_temporal(until->second);
        if (kind == TemporalKind::invalid || kind == TemporalKind::floating_datetime ||
            (start_kind == TemporalKind::date && kind != TemporalKind::date) ||
            (start_kind != TemporalKind::date && kind == TemporalKind::date))
            return "UNTIL must be a valid DATE or UTC DATE-TIME matching DTSTART's value type.";
    }
    const auto check_list = [&](std::string_view name, int minimum, int maximum, bool zero_allowed) {
        const auto found = fields.find(std::string(name));
        if (found == fields.end()) return true;
        for (const auto item : split(found->second, ',')) {
            const bool signed_value = !item.empty() && (item.front() == '-' || item.front() == '+');
            const auto digits_text = signed_value ? item.substr(1U) : item;
            if (digits_text.empty()) return false;
            int magnitude = 0;
            for (const char character : digits_text) {
                if (character < '0' || character > '9') return false;
                if (magnitude > (maximum - (character - '0')) / 10) return false;
                magnitude = magnitude * 10 + (character - '0');
            }
            const int value = signed_value && item.front() == '-' ? -magnitude : magnitude;
            if (value < minimum || value > maximum || (!zero_allowed && value == 0)) return false;
        }
        return true;
    };
    if (!check_list("BYSECOND", 0, 60, true) || !check_list("BYMINUTE", 0, 59, true) ||
        !check_list("BYHOUR", 0, 23, true) || !check_list("BYMONTH", 1, 12, false) ||
        !check_list("BYMONTHDAY", -31, 31, false) || !check_list("BYYEARDAY", -366, 366, false) ||
        !check_list("BYWEEKNO", -53, 53, false) || !check_list("BYSETPOS", -366, 366, false))
        return "A BY-rule value is outside its permitted numeric range.";
    const auto byday_field = fields.find("BYDAY");
    const std::string_view byday_value = byday_field == fields.end() ? std::string_view{} :
                                                                         std::string_view(byday_field->second);
    for (const auto item : split(byday_value, ',')) {
        if (item.empty()) break;
        std::size_t day_offset = 0U;
        if (item[day_offset] == '+' || item[day_offset] == '-') ++day_offset;
        while (day_offset < item.size() && item[day_offset] >= '0' && item[day_offset] <= '9') ++day_offset;
        const auto weekday = item.substr(day_offset);
        static const std::set<std::string_view> weekdays{"MO", "TU", "WE", "TH", "FR", "SA", "SU"};
        if (weekdays.find(weekday) == weekdays.end()) return "BYDAY contains an invalid weekday.";
        if (day_offset > 0U && !integer_range(item.substr(0U, day_offset), -53, 53, false)) {
            // Signed ordinal parsing is handled explicitly below.
            auto ordinal_text = item.substr(0U, day_offset);
            if (ordinal_text.front() == '+' || ordinal_text.front() == '-') ordinal_text.remove_prefix(1U);
            if (!integer_range(ordinal_text, 1, 53, false)) return "BYDAY contains an invalid ordinal.";
        }
    }
    if (const auto wkst = fields.find("WKST"); wkst != fields.end()) {
        static const std::set<std::string> weekdays{"MO", "TU", "WE", "TH", "FR", "SA", "SU"};
        if (weekdays.find(upper_ascii(wkst->second)) == weekdays.end()) return "WKST is not a valid weekday.";
    }
    const std::string frequency_name = upper_ascii(frequency->second);
    const bool has_byday = fields.contains("BYDAY");
    const bool has_byother = fields.contains("BYSECOND") || fields.contains("BYMINUTE") ||
                             fields.contains("BYHOUR") || has_byday || fields.contains("BYMONTHDAY") ||
                             fields.contains("BYYEARDAY") || fields.contains("BYWEEKNO") ||
                             fields.contains("BYMONTH");
    if (fields.contains("BYSETPOS") && !has_byother)
        return "BYSETPOS requires another BY rule part.";
    if (fields.contains("BYWEEKNO") && frequency_name != "YEARLY")
        return "BYWEEKNO is only valid with YEARLY frequency.";
    if (fields.contains("BYMONTHDAY") && frequency_name == "WEEKLY")
        return "BYMONTHDAY cannot be used with WEEKLY frequency.";
    if (fields.contains("BYYEARDAY") && (frequency_name == "DAILY" || frequency_name == "WEEKLY" ||
                                          frequency_name == "MONTHLY"))
        return "BYYEARDAY cannot be used with DAILY, WEEKLY, or MONTHLY frequency.";
    if (has_byday) {
        for (const auto item : split(fields.at("BYDAY"), ',')) {
            std::size_t weekday_start = 0U;
            if (!item.empty() && (item.front() == '+' || item.front() == '-')) ++weekday_start;
            while (weekday_start < item.size() && item[weekday_start] >= '0' && item[weekday_start] <= '9')
                ++weekday_start;
            if (weekday_start > 0U && frequency_name != "MONTHLY" && frequency_name != "YEARLY")
                return "Ordinal BYDAY values are only valid with MONTHLY or YEARLY frequency.";
        }
    }
    static const std::set<std::string> known{"FREQ", "UNTIL", "COUNT", "INTERVAL", "BYSECOND", "BYMINUTE",
                                              "BYHOUR", "BYDAY", "BYMONTHDAY", "BYYEARDAY", "BYWEEKNO",
                                              "BYMONTH", "BYSETPOS", "WKST"};
    for (const auto& [name, ignored] : fields) {
        (void)ignored;
        if (known.find(name) == known.end()) return "The recurrence rule contains an unsupported part.";
    }
    return std::nullopt;
}

struct EventData {
    IcsCalendarEventReview review;
    std::vector<Property> properties;
    bool valid_for_duplicate_scan{true};
    std::optional<TemporalKind> start_kind;
    std::string start_tzid;
};

struct TimezoneData {
    std::size_t line{};
    std::string tzid;
    bool has_observance{};
    bool bad{};
    std::size_t observance_count{};
    std::size_t complete_observances{};
    bool in_observance{};
    bool observance_has_start{};
    bool observance_has_from{};
    bool observance_has_to{};
};

struct TimezoneReference {
    std::string tzid;
    std::size_t event_index{};
    std::size_t line{};
};

[[nodiscard]] bool offset_is_valid(std::string_view value) noexcept {
    if (value.size() != 5U && value.size() != 7U) return false;
    if (value.front() != '+' && value.front() != '-') return false;
    for (std::size_t index = 1U; index < value.size(); ++index) {
        if (value[index] < '0' || value[index] > '9') return false;
    }
    return digits(value, 1U, 2U) <= 23U && digits(value, 3U, 2U) <= 59U &&
           (value.size() == 5U || digits(value, 5U, 2U) <= 59U);
}

[[nodiscard]] bool duration_is_valid(std::string_view value) noexcept {
    std::size_t cursor = 0U;
    if (cursor < value.size() && (value[cursor] == '+' || value[cursor] == '-')) ++cursor;
    if (cursor >= value.size() || value[cursor] != 'P') return false;
    ++cursor;
    bool in_time = false;
    bool saw_component = false;
    bool saw_time_component = false;
    bool saw_date_component = false;
    int previous_order = 0;
    while (cursor < value.size()) {
        if (value[cursor] == 'T') {
            if (in_time) return false;
            in_time = true;
            previous_order = 0;
            ++cursor;
            continue;
        }
        const std::size_t number_start = cursor;
        while (cursor < value.size() && value[cursor] >= '0' && value[cursor] <= '9') ++cursor;
        if (number_start == cursor || cursor >= value.size()) return false;
        const char unit = value[cursor++];
        int order = 0;
        if (!in_time && unit == 'W') {
            if (saw_component || cursor != value.size()) return false;
            return true;
        }
        if (!in_time) {
            if (unit == 'D') order = 1;
            else return false;
            saw_date_component = true;
        } else {
            if (unit == 'H') order = 1;
            else if (unit == 'M') order = 2;
            else if (unit == 'S') order = 3;
            else return false;
            saw_time_component = true;
        }
        if (order <= previous_order) return false;
        previous_order = order;
        saw_component = true;
    }
    return saw_component && (saw_date_component || saw_time_component) && (!in_time || saw_time_component);
}

[[nodiscard]] bool ascii_control(std::string_view value) noexcept {
    return std::any_of(value.begin(), value.end(), [](unsigned char character) {
        return character == 0U || (character < 0x20U && character != '\t');
    });
}

[[nodiscard]] std::string unescape_text(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    bool escaped = false;
    for (const char character : value) {
        if (escaped) {
            if (character == 'n' || character == 'N') result.push_back('\n');
            else result.push_back(character);
            escaped = false;
        } else if (character == '\\') {
            escaped = true;
        } else {
            result.push_back(character);
        }
    }
    if (escaped) result.push_back('\\');
    return result;
}

[[nodiscard]] std::string event_signature(const std::vector<Property>& properties) {
    std::vector<std::string_view> canonical;
    canonical.reserve(properties.size());
    for (const auto& property : properties) {
        if (property.name == "UID" || property.name == "DTSTAMP" || property.name == "CREATED" ||
            property.name == "LAST-MODIFIED" || property.name == "SEQUENCE") continue;
        canonical.push_back(property.canonical);
    }
    std::sort(canonical.begin(), canonical.end());
    std::string signature;
    for (const auto property : canonical) {
        signature.append(property);
        signature.push_back('\n');
    }
    return signature;
}

[[nodiscard]] std::string_view property_temporal_value(const Property& property) noexcept {
    return property.value;
}

[[nodiscard]] std::optional<std::string> validate_temporal_property(const Property& property,
                                                                     TemporalKind& kind_out) {
    const auto type = value_type(property);
    if (type && *type != "DATE" && *type != "DATE-TIME") return "The VALUE parameter is not DATE or DATE-TIME.";
    const auto parsed = parse_temporal(property_temporal_value(property));
    if (parsed == TemporalKind::invalid) return "The property does not contain a valid iCalendar DATE or DATE-TIME.";
    if (type && *type == "DATE" && parsed != TemporalKind::date)
        return "VALUE=DATE requires a basic-format calendar date.";
    if (type && *type == "DATE-TIME" && parsed == TemporalKind::date)
        return "VALUE=DATE-TIME requires a date-time value.";
    kind_out = parsed;
    return std::nullopt;
}

} // namespace

OperationResult<IcsCalendarRepairReport> repair_ics_calendar(std::string_view input,
                                                              const IcsCalendarRepairOptions& options,
                                                              std::stop_token cancellation) {
    if (options.maximum_input_bytes == 0U || options.maximum_input_bytes > kIcsCalendarHardMaximumInputBytes ||
        options.maximum_events == 0U || options.maximum_events > kIcsCalendarHardMaximumEvents ||
        options.maximum_properties == 0U || options.maximum_properties > kIcsCalendarHardMaximumProperties ||
        options.maximum_physical_lines == 0U ||
        options.maximum_physical_lines > kIcsCalendarHardMaximumPhysicalLines || options.maximum_line_bytes == 0U ||
        options.maximum_line_bytes > kIcsCalendarHardMaximumLineBytes || options.maximum_findings == 0U ||
        options.maximum_findings > kIcsCalendarHardMaximumFindings ||
        options.maximum_duplicate_comparisons > kIcsCalendarHardMaximumDuplicateComparisons ||
        options.maximum_preview_bytes == 0U || options.maximum_preview_bytes > kIcsCalendarHardMaximumPreviewBytes ||
        options.input_encoding.size() > 128U ||
        std::any_of(options.input_encoding.begin(), options.input_encoding.end(), [](unsigned char character) {
            return character < 0x20U || character == 0x7fU;
        })) {
        return failure(OperationErrorCode::invalid_input, "The calendar limits or encoding option are invalid.");
    }
    if (input.size() > options.maximum_input_bytes || input.size() > kIcsCalendarHardMaximumInputBytes) {
        return failure(OperationErrorCode::invalid_input, "The calendar exceeds the configured input byte limit.");
    }
    if (cancellation.stop_requested()) return failure(OperationErrorCode::cancelled, "Calendar inspection was cancelled.");

    IcsCalendarRepairReport report;
    report.input_bytes = input.size();
    const auto decoded = decode_input(input, options.input_encoding);
    if (!decoded) {
        report.detected_encoding = options.input_encoding.empty() ? "unknown" : options.input_encoding;
        report.preview_available = false;
        const bool unsupported = !options.input_encoding.empty() && !icu_encoding_available(options.input_encoding);
        report.findings.push_back(IcsCalendarFinding{
            unsupported ? IcsFindingKind::unsupported_encoding : IcsFindingKind::invalid_utf8,
            IcsFindingSeverity::error, 0U, 0U, {},
            unsupported ? "The requested input encoding is not supported by the installed ICU converters."
                        : "Input bytes are invalid for the selected encoding; choose a correct explicit encoding."});
        return report;
    }
    report.detected_encoding = decoded->encoding;
    report.input_was_converted = decoded->converted;
    auto add_finding = [&](IcsFindingKind kind, IcsFindingSeverity severity, std::size_t event_index,
                           std::size_t line, std::string property, std::string explanation) {
        if (report.findings.size() >= options.maximum_findings) {
            ++report.findings_omitted;
            report.findings_truncated = true;
            return;
        }
        report.findings.push_back(IcsCalendarFinding{kind, severity, event_index, line, std::move(property),
                                                     std::move(explanation)});
    };
    if (decoded->converted || decoded->encoding == "UTF-8 BOM") {
        add_finding(IcsFindingKind::encoding_detected, IcsFindingSeverity::information, 0U, 0U, {},
                    "Input encoding was detected and decoded to UTF-8 for inspection.");
    }
    const auto scan = scan_lines(decoded->text, options, report, cancellation);
    if (scan.saw_noncanonical_ending) {
        add_finding(IcsFindingKind::noncanonical_line_ending, IcsFindingSeverity::information, 0U, 0U, {},
                    "One or more lines do not use the RFC 5545 CRLF line ending; the preview normalizes line endings.");
    }
    if (scan.saw_fold) {
        add_finding(IcsFindingKind::unfolded_line, IcsFindingSeverity::information, 0U, 0U, {},
                    "Folded content lines were unfolded before inspection and folded to the RFC byte limit in the preview.");
    }
    if (scan.truncated) {
        add_finding(IcsFindingKind::input_truncated_by_limit, IcsFindingSeverity::error, 0U, 0U, {},
                    "Input line processing stopped at a configured line, size, or cancellation limit.");
    }

    std::vector<std::string> component_stack;
    std::optional<EventData> event;
    bool skipping_event = false;
    std::optional<TimezoneData> timezone;
    std::vector<TimezoneData> timezones;
    std::vector<TimezoneReference> timezone_references;
    std::map<std::string, std::size_t> uid_first_event;
    std::map<std::string, std::vector<std::size_t>> duplicate_groups;
    std::size_t seen_events = 0U;
    bool saw_calendar = false;
    bool property_limit_hit = false;

    auto finish_event = [&](EventData finished) {
        const std::size_t index = finished.review.index;
        const auto find_properties = [&](std::string_view name) {
            std::vector<const Property*> found;
            for (const auto& property : finished.properties) {
                if (property.name == name) found.push_back(&property);
            }
            return found;
        };
        const auto uids = find_properties("UID");
        if (uids.empty()) {
            add_finding(IcsFindingKind::missing_event_identifier, IcsFindingSeverity::warning, index,
                        finished.review.line_number, "UID", "The event has no UID; a stable event identifier is required for synchronization.");
            finished.review.structurally_valid = false;
        } else if (uids.size() > 1U) {
            add_finding(IcsFindingKind::duplicate_event_identifier, IcsFindingSeverity::error, index,
                        uids[1U]->line, "UID", "The event contains more than one UID property.");
            finished.review.structurally_valid = false;
        } else if (!uids.front()->value.empty()) {
            const auto [it, inserted] = uid_first_event.emplace(uids.front()->value, index);
            if (!inserted) {
                add_finding(IcsFindingKind::duplicate_event_identifier, IcsFindingSeverity::warning, index,
                            uids.front()->line, "UID", "Another event uses the same UID.");
            }
        }
        const auto starts = find_properties("DTSTART");
        const auto ends = find_properties("DTEND");
        const auto durations = find_properties("DURATION");
        if (starts.empty()) {
            add_finding(IcsFindingKind::missing_event_start, IcsFindingSeverity::error, index,
                        finished.review.line_number, "DTSTART", "The event has no DTSTART property.");
            finished.review.structurally_valid = false;
            finished.valid_for_duplicate_scan = false;
        } else if (starts.size() > 1U) {
            add_finding(IcsFindingKind::invalid_timestamp, IcsFindingSeverity::error, index, starts[1U]->line,
                        "DTSTART", "The event has multiple DTSTART properties.");
            finished.review.structurally_valid = false;
            finished.valid_for_duplicate_scan = false;
        }
        if (!ends.empty() && !durations.empty()) {
            add_finding(IcsFindingKind::conflicting_event_end, IcsFindingSeverity::error, index,
                        durations.front()->line, "DURATION", "An event cannot contain both DTEND and DURATION.");
            finished.review.structurally_valid = false;
            finished.valid_for_duplicate_scan = false;
        }
        std::optional<TemporalKind> start_kind;
        std::string start_tzid;
        for (const auto& property : finished.properties) {
            const bool scalar_time = property.name == "DTSTART" || property.name == "DTEND" ||
                                     property.name == "RECURRENCE-ID" || property.name == "DUE" ||
                                     property.name == "DTSTAMP" || property.name == "CREATED" ||
                                     property.name == "LAST-MODIFIED" || property.name == "COMPLETED";
            if (scalar_time) {
                TemporalKind kind = TemporalKind::invalid;
                if (const auto problem = validate_temporal_property(property, kind)) {
                    add_finding(IcsFindingKind::invalid_timestamp, IcsFindingSeverity::error, index,
                                property.line, property.name, *problem);
                    finished.review.structurally_valid = false;
                    finished.valid_for_duplicate_scan = false;
                } else {
                    const bool utc_required = property.name == "DTSTAMP" || property.name == "CREATED" ||
                                              property.name == "LAST-MODIFIED" || property.name == "COMPLETED";
                    if (utc_required && kind != TemporalKind::utc_datetime) {
                        add_finding(IcsFindingKind::invalid_timestamp, IcsFindingSeverity::error, index,
                                    property.line, property.name,
                                    "This timestamp property must use UTC DATE-TIME form.");
                        finished.review.structurally_valid = false;
                        finished.valid_for_duplicate_scan = false;
                    }
                    if (property.name == "DTSTART") {
                        start_kind = kind;
                        finished.review.start = property.value;
                        if (const auto tzid = parameter_value(property, "TZID")) start_tzid = std::string(*tzid);
                        else if (kind == TemporalKind::floating_datetime) {
                            add_finding(IcsFindingKind::floating_timestamp, IcsFindingSeverity::information,
                                        index, property.line, property.name,
                                        "The start time has no UTC marker or TZID and is therefore a floating local time.");
                        }
                    } else if (property.name == "DTEND") {
                        finished.review.end = property.value;
                    }
                    if (const auto tzid = parameter_value(property, "TZID")) {
                        const bool date_only = kind == TemporalKind::date;
                        const bool utc = kind == TemporalKind::utc_datetime;
                        if (date_only || utc || trim_ascii(*tzid).empty()) {
                            add_finding(IcsFindingKind::invalid_timezone_reference, IcsFindingSeverity::error,
                                        index, property.line, property.name,
                                        "TZID is invalid on a DATE, a UTC DATE-TIME, or an empty value.");
                            finished.review.structurally_valid = false;
                        } else {
                            timezone_references.push_back(TimezoneReference{std::string(*tzid), index, property.line});
                        }
                    }
                }
            } else if (property.name == "EXDATE" || property.name == "RDATE") {
                const auto type = value_type(property);
                if (type && *type == "PERIOD" && property.name != "RDATE") {
                    add_finding(IcsFindingKind::invalid_timestamp, IcsFindingSeverity::error, index,
                                property.line, property.name, "VALUE=PERIOD is only valid for RDATE.");
                    finished.review.structurally_valid = false;
                    finished.valid_for_duplicate_scan = false;
                }
                for (const auto value : split(property.value, ',')) {
                    auto temporal = value;
                    const auto slash = temporal.find('/');
                    if (type && *type == "PERIOD") {
                        if (slash == std::string_view::npos || slash == 0U || slash + 1U == temporal.size()) {
                            add_finding(IcsFindingKind::invalid_timestamp, IcsFindingSeverity::error,
                                        index, property.line, property.name,
                                        "A PERIOD recurrence date must contain a start and an end or duration.");
                            finished.review.structurally_valid = false;
                            finished.valid_for_duplicate_scan = false;
                            continue;
                        }
                        const auto period_start = temporal.substr(0U, slash);
                        const auto period_end = temporal.substr(slash + 1U);
                        const auto start_temporal = parse_temporal(period_start);
                        const auto end_temporal = parse_temporal(period_end);
                        if (start_temporal == TemporalKind::invalid ||
                            (end_temporal == TemporalKind::invalid && !duration_is_valid(period_end)) ||
                            start_temporal == TemporalKind::date ||
                            (end_temporal != TemporalKind::invalid && end_temporal != start_temporal)) {
                            add_finding(IcsFindingKind::invalid_timestamp, IcsFindingSeverity::error,
                                        index, property.line, property.name,
                                        "A PERIOD recurrence date contains an invalid or mismatched temporal value.");
                            finished.review.structurally_valid = false;
                            finished.valid_for_duplicate_scan = false;
                            continue;
                        }
                        temporal = period_start;
                    } else if (slash != std::string_view::npos) {
                        add_finding(IcsFindingKind::invalid_timestamp, IcsFindingSeverity::error,
                                    index, property.line, property.name,
                                    "A recurrence date contains an unexpected period separator.");
                        finished.review.structurally_valid = false;
                        finished.valid_for_duplicate_scan = false;
                        continue;
                    }
                    Property one = property;
                    one.value = std::string(temporal);
                    if (type && *type == "PERIOD") {
                        one.parameters.erase(std::remove_if(one.parameters.begin(), one.parameters.end(),
                                                           [](const Parameter& parameter) {
                                                               return parameter.name == "VALUE";
                                                           }),
                                              one.parameters.end());
                    }
                    TemporalKind kind = TemporalKind::invalid;
                    if (const auto problem = validate_temporal_property(one, kind)) {
                        add_finding(IcsFindingKind::invalid_timestamp, IcsFindingSeverity::error,
                                    index, property.line, property.name, *problem);
                        finished.review.structurally_valid = false;
                        finished.valid_for_duplicate_scan = false;
                    } else if (type && *type == "DATE" && kind != TemporalKind::date) {
                        add_finding(IcsFindingKind::invalid_timestamp, IcsFindingSeverity::error,
                                    index, property.line, property.name,
                                    "DATE-valued recurrence dates must contain calendar dates.");
                        finished.review.structurally_valid = false;
                    }
                    if (const auto tzid = parameter_value(property, "TZID")) {
                        if (kind == TemporalKind::date || kind == TemporalKind::utc_datetime ||
                            trim_ascii(*tzid).empty()) {
                            add_finding(IcsFindingKind::invalid_timezone_reference, IcsFindingSeverity::error,
                                        index, property.line, property.name,
                                        "TZID is invalid on a DATE, a UTC DATE-TIME, or an empty value.");
                            finished.review.structurally_valid = false;
                        } else if (kind != TemporalKind::invalid) {
                            timezone_references.push_back(TimezoneReference{std::string(*tzid), index, property.line});
                        }
                    }
                }
            }
        }
        for (const auto* duration : durations) {
            if (!duration_is_valid(duration->value)) {
                add_finding(IcsFindingKind::invalid_timestamp, IcsFindingSeverity::error, index,
                            duration->line, "DURATION", "The event has a malformed DURATION value.");
                finished.review.structurally_valid = false;
                finished.valid_for_duplicate_scan = false;
            }
        }
        finished.start_kind = start_kind;
        finished.start_tzid = start_tzid;
        if (starts.size() == 1U && ends.size() == 1U && start_kind) {
            TemporalKind end_kind = TemporalKind::invalid;
            if (!validate_temporal_property(*ends.front(), end_kind)) {
                const auto end_tzid = parameter_value(*ends.front(), "TZID");
                const bool same_timezone = (start_tzid.empty() && !end_tzid.has_value()) ||
                                           (end_tzid && *end_tzid == start_tzid);
                if (end_kind != *start_kind) {
                    add_finding(IcsFindingKind::timestamp_type_mismatch, IcsFindingSeverity::error, index,
                                ends.front()->line, "DTEND", "DTEND and DTSTART use different DATE or DATE-TIME value types.");
                    finished.review.structurally_valid = false;
                } else if (same_timezone && ends.front()->value <= starts.front()->value) {
                    add_finding(IcsFindingKind::event_end_not_after_start, IcsFindingSeverity::error, index,
                                ends.front()->line, "DTEND", "DTEND is not later than DTSTART in the same comparable time zone.");
                    finished.review.structurally_valid = false;
                }
            }
        }
        const auto rules = find_properties("RRULE");
        if (rules.size() > 1U) {
            add_finding(IcsFindingKind::duplicate_recurrence_rule, IcsFindingSeverity::error, index,
                        rules[1U]->line, "RRULE", "The event contains more than one RRULE property.");
            finished.review.structurally_valid = false;
            finished.valid_for_duplicate_scan = false;
        }
        for (const auto* rule : rules) {
            const auto problem = validate_recurrence_rule(rule->value, start_kind.value_or(TemporalKind::invalid));
            if (problem || !start_kind) {
                add_finding(IcsFindingKind::invalid_recurrence_rule, IcsFindingSeverity::error, index,
                            rule->line, "RRULE", problem.value_or("A recurrence rule requires a valid DTSTART."));
                finished.review.structurally_valid = false;
                finished.valid_for_duplicate_scan = false;
            }
            if (finished.review.recurrence_rule.empty()) finished.review.recurrence_rule = rule->value;
        }
        if (finished.valid_for_duplicate_scan && !finished.properties.empty()) {
            if (report.duplicate_comparisons >= options.maximum_duplicate_comparisons) {
                report.duplicate_scan_truncated = true;
            } else {
                ++report.duplicate_comparisons;
                auto signature = event_signature(finished.properties);
                auto& indexes = duplicate_groups[signature];
                if (!indexes.empty()) {
                    indexes.push_back(index);
                    add_finding(IcsFindingKind::duplicate_event, IcsFindingSeverity::warning, index,
                                finished.review.line_number, {},
                                "This event matches an earlier event after ignoring UID and revision timestamps; review before removing either.");
                } else {
                    indexes.push_back(index);
                }
            }
        }
        if (report.events.size() < options.maximum_events) report.events.push_back(std::move(finished.review));
        else ++report.events_omitted;
    };

    std::size_t global_property_count = 0U;
    for (const auto& logical : scan.lines) {
        if (cancellation.stop_requested()) return failure(OperationErrorCode::cancelled, "Calendar inspection was cancelled.");
        if (ascii_control(logical.text)) {
            add_finding(IcsFindingKind::malformed_content_line, IcsFindingSeverity::error,
                        event ? event->review.index : 0U, logical.line, {},
                        "A content line contains a forbidden control character and was skipped.");
            if (event) {
                event->review.structurally_valid = false;
                event->valid_for_duplicate_scan = false;
            }
            continue;
        }
        const auto parsed = parse_property(logical);
        if (!parsed) {
            add_finding(IcsFindingKind::malformed_content_line, IcsFindingSeverity::warning,
                        event ? event->review.index : 0U, logical.line, {},
                        "The line is not a valid iCalendar content line and was excluded from structural analysis.");
            if (event) {
                event->review.structurally_valid = false;
                event->valid_for_duplicate_scan = false;
            }
            continue;
        }
        const Property& property = *parsed;
        if (++global_property_count > options.maximum_properties) {
            property_limit_hit = true;
            report.event_scan_truncated = true;
            report.preview_available = false;
            break;
        }
        if (property.name == "BEGIN" || property.name == "END") {
            const std::string component = upper_ascii(trim_ascii(property.value));
            if (component.empty() || component.size() > 64U) {
                add_finding(IcsFindingKind::unmatched_component_boundary, IcsFindingSeverity::error,
                            event ? event->review.index : 0U, logical.line, property.name,
                            "A component boundary has an empty or oversized component name.");
                continue;
            }
            if (property.name == "BEGIN") {
                if (component == "VCALENDAR") saw_calendar = true;
                if (component == "VEVENT") {
                    ++seen_events;
                    if (seen_events <= options.maximum_events) {
                        if (event) {
                            add_finding(IcsFindingKind::unmatched_component_boundary, IcsFindingSeverity::error,
                                        event->review.index, logical.line, "BEGIN",
                                        "An event component began before the preceding event ended.");
                            event->valid_for_duplicate_scan = false;
                        }
                        event = EventData{IcsCalendarEventReview{seen_events, logical.line}, {}, true, {}, {}};
                    } else {
                        ++report.events_omitted;
                        report.event_scan_truncated = true;
                        skipping_event = true;
                    }
                } else if (component == "VTIMEZONE") {
                    timezone = TimezoneData{logical.line};
                } else if ((component == "STANDARD" || component == "DAYLIGHT") && timezone) {
                    timezone->has_observance = true;
                    ++timezone->observance_count;
                    if (timezone->in_observance) timezone->bad = true;
                    timezone->in_observance = true;
                    timezone->observance_has_start = false;
                    timezone->observance_has_from = false;
                    timezone->observance_has_to = false;
                }
                component_stack.push_back(component);
            } else {
                if (component_stack.empty() || component_stack.back() != component) {
                    add_finding(IcsFindingKind::unmatched_component_boundary, IcsFindingSeverity::error,
                                event ? event->review.index : 0U, logical.line, "END",
                                "The END component does not match the currently open component.");
                    if (event) event->valid_for_duplicate_scan = false;
                    continue;
                }
                component_stack.pop_back();
                if ((component == "STANDARD" || component == "DAYLIGHT") && timezone && timezone->in_observance) {
                    if (timezone->observance_has_start && timezone->observance_has_from &&
                        timezone->observance_has_to) {
                        ++timezone->complete_observances;
                    } else {
                        timezone->bad = true;
                    }
                    timezone->in_observance = false;
                }
                if (component == "VEVENT") {
                    if (event) {
                        finish_event(std::move(*event));
                        event.reset();
                    }
                    skipping_event = false;
                } else if (component == "VTIMEZONE" && timezone) {
                    timezones.push_back(std::move(*timezone));
                    timezone.reset();
                }
            }
            continue;
        }
        if (component_stack.empty()) continue;
        if (component_stack.back() == "VEVENT" && event && !skipping_event) {
            event->properties.push_back(property);
            if (property.name == "SUMMARY" && event->review.summary.empty())
                event->review.summary = unescape_text(property.value);
        }
        if (timezone) {
            if (component_stack.back() == "VTIMEZONE" && property.name == "TZID") {
                if (!timezone->tzid.empty()) timezone->bad = true;
                else timezone->tzid = property.value;
            }
            if ((component_stack.back() == "STANDARD" || component_stack.back() == "DAYLIGHT") &&
                component_stack.size() >= 2U && component_stack[component_stack.size() - 2U] == "VTIMEZONE") {
                if (property.name == "DTSTART") {
                    const auto kind = parse_temporal(property.value);
                    if (kind == TemporalKind::floating_datetime && !parameter_value(property, "TZID"))
                        timezone->observance_has_start = true;
                    else
                        timezone->bad = true;
                }
                if (property.name == "TZOFFSETFROM") {
                    if (timezone->observance_has_from) timezone->bad = true;
                    timezone->observance_has_from = true;
                    if (!offset_is_valid(property.value)) timezone->bad = true;
                }
                if (property.name == "TZOFFSETTO") {
                    if (timezone->observance_has_to) timezone->bad = true;
                    timezone->observance_has_to = true;
                    if (!offset_is_valid(property.value)) timezone->bad = true;
                }
                if (property.name == "RRULE") {
                    if (validate_recurrence_rule(property.value, TemporalKind::floating_datetime)) timezone->bad = true;
                }
            }
        }
    }
    if (event) {
        add_finding(IcsFindingKind::unmatched_component_boundary, IcsFindingSeverity::error,
                    event->review.index, event->review.line_number, "VEVENT",
                    "The event component has no matching END line.");
        event->valid_for_duplicate_scan = false;
        finish_event(std::move(*event));
    }
    if (timezone) timezones.push_back(std::move(*timezone));
    if (!component_stack.empty()) {
        add_finding(IcsFindingKind::unmatched_component_boundary, IcsFindingSeverity::error, 0U, 0U, {},
                    "One or more calendar components have no matching END line.");
    }
    if (!saw_calendar) {
        add_finding(IcsFindingKind::missing_calendar_component, IcsFindingSeverity::error, 0U, 0U, "VCALENDAR",
                    "The input does not contain a VCALENDAR component.");
    }
    if (property_limit_hit) {
        add_finding(IcsFindingKind::input_truncated_by_limit, IcsFindingSeverity::error, 0U, 0U, {},
                    "Property parsing stopped at the configured property limit.");
    }
    if (report.duplicate_scan_truncated) {
        add_finding(IcsFindingKind::input_truncated_by_limit, IcsFindingSeverity::warning, 0U, 0U, {},
                    "Duplicate comparison stopped at the configured comparison limit.");
    }
    if (report.events_omitted != 0U) {
        report.event_scan_truncated = true;
        add_finding(IcsFindingKind::input_truncated_by_limit, IcsFindingSeverity::warning, 0U, 0U, {},
                    "The event result limit was reached; some event summaries were omitted.");
    }

    std::map<std::string, std::size_t> timezone_first_line;
    for (const auto& zone : timezones) {
        if (zone.tzid.empty() || !zone.has_observance || zone.observance_count == 0U ||
            zone.complete_observances < zone.observance_count || zone.in_observance ||
            zone.bad) {
            add_finding(IcsFindingKind::broken_timezone_definition, IcsFindingSeverity::error, 0U,
                        zone.line, "VTIMEZONE",
                        "The VTIMEZONE definition is missing a TZID, a complete STANDARD or DAYLIGHT observance, or a valid offset.");
        }
        if (!zone.tzid.empty()) {
            const auto [it, inserted] = timezone_first_line.emplace(zone.tzid, zone.line);
            if (!inserted) {
                add_finding(IcsFindingKind::duplicate_timezone_definition, IcsFindingSeverity::warning, 0U,
                            zone.line, "TZID", "The calendar defines the same timezone identifier more than once.");
            }
        }
    }
    for (const auto& reference : timezone_references) {
        if (timezone_first_line.find(reference.tzid) == timezone_first_line.end()) {
            add_finding(IcsFindingKind::missing_timezone_definition, IcsFindingSeverity::warning,
                        reference.event_index, reference.line, {},
                        "The TZID reference has no matching VTIMEZONE definition in this calendar.");
        }
    }
    for (const auto& [signature, indexes] : duplicate_groups) {
        (void)signature;
        if (indexes.size() > 1U) report.duplicate_groups.push_back(IcsDuplicateEventGroup{indexes});
    }

    if (scan.truncated || property_limit_hit || report.event_scan_truncated) report.preview_available = false;
    if (report.preview_available) {
        std::string preview;
        auto append_folded = [&](std::string_view line) {
            std::size_t offset = 0U;
            bool continuation = false;
            while (offset < line.size()) {
                const std::size_t capacity = continuation ? 74U : 75U;
                std::size_t end = std::min(line.size(), offset + capacity);
                while (end > offset && end < line.size() &&
                       (static_cast<unsigned char>(line[end]) & 0xc0U) == 0x80U) --end;
                if (end == offset) return false;
                if (continuation) preview.push_back(' ');
                preview.append(line.substr(offset, end - offset));
                preview += "\r\n";
                offset = end;
                continuation = true;
            }
            if (line.empty()) preview += "\r\n";
            return preview.size() <= options.maximum_preview_bytes;
        };
        for (const auto& line : scan.lines) {
            if (!append_folded(line.text) || preview.size() > options.maximum_preview_bytes) {
                report.preview_available = false;
                report.normalized_preview.clear();
                break;
            }
        }
        if (report.preview_available) {
            report.normalized_preview = std::move(preview);
            report.output_bytes = report.normalized_preview.size();
        }
    }
    if (!report.preview_available) report.normalized_preview.clear();
    if (cancellation.stop_requested()) return failure(OperationErrorCode::cancelled, "Calendar inspection was cancelled.");
    return report;
}

std::string_view to_string(IcsFindingKind kind) noexcept {
    switch (kind) {
    case IcsFindingKind::encoding_detected: return "encoding_detected";
    case IcsFindingKind::unsupported_encoding: return "unsupported_encoding";
    case IcsFindingKind::invalid_utf8: return "invalid_utf8";
    case IcsFindingKind::noncanonical_line_ending: return "noncanonical_line_ending";
    case IcsFindingKind::unfolded_line: return "unfolded_line";
    case IcsFindingKind::malformed_content_line: return "malformed_content_line";
    case IcsFindingKind::unmatched_component_boundary: return "unmatched_component_boundary";
    case IcsFindingKind::missing_calendar_component: return "missing_calendar_component";
    case IcsFindingKind::missing_event_identifier: return "missing_event_identifier";
    case IcsFindingKind::duplicate_event_identifier: return "duplicate_event_identifier";
    case IcsFindingKind::missing_event_start: return "missing_event_start";
    case IcsFindingKind::conflicting_event_end: return "conflicting_event_end";
    case IcsFindingKind::invalid_timestamp: return "invalid_timestamp";
    case IcsFindingKind::timestamp_type_mismatch: return "timestamp_type_mismatch";
    case IcsFindingKind::event_end_not_after_start: return "event_end_not_after_start";
    case IcsFindingKind::floating_timestamp: return "floating_timestamp";
    case IcsFindingKind::invalid_timezone_reference: return "invalid_timezone_reference";
    case IcsFindingKind::missing_timezone_definition: return "missing_timezone_definition";
    case IcsFindingKind::duplicate_timezone_definition: return "duplicate_timezone_definition";
    case IcsFindingKind::broken_timezone_definition: return "broken_timezone_definition";
    case IcsFindingKind::invalid_recurrence_rule: return "invalid_recurrence_rule";
    case IcsFindingKind::duplicate_recurrence_rule: return "duplicate_recurrence_rule";
    case IcsFindingKind::duplicate_event: return "duplicate_event";
    case IcsFindingKind::input_truncated_by_limit: return "input_truncated_by_limit";
    }
    return "unknown";
}

std::string_view to_string(IcsFindingSeverity severity) noexcept {
    switch (severity) {
    case IcsFindingSeverity::information: return "information";
    case IcsFindingSeverity::warning: return "warning";
    case IcsFindingSeverity::error: return "error";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
