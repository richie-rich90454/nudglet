// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/csv_locale_normalizer.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::array<char, 4> kDetectedDelimiters{',', ';', '\t', '|'};
constexpr std::string_view kUtf8Bom{"\xEF\xBB\xBF", 3U};
constexpr std::string_view kNoBreakSpace{"\xC2\xA0", 2U};
constexpr std::string_view kNarrowNoBreakSpace{"\xE2\x80\xAF", 3U};

struct Cell {
    std::size_t start{};
    std::size_t end{};
    std::string value;
    bool quoted{};
    bool valid{true};
};

struct Row {
    std::size_t start{};
    std::size_t end{};
    std::size_t content_end{};
    std::size_t line_start{1U};
    std::size_t line_end{1U};
    bool valid{true};
    bool embedded_newline{};
    std::vector<Cell> cells;
};

struct DelimiterChoice {
    char delimiter{','};
    bool ambiguous{};
    std::size_t scan_start{};
};

struct LocaleSpec {
    std::string_view decimal;
    std::string_view grouping;
    CsvDateOrder date_order{CsvDateOrder::automatic};
};

struct FindingBuffer {
    std::vector<CsvLocaleFinding> values;
    bool truncated{};

    void add(CsvLocaleFinding finding) {
        if (values.size() >= kCsvLocaleMaximumFindings) {
            truncated = true;
            return;
        }
        values.push_back(std::move(finding));
    }
};

enum class NumberStatus { valid, ambiguous, invalid, identifier };

struct NumberValue {
    NumberStatus status{NumberStatus::invalid};
    std::string integer;
    std::string fraction;
    bool negative{};
    bool had_decimal{};
};

struct DateValue {
    enum class Status { valid, ambiguous, invalid } status{Status::invalid};
    int year{};
    int month{};
    int day{};
};

struct BooleanValue {
    bool recognized{};
    bool value{};
};

[[nodiscard]] bool newline_at(std::string_view text, std::size_t offset, std::size_t& width) noexcept {
    if (offset >= text.size() || (text[offset] != '\r' && text[offset] != '\n')) {
        return false;
    }
    width = text[offset] == '\r' && offset + 1U < text.size() && text[offset + 1U] == '\n' ? 2U : 1U;
    return true;
}

[[nodiscard]] std::optional<std::size_t> delimiter_index(char value) noexcept {
    for (std::size_t index = 0U; index < kDetectedDelimiters.size(); ++index) {
        if (kDetectedDelimiters[index] == value) {
            return index;
        }
    }
    return std::nullopt;
}

[[nodiscard]] bool valid_delimiter(char value) noexcept {
    const auto byte = static_cast<unsigned char>(value);
    return value == '\t' ||
           (byte >= 0x20U && byte <= 0x7EU && value != '"' && value != '\r' && value != '\n');
}

[[nodiscard]] bool valid_utf8(std::string_view text) noexcept {
    std::size_t index = 0U;
    while (index < text.size()) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7FU) {
            ++index;
            continue;
        }
        std::size_t width = 0U;
        std::uint32_t code_point = 0U;
        if (first >= 0xC2U && first <= 0xDFU) {
            width = 2U;
            code_point = first & 0x1FU;
        } else if (first >= 0xE0U && first <= 0xEFU) {
            width = 3U;
            code_point = first & 0x0FU;
        } else if (first >= 0xF0U && first <= 0xF4U) {
            width = 4U;
            code_point = first & 0x07U;
        } else {
            return false;
        }
        if (index + width > text.size()) {
            return false;
        }
        for (std::size_t continuation = 1U; continuation < width; ++continuation) {
            const auto byte = static_cast<unsigned char>(text[index + continuation]);
            if ((byte & 0xC0U) != 0x80U) {
                return false;
            }
            code_point = (code_point << 6U) | (byte & 0x3FU);
        }
        if ((width == 3U && code_point < 0x800U) || (width == 4U && code_point < 0x10000U) ||
            (code_point >= 0xD800U && code_point <= 0xDFFFU) || code_point > 0x10FFFFU) {
            return false;
        }
        index += width;
    }
    return true;
}

[[nodiscard]] DelimiterChoice detect_delimiter(std::string_view text, std::stop_token cancellation) {
    DelimiterChoice choice;
    choice.scan_start = text.starts_with(kUtf8Bom) ? kUtf8Bom.size() : 0U;
    std::array<std::size_t, 4> counts{};
    bool quoted = false;
    for (std::size_t index = choice.scan_start; index < text.size(); ++index) {
        if ((index & 0xFFFU) == 0U && cancellation.stop_requested()) {
            return choice;
        }
        if (text[index] == '"') {
            if (quoted && index + 1U < text.size() && text[index + 1U] == '"') {
                ++index;
            } else {
                quoted = !quoted;
            }
            continue;
        }
        std::size_t width = 0U;
        if (!quoted && newline_at(text, index, width)) {
            break;
        }
        if (!quoted) {
            if (const auto candidate = delimiter_index(text[index]); candidate.has_value()) {
                ++counts[*candidate];
            }
        }
    }
    const auto maximum = *std::max_element(counts.begin(), counts.end());
    if (maximum == 0U) {
        return choice;
    }
    std::size_t selected = 0U;
    std::size_t tied = 0U;
    for (std::size_t index = 0U; index < counts.size(); ++index) {
        if (counts[index] == maximum) {
            ++tied;
            if (tied == 1U) {
                selected = index;
            }
        }
    }
    if (counts[0] == maximum) {
        selected = 0U;
    }
    choice.delimiter = kDetectedDelimiters[selected];
    choice.ambiguous = tied > 1U;
    return choice;
}

