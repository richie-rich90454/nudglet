// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/json_schema_workbench.h"

#include <nlohmann/json.hpp>

#include <unicode/uregex.h>
#include <unicode/ustring.h>
#include <unicode/utypes.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

using Json = nlohmann::json;

struct Cancelled final {};
struct ResourceLimit final {};
struct InvalidDocument final {
    std::string message;
};
struct InvalidSchema final {
    std::string message;
};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] bool is_json_space(char value) noexcept {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n';
}

[[nodiscard]] std::size_t source_line(std::string_view text, std::size_t byte_offset) noexcept {
    const auto end = std::min(byte_offset, text.size());
    std::size_t line = 1U;
    bool previous_was_cr = false;
    for (std::size_t index = 0U; index < end; ++index) {
        if (text[index] == '\r') {
            ++line;
            previous_was_cr = true;
        } else if (text[index] == '\n') {
            if (!previous_was_cr) {
                ++line;
            }
            previous_was_cr = false;
        } else {
            previous_was_cr = false;
        }
    }
    return line;
}

[[nodiscard]] std::size_t source_column(std::string_view text, std::size_t byte_offset) noexcept {
    const auto end = std::min(byte_offset, text.size());
    std::size_t line_start = 0U;
    for (std::size_t index = 0U; index < end; ++index) {
        if (text[index] == '\r' || text[index] == '\n') {
            line_start = index + 1U;
            if (text[index] == '\r' && line_start < end && text[line_start] == '\n') {
                ++line_start;
            }
        }
    }
    std::size_t column = 1U;
    for (std::size_t index = line_start; index < end;) {
        const auto byte = static_cast<unsigned char>(text[index]);
        std::size_t width = 1U;
        if (byte >= 0xC2U && byte <= 0xDFU) {
            width = 2U;
        } else if (byte >= 0xE0U && byte <= 0xEFU) {
            width = 3U;
        } else if (byte >= 0xF0U && byte <= 0xF4U) {
            width = 4U;
        }
        index += std::min(width, end - index);
        ++column;
    }
    return column;
}

[[nodiscard]] std::size_t parse_error_offset(std::size_t parser_byte, std::size_t input_size) noexcept {
    return parser_byte == 0U ? 0U : std::min(parser_byte - 1U, input_size);
}