[[nodiscard]] std::string decode_field(std::string_view input, std::size_t start, std::size_t end,
                                       bool quoted, bool valid) {
    if (!quoted || !valid || end <= start + 1U || input[end - 1U] != '"') {
        return std::string(input.substr(start, end - start));
    }
    std::string result;
    result.reserve(end - start - 2U);
    for (std::size_t index = start + 1U; index + 1U < end; ++index) {
        if (input[index] == '"' && index + 1U < end - 1U && input[index + 1U] == '"') {
            result.push_back('"');
            ++index;
        } else {
            result.push_back(input[index]);
        }
    }
    return result;
}

[[nodiscard]] std::vector<Row> parse_csv(std::string_view input, std::size_t scan_start, char delimiter,
                                         std::stop_token cancellation, std::optional<OperationError>& error) {
    enum class State { field_start, unquoted, quoted, after_quote };
    std::vector<Row> rows;
    if (scan_start >= input.size()) {
        return rows;
    }

    Row row;
    row.start = scan_start;
    row.line_start = 1U;
    std::size_t line = 1U;
    std::size_t field_start = scan_start;
    bool field_quoted = false;
    bool field_valid = true;
    State state = State::field_start;

    const auto add_field = [&](std::size_t end) {
        row.cells.push_back(Cell{field_start, end,
                                 decode_field(input, field_start, end, field_quoted, field_valid),
                                 field_quoted, field_valid});
        if (row.cells.size() > kCsvLocaleMaximumFieldsPerRow) {
            error = OperationError{OperationErrorCode::invalid_input,
                                   "CSV Locale Normalizer accepts at most 4,096 fields per row."};
            return false;
        }
        return true;
    };
    const auto finish_row = [&](std::size_t content_end, std::size_t end) {
        if (!add_field(content_end)) {
            return false;
        }
        row.content_end = content_end;
        row.end = end;
        row.line_end = line;
        rows.push_back(std::move(row));
        if (rows.size() > kCsvLocaleMaximumRows) {
            error = OperationError{OperationErrorCode::invalid_input,
                                   "CSV Locale Normalizer accepts at most 100,000 logical rows."};
            return false;
        }
        row = Row{};
        row.start = end;
        row.line_start = line + (end > content_end ? 1U : 0U);
        row.line_end = row.line_start;
        field_start = end;
        field_quoted = false;
        field_valid = true;
        state = State::field_start;
        return true;
    };

    std::size_t position = scan_start;
    while (position < input.size()) {
        if ((position & 0xFFFU) == 0U && cancellation.stop_requested()) {
            error = OperationError{OperationErrorCode::cancelled, "CSV locale normalization was cancelled."};
            return {};
        }
        const char value = input[position];
        if (state == State::quoted) {
            if (value == '"') {
                if (position + 1U < input.size() && input[position + 1U] == '"') {
                    position += 2U;
                    continue;
                }
                state = State::after_quote;
                ++position;
                continue;
            }
            std::size_t width = 0U;
            if (newline_at(input, position, width)) {
                row.embedded_newline = true;
                position += width;
                ++line;
                continue;
            }
            ++position;
            continue;
        }

        std::size_t newline_width = 0U;
        if (newline_at(input, position, newline_width)) {
            if (state == State::quoted) {
                row.embedded_newline = true;
                position += newline_width;
                ++line;
                continue;
            }
            if (!finish_row(position, position + newline_width)) {
                return {};
            }
            position += newline_width;
            ++line;
            row.line_start = line;
            row.line_end = line;
            continue;
        }

        if (state == State::field_start) {
            if (value == '"') {
                field_quoted = true;
                state = State::quoted;
                ++position;
                continue;
            }
            state = State::unquoted;
        } else if (state == State::after_quote && value != delimiter) {
            row.valid = false;
            field_valid = false;
        } else if (state == State::unquoted && value == '"') {
            row.valid = false;
            field_valid = false;
        }

        if (value == delimiter) {
            if (!add_field(position)) {
                return {};
            }
            field_start = position + 1U;
            field_quoted = false;
            field_valid = true;
            state = State::field_start;
        } else if (state == State::after_quote) {
            // Keep scanning the field as malformed text until a delimiter or record boundary.
            state = State::unquoted;
        }
        ++position;
    }

    if (state == State::quoted) {
        row.valid = false;
        field_valid = false;
    }
    if (field_start < input.size() || !row.cells.empty() || state != State::field_start) {
        if (!finish_row(input.size(), input.size())) {
            return {};
        }
    }
    return rows;
}

[[nodiscard]] LocaleSpec locale_spec(CsvLocale locale) noexcept {
    switch (locale) {
    case CsvLocale::english_us:
        return {".", ",", CsvDateOrder::month_day_year};
    case CsvLocale::english_uk:
        return {".", ",", CsvDateOrder::day_month_year};
    case CsvLocale::german:
        return {",", ".", CsvDateOrder::day_month_year};
    case CsvLocale::french:
        return {",", kNarrowNoBreakSpace, CsvDateOrder::day_month_year};
    case CsvLocale::spanish:
        return {",", ".", CsvDateOrder::day_month_year};
    case CsvLocale::italian:
        return {",", ".", CsvDateOrder::day_month_year};
    case CsvLocale::portuguese:
        return {",", ".", CsvDateOrder::day_month_year};
    case CsvLocale::dutch:
        return {",", ".", CsvDateOrder::day_month_year};
    case CsvLocale::automatic:
        return {"", "", CsvDateOrder::automatic};
    }
    return {"", "", CsvDateOrder::automatic};
}

[[nodiscard]] bool is_ascii_space(char value) noexcept {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\f' || value == '\v';
}