[[nodiscard]] bool nesting_exceeds_limit(std::string_view text, std::stop_token cancellation) {
    bool in_string = false;
    bool escaped = false;
    std::size_t depth = 0U;
    for (std::size_t index = 0U; index < text.size(); ++index) {
        if ((index & 0xFFFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const char value = text[index];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (value == '\\') {
                escaped = true;
            } else if (value == '"') {
                in_string = false;
            }
            continue;
        }
        if (value == '"') {
            in_string = true;
        } else if (value == '{' || value == '[') {
            if (++depth > kJsonSchemaMaximumDepth) {
                return true;
            }
        } else if ((value == '}' || value == ']') && depth > 0U) {
            --depth;
        }
    }
    return false;
}

[[nodiscard]] Json parse_document(std::string_view text, std::string_view label,
                                  std::stop_token cancellation) {
    if (text.size() > kJsonSchemaMaximumDocumentBytes) {
        throw InvalidDocument{std::string(label) + " exceeds the 1048576 byte limit."};
    }
    if (nesting_exceeds_limit(text, cancellation)) {
        throw ResourceLimit{};
    }
    if (cancellation.stop_requested()) {
        throw Cancelled{};
    }
    try {
        return Json::parse(text.begin(), text.end(), nullptr, true, false);
    } catch (const Json::parse_error& error) {
        const auto offset = parse_error_offset(error.byte, text.size());
        throw InvalidDocument{std::string(label) + " is invalid JSON at line " +
                              std::to_string(source_line(text, offset)) + ", column " +
                              std::to_string(source_column(text, offset)) + "."};
    }
}

void check_json_tree(const Json& root, std::stop_token cancellation) {
    std::vector<std::pair<const Json*, std::size_t>> pending{{&root, 0U}};
    std::size_t visited = 0U;
    while (!pending.empty()) {
        if ((visited & 0x3FFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const auto [node, depth] = pending.back();
        pending.pop_back();
        if (depth > kJsonSchemaMaximumDepth || ++visited > kJsonSchemaMaximumNodes) {
            throw ResourceLimit{};
        }
        if (node->is_array()) {
            for (const auto& child : *node) {
                pending.emplace_back(&child, depth + 1U);
            }
        } else if (node->is_object()) {
            for (auto it = node->begin(); it != node->end(); ++it) {
                pending.emplace_back(&it.value(), depth + 1U);
            }
        }
    }
}

[[nodiscard]] std::string pointer_child(std::string_view parent, std::string_view token) {
    std::string pointer(parent);
    pointer.push_back('/');
    for (const char value : token) {
        if (value == '~') {
            pointer += "~0";
        } else if (value == '/') {
            pointer += "~1";
        } else {
            pointer.push_back(value);
        }
    }
    return pointer;
}

[[nodiscard]] std::string index_string(std::size_t index) { return std::to_string(index); }

[[nodiscard]] bool is_integer_number(const Json& value) noexcept {
    return value.is_number_integer() || value.is_number_unsigned();
}

[[nodiscard]] std::uint64_t absolute_signed(std::int64_t value) noexcept {
    if (value >= 0) {
        return static_cast<std::uint64_t>(value);
    }
    return static_cast<std::uint64_t>(-(value + 1)) + 1U;
}

[[nodiscard]] int compare_signed_unsigned(std::int64_t left, std::uint64_t right) noexcept {
    if (left < 0) {
        return -1;
    }
    const auto converted = static_cast<std::uint64_t>(left);
    return converted < right ? -1 : (converted > right ? 1 : 0);
}

[[nodiscard]] int compare_unsigned_double(std::uint64_t integer, double real) noexcept {
    if (real < 0.0) {
        return 1;
    }
    const double uint64_limit = std::ldexp(1.0, 64);
    if (real >= uint64_limit) {
        return -1;
    }
    const auto truncated = static_cast<std::uint64_t>(real);
    if (integer < truncated) {
        return -1;
    }
    if (integer > truncated) {
        return 1;
    }
    const auto integer_as_double = static_cast<double>(truncated);
    return real > integer_as_double ? -1 : (real < integer_as_double ? 1 : 0);
}

[[nodiscard]] int compare_signed_double(std::int64_t integer, double real) noexcept {
    constexpr double kInt64Minimum = -9'223'372'036'854'775'808.0;
    constexpr double kInt64UpperBound = 9'223'372'036'854'775'808.0;
    if (real < kInt64Minimum) {
        return 1;
    }
    if (real >= kInt64UpperBound) {
        return -1;
    }
    const auto truncated = static_cast<std::int64_t>(real);
    if (integer < truncated) {
        return -1;
    }
    if (integer > truncated) {
        return 1;
    }
    const auto integer_as_double = static_cast<double>(truncated);
    return real > integer_as_double ? -1 : (real < integer_as_double ? 1 : 0);
}

[[nodiscard]] int compare_numbers(const Json& left, const Json& right) noexcept {
    const bool left_integer = is_integer_number(left);
    const bool right_integer = is_integer_number(right);
    if (left_integer && right_integer) {
        if (left.is_number_unsigned() && right.is_number_unsigned()) {
            const auto a = left.get<std::uint64_t>();
            const auto b = right.get<std::uint64_t>();
            return a < b ? -1 : (a > b ? 1 : 0);
        }
        if (left.is_number_integer() && !left.is_number_unsigned() && right.is_number_integer() &&
            !right.is_number_unsigned()) {
            const auto a = left.get<std::int64_t>();
            const auto b = right.get<std::int64_t>();
            return a < b ? -1 : (a > b ? 1 : 0);
        }
        if (!left.is_number_unsigned()) {
            return compare_signed_unsigned(left.get<std::int64_t>(), right.get<std::uint64_t>());
        }
        return -compare_signed_unsigned(right.get<std::int64_t>(), left.get<std::uint64_t>());
    }
    if (left_integer && right.is_number_float()) {
        const auto real = right.get<double>();
        return left.is_number_unsigned() ? compare_unsigned_double(left.get<std::uint64_t>(), real)
                                         : compare_signed_double(left.get<std::int64_t>(), real);
    }
    if (left.is_number_float() && right_integer) {
        return -compare_numbers(right, left);
    }
    const auto a = left.get<double>();
    const auto b = right.get<double>();
    return a < b ? -1 : (a > b ? 1 : 0);
}

struct DecimalNumber {
    std::uint64_t significand{};
    int exponent{};
};

[[nodiscard]] std::optional<DecimalNumber> decimal_number(const Json& value) noexcept {
    if (value.is_number_unsigned()) {
        return DecimalNumber{value.get<std::uint64_t>(), 0};
    }
    if (value.is_number_integer()) {
        return DecimalNumber{absolute_signed(value.get<std::int64_t>()), 0};
    }
    if (!value.is_number_float()) {
        return std::nullopt;
    }

    // Use the shortest decimal representation that round-trips to the parsed binary64 value.
    // This keeps common decimal ratios such as 0.3 / 0.1 exact without a scale-dependent epsilon.
    std::array<char, 64U> buffer{};
    const auto conversion = std::to_chars(buffer.data(), buffer.data() + buffer.size(),
                                          value.get<double>(), std::chars_format::general);
    if (conversion.ec != std::errc{}) {
        return std::nullopt;
    }
    const std::string_view text(buffer.data(), static_cast<std::size_t>(conversion.ptr - buffer.data()));
    std::size_t index = text.starts_with('-') ? 1U : 0U;
    std::uint64_t significand = 0U;
    int fractional_digits = 0;
    bool fractional = false;
    bool saw_digit = false;
    for (; index < text.size() && text[index] != 'e' && text[index] != 'E'; ++index) {
        const auto character = text[index];
        if (character == '.') {
            fractional = true;
            continue;
        }
        if (character < '0' || character > '9') {
            return std::nullopt;
        }
        const auto digit = static_cast<std::uint64_t>(character - '0');
        if (significand > (std::numeric_limits<std::uint64_t>::max() - digit) / 10U) {
            return std::nullopt;
        }
        significand = significand * 10U + digit;
        saw_digit = true;
        if (fractional) {
            ++fractional_digits;
        }
    }
    if (!saw_digit) {
        return std::nullopt;
    }

    int explicit_exponent = 0;
    if (index < text.size()) {
        ++index;
        bool negative_exponent = false;
        if (index < text.size() && (text[index] == '+' || text[index] == '-')) {
            negative_exponent = text[index] == '-';
            ++index;
        }
        if (index == text.size()) {
            return std::nullopt;
        }
        for (; index < text.size(); ++index) {
            const auto character = text[index];
            if (character < '0' || character > '9' || explicit_exponent > 1'000) {
                return std::nullopt;
            }
            explicit_exponent = explicit_exponent * 10 + (character - '0');
        }
        if (negative_exponent) {
            explicit_exponent = -explicit_exponent;
        }
    }

    int exponent = explicit_exponent - fractional_digits;
    while (significand != 0U && significand % 10U == 0U) {
        significand /= 10U;
        ++exponent;
    }
    return DecimalNumber{significand, exponent};
}

[[nodiscard]] bool is_multiple_of(const Json& value, const Json& divisor) noexcept {
    const auto numerator = decimal_number(value);
    const auto denominator = decimal_number(divisor);
    if (!numerator.has_value() || !denominator.has_value() || denominator->significand == 0U) {
        return false;
    }
    if (numerator->significand == 0U) {
        return true;
    }

    const auto power = numerator->exponent - denominator->exponent;
    if (power >= 0) {
        // gcd(denominator, 10^power) is found by removing at most `power` factors of each prime.
        auto remaining = denominator->significand;
        auto twos = power;
        while (twos > 0 && remaining % 2U == 0U) {
            remaining /= 2U;
            --twos;
        }
        auto fives = power;
        while (fives > 0 && remaining % 5U == 0U) {
            remaining /= 5U;
            --fives;
        }
        return numerator->significand % remaining == 0U;
    }

    const auto negative_power = -power;
    if (negative_power > 19) {
        return false;
    }
    std::uint64_t scale = 1U;
    for (int index = 0; index < negative_power; ++index) {
        scale *= 10U;
    }
    if (denominator->significand > numerator->significand / scale) {
        return false;
    }
    const auto scaled_denominator = denominator->significand * scale;
    return numerator->significand % scaled_denominator == 0U;
}

[[nodiscard]] std::size_t utf8_codepoint_count(std::string_view text) noexcept {
    std::size_t count = 0U;
    for (const auto value : text) {
        if ((static_cast<unsigned char>(value) & 0xC0U) != 0x80U) {
            ++count;
        }
    }
    return count;
}

struct Utf16Text {
    std::vector<UChar> storage;
    int32_t length{};
};

[[nodiscard]] Utf16Text to_utf16(std::string_view input) {
    if (input.size() > static_cast<std::size_t>(std::numeric_limits<int32_t>::max())) {
        throw ResourceLimit{};
    }
    UErrorCode status = U_ZERO_ERROR;
    int32_t needed = 0;
    const auto* source = input.empty() ? "" : input.data();
    (void)u_strFromUTF8(nullptr, 0, &needed, source, static_cast<int32_t>(input.size()), &status);
    if (status == U_BUFFER_OVERFLOW_ERROR) {
        status = U_ZERO_ERROR;
    }
    if (U_FAILURE(status) || needed < 0) {
        throw InvalidSchema{"Unable to convert a regular expression to ICU text."};
    }
    Utf16Text result;
    result.storage.resize(static_cast<std::size_t>(needed) + 1U);
    status = U_ZERO_ERROR;
    int32_t actual = 0;
    (void)u_strFromUTF8(result.storage.data(), static_cast<int32_t>(result.storage.size()), &actual, source,
                        static_cast<int32_t>(input.size()), &status);
    if (U_FAILURE(status) || actual < 0) {
        throw InvalidSchema{"Unable to convert a regular expression to ICU text."};
    }
    result.length = actual;
    return result;
}

struct RegexDeleter {
    void operator()(URegularExpression* value) const noexcept {
        if (value != nullptr) {
            uregex_close(value);
        }
    }
};
using RegexPointer = std::unique_ptr<URegularExpression, RegexDeleter>;

[[nodiscard]] RegexPointer compile_pattern(std::string_view pattern) {
    if (pattern.size() > kJsonSchemaMaximumPatternBytes) {
        throw InvalidSchema{"A schema pattern exceeds the 4096 byte limit."};
    }
    const auto utf16 = to_utf16(pattern);
    UParseError parse_error{};
    UErrorCode status = U_ZERO_ERROR;
    auto* raw = uregex_open(utf16.storage.data(), utf16.length, 0U, &parse_error, &status);
    if (U_FAILURE(status) || raw == nullptr) {
        if (raw != nullptr) {
            uregex_close(raw);
        }
        throw InvalidSchema{"A schema pattern is not supported by the bounded regex engine."};
    }
    RegexPointer result(raw);
    status = U_ZERO_ERROR;
    uregex_setTimeLimit(result.get(), 5, &status);
    if (U_SUCCESS(status)) {
        uregex_setStackLimit(result.get(), 1'048'576, &status);
    }
    if (U_FAILURE(status)) {
        throw InvalidSchema{"Unable to apply regex resource limits."};
    }
    return result;
}

[[nodiscard]] bool regex_search(URegularExpression* expression, std::string_view text) {
    const auto utf16 = to_utf16(text);
    UErrorCode status = U_ZERO_ERROR;
    uregex_setText(expression, utf16.storage.data(), utf16.length, &status);
    if (U_FAILURE(status)) {
        if (status == U_REGEX_TIME_OUT || status == U_REGEX_STACK_OVERFLOW) {
            throw ResourceLimit{};
        }
        throw InvalidSchema{"The bounded regex engine could not read the instance text."};
    }
    const auto found = uregex_findNext(expression, &status);
    if (status == U_REGEX_TIME_OUT || status == U_REGEX_STACK_OVERFLOW) {
        throw ResourceLimit{};
    }
    if (U_FAILURE(status)) {
        throw InvalidSchema{"The bounded regex engine could not evaluate the schema pattern."};
    }
    return found != 0;
}

} // namespace

namespace {

[[nodiscard]] bool is_supported_schema_keyword(std::string_view key) noexcept {
    constexpr std::array<std::string_view, 40U> kKeywords{"$schema",
                                                          "$id",
                                                          "$ref",
                                                          "$defs",
                                                          "definitions",
                                                          "$comment",
                                                          "title",
                                                          "description",
                                                          "default",
                                                          "examples",
                                                          "deprecated",
                                                          "readOnly",
                                                          "writeOnly",
                                                          "format",
                                                          "type",
                                                          "enum",
                                                          "const",
                                                          "properties",
                                                          "required",
                                                          "additionalProperties",
                                                          "minProperties",
                                                          "maxProperties",
                                                          "items",
                                                          "minItems",
                                                          "maxItems",
                                                          "uniqueItems",
                                                          "minimum",
                                                          "maximum",
                                                          "exclusiveMinimum",
                                                          "exclusiveMaximum",
                                                          "multipleOf",
                                                          "minLength",
                                                          "maxLength",
                                                          "pattern",
                                                          "allOf",
                                                          "anyOf",
                                                          "oneOf",
                                                          "not",
                                                          "contains",
                                                          "minContains"};
    constexpr std::array<std::string_view, 1U> kFinalKeyword{"maxContains"};
    return std::find(kKeywords.begin(), kKeywords.end(), key) != kKeywords.end() ||
           std::find(kFinalKeyword.begin(), kFinalKeyword.end(), key) != kFinalKeyword.end();
}

[[nodiscard]] bool is_schema_type(std::string_view type) noexcept {
    constexpr std::array<std::string_view, 7U> kTypes{"null",   "boolean", "object", "array",
                                                      "number", "integer", "string"};
    return std::find(kTypes.begin(), kTypes.end(), type) != kTypes.end();
}

[[nodiscard]] std::uint64_t schema_nonnegative_integer(const Json& value, std::string_view keyword,
                                                       std::string_view path) {
    if (!is_integer_number(value)) {
        throw InvalidSchema{"Keyword '" + std::string(keyword) + "' at " + std::string(path) +
                            " must be a nonnegative integer."};
    }
    if (value.is_number_integer() && !value.is_number_unsigned()) {
        const auto signed_value = value.get<std::int64_t>();
        if (signed_value < 0) {
            throw InvalidSchema{"Keyword '" + std::string(keyword) + "' at " + std::string(path) +
                                " must be a nonnegative integer."};
        }
        return static_cast<std::uint64_t>(signed_value);
    }
    return value.get<std::uint64_t>();
}

[[nodiscard]] std::string decode_uri_fragment(std::string_view value, std::string_view schema_path) {
    std::string decoded;
    decoded.reserve(value.size());
    const auto hex_value = [](char value) -> int {
        if (value >= '0' && value <= '9') {
            return value - '0';
        }
        if (value >= 'a' && value <= 'f') {
            return value - 'a' + 10;
        }
        if (value >= 'A' && value <= 'F') {
            return value - 'A' + 10;
        }
        return -1;
    };
    for (std::size_t index = 0U; index < value.size(); ++index) {
        if (value[index] != '%') {
            decoded.push_back(value[index]);
            continue;
        }
        if (index + 2U >= value.size()) {
            throw InvalidSchema{"A local $ref at " + std::string(schema_path) +
                                " has an invalid URI fragment."};
        }
        const auto high = hex_value(value[index + 1U]);
        const auto low = hex_value(value[index + 2U]);
        if (high < 0 || low < 0) {
            throw InvalidSchema{"A local $ref at " + std::string(schema_path) +
                                " has an invalid URI fragment."};
        }
        decoded.push_back(static_cast<char>((high << 4) | low));
        index += 2U;
    }
    return decoded;
}

struct ResolvedSchema {
    const Json* value{};
    std::string pointer;
};

[[nodiscard]] ResolvedSchema resolve_local_reference(const Json& root, std::string_view reference,
                                                     std::string_view schema_path) {
    if (reference.empty() || reference.front() != '#') {
        throw InvalidSchema{"Only local JSON Pointer $ref values are supported at " +
                            std::string(schema_path) + "."};
    }
    const auto fragment = decode_uri_fragment(reference.substr(1U), schema_path);
    if (!fragment.empty() && fragment.front() != '/') {
        throw InvalidSchema{"Only local JSON Pointer $ref values are supported at " +
                            std::string(schema_path) + "."};
    }
    try {
        const Json::json_pointer pointer(fragment);
        return ResolvedSchema{&root.at(pointer), fragment};
    } catch (const Json::out_of_range&) {
        throw InvalidSchema{"A local $ref at " + std::string(schema_path) + " does not resolve."};
    } catch (const Json::parse_error&) {
        throw InvalidSchema{"A local $ref at " + std::string(schema_path) + " is not a valid JSON Pointer."};
    }
}

void validate_schema_node(const Json& root, const Json& schema, std::string_view path, std::size_t depth,
                          std::size_t& visited, std::set<std::string, std::less<>>& patterns,
                          std::set<const Json*, std::less<const Json*>>& schema_locations,
                          std::vector<std::pair<const Json*, const Json*>>& references,
                          std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        throw Cancelled{};
    }
    if (depth > kJsonSchemaMaximumDepth || ++visited > kJsonSchemaMaximumNodes) {
        throw ResourceLimit{};
    }
    schema_locations.emplace(&schema);
    if (schema.is_boolean()) {
        return;
    }
    if (!schema.is_object()) {
        throw InvalidSchema{"A schema at " + std::string(path) + " must be an object or boolean."};
    }
    for (auto it = schema.begin(); it != schema.end(); ++it) {
        if (!is_supported_schema_keyword(it.key())) {
            throw InvalidSchema{"Unsupported schema keyword '" + it.key() + "' at " + std::string(path) +
                                "."};
        }
    }
    if (schema.contains("$schema") &&
        (!schema["$schema"].is_string() ||
         schema["$schema"].get_ref<const std::string&>() != "https://json-schema.org/draft/2020-12/schema")) {
        throw InvalidSchema{"Only JSON Schema Draft 2020-12 is supported."};
    }
    for (const auto* keyword : {"$id", "$comment", "title", "description", "format"}) {
        if (schema.contains(keyword) && !schema[keyword].is_string()) {
            throw InvalidSchema{"Keyword '" + std::string(keyword) + "' at " + std::string(path) +
                                " must be a string."};
        }
    }
    for (const auto* keyword : {"deprecated", "readOnly", "writeOnly"}) {
        if (schema.contains(keyword) && !schema[keyword].is_boolean()) {
            throw InvalidSchema{"Keyword '" + std::string(keyword) + "' at " + std::string(path) +
                                " must be a boolean."};
        }
    }
    if (schema.contains("examples") && !schema["examples"].is_array()) {
        throw InvalidSchema{"Keyword 'examples' at " + std::string(path) + " must be an array."};
    }
    if (schema.contains("type")) {
        const auto& type = schema["type"];
        if (type.is_string()) {
            if (!is_schema_type(type.get_ref<const std::string&>())) {
                throw InvalidSchema{"Keyword 'type' at " + std::string(path) + " contains an unknown type."};
            }
        } else if (type.is_array() && !type.empty()) {
            std::set<std::string, std::less<>> unique_types;
            for (const auto& item : type) {
                if (!item.is_string() || !is_schema_type(item.get_ref<const std::string&>()) ||
                    !unique_types.insert(item.get<std::string>()).second) {
                    throw InvalidSchema{"Keyword 'type' at " + std::string(path) +
                                        " must contain unique JSON Schema types."};
                }
            }
        } else {
            throw InvalidSchema{"Keyword 'type' at " + std::string(path) +
                                " must be a type name or a nonempty array of type names."};
        }
    }
    if (schema.contains("enum")) {
        if (!schema["enum"].is_array() || schema["enum"].empty()) {
            throw InvalidSchema{"Keyword 'enum' at " + std::string(path) + " must be a nonempty array."};
        }
        std::set<Json> unique_values;
        for (const auto& item : schema["enum"]) {
            if (!unique_values.insert(item).second) {
                throw InvalidSchema{"Keyword 'enum' at " + std::string(path) + " contains duplicate values."};
            }
        }
    }
    if (schema.contains("required")) {
        if (!schema["required"].is_array()) {
            throw InvalidSchema{"Keyword 'required' at " + std::string(path) +
                                " must be an array of strings."};
        }
        std::set<std::string, std::less<>> names;
        for (const auto& item : schema["required"]) {
            if (!item.is_string() || !names.insert(item.get<std::string>()).second) {
                throw InvalidSchema{"Keyword 'required' at " + std::string(path) +
                                    " must contain unique property names."};
            }
        }
    }
    for (const auto* keyword : {"minLength", "maxLength", "minItems", "maxItems", "minProperties",
                                "maxProperties", "minContains", "maxContains"}) {
        if (schema.contains(keyword)) {
            (void)schema_nonnegative_integer(schema[keyword], keyword, path);
        }
    }
    for (const auto* keyword : {"minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum"}) {
        if (schema.contains(keyword) && !schema[keyword].is_number()) {
            throw InvalidSchema{"Keyword '" + std::string(keyword) + "' at " + std::string(path) +
                                " must be a number."};
        }
    }
    if (schema.contains("multipleOf") &&
        (!schema["multipleOf"].is_number() || compare_numbers(schema["multipleOf"], Json(0)) <= 0)) {
        throw InvalidSchema{"Keyword 'multipleOf' at " + std::string(path) + " must be a positive number."};
    }
    if (schema.contains("uniqueItems") && !schema["uniqueItems"].is_boolean()) {
        throw InvalidSchema{"Keyword 'uniqueItems' at " + std::string(path) + " must be a boolean."};
    }
    if (schema.contains("pattern")) {
        if (!schema["pattern"].is_string()) {
            throw InvalidSchema{"Keyword 'pattern' at " + std::string(path) + " must be a string."};
        }
        const auto& pattern = schema["pattern"].get_ref<const std::string&>();
        if (pattern.size() > kJsonSchemaMaximumPatternBytes) {
            throw InvalidSchema{"A schema pattern exceeds the 4096 byte limit at " + std::string(path) + "."};
        }
        patterns.insert(pattern);
        if (patterns.size() > kJsonSchemaMaximumPatterns) {
            throw ResourceLimit{};
        }
    }
    if (schema.contains("$ref")) {
        if (!schema["$ref"].is_string()) {
            throw InvalidSchema{"Keyword '$ref' at " + std::string(path) + " must be a string."};
        }
        const auto resolved = resolve_local_reference(root, schema["$ref"].get_ref<const std::string&>(), path);
        references.emplace_back(&schema, resolved.value);
    }
    if (schema.contains("properties")) {
        if (!schema["properties"].is_object()) {
            throw InvalidSchema{"Keyword 'properties' at " + std::string(path) + " must be an object."};
        }
        for (auto it = schema["properties"].begin(); it != schema["properties"].end(); ++it) {
            validate_schema_node(root, it.value(), pointer_child(pointer_child(path, "properties"), it.key()),
                                 depth + 1U, visited, patterns, schema_locations, references, cancellation);
        }
    }
    if (schema.contains("additionalProperties")) {
        const auto& child = schema["additionalProperties"];
        if (!child.is_boolean() && !child.is_object()) {
            throw InvalidSchema{"Keyword 'additionalProperties' at " + std::string(path) +
                                " must be a schema or boolean."};
        }
        validate_schema_node(root, child, pointer_child(path, "additionalProperties"), depth + 1U, visited,
                             patterns, schema_locations, references, cancellation);
    }
    if (schema.contains("items")) {
        const auto& child = schema["items"];
        if (!child.is_boolean() && !child.is_object()) {
            throw InvalidSchema{"Keyword 'items' at " + std::string(path) + " must be a schema or boolean."};
        }
        validate_schema_node(root, child, pointer_child(path, "items"), depth + 1U, visited, patterns,
                             schema_locations, references, cancellation);
    }
    for (const auto* keyword : {"$defs", "definitions"}) {
        if (schema.contains(keyword)) {
            if (!schema[keyword].is_object()) {
                throw InvalidSchema{"Keyword '" + std::string(keyword) + "' at " + std::string(path) +
                                    " must be an object."};
            }
            for (auto it = schema[keyword].begin(); it != schema[keyword].end(); ++it) {
                validate_schema_node(root, it.value(), pointer_child(pointer_child(path, keyword), it.key()),
                                     depth + 1U, visited, patterns, schema_locations, references, cancellation);
            }
        }
    }
    for (const auto* keyword : {"allOf", "anyOf", "oneOf"}) {
        if (schema.contains(keyword)) {
            const auto& children = schema[keyword];
            if (!children.is_array() || children.empty()) {
                throw InvalidSchema{"Keyword '" + std::string(keyword) + "' at " + std::string(path) +
                                    " must be a nonempty array of schemas."};
            }
            for (std::size_t index = 0U; index < children.size(); ++index) {
                validate_schema_node(root, children[index],
                                     pointer_child(pointer_child(path, keyword), index_string(index)),
                                     depth + 1U, visited, patterns, schema_locations, references, cancellation);
            }
        }
    }
    if (schema.contains("not")) {
        const auto& child = schema["not"];
        if (!child.is_boolean() && !child.is_object()) {
            throw InvalidSchema{"Keyword 'not' at " + std::string(path) + " must be a schema or boolean."};
        }
        validate_schema_node(root, child, pointer_child(path, "not"), depth + 1U, visited, patterns,
                             schema_locations, references, cancellation);
    }
    if (schema.contains("contains")) {
        const auto& child = schema["contains"];
        if (!child.is_boolean() && !child.is_object()) {
            throw InvalidSchema{"Keyword 'contains' at " + std::string(path) +
                                " must be a schema or boolean."};
        }
        validate_schema_node(root, child, pointer_child(path, "contains"), depth + 1U, visited, patterns,
                             schema_locations, references, cancellation);
    }
}

} // namespace

namespace {

[[nodiscard]] bool is_ascii_digits(std::string_view value) noexcept {
    return !value.empty() &&
           std::all_of(value.begin(), value.end(), [](char item) { return item >= '0' && item <= '9'; });
}

[[nodiscard]] bool is_ascii_uppercase_word(std::string_view value) noexcept {
    return !value.empty() && std::all_of(value.begin(), value.end(), [](char item) {
        return (item >= 'A' && item <= 'Z') || item == '_' || item == '-';
    });
}

[[nodiscard]] bool is_ascii_lowercase_word(std::string_view value) noexcept {
    return !value.empty() && std::all_of(value.begin(), value.end(), [](char item) {
        return (item >= 'a' && item <= 'z') || item == '_' || item == '-';
    });
}

[[nodiscard]] bool is_uuid_text(std::string_view value) noexcept {
    constexpr std::array<std::size_t, 4U> kHyphenPositions{8U, 13U, 18U, 23U};
    if (value.size() != 36U) {
        return false;
    }
    for (std::size_t index = 0U; index < value.size(); ++index) {
        if (std::find(kHyphenPositions.begin(), kHyphenPositions.end(), index) != kHyphenPositions.end()) {
            if (value[index] != '-') {
                return false;
            }
        } else {
            const auto item = value[index];
            if (!((item >= '0' && item <= '9') || (item >= 'a' && item <= 'f') ||
                  (item >= 'A' && item <= 'F'))) {
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] bool is_iso_date(std::string_view value) noexcept {
    if (value.size() != 10U || value[4] != '-' || value[7] != '-' || !is_ascii_digits(value.substr(0U, 4U)) ||
        !is_ascii_digits(value.substr(5U, 2U)) || !is_ascii_digits(value.substr(8U, 2U))) {
        return false;
    }
    const auto parse_two = [](std::string_view digits) { return (digits[0] - '0') * 10 + digits[1] - '0'; };
    const auto year = static_cast<int>((value[0] - '0') * 1000 + (value[1] - '0') * 100 +
                                       (value[2] - '0') * 10 + value[3] - '0');
    const auto month = parse_two(value.substr(5U, 2U));
    const auto day = parse_two(value.substr(8U, 2U));
    if (month < 1 || month > 12 || day < 1) {
        return false;
    }
    constexpr std::array<int, 12U> kMonthDays{31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    auto maximum_day = kMonthDays[static_cast<std::size_t>(month - 1)];
    if (month == 2 && ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0)) {
        maximum_day = 29;
    }
    return day <= maximum_day;
}

[[nodiscard]] std::optional<std::string> infer_string_pattern(const std::vector<std::string_view>& values) {
    if (values.empty()) {
        return std::nullopt;
    }
    const auto all_match = [&](auto predicate) {
        return std::all_of(values.begin(), values.end(), predicate);
    };
    if (all_match(is_uuid_text)) {
        return std::string("^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$");
    }
    if (all_match(is_iso_date)) {
        return std::string("^[0-9]{4}-[0-9]{2}-[0-9]{2}$");
    }
    if (all_match(is_ascii_digits)) {
        return std::string("^[0-9]+$");
    }
    if (all_match(is_ascii_uppercase_word)) {
        return std::string("^[A-Z_-]+$");
    }
    if (all_match(is_ascii_lowercase_word)) {
        return std::string("^[a-z_-]+$");
    }
    return std::nullopt;
}

[[nodiscard]] int type_rank(std::string_view type) noexcept {
    constexpr std::array<std::string_view, 7U> kTypes{"null",   "boolean", "integer", "number",
                                                      "string", "array",   "object"};
    const auto found = std::find(kTypes.begin(), kTypes.end(), type);
    return found == kTypes.end() ? static_cast<int>(kTypes.size())
                                 : static_cast<int>(std::distance(kTypes.begin(), found));
}

struct InferenceState {
    JsonSchemaInferenceOptions options;
    std::stop_token cancellation;
    std::size_t visited_nodes{};
    std::set<std::string, std::less<>> warnings;
};

[[nodiscard]] Json infer_schema_node(const std::vector<const Json*>& values, std::size_t depth,
                                     InferenceState& state) {
    if (state.cancellation.stop_requested()) {
        throw Cancelled{};
    }
    if (depth > kJsonSchemaMaximumDepth || state.visited_nodes + values.size() > kJsonSchemaMaximumNodes) {
        throw ResourceLimit{};
    }
    state.visited_nodes += values.size();
    if (values.empty()) {
        return Json::object();
    }

    std::set<std::string, std::less<>> types;
    bool saw_integer = false;
    bool saw_non_integer_number = false;
    bool all_strings = true;
    std::vector<std::string_view> strings;
    std::vector<const Json*> numbers;
    const bool collect_enumeration = state.options.infer_enumerations &&
                                    state.options.maximum_enum_values >= 2U;
    bool enumeration_overflowed = false;
    std::set<std::string, std::less<>> seen_strings;
    std::vector<Json> distinct_strings;
    for (const auto* value : values) {
        if (state.cancellation.stop_requested()) {
            throw Cancelled{};
        }
        if (value->is_null()) {
            types.insert("null");
            all_strings = false;
        } else if (value->is_boolean()) {
            types.insert("boolean");
            all_strings = false;
        } else if (value->is_number()) {
            if (is_integer_number(*value)) {
                saw_integer = true;
            } else {
                saw_non_integer_number = true;
            }
            numbers.push_back(value);
            all_strings = false;
        } else if (value->is_string()) {
            types.insert("string");
            const auto& string_value = value->get_ref<const std::string&>();
            strings.push_back(string_value);
            if (collect_enumeration && !enumeration_overflowed && seen_strings.insert(string_value).second) {
                distinct_strings.push_back(*value);
                if (distinct_strings.size() > state.options.maximum_enum_values) {
                    enumeration_overflowed = true;
                    distinct_strings.clear();
                    seen_strings.clear();
                }
            }
        } else if (value->is_array()) {
            types.insert("array");
            all_strings = false;
        } else if (value->is_object()) {
            types.insert("object");
            all_strings = false;
        }
    }
    if (saw_integer && saw_non_integer_number) {
        types.erase("integer");
        types.insert("number");
    } else if (saw_integer) {
        types.insert("integer");
    } else if (saw_non_integer_number) {
        types.insert("number");
    }

    Json result = Json::object();
    std::vector<std::string> type_list(types.begin(), types.end());
    std::sort(type_list.begin(), type_list.end(), [](const std::string& left, const std::string& right) {
        return type_rank(left) < type_rank(right);
    });
    if (type_list.size() == 1U) {
        result["type"] = type_list.front();
    } else {
        result["type"] = type_list;
    }

    if (collect_enumeration && !enumeration_overflowed && all_strings &&
        distinct_strings.size() >= 2U && distinct_strings.size() <= state.options.maximum_enum_values) {
        result["enum"] = distinct_strings;
    }
    if (state.options.infer_numeric_bounds && numbers.size() >= 2U) {
        const Json* minimum = numbers.front();
        const Json* maximum = numbers.front();
        for (const auto* value : numbers) {
            if (compare_numbers(*value, *minimum) < 0) {
                minimum = value;
            }
            if (compare_numbers(*value, *maximum) > 0) {
                maximum = value;
            }
        }
        if (compare_numbers(*minimum, *maximum) < 0) {
            result["minimum"] = *minimum;
            result["maximum"] = *maximum;
            state.warnings.insert("Numeric bounds reflect observed sample extrema and may overfit.");
        }
    }
    if (state.options.infer_string_patterns && strings.size() >= 2U && result.find("enum") == result.end()) {
        if (const auto pattern = infer_string_pattern(strings); pattern.has_value()) {
            result["pattern"] = *pattern;
            state.warnings.insert("String patterns are inferred from observed samples and may overfit.");
        }
    }

    std::size_t object_count = 0U;
    std::map<std::string, std::vector<const Json*>, std::less<>> properties;
    std::vector<const Json*> array_items;
    std::size_t array_count = 0U;
    std::size_t empty_object_count = 0U;
    for (const auto* value : values) {
        if (state.cancellation.stop_requested()) {
            throw Cancelled{};
        }
        if (value->is_object()) {
            ++object_count;
            if (value->empty()) {
                ++empty_object_count;
            }
            for (auto it = value->begin(); it != value->end(); ++it) {
                properties[it.key()].push_back(&it.value());
            }
        } else if (value->is_array()) {
            ++array_count;
            for (const auto& child : *value) {
                array_items.push_back(&child);
            }
        }
    }
    if (object_count != 0U) {
        Json inferred_properties = Json::object();
        Json required = Json::array();
        for (const auto& [name, observed] : properties) {
            inferred_properties[name] = infer_schema_node(observed, depth + 1U, state);
            if (observed.size() == object_count) {
                required.push_back(name);
            }
        }
        result["properties"] = std::move(inferred_properties);
        if (!required.empty()) {
            result["required"] = std::move(required);
        }
        if (empty_object_count == object_count && properties.empty()) {
            state.warnings.insert(
                "Observed objects contain no fields; additional properties remain allowed.");
        }
    }
    if (array_count != 0U) {
        if (array_items.empty()) {
            result["items"] = Json::object();
            state.warnings.insert("Observed arrays contain no items; the item schema is unconstrained.");
        } else {
            result["items"] = infer_schema_node(array_items, depth + 1U, state);
        }
    }
    return result;
}

} // namespace

namespace {

[[nodiscard]] bool instance_matches_type(const Json& value, std::string_view type) noexcept {
    if (type == "null") {
        return value.is_null();
    }
    if (type == "boolean") {
        return value.is_boolean();
    }
    if (type == "object") {
        return value.is_object();
    }
    if (type == "array") {
        return value.is_array();
    }
    if (type == "number") {
        return value.is_number();
    }
    if (type == "integer") {
        return is_integer_number(value) || (value.is_number_float() && std::isfinite(value.get<double>()) &&
                                            std::floor(value.get<double>()) == value.get<double>());
    }
    return value.is_string();
}

[[nodiscard]] bool matches_type_keyword(const Json& value, const Json& type) noexcept {
    if (type.is_string()) {
        return instance_matches_type(value, type.get_ref<const std::string&>());
    }
    return std::any_of(type.begin(), type.end(), [&](const Json& candidate) {
        return instance_matches_type(value, candidate.get_ref<const std::string&>());
    });
}

class Validator final {
  public:
    Validator(const Json& root, std::stop_token cancellation) : root_(root), cancellation_(cancellation) {}

    void prepare_patterns(const std::set<std::string, std::less<>>& patterns) {
        for (const auto& pattern : patterns) {
            if (cancellation_.stop_requested()) {
                throw Cancelled{};
            }
            pattern_cache_.emplace(pattern, compile_pattern(pattern));
        }
    }

    [[nodiscard]] JsonSchemaValidationReport run(const Json& instance) {
        JsonSchemaValidationReport report;
        report.valid = evaluate(root_, "", instance, "", 0U, true);
        report.evaluated_nodes = evaluated_nodes_;
        report.pattern_evaluations = pattern_evaluations_;
        report.issues = std::move(issues_);
        report.issues_truncated = issues_truncated_;
        return report;
    }

  private:
    void add_issue(std::string_view instance_path, std::string_view schema_path, std::string_view keyword,
                   std::string message, bool capture) {
        if (!capture) {
            return;
        }
        if (issues_.size() >= kJsonSchemaMaximumIssues) {
            issues_truncated_ = true;
            return;
        }
        issues_.push_back(JsonSchemaValidationIssue{std::string(instance_path), std::string(schema_path),
                                                    std::string(keyword), std::move(message)});
    }

    [[nodiscard]] bool evaluate(const Json& schema, std::string schema_path, const Json& instance,
                                std::string instance_path, std::size_t depth, bool capture) {
        if (cancellation_.stop_requested()) {
            throw Cancelled{};
        }
        if (depth > kJsonSchemaMaximumDepth || ++evaluated_nodes_ > kJsonSchemaMaximumNodes) {
            throw ResourceLimit{};
        }
        const auto pair_key = schema_path + '\0' + instance_path;
        if (!active_pairs_.insert(pair_key).second) {
            throw InvalidSchema{"A local $ref cycle does not descend into the instance at " + schema_path +
                                "."};
        }
        struct ActiveGuard {
            std::set<std::string, std::less<>>& active;
            std::string key;
            ~ActiveGuard() { active.erase(key); }
        } guard{active_pairs_, pair_key};

        if (schema.is_boolean()) {
            if (!schema.get<bool>()) {
                add_issue(instance_path, schema_path, "false", "The instance is rejected by a false schema.",
                          capture);
                return false;
            }
            return true;
        }

        bool valid = true;
        const auto fail = [&](std::string_view keyword, std::string message,
                              std::string_view issue_instance_path = std::string_view{}) {
            add_issue(issue_instance_path.empty() ? std::string_view(instance_path) : issue_instance_path,
                      pointer_child(schema_path, keyword), keyword, std::move(message), capture);
            valid = false;
        };

        if (schema.contains("$ref")) {
            const auto resolved =
                resolve_local_reference(root_, schema["$ref"].get_ref<const std::string&>(), schema_path);
            if (!evaluate(*resolved.value, resolved.pointer, instance, instance_path, depth + 1U, capture)) {
                valid = false;
            }
        }
        if (schema.contains("type") && !matches_type_keyword(instance, schema["type"])) {
            fail("type", "The value does not match the schema type.");
        }
        if (schema.contains("enum")) {
            const auto& values = schema["enum"];
            if (std::find(values.begin(), values.end(), instance) == values.end()) {
                fail("enum", "The value is not one of the allowed values.");
            }
        }
        if (schema.contains("const") && schema["const"] != instance) {
            fail("const", "The value does not equal the required constant.");
        }

        if (instance.is_object()) {
            if (schema.contains("minProperties") &&
                instance.size() <
                    schema_nonnegative_integer(schema["minProperties"], "minProperties", schema_path)) {
                fail("minProperties", "The object has fewer properties than allowed.");
            }
            if (schema.contains("maxProperties") &&
                instance.size() >
                    schema_nonnegative_integer(schema["maxProperties"], "maxProperties", schema_path)) {
                fail("maxProperties", "The object has more properties than allowed.");
            }
            if (schema.contains("required")) {
                const auto& required = schema["required"];
                for (std::size_t index = 0U; index < required.size(); ++index) {
                    const auto& name = required[index].get_ref<const std::string&>();
                    if (!instance.contains(name)) {
                        const auto required_schema_path =
                            pointer_child(pointer_child(schema_path, "required"), index_string(index));
                        add_issue(pointer_child(instance_path, name), required_schema_path, "required",
                                  "A required property is missing.", capture);
                        valid = false;
                    }
                }
            }
            const Json empty_schema = Json::object();
            const auto& properties = schema.contains("properties") ? schema["properties"] : empty_schema;
            for (auto it = instance.begin(); it != instance.end(); ++it) {
                const auto property_schema = properties.find(it.key());
                if (property_schema != properties.end()) {
                    if (!evaluate(property_schema.value(),
                                  pointer_child(pointer_child(schema_path, "properties"), it.key()),
                                  it.value(), pointer_child(instance_path, it.key()), depth + 1U, capture)) {
                        valid = false;
                    }
                } else if (schema.contains("additionalProperties")) {
                    const auto& additional = schema["additionalProperties"];
                    if (!evaluate(additional, pointer_child(schema_path, "additionalProperties"), it.value(),
                                  pointer_child(instance_path, it.key()), depth + 1U, capture)) {
                        valid = false;
                    }
                }
            }
        }

        if (instance.is_array()) {
            if (schema.contains("minItems") &&
                instance.size() < schema_nonnegative_integer(schema["minItems"], "minItems", schema_path)) {
                fail("minItems", "The array has fewer items than allowed.");
            }
            if (schema.contains("maxItems") &&
                instance.size() > schema_nonnegative_integer(schema["maxItems"], "maxItems", schema_path)) {
                fail("maxItems", "The array has more items than allowed.");
            }
            if (schema.contains("uniqueItems") && schema["uniqueItems"].get<bool>()) {
                std::set<Json> unique_values;
                for (const auto& item : instance) {
                    if (!unique_values.insert(item).second) {
                        fail("uniqueItems", "The array contains duplicate items.");
                        break;
                    }
                }
            }
            if (schema.contains("items")) {
                for (std::size_t index = 0U; index < instance.size(); ++index) {
                    if (!evaluate(schema["items"], pointer_child(schema_path, "items"), instance[index],
                                  pointer_child(instance_path, index_string(index)), depth + 1U, capture)) {
                        valid = false;
                    }
                }
            }
            if (schema.contains("contains")) {
                const auto& minimum = schema.contains("minContains") ? schema["minContains"]
                                                                     : Json(static_cast<std::uint64_t>(1U));
                const auto min_count = schema_nonnegative_integer(minimum, "minContains", schema_path);
                const auto max_count =
                    schema.contains("maxContains")
                        ? schema_nonnegative_integer(schema["maxContains"], "maxContains", schema_path)
                        : std::numeric_limits<std::uint64_t>::max();
                std::uint64_t matched = 0U;
                for (std::size_t index = 0U; index < instance.size(); ++index) {
                    if (evaluate(schema["contains"], pointer_child(schema_path, "contains"), instance[index],
                                 pointer_child(instance_path, index_string(index)), depth + 1U, false)) {
                        ++matched;
                    }
                }
                if (matched < min_count || matched > max_count) {
                    fail("contains", "The array does not contain the allowed number of matching items.");
                }
            }
        }

        if (instance.is_string()) {
            const auto& value = instance.get_ref<const std::string&>();
            const auto length = utf8_codepoint_count(value);
            if (schema.contains("minLength") &&
                length < schema_nonnegative_integer(schema["minLength"], "minLength", schema_path)) {
                fail("minLength", "The string is shorter than allowed.");
            }
            if (schema.contains("maxLength") &&
                length > schema_nonnegative_integer(schema["maxLength"], "maxLength", schema_path)) {
                fail("maxLength", "The string is longer than allowed.");
            }
            if (schema.contains("pattern")) {
                if (++pattern_evaluations_ > kJsonSchemaMaximumPatternEvaluations) {
                    throw ResourceLimit{};
                }
                const auto& pattern = schema["pattern"].get_ref<const std::string&>();
                auto found = pattern_cache_.find(pattern);
                if (found == pattern_cache_.end()) {
                    found = pattern_cache_.emplace(pattern, compile_pattern(pattern)).first;
                }
                if (!regex_search(found->second.get(), value)) {
                    fail("pattern", "The string does not match the required pattern.");
                }
            }
        }

        if (instance.is_number()) {
            for (const auto* keyword : {"minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum"}) {
                if (!schema.contains(keyword)) {
                    continue;
                }
                const auto comparison = compare_numbers(instance, schema[keyword]);
                const bool lower =
                    std::string_view(keyword) == "minimum" || std::string_view(keyword) == "exclusiveMinimum";
                const bool exclusive = std::string_view(keyword).starts_with("exclusive");
                if ((lower && (comparison < 0 || (exclusive && comparison == 0))) ||
                    (!lower && (comparison > 0 || (exclusive && comparison == 0)))) {
                    fail(keyword, "The number is outside the allowed bound.");
                }
            }
            if (schema.contains("multipleOf") && !is_multiple_of(instance, schema["multipleOf"])) {
                fail("multipleOf", "The number is not a multiple of the required value.");
            }
        }

        for (const auto* keyword : {"allOf", "anyOf", "oneOf"}) {
            if (!schema.contains(keyword)) {
                continue;
            }
            const auto& branches = schema[keyword];
            std::size_t matches = 0U;
            for (std::size_t index = 0U; index < branches.size(); ++index) {
                const bool branch_valid = evaluate(
                    branches[index], pointer_child(pointer_child(schema_path, keyword), index_string(index)),
                    instance, instance_path, depth + 1U, std::string_view(keyword) == "allOf" && capture);
                if (branch_valid) {
                    ++matches;
                }
            }
            const bool combinator_valid = std::string_view(keyword) == "allOf"   ? matches == branches.size()
                                          : std::string_view(keyword) == "anyOf" ? matches >= 1U
                                                                                 : matches == 1U;
            if (!combinator_valid) {
                fail(keyword, std::string("The value does not satisfy ") + keyword + ".");
            }
        }
        if (schema.contains("not") && evaluate(schema["not"], pointer_child(schema_path, "not"), instance,
                                               instance_path, depth + 1U, false)) {
            fail("not", "The value matches a schema it must not match.");
        }
        return valid;
    }

    const Json& root_;
    std::stop_token cancellation_;
    std::map<std::string, RegexPointer, std::less<>> pattern_cache_;
    std::set<std::string, std::less<>> active_pairs_;
    std::vector<JsonSchemaValidationIssue> issues_;
    std::size_t evaluated_nodes_{};
    std::size_t pattern_evaluations_{};
    bool issues_truncated_{};
};

[[nodiscard]] OperationError cancelled_error() {
    return OperationError{OperationErrorCode::cancelled, "The JSON Schema operation was cancelled."};
}

[[nodiscard]] OperationError resource_error() {
    return invalid_input("The document or schema exceeds a bounded JSON Schema processing limit.");
}

} // namespace

OperationResult<JsonSchemaInferenceReport> infer_json_schema(std::span<const std::string_view> sample_json,
                                                             const JsonSchemaInferenceOptions& options,
                                                             std::stop_token cancellation) {
    try {
        if (sample_json.empty() || sample_json.size() > kJsonSchemaMaximumSamples) {
            return invalid_input("Schema inference requires between 1 and 1000 JSON samples.");
        }
        if (options.maximum_enum_values > 64U) {
            return invalid_input("The maximum inferred enumeration size cannot exceed 64.");
        }
        std::size_t total_bytes = 0U;
        std::vector<Json> samples;
        samples.reserve(sample_json.size());
        for (const auto text : sample_json) {
            if (cancellation.stop_requested()) {
                return cancelled_error();
            }
            if (text.size() > kJsonSchemaMaximumSampleBytes - total_bytes) {
                return invalid_input("The aggregate JSON samples exceed the 4194304 byte limit.");
            }
            total_bytes += text.size();
            samples.push_back(parse_document(text, "Sample", cancellation));
            check_json_tree(samples.back(), cancellation);
        }
        std::vector<const Json*> roots;
        roots.reserve(samples.size());
        for (const auto& sample : samples) {
            roots.push_back(&sample);
        }
        InferenceState state{options, cancellation};
        Json schema = infer_schema_node(roots, 0U, state);
        schema["$schema"] = "https://json-schema.org/draft/2020-12/schema";
        auto serialized = schema.dump(2) + "\n";
        if (serialized.size() > kJsonSchemaMaximumOutputBytes) {
            return resource_error();
        }
        return JsonSchemaInferenceReport{
            std::move(serialized), samples.size(),
            std::vector<std::string>(state.warnings.begin(), state.warnings.end())};
    } catch (const Cancelled&) {
        return cancelled_error();
    } catch (const ResourceLimit&) {
        return resource_error();
    } catch (const InvalidDocument& error) {
        return invalid_input(error.message);
    } catch (const std::bad_alloc&) {
        return resource_error();
    }
}

OperationResult<JsonSchemaInferenceReport> infer_json_schema(std::string_view sample_json,
                                                             const JsonSchemaInferenceOptions& options,
                                                             std::stop_token cancellation) {
    const std::array<std::string_view, 1U> samples{sample_json};
    return infer_json_schema(samples, options, cancellation);
}

OperationResult<JsonSchemaValidationReport> validate_json_schema(std::string_view instance_json,
                                                                 std::string_view schema_json,
                                                                 std::stop_token cancellation) {
    try {
        const auto instance = parse_document(instance_json, "Instance", cancellation);
        check_json_tree(instance, cancellation);
        const auto schema = parse_document(schema_json, "Schema", cancellation);
        check_json_tree(schema, cancellation);
        std::size_t schema_nodes = 0U;
        std::set<std::string, std::less<>> patterns;
        std::set<const Json*, std::less<const Json*>> schema_locations;
        std::vector<std::pair<const Json*, const Json*>> references;
        validate_schema_node(schema, schema, "", 0U, schema_nodes, patterns, schema_locations,
                             references, cancellation);
        for (const auto& [source, target] : references) {
            if (cancellation.stop_requested()) {
                throw Cancelled{};
            }
            if (!schema_locations.contains(target)) {
                const auto& reference = source->at("$ref").get_ref<const std::string&>();
                throw InvalidSchema{"A local $ref ('" + reference +
                                    "') does not target a schema node."};
            }
        }
        Validator validator(schema, cancellation);
        validator.prepare_patterns(patterns);
        return validator.run(instance);
    } catch (const Cancelled&) {
        return cancelled_error();
    } catch (const ResourceLimit&) {
        return resource_error();
    } catch (const InvalidDocument& error) {
        return invalid_input(error.message);
    } catch (const InvalidSchema& error) {
        return invalid_input(error.message);
    } catch (const std::bad_alloc&) {
        return resource_error();
    }
}

} // namespace nudglet::diagnostics