[[nodiscard]] std::string_view trim_view(std::string_view value) noexcept {
    while (!value.empty()) {
        if (is_ascii_space(value.front())) {
            value.remove_prefix(1U);
        } else if (value.starts_with(kNoBreakSpace)) {
            value.remove_prefix(kNoBreakSpace.size());
        } else if (value.starts_with(kNarrowNoBreakSpace)) {
            value.remove_prefix(kNarrowNoBreakSpace.size());
        } else {
            break;
        }
    }
    while (!value.empty()) {
        if (is_ascii_space(value.back())) {
            value.remove_suffix(1U);
        } else if (value.ends_with(kNoBreakSpace)) {
            value.remove_suffix(kNoBreakSpace.size());
        } else if (value.ends_with(kNarrowNoBreakSpace)) {
            value.remove_suffix(kNarrowNoBreakSpace.size());
        } else {
            break;
        }
    }
    return value;
}

[[nodiscard]] bool all_digits(std::string_view value) noexcept {
    return !value.empty() &&
           std::all_of(value.begin(), value.end(), [](char byte) { return byte >= '0' && byte <= '9'; });
}

[[nodiscard]] bool validate_grouping(std::string_view integer, std::string_view grouping) {
    if (grouping.empty() || integer.find(grouping) == std::string_view::npos) {
        return all_digits(integer);
    }
    std::size_t start = 0U;
    std::size_t part = 0U;
    while (true) {
        const auto at = integer.find(grouping, start);
        const auto end = at == std::string_view::npos ? integer.size() : at;
        const auto digits = integer.substr(start, end - start);
        if (!all_digits(digits) ||
            (part == 0U ? (digits.size() < 1U || digits.size() > 3U) : digits.size() != 3U)) {
            return false;
        }
        ++part;
        if (at == std::string_view::npos) {
            break;
        }
        start = at + grouping.size();
    }
    return part >= 2U;
}

[[nodiscard]] std::string remove_grouping(std::string_view value, std::string_view grouping) {
    std::string result(value);
    if (grouping.empty()) {
        return result;
    }
    std::size_t position = 0U;
    while ((position = result.find(grouping, position)) != std::string::npos) {
        result.erase(position, grouping.size());
    }
    return result;
}

[[nodiscard]] NumberValue parse_number(std::string_view original, CsvLocale source_locale,
                                       bool identifier_like) {
    NumberValue parsed;
    const auto trimmed = trim_view(original);
    if (trimmed.empty()) {
        return parsed;
    }
    if (identifier_like) {
        parsed.status = NumberStatus::identifier;
        return parsed;
    }
    bool negative = false;
    if (trimmed.front() == '+' || trimmed.front() == '-') {
        negative = trimmed.front() == '-';
    }
    std::string value_storage(trimmed);
    if (source_locale == CsvLocale::french) {
        std::size_t space = 0U;
        while ((space = value_storage.find(kNoBreakSpace, space)) != std::string::npos) {
            value_storage.replace(space, kNoBreakSpace.size(), kNarrowNoBreakSpace);
            space += kNarrowNoBreakSpace.size();
        }
        space = 0U;
        while ((space = value_storage.find(' ', space)) != std::string::npos) {
            const bool between_digits = space > 0U && space + 1U < value_storage.size() &&
                value_storage[space - 1U] >= '0' && value_storage[space - 1U] <= '9' &&
                value_storage[space + 1U] >= '0' && value_storage[space + 1U] <= '9';
            if (between_digits) {
                value_storage.replace(space, 1U, kNarrowNoBreakSpace);
                space += kNarrowNoBreakSpace.size();
            } else {
                ++space;
            }
        }
    }
    std::string_view value = value_storage;
    if (value.front() == '+' || value.front() == '-') {
        value.remove_prefix(1U);
    }
    if (value.empty()) {
        return parsed;
    }

    std::string_view decimal;
    std::string_view grouping;
    const auto spec = locale_spec(source_locale);
    if (source_locale != CsvLocale::automatic) {
        decimal = spec.decimal;
        grouping = spec.grouping;
    } else {
        const auto comma = value.rfind(',');
        const auto period = value.rfind('.');
        if (comma != std::string_view::npos && period != std::string_view::npos) {
            decimal = comma > period ? std::string_view{","} : std::string_view{"."};
            grouping = decimal == "," ? std::string_view{"."} : std::string_view{","};
        } else {
            const auto separator = comma != std::string_view::npos    ? std::string_view{","}
                                   : period != std::string_view::npos ? std::string_view{"."}
                                                                      : std::string_view{};
            if (separator.empty()) {
                if (!all_digits(value)) {
                    return parsed;
                }
                parsed.status = NumberStatus::valid;
                parsed.integer = std::string(value);
                parsed.negative = negative;
                return parsed;
            }
            const auto first = value.find(separator);
            const auto last = value.rfind(separator);
            if (first != last) {
                grouping = separator;
            } else {
                const auto suffix = value.substr(last + separator.size());
                if (suffix.size() == 3U && all_digits(suffix)) {
                    parsed.status = NumberStatus::ambiguous;
                    return parsed;
                }
                decimal = separator;
            }
        }
    }

    const auto decimal_at = decimal.empty() ? std::string_view::npos : value.find(decimal);
    if (decimal_at != std::string_view::npos &&
        value.find(decimal, decimal_at + decimal.size()) != std::string_view::npos) {
        return parsed;
    }
    const auto integer_part = decimal_at == std::string_view::npos ? value : value.substr(0U, decimal_at);
    const auto fraction_part =
        decimal_at == std::string_view::npos ? std::string_view{} : value.substr(decimal_at + decimal.size());
    if (decimal_at != std::string_view::npos && fraction_part.empty()) {
        return parsed;
    }
    if (!grouping.empty() && fraction_part.find(grouping) != std::string_view::npos) {
        return parsed;
    }
    if (!validate_grouping(integer_part, grouping)) {
        return parsed;
    }
    const auto integer_digits = remove_grouping(integer_part, grouping);
    if (integer_digits.empty() && fraction_part.empty()) {
        return parsed;
    }
    if (!integer_digits.empty() && !all_digits(integer_digits)) {
        return parsed;
    }
    if (!fraction_part.empty() && !all_digits(fraction_part)) {
        return parsed;
    }
    parsed.status = NumberStatus::valid;
    parsed.integer = integer_digits.empty() ? "0" : integer_digits;
    parsed.fraction = std::string(fraction_part);
    parsed.negative = negative;
    parsed.had_decimal = decimal_at != std::string_view::npos;
    return parsed;
}

[[nodiscard]] bool has_leading_zero(std::string_view value) noexcept {
    auto trimmed = trim_view(value);
    if (trimmed.starts_with('+') || trimmed.starts_with('-')) {
        trimmed.remove_prefix(1U);
    }
    return trimmed.size() > 1U && trimmed.front() == '0' && all_digits(trimmed);
}

[[nodiscard]] bool header_suggests_identifier(std::string_view header) {
    std::string normalized;
    normalized.reserve(header.size());
    for (const char raw_byte : header) {
        const auto byte = static_cast<unsigned char>(raw_byte);
        normalized.push_back((byte < 0x80U && std::isalnum(byte) != 0) ? static_cast<char>(std::tolower(byte))
                                                                       : ' ');
    }
    std::size_t start = 0U;
    while (start < normalized.size()) {
        while (start < normalized.size() && normalized[start] == ' ') {
            ++start;
        }
        const auto end = normalized.find(' ', start);
        const auto token =
            std::string_view(normalized).substr(start, end == std::string::npos ? end : end - start);
        if (token == "id" || token == "identifier" || token == "code" || token == "zip" ||
            token == "zipcode" || token == "postal" || token == "phone" || token == "account" ||
            token == "sku" || token == "isbn" || token == "ssn" || token == "taxid" ||
            token == "customerid" || token == "productid" || token == "orderid") {
            return true;
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1U;
    }
    return false;
}

[[nodiscard]] std::string format_number(const NumberValue& number, CsvLocale target_locale) {
    const auto spec = locale_spec(target_locale);
    std::string integer = number.integer;
    for (std::size_t position = integer.size(); position > 3U;) {
        position -= 3U;
        integer.insert(position, spec.grouping);
    }
    std::string result;
    if (number.negative) {
        result.push_back('-');
    }
    result += integer;
    if (number.had_decimal) {
        result += spec.decimal;
        result += number.fraction;
    }
    return result;
}

[[nodiscard]] bool parse_unsigned_component(std::string_view value, int& parsed) noexcept {
    if (value.empty() || value.size() > 4U || !all_digits(value)) {
        return false;
    }
    int accumulator = 0;
    for (const char digit : value) {
        accumulator = accumulator * 10 + (digit - '0');
    }
    parsed = accumulator;
    return true;
}

[[nodiscard]] bool valid_calendar_date(int year, int month, int day) noexcept {
    if (year < 1 || year > 9999 || month < 1 || month > 12 || day < 1) {
        return false;
    }
    constexpr std::array<int, 12> days{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int maximum = days[static_cast<std::size_t>(month - 1)];
    if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) {
        maximum = 29;
    }
    return day <= maximum;
}

[[nodiscard]] DateValue parse_date(std::string_view original, CsvDateOrder selected_order,
                                   CsvLocale source_locale) {
    DateValue result;
    const auto value = trim_view(original);
    std::array<std::string_view, 3> parts{};
    std::size_t part_count = 0U;
    std::size_t part_start = 0U;
    char separator = '\0';
    for (std::size_t index = 0U; index <= value.size(); ++index) {
        const bool at_end = index == value.size();
        if (!at_end && value[index] != '/' && value[index] != '-' && value[index] != '.') {
            continue;
        }
        if (!at_end) {
            if (separator != '\0' && separator != value[index]) {
                return result;
            }
            separator = value[index];
        }
        if (part_count >= parts.size()) {
            return result;
        }
        parts[part_count++] = value.substr(part_start, index - part_start);
        part_start = index + 1U;
    }
    if (part_count != 3U || parts[0].empty() || parts[1].empty() || parts[2].empty()) {
        return result;
    }

    CsvDateOrder order = selected_order;
    if (parts[0].size() == 4U) {
        order = CsvDateOrder::year_month_day;
    } else if (order == CsvDateOrder::automatic) {
        order = locale_spec(source_locale).date_order;
        if (order == CsvDateOrder::automatic) {
            int first = 0;
            int second = 0;
            int third = 0;
            if (!parse_unsigned_component(parts[0], first) || !parse_unsigned_component(parts[1], second) ||
                !parse_unsigned_component(parts[2], third)) {
                return result;
            }
            if (third < 1000 || third > 9999) {
                return result;
            }
            if (first > 12 && second <= 12) {
                order = CsvDateOrder::day_month_year;
            } else if (second > 12 && first <= 12) {
                order = CsvDateOrder::month_day_year;
            } else if (first == second && first <= 12) {
                order = CsvDateOrder::day_month_year;
            } else if (first <= 12 && second <= 12) {
                result.status = DateValue::Status::ambiguous;
                return result;
            } else {
                return result;
            }
        }
    }

    int first = 0;
    int second = 0;
    int third = 0;
    if (!parse_unsigned_component(parts[0], first) || !parse_unsigned_component(parts[1], second) ||
        !parse_unsigned_component(parts[2], third)) {
        return result;
    }
    switch (order) {
    case CsvDateOrder::year_month_day:
        result.year = first;
        result.month = second;
        result.day = third;
        break;
    case CsvDateOrder::day_month_year:
        result.year = third;
        result.month = second;
        result.day = first;
        break;
    case CsvDateOrder::month_day_year:
        result.year = third;
        result.month = first;
        result.day = second;
        break;
    case CsvDateOrder::automatic:
        return result;
    }
    if (result.year < 1000 || result.year > 9999 ||
        !valid_calendar_date(result.year, result.month, result.day)) {
        return DateValue{};
    }
    result.status = DateValue::Status::valid;
    return result;
}

[[nodiscard]] std::string format_date(const DateValue& date, CsvDateFormat format) {
    const auto two_digits = [](int value) {
        std::string result;
        result.push_back(static_cast<char>('0' + value / 10));
        result.push_back(static_cast<char>('0' + value % 10));
        return result;
    };
    const auto year = std::to_string(date.year);
    const auto month = two_digits(date.month);
    const auto day = two_digits(date.day);
    switch (format) {
    case CsvDateFormat::iso_8601:
    case CsvDateFormat::year_month_day_dash:
        return year + "-" + month + "-" + day;
    case CsvDateFormat::day_month_year_slash:
        return day + "/" + month + "/" + year;
    case CsvDateFormat::month_day_year_slash:
        return month + "/" + day + "/" + year;
    case CsvDateFormat::day_month_year_dot:
        return day + "." + month + "." + year;
    }
    return {};
}

[[nodiscard]] BooleanValue parse_boolean(std::string_view original, CsvLocale source_locale) {
    std::string value(trim_view(original));
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char byte) {
        return byte < 0x80U ? static_cast<char>(std::tolower(byte)) : static_cast<char>(byte);
    });
    // Locale boolean tokens include Spanish "sí" and Portuguese "não". Fold their
    // uppercase Latin-1 letters explicitly because the standard C locale only folds ASCII.
    const auto fold_latin1 = [&value](std::string_view uppercase, std::string_view lowercase) {
        std::size_t position = 0U;
        while ((position = value.find(uppercase, position)) != std::string::npos) {
            value.replace(position, uppercase.size(), lowercase);
            position += lowercase.size();
        }
    };
    fold_latin1("\xC3\x8D", "\xC3\xAD"); // Í -> í
    fold_latin1("\xC3\x83", "\xC3\xA3"); // Ã -> ã
    constexpr std::array<std::string_view, 3> english_true{"true", "yes", "y"};
    constexpr std::array<std::string_view, 3> english_false{"false", "no", "n"};
    constexpr std::array<std::string_view, 2> german_true{"wahr", "ja"};
    constexpr std::array<std::string_view, 2> german_false{"falsch", "nein"};
    constexpr std::array<std::string_view, 2> french_true{"vrai", "oui"};
    constexpr std::array<std::string_view, 2> french_false{"faux", "non"};
    constexpr std::array<std::string_view, 3> spanish_true{"verdadero", "si", "sí"};
    constexpr std::array<std::string_view, 2> spanish_false{"falso", "no"};
    constexpr std::array<std::string_view, 2> italian_true{"vero", "si"};
    constexpr std::array<std::string_view, 2> italian_false{"falso", "no"};
    constexpr std::array<std::string_view, 2> portuguese_true{"verdadeiro", "sim"};
    constexpr std::array<std::string_view, 3> portuguese_false{"falso", "nao", "não"};
    constexpr std::array<std::string_view, 2> dutch_true{"waar", "ja"};
    constexpr std::array<std::string_view, 2> dutch_false{"onwaar", "nee"};
    const auto contains = [&value](const auto& words) {
        return std::find(words.begin(), words.end(), value) != words.end();
    };
    if (contains(english_true) || value == "1") {
        return {true, true};
    }
    if (contains(english_false) || value == "0") {
        return {true, false};
    }
    if (source_locale == CsvLocale::automatic || source_locale == CsvLocale::german) {
        if (contains(german_true))
            return {true, true};
        if (contains(german_false))
            return {true, false};
    }
    if (source_locale == CsvLocale::automatic || source_locale == CsvLocale::french) {
        if (contains(french_true))
            return {true, true};
        if (contains(french_false))
            return {true, false};
    }
    if (source_locale == CsvLocale::automatic || source_locale == CsvLocale::spanish) {
        if (contains(spanish_true))
            return {true, true};
        if (contains(spanish_false))
            return {true, false};
    }
    if (source_locale == CsvLocale::automatic || source_locale == CsvLocale::italian) {
        if (contains(italian_true))
            return {true, true};
        if (contains(italian_false))
            return {true, false};
    }
    if (source_locale == CsvLocale::automatic || source_locale == CsvLocale::portuguese) {
        if (contains(portuguese_true))
            return {true, true};
        if (contains(portuguese_false))
            return {true, false};
    }
    if (source_locale == CsvLocale::automatic || source_locale == CsvLocale::dutch) {
        if (contains(dutch_true))
            return {true, true};
        if (contains(dutch_false))
            return {true, false};
    }
    // Spanish and Italian use the same common spelling; source locale selects its meaning.
    if ((source_locale == CsvLocale::spanish || source_locale == CsvLocale::italian) &&
        (value == "si" || (source_locale == CsvLocale::spanish && value == "sí"))) {
        return {true, true};
    }
    if (source_locale == CsvLocale::portuguese && (value == "nao" || value == "não")) {
        return {true, false};
    }
    return {};
}

[[nodiscard]] std::string localized_boolean(bool value, CsvLocale locale) {
    switch (locale) {
    case CsvLocale::german:
        return value ? "wahr" : "falsch";
    case CsvLocale::french:
        return value ? "vrai" : "faux";
    case CsvLocale::spanish:
        return value ? "verdadero" : "falso";
    case CsvLocale::italian:
        return value ? "vero" : "falso";
    case CsvLocale::portuguese:
        return value ? "verdadeiro" : "falso";
    case CsvLocale::dutch:
        return value ? "waar" : "onwaar";
    case CsvLocale::automatic:
    case CsvLocale::english_us:
    case CsvLocale::english_uk:
        return value ? "true" : "false";
    }
    return value ? "true" : "false";
}

[[nodiscard]] std::string boolean_output(bool value, CsvBooleanFormat format, CsvLocale target_locale) {
    std::string result = format == CsvBooleanFormat::localized ? localized_boolean(value, target_locale)
                         : value                               ? "true"
                                                               : "false";
    if (format == CsvBooleanFormat::title_case_true_false && !result.empty()) {
        result[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(result[0])));
    } else if (format == CsvBooleanFormat::uppercase_true_false) {
        std::transform(result.begin(), result.end(), result.begin(),
                       [](unsigned char byte) { return static_cast<char>(std::toupper(byte)); });
    }
    return result;
}

[[nodiscard]] std::string_view trim_edges(std::string_view original, std::string_view trimmed,
                                          bool& prefix_space, std::string& prefix, std::string& suffix) {
    prefix_space = false;
    const auto offset = static_cast<std::size_t>(trimmed.data() - original.data());
    prefix.assign(original.substr(0U, offset));
    suffix.assign(original.substr(offset + trimmed.size()));
    prefix_space = !prefix.empty() || !suffix.empty();
    return trimmed;
}

[[nodiscard]] std::string encode_field(std::string_view value, char delimiter, bool preserve_quoted) {
    const bool needs_quotes =
        preserve_quoted || value.find(delimiter) != std::string_view::npos ||
        value.find('"') != std::string_view::npos || value.find('\r') != std::string_view::npos ||
        value.find('\n') != std::string_view::npos ||
        (!value.empty() && (is_ascii_space(value.front()) || is_ascii_space(value.back())));
    if (!needs_quotes) {
        return std::string(value);
    }
    std::string encoded;
    encoded.reserve(value.size() + 2U);
    encoded.push_back('"');
    for (const char byte : value) {
        if (byte == '"') {
            encoded.push_back('"');
        }
        encoded.push_back(byte);
    }
    encoded.push_back('"');
    return encoded;
}

void add_finding(FindingBuffer& findings, CsvLocaleFindingKind kind, CsvLocaleFindingSeverity severity,
                 std::size_t offset, std::size_t length, std::size_t row, std::size_t column,
                 std::string explanation) {
    findings.add(CsvLocaleFinding{kind, severity, offset, length, row, column, std::move(explanation)});
}

[[nodiscard]] std::string normalize_cell(const Cell& cell, CsvColumnPolicy policy, CsvLocale source_locale,
                                         CsvLocale target_locale, CsvDateFormat target_date_format,
                                         CsvBooleanFormat boolean_format, std::string_view column_header,
                                         std::size_t row_number, std::size_t byte_offset,
                                         FindingBuffer& findings) {
    if (policy.type == CsvColumnType::text || policy.type == CsvColumnType::identifier) {
        return {};
    }
    bool has_edge_space = false;
    std::string prefix;
    std::string suffix;
    const auto value = trim_edges(cell.value, trim_view(cell.value), has_edge_space, prefix, suffix);
    if (value.empty()) {
        return {};
    }
    if (policy.type == CsvColumnType::number) {
        const bool header_id = header_suggests_identifier(column_header);
        const bool leading_zero = has_leading_zero(value);
        const bool long_digits = all_digits(value) && value.size() > 15U;
        const bool id_like =
            (header_id || leading_zero || long_digits) && !policy.allow_identifier_conversion;
        const auto parsed = parse_number(value, source_locale, id_like);
        if (parsed.status == NumberStatus::identifier) {
            add_finding(findings, CsvLocaleFindingKind::identifier_preserved,
                        CsvLocaleFindingSeverity::warning, byte_offset, cell.end - cell.start, row_number,
                        policy.column_index,
                        "Identifier-like content was preserved; explicitly allow conversion only when it is "
                        "a number.");
            return {};
        }
        if (parsed.status == NumberStatus::ambiguous) {
            add_finding(
                findings, CsvLocaleFindingKind::ambiguous_number, CsvLocaleFindingSeverity::warning,
                byte_offset, cell.end - cell.start, row_number, policy.column_index,
                "A single separator followed by three digits can mean a decimal or a thousands separator.");
            return {};
        }
        if (parsed.status == NumberStatus::invalid) {
            add_finding(findings, CsvLocaleFindingKind::invalid_number, CsvLocaleFindingSeverity::warning,
                        byte_offset, cell.end - cell.start, row_number, policy.column_index,
                        "The value does not match a valid number for the selected source locale.");
            return {};
        }
        auto number = parsed;
        if (policy.allow_identifier_conversion && number.integer.size() > 1U && all_digits(number.integer)) {
            const auto first_non_zero = number.integer.find_first_not_of('0');
            number.integer =
                first_non_zero == std::string::npos ? "0" : number.integer.substr(first_non_zero);
        }
        const auto normalized = format_number(number, target_locale);
        return has_edge_space ? prefix + normalized + suffix : normalized;
    }
    if (policy.type == CsvColumnType::date) {
        const auto parsed = parse_date(value, policy.date_order, source_locale);
        if (parsed.status == DateValue::Status::ambiguous) {
            add_finding(findings, CsvLocaleFindingKind::ambiguous_date, CsvLocaleFindingSeverity::warning,
                        byte_offset, cell.end - cell.start, row_number, policy.column_index,
                        "Both day-first and month-first interpretations are valid; select a date order for "
                        "this column.");
            return {};
        }
        if (parsed.status == DateValue::Status::invalid) {
            add_finding(findings, CsvLocaleFindingKind::invalid_date, CsvLocaleFindingSeverity::warning,
                        byte_offset, cell.end - cell.start, row_number, policy.column_index,
                        "The value is not a supported, valid calendar date.");
            return {};
        }
        const auto normalized = format_date(parsed, target_date_format);
        return has_edge_space ? prefix + normalized + suffix : normalized;
    }
    const auto parsed = parse_boolean(value, source_locale);
    if (!parsed.recognized) {
        add_finding(findings, CsvLocaleFindingKind::unrecognized_boolean, CsvLocaleFindingSeverity::warning,
                    byte_offset, cell.end - cell.start, row_number, policy.column_index,
                    "The value is not a recognized boolean token for the selected source locale.");
        return {};
    }
    const auto normalized = boolean_output(parsed.value, boolean_format, target_locale);
    return has_edge_space ? prefix + normalized + suffix : normalized;
}

} // namespace

OperationResult<CsvLocaleNormalizerReport> normalize_csv_locale(std::string_view input,
                                                                const CsvLocaleNormalizerOptions& options,
                                                                std::stop_token cancellation) {
    if (input.size() > kCsvLocaleMaximumInputBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "CSV Locale Normalizer accepts input up to 1 MiB."};
    }
    if (options.target_locale == CsvLocale::automatic) {
        return OperationError{OperationErrorCode::invalid_input, "The target locale must be explicit."};
    }
    if (options.columns.size() > kCsvLocaleMaximumPolicies) {
        return OperationError{OperationErrorCode::invalid_input,
                              "CSV Locale Normalizer accepts at most 4,096 column policies."};
    }
    if (options.delimiter.has_value() && !valid_delimiter(*options.delimiter)) {
        return OperationError{OperationErrorCode::invalid_input, "The configured CSV delimiter is invalid."};
    }
    std::vector<CsvColumnPolicy> policies = options.columns;
    std::sort(policies.begin(), policies.end(),
              [](const auto& left, const auto& right) { return left.column_index < right.column_index; });
    for (std::size_t index = 0U; index < policies.size(); ++index) {
        if (policies[index].column_index >= kCsvLocaleMaximumFieldsPerRow ||
            (index > 0U && policies[index - 1U].column_index == policies[index].column_index)) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Column indexes must be unique and within the supported CSV field limit."};
        }
    }
    if (!valid_utf8(input)) {
        return OperationError{
            OperationErrorCode::invalid_input,
            "CSV Locale Normalizer requires valid UTF-8 input; source bytes were not changed."};
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "CSV locale normalization was cancelled."};
    }

    CsvLocaleNormalizerReport report;
    report.preview_text.assign(input);
    report.input_bytes = input.size();
    const auto detected = detect_delimiter(input, cancellation);
    const char delimiter = options.delimiter.value_or(detected.delimiter);
    report.delimiter = delimiter;
    report.delimiter_was_detected = !options.delimiter.has_value();
    report.delimiter_detection_ambiguous = !options.delimiter.has_value() && detected.ambiguous;
    const std::size_t scan_start = detected.scan_start;
    FindingBuffer findings;
    if (report.delimiter_detection_ambiguous) {
        add_finding(findings, CsvLocaleFindingKind::delimiter_detection_ambiguous,
                    CsvLocaleFindingSeverity::warning, scan_start, 0U, 1U, 0U,
                    "Delimiter detection tied; the stable comma-first choice was used. Select a delimiter "
                    "explicitly.");
    }

    std::optional<OperationError> parse_error;
    auto rows = parse_csv(input, scan_start, delimiter, cancellation, parse_error);
    if (parse_error.has_value()) {
        return *parse_error;
    }
    std::size_t maximum_columns = 0U;
    for (const auto& row : rows) {
        maximum_columns = std::max(maximum_columns, row.cells.size());
    }
    for (const auto& policy : policies) {
        if (policy.column_index >= maximum_columns) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "A configured column policy does not match any field in the CSV input."};
        }
    }
    report.rows.reserve(rows.size());
    std::vector<std::string> headers;
    if (options.first_row_is_header && !rows.empty()) {
        headers.reserve(rows.front().cells.size());
        for (const auto& cell : rows.front().cells) {
            headers.push_back(cell.value);
        }
    }

    std::size_t candidate_bytes = 0U;
    std::size_t candidate_count = 0U;
    for (std::size_t row_index = 0U; row_index < rows.size(); ++row_index) {
        if ((row_index & 0x3FFU) == 0U && cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "CSV locale normalization was cancelled."};
        }
        const auto& source_row = rows[row_index];
        CsvLocaleRowPreview preview;
        preview.row_number = row_index + 1U;
        preview.physical_line_start = source_row.line_start;
        preview.physical_line_end = source_row.line_end;
        preview.byte_offset = source_row.start;
        preview.byte_length = source_row.end - source_row.start;
        preview.structurally_valid = source_row.valid;
        preview.original_text.assign(input.substr(source_row.start, source_row.end - source_row.start));
        preview.cells.reserve(source_row.cells.size());
        if (!source_row.valid) {
            add_finding(
                findings, CsvLocaleFindingKind::malformed_csv, CsvLocaleFindingSeverity::error,
                source_row.start, source_row.end - source_row.start, row_index + 1U, 0U,
                "Malformed quoting was found; the row is preserved without normalization suggestions.");
        }
        if (source_row.embedded_newline) {
            add_finding(
                findings, CsvLocaleFindingKind::embedded_newline, CsvLocaleFindingSeverity::information,
                source_row.start, source_row.end - source_row.start, row_index + 1U, 0U,
                "The logical CSV row contains a quoted line break and remains intact in the preview.");
        }

        std::vector<std::pair<std::size_t, std::string>> replacements;
        for (std::size_t column = 0U; column < source_row.cells.size(); ++column) {
            const auto& cell = source_row.cells[column];
            CsvNormalizedCellPreview cell_preview;
            cell_preview.column_index = column;
            cell_preview.byte_offset = cell.start;
            cell_preview.byte_length = cell.end - cell.start;
            cell_preview.original_value = cell.value;
            const auto policy = std::lower_bound(
                policies.begin(), policies.end(), column,
                [](const auto& current, std::size_t wanted) { return current.column_index < wanted; });
            const bool is_header_row = options.first_row_is_header && row_index == 0U;
            if (source_row.valid && !is_header_row && cell.valid && policy != policies.end() &&
                policy->column_index == column) {
                const auto header =
                    column < headers.size() ? std::string_view(headers[column]) : std::string_view{};
                auto suggestion = normalize_cell(cell, *policy, options.source_locale, options.target_locale,
                                                 options.target_date_format, options.boolean_format, header,
                                                 row_index + 1U, cell.start, findings);
                if (!suggestion.empty() && suggestion != cell.value) {
                    cell_preview.suggested_value = suggestion;
                    replacements.emplace_back(column, encode_field(suggestion, delimiter, cell.quoted));
                }
            }
            preview.cells.push_back(std::move(cell_preview));
        }

        if (!replacements.empty()) {
            std::string suggested;
            suggested.reserve(preview.original_text.size() + replacements.size() * 4U);
            std::size_t cursor = source_row.start;
            std::size_t replacement_index = 0U;
            for (std::size_t column = 0U; column < source_row.cells.size(); ++column) {
                if (replacement_index >= replacements.size() ||
                    replacements[replacement_index].first != column) {
                    continue;
                }
                const auto& source_cell = source_row.cells[column];
                suggested.append(input.substr(cursor, source_cell.start - cursor));
                suggested += replacements[replacement_index].second;
                cursor = source_cell.end;
                ++replacement_index;
            }
            suggested.append(input.substr(cursor, source_row.end - cursor));
            if (candidate_bytes + suggested.size() > kCsvLocaleMaximumPreviewBytes) {
                for (auto& cell : preview.cells) {
                    cell.suggested_value.reset();
                }
                add_finding(
                    findings, CsvLocaleFindingKind::preview_limit, CsvLocaleFindingSeverity::warning,
                    source_row.start, source_row.end - source_row.start, row_index + 1U, 0U,
                    "The aggregate candidate preview limit was reached; this row has no candidate text.");
            } else {
                candidate_bytes += suggested.size();
                preview.suggested_text = std::move(suggested);
                ++candidate_count;
            }
        }
        report.rows.push_back(std::move(preview));
    }
    report.candidate_count = candidate_count;
    report.findings = std::move(findings.values);
    report.findings_truncated = findings.truncated;
    return report;
}

std::string_view to_string(CsvLocale value) noexcept {
    switch (value) {
    case CsvLocale::automatic:
        return "automatic";
    case CsvLocale::english_us:
        return "english_us";
    case CsvLocale::english_uk:
        return "english_uk";
    case CsvLocale::german:
        return "german";
    case CsvLocale::french:
        return "french";
    case CsvLocale::spanish:
        return "spanish";
    case CsvLocale::italian:
        return "italian";
    case CsvLocale::portuguese:
        return "portuguese";
    case CsvLocale::dutch:
        return "dutch";
    }
    return "unknown";
}

std::string_view to_string(CsvColumnType value) noexcept {
    switch (value) {
    case CsvColumnType::text:
        return "text";
    case CsvColumnType::number:
        return "number";
    case CsvColumnType::date:
        return "date";
    case CsvColumnType::boolean:
        return "boolean";
    case CsvColumnType::identifier:
        return "identifier";
    }
    return "unknown";
}

std::string_view to_string(CsvDateOrder value) noexcept {
    switch (value) {
    case CsvDateOrder::automatic:
        return "automatic";
    case CsvDateOrder::day_month_year:
        return "day_month_year";
    case CsvDateOrder::month_day_year:
        return "month_day_year";
    case CsvDateOrder::year_month_day:
        return "year_month_day";
    }
    return "unknown";
}

std::string_view to_string(CsvDateFormat value) noexcept {
    switch (value) {
    case CsvDateFormat::iso_8601:
        return "iso_8601";
    case CsvDateFormat::day_month_year_slash:
        return "day_month_year_slash";
    case CsvDateFormat::month_day_year_slash:
        return "month_day_year_slash";
    case CsvDateFormat::year_month_day_dash:
        return "year_month_day_dash";
    case CsvDateFormat::day_month_year_dot:
        return "day_month_year_dot";
    }
    return "unknown";
}

std::string_view to_string(CsvBooleanFormat value) noexcept {
    switch (value) {
    case CsvBooleanFormat::localized:
        return "localized";
    case CsvBooleanFormat::lowercase_true_false:
        return "lowercase_true_false";
    case CsvBooleanFormat::title_case_true_false:
        return "title_case_true_false";
    case CsvBooleanFormat::uppercase_true_false:
        return "uppercase_true_false";
    }
    return "unknown";
}

std::string_view to_string(CsvLocaleFindingKind value) noexcept {
    switch (value) {
    case CsvLocaleFindingKind::malformed_csv:
        return "malformed_csv";
    case CsvLocaleFindingKind::delimiter_detection_ambiguous:
        return "delimiter_detection_ambiguous";
    case CsvLocaleFindingKind::ambiguous_number:
        return "ambiguous_number";
    case CsvLocaleFindingKind::invalid_number:
        return "invalid_number";
    case CsvLocaleFindingKind::ambiguous_date:
        return "ambiguous_date";
    case CsvLocaleFindingKind::invalid_date:
        return "invalid_date";
    case CsvLocaleFindingKind::identifier_preserved:
        return "identifier_preserved";
    case CsvLocaleFindingKind::unrecognized_boolean:
        return "unrecognized_boolean";
    case CsvLocaleFindingKind::embedded_newline:
        return "embedded_newline";
    case CsvLocaleFindingKind::preview_limit:
        return "preview_limit";
    }
    return "unknown";
}

std::string_view to_string(CsvLocaleFindingSeverity value) noexcept {
    switch (value) {
    case CsvLocaleFindingSeverity::information:
        return "information";
    case CsvLocaleFindingSeverity::warning:
        return "warning";
    case CsvLocaleFindingSeverity::error:
        return "error";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
