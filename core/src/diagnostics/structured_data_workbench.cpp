// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/structured_data_workbench.h"

#include <nlohmann/json.hpp>
#include <pugixml.hpp>
#include <toml++/toml.hpp>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <new>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

using Json = nlohmann::json;

constexpr std::size_t kStructuredDataMaximumIntermediateBytes = 64U << 20U;

struct Utf8Issue {
    std::size_t offset{};
};

struct ParseOutcome {
    std::string canonical;
    std::string semantic;
    std::optional<Json> json_value;
    std::optional<StructuredDataError> error;
};

struct ResourceLimit final {};
struct Cancelled final {};
struct DuplicateYamlKey final {
    std::size_t offset{};
};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] bool decode_utf8(std::string_view text, std::size_t offset, std::size_t& width) noexcept {
    const auto first = static_cast<unsigned char>(text[offset]);
    if (first <= 0x7FU) {
        width = 1;
        return true;
    }
    std::uint32_t value = 0;
    std::size_t continuation_count = 0;
    if (first >= 0xC2U && first <= 0xDFU) {
        value = static_cast<std::uint32_t>(first & 0x1FU);
        continuation_count = 1;
    } else if (first >= 0xE0U && first <= 0xEFU) {
        value = static_cast<std::uint32_t>(first & 0x0FU);
        continuation_count = 2;
    } else if (first >= 0xF0U && first <= 0xF4U) {
        value = static_cast<std::uint32_t>(first & 0x07U);
        continuation_count = 3;
    } else {
        return false;
    }
    if (offset + continuation_count >= text.size()) {
        return false;
    }
    for (std::size_t index = 1; index <= continuation_count; ++index) {
        const auto byte = static_cast<unsigned char>(text[offset + index]);
        if ((byte & 0xC0U) != 0x80U) {
            return false;
        }
        value = (value << 6U) | static_cast<std::uint32_t>(byte & 0x3FU);
    }
    if ((continuation_count == 1U && value < 0x80U) || (continuation_count == 2U && value < 0x800U) ||
        (continuation_count == 3U && value < 0x10000U) || value > 0x10FFFFU ||
        (value >= 0xD800U && value <= 0xDFFFU)) {
        return false;
    }
    width = continuation_count + 1U;
    return true;
}

[[nodiscard]] std::optional<Utf8Issue> invalid_utf8(std::string_view text, std::stop_token cancellation) {
    for (std::size_t offset = 0; offset < text.size();) {
        if ((offset & 0xFFFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        std::size_t width = 0;
        if (!decode_utf8(text, offset, width)) {
            return Utf8Issue{offset};
        }
        offset += width;
    }
    return std::nullopt;
}

[[nodiscard]] StructuredDataErrorLocation location_at(std::string_view text,
                                                      std::size_t byte_offset) noexcept {
    const auto end = std::min(byte_offset, text.size());
    StructuredDataErrorLocation location{end, 1, 1};
    bool previous_was_cr = false;
    std::size_t index = 0;
    if (end >= 3U && static_cast<unsigned char>(text[0]) == 0xEFU &&
        static_cast<unsigned char>(text[1]) == 0xBBU && static_cast<unsigned char>(text[2]) == 0xBFU) {
        index = 3U;
    }
    for (; index < end;) {
        const auto value = static_cast<unsigned char>(text[index]);
        if (value == '\r') {
            ++location.line;
            location.column = 1;
            previous_was_cr = true;
            ++index;
            continue;
        }
        if (value == '\n') {
            if (!previous_was_cr) {
                ++location.line;
            }
            location.column = 1;
            previous_was_cr = false;
            ++index;
            continue;
        }
        previous_was_cr = false;
        std::size_t width = 1;
        if (value >= 0x80U && !decode_utf8(text, index, width)) {
            width = 1;
        }
        ++location.column;
        index += width;
    }
    return location;
}

[[nodiscard]] std::size_t byte_offset_at(std::string_view text, std::size_t line,
                                         std::size_t column) noexcept {
    std::size_t current_line = 1;
    std::size_t current_column = 1;
    bool previous_was_cr = false;
    std::size_t index = 0;
    if (text.size() >= 3U && static_cast<unsigned char>(text[0]) == 0xEFU &&
        static_cast<unsigned char>(text[1]) == 0xBBU && static_cast<unsigned char>(text[2]) == 0xBFU) {
        index = 3U;
    }
    for (; index < text.size();) {
        if (current_line == line && current_column == column) {
            return index;
        }
        const auto value = static_cast<unsigned char>(text[index]);
        if (value == '\r') {
            if (current_line == line) {
                return index;
            }
            ++current_line;
            current_column = 1;
            previous_was_cr = true;
            ++index;
            continue;
        }
        if (value == '\n') {
            if (current_line == line) {
                return index;
            }
            if (!previous_was_cr) {
                ++current_line;
            }
            current_column = 1;
            previous_was_cr = false;
            ++index;
            continue;
        }
        previous_was_cr = false;
        std::size_t width = 1;
        if (value >= 0x80U && !decode_utf8(text, index, width)) {
            width = 1;
        }
        ++current_column;
        index += width;
    }
    if (current_line == line) {
        return text.size();
    }
    return text.size();
}

[[nodiscard]] StructuredDataError make_error(std::string_view text, std::size_t offset, std::string message) {
    return StructuredDataError{location_at(text, offset), std::move(message)};
}

[[nodiscard]] StructuredDataError syntax_error(std::string_view text, std::size_t offset,
                                               StructuredDataFormat format) {
    std::string message;
    switch (format) {
    case StructuredDataFormat::json:
        message = "Malformed JSON document.";
        break;
    case StructuredDataFormat::yaml:
        message = "Malformed YAML document.";
        break;
    case StructuredDataFormat::toml:
        message = "Malformed TOML document.";
        break;
    case StructuredDataFormat::xml:
        message = "Malformed XML document.";
        break;
    case StructuredDataFormat::ini:
        message = "Malformed INI document.";
        break;
    }
    return make_error(text, offset, std::move(message));
}

[[nodiscard]] std::string json_quote(std::string_view value) {
    return Json(value).dump(-1, ' ', false, Json::error_handler_t::strict);
}

void check_work_limits(std::size_t depth, std::size_t& nodes, std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        throw Cancelled{};
    }
    if (depth > kStructuredDataMaximumDepth || ++nodes > kStructuredDataMaximumNodes) {
        throw ResourceLimit{};
    }
}

void check_json_limits(const Json& value, std::stop_token cancellation) {
    std::vector<std::pair<const Json*, std::size_t>> pending{{&value, 0U}};
    std::size_t nodes = 0;
    while (!pending.empty()) {
        if ((nodes & 0x3FFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const auto [current, depth] = pending.back();
        pending.pop_back();
        check_work_limits(depth, nodes, cancellation);
        if (current->is_array()) {
            for (const auto& child : *current) {
                pending.emplace_back(&child, depth + 1U);
            }
        } else if (current->is_object()) {
            for (auto it = current->begin(); it != current->end(); ++it) {
                pending.emplace_back(&it.value(), depth + 1U);
            }
        }
    }
}

void check_json_nesting(std::string_view input, std::stop_token cancellation) {
    std::size_t depth = 0U;
    bool in_string = false;
    bool escaped = false;
    for (std::size_t offset = 0U; offset < input.size(); ++offset) {
        if ((offset & 0xFFFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const char value = input[offset];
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
            ++depth;
            if (depth > kStructuredDataMaximumDepth) {
                throw ResourceLimit{};
            }
        } else if ((value == '}' || value == ']') && depth > 0U) {
            --depth;
        }
    }
}

void charge_intermediate_bytes(std::size_t& current, std::size_t additional) {
    if (additional > kStructuredDataMaximumIntermediateBytes - current) {
        throw ResourceLimit{};
    }
    current += additional;
}

void check_output_growth(std::size_t current, std::size_t additional) {
    if (additional > kStructuredDataMaximumOutputBytes - current) {
        throw ResourceLimit{};
    }
}

struct IniDocument {
    std::map<std::string, std::map<std::string, std::string, std::less<>>, std::less<>> sections;
};

[[nodiscard]] std::string_view trim_ascii(std::string_view text) noexcept {
    while (!text.empty() &&
           (text.front() == ' ' || text.front() == '\t' || text.front() == '\v' || text.front() == '\f')) {
        text.remove_prefix(1);
    }
    while (!text.empty() &&
           (text.back() == ' ' || text.back() == '\t' || text.back() == '\v' || text.back() == '\f')) {
        text.remove_suffix(1);
    }
    return text;
}

[[nodiscard]] bool has_forbidden_ini_control(std::string_view value) noexcept {
    for (const auto character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if ((byte < 0x20U && byte != '\t') || byte == 0x7FU) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::string format_ini(const IniDocument& document) {
    std::string output;
    const auto root = document.sections.find("");
    if (root != document.sections.end()) {
        for (const auto& [key, value] : root->second) {
            output += key;
            output += " = ";
            output += value;
            output.push_back('\n');
        }
    }
    bool first_section = true;
    for (const auto& [section, values] : document.sections) {
        if (section.empty()) {
            continue;
        }
        if (!first_section || (root != document.sections.end() && !root->second.empty())) {
            output.push_back('\n');
        }
        first_section = false;
        output.push_back('[');
        output += section;
        output += "]\n";
        for (const auto& [key, value] : values) {
            output += key;
            output += " = ";
            output += value;
            output.push_back('\n');
        }
    }
    return output;
}

[[nodiscard]] ParseOutcome parse_ini(std::string_view input, std::stop_token cancellation) {
    ParseOutcome outcome;
    IniDocument document;
    document.sections[""];
    std::string current_section;
    std::size_t line_number = 1;
    std::size_t first_line_offset = 0;
    if (input.size() >= 3U && static_cast<unsigned char>(input[0]) == 0xEFU &&
        static_cast<unsigned char>(input[1]) == 0xBBU && static_cast<unsigned char>(input[2]) == 0xBFU) {
        first_line_offset = 3U;
    }
    for (std::size_t start = first_line_offset; start <= input.size();) {
        if ((line_number & 0x3FFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const auto ending = input.find_first_of("\r\n", start);
        const auto end = ending == std::string_view::npos ? input.size() : ending;
        const auto line = input.substr(start, end - start);
        const auto trimmed = trim_ascii(line);
        if (!trimmed.empty() && trimmed.front() != ';' && trimmed.front() != '#') {
            if (trimmed.front() == '[') {
                const auto close = trimmed.find(']');
                if (close == std::string_view::npos || !trim_ascii(trimmed.substr(close + 1U)).empty()) {
                    outcome.error =
                        syntax_error(input, start + static_cast<std::size_t>(trimmed.data() - line.data()),
                                     StructuredDataFormat::ini);
                    return outcome;
                }
                const auto section = trim_ascii(trimmed.substr(1U, close - 1U));
                if (section.empty() || section.find_first_of("[]\r\n") != std::string_view::npos ||
                    has_forbidden_ini_control(section)) {
                    outcome.error = syntax_error(input, start, StructuredDataFormat::ini);
                    return outcome;
                }
                current_section.assign(section);
                document.sections[current_section];
            } else {
                const auto equals = trimmed.find('=');
                if (equals == std::string_view::npos) {
                    outcome.error = syntax_error(input, start, StructuredDataFormat::ini);
                    return outcome;
                }
                const auto key = trim_ascii(trimmed.substr(0, equals));
                const auto value = trim_ascii(trimmed.substr(equals + 1U));
                if (key.empty() || key.find_first_of("[]=\r\n") != std::string_view::npos ||
                    has_forbidden_ini_control(key) || has_forbidden_ini_control(value)) {
                    outcome.error = syntax_error(input, start, StructuredDataFormat::ini);
                    return outcome;
                }
                auto& values = document.sections[current_section];
                const auto [it, inserted] = values.emplace(std::string(key), std::string(value));
                (void)it;
                if (!inserted) {
                    const auto key_offset = start + static_cast<std::size_t>(key.data() - line.data());
                    outcome.error = syntax_error(input, key_offset, StructuredDataFormat::ini);
                    return outcome;
                }
            }
        }
        if (end == input.size()) {
            break;
        }
        start = end + 1U;
        if (input[end] == '\r' && start < input.size() && input[start] == '\n') {
            ++start;
        }
        ++line_number;
    }
    outcome.canonical = format_ini(document);
    outcome.semantic = outcome.canonical;
    return outcome;
}

[[nodiscard]] ParseOutcome parse_json(std::string_view input, std::stop_token cancellation) {
    ParseOutcome outcome;
    try {
        check_json_nesting(input, cancellation);
        outcome.json_value = Json::parse(input.begin(), input.end(), nullptr, true, false);
        check_json_limits(*outcome.json_value, cancellation);
        outcome.canonical = outcome.json_value->dump(2, ' ', false, Json::error_handler_t::strict);
        outcome.canonical.push_back('\n');
    } catch (const Json::parse_error& error) {
        const auto offset = error.byte == 0U ? 0U : std::min(error.byte - 1U, input.size());
        outcome.error = syntax_error(input, offset, StructuredDataFormat::json);
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception&) {
        outcome.error = syntax_error(input, 0U, StructuredDataFormat::json);
    }
    return outcome;
}

[[nodiscard]] std::string toml_semantic(const toml::node& node, std::size_t depth, std::size_t& nodes,
                                        std::stop_token cancellation) {
    check_work_limits(depth, nodes, cancellation);
    if (node.is_table()) {
        const auto* table = node.as_table();
        std::vector<std::pair<std::string, std::string>> entries;
        entries.reserve(table->size());
        for (const auto& [key, value] : *table) {
            entries.emplace_back(key.str(), toml_semantic(value, depth + 1U, nodes, cancellation));
        }
        std::sort(entries.begin(), entries.end());
        std::string result = "table{";
        for (const auto& [key, value] : entries) {
            const auto semantic_key = json_quote(key);
            result += std::to_string(semantic_key.size());
            result.push_back(':');
            result += semantic_key;
            result += std::to_string(value.size());
            result.push_back(':');
            result += value;
            result.push_back(';');
        }
        result.push_back('}');
        return result;
    }
    if (node.is_array()) {
        const auto* array = node.as_array();
        std::string result = "array[";
        for (const auto& value : *array) {
            const auto semantic_value = toml_semantic(value, depth + 1U, nodes, cancellation);
            result += std::to_string(semantic_value.size());
            result.push_back(':');
            result += semantic_value;
            result.push_back(';');
        }
        result.push_back(']');
        return result;
    }
    std::ostringstream scalar;
    scalar << "scalar:" << static_cast<int>(node.type()) << ':' << toml::toml_formatter{node};
    return scalar.str();
}

[[nodiscard]] ParseOutcome parse_toml(std::string_view input, std::stop_token cancellation) {
    ParseOutcome outcome;
    try {
        std::optional<toml::table> parsed;
        try {
            parsed = toml::parse(std::string(input));
        } catch (const toml::parse_error& error) {
            const auto& position = error.source().begin;
            const auto line = static_cast<std::size_t>(position.line);
            const auto column = static_cast<std::size_t>(position.column);
            outcome.error =
                syntax_error(input, byte_offset_at(input, line, column), StructuredDataFormat::toml);
            return outcome;
        }
        if (cancellation.stop_requested()) {
            throw Cancelled{};
        }
        std::size_t nodes = 0;
        outcome.semantic = toml_semantic(*parsed, 0U, nodes, cancellation);
        std::ostringstream formatted;
        formatted << toml::toml_formatter{*parsed};
        outcome.canonical = formatted.str();
        if (!outcome.canonical.empty() && outcome.canonical.back() != '\n') {
            outcome.canonical.push_back('\n');
        }
    } catch (const ResourceLimit&) {
        throw;
    } catch (const Cancelled&) {
        throw;
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception&) {
        outcome.error = syntax_error(input, 0U, StructuredDataFormat::toml);
    }
    return outcome;
}

[[nodiscard]] std::string lower_ascii(std::string_view value) {
    std::string result(value);
    for (auto& character : result) {
        if (character >= 'A' && character <= 'Z') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return result;
}

[[nodiscard]] std::optional<std::string> normalized_yaml_integer(std::string_view value) {
    for (std::size_t index = 0; index < value.size(); ++index) {
        if (value[index] == '_' &&
            (index == 0U || index + 1U >= value.size() || value[index - 1U] == '_' ||
             value[index + 1U] == '_' || value[index - 1U] == '+' || value[index - 1U] == '-')) {
            return std::nullopt;
        }
    }
    std::string cleaned;
    cleaned.reserve(value.size());
    for (const auto character : value) {
        if (character != '_') {
            cleaned.push_back(character);
        }
    }
    bool negative = false;
    std::string_view digits(cleaned);
    if (!digits.empty() && (digits.front() == '+' || digits.front() == '-')) {
        negative = digits.front() == '-';
        digits.remove_prefix(1U);
    }
    int base = 10;
    if (digits.size() > 2U && digits[0] == '0') {
        const auto marker = static_cast<char>(digits[1] | 0x20);
        if (marker == 'x') {
            base = 16;
            digits.remove_prefix(2U);
        } else if (marker == 'o') {
            base = 8;
            digits.remove_prefix(2U);
        } else if (marker == 'b') {
            base = 2;
            digits.remove_prefix(2U);
        }
    }
    if (digits.empty()) {
        return std::nullopt;
    }
    std::uint64_t magnitude = 0;
    const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), magnitude, base);
    if (parsed.ec == std::errc{} && parsed.ptr == digits.data() + digits.size()) {
        auto normalized = std::to_string(magnitude);
        if (negative && magnitude != 0U) {
            normalized.insert(normalized.begin(), '-');
        }
        return normalized;
    }
    if (base == 10) {
        if (!std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) {
            return std::nullopt;
        }
        while (digits.size() > 1U && digits.front() == '0') {
            digits.remove_prefix(1U);
        }
        std::string normalized(digits);
        if (negative && normalized != "0") {
            normalized.insert(normalized.begin(), '-');
        }
        return normalized;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::string> normalized_yaml_float(std::string_view value) {
    const auto folded = lower_ascii(value);
    if (folded == ".inf" || folded == "+.inf" || folded == "inf" || folded == "+inf") {
        return std::string("inf");
    }
    if (folded == "-.inf" || folded == "-inf") {
        return std::string("-inf");
    }
    if (folded == ".nan" || folded == "+.nan" || folded == "-.nan" || folded == "nan") {
        return std::string("nan");
    }
    std::string cleaned;
    cleaned.reserve(value.size());
    for (std::size_t index = 0; index < value.size(); ++index) {
        const auto character = value[index];
        if (character == '_' &&
            (index == 0U || index + 1U >= value.size() || value[index - 1U] == '_' ||
             value[index + 1U] == '_' || value[index - 1U] == '.' || value[index - 1U] == '+' ||
             value[index - 1U] == '-' || value[index + 1U] == '.' || value[index + 1U] == '+' ||
             value[index + 1U] == '-')) {
            return std::nullopt;
        }
        if (character != '_') {
            cleaned.push_back(character);
        }
    }
    std::string_view parse_text(cleaned);
    if (!parse_text.empty() && parse_text.front() == '+') {
        parse_text.remove_prefix(1U);
    }
    double number = 0.0;
    const auto parsed = std::from_chars(parse_text.data(), parse_text.data() + parse_text.size(), number,
                                        std::chars_format::general);
    if (parsed.ec != std::errc{} || parsed.ptr != parse_text.data() + parse_text.size()) {
        return std::nullopt;
    }
    char buffer[64]{};
    const auto formatted = std::to_chars(buffer, buffer + sizeof(buffer), number, std::chars_format::general,
                                         std::numeric_limits<double>::max_digits10);
    if (formatted.ec != std::errc{}) {
        return std::nullopt;
    }
    return std::string(buffer, formatted.ptr);
}

[[nodiscard]] std::string yaml_scalar_semantic(const YAML::Node& node) {
    const auto value = node.Scalar();
    const auto tag = node.Tag();
    std::string effective_tag = tag;
    std::string normalized(value);
    if (tag == "?") {
        const auto folded = lower_ascii(value);
        if (value.empty() || folded == "null" || value == "~") {
            effective_tag = "tag:yaml.org,2002:null";
            normalized = "null";
        } else if (folded == "true" || folded == "false") {
            effective_tag = "tag:yaml.org,2002:bool";
            normalized = folded;
        } else {
            const auto integer_value = normalized_yaml_integer(value);
            if (integer_value.has_value()) {
                effective_tag = "tag:yaml.org,2002:int";
                normalized = *integer_value;
            } else {
                const auto float_value = normalized_yaml_float(value);
                if (float_value.has_value()) {
                    effective_tag = "tag:yaml.org,2002:float";
                    normalized = *float_value;
                } else {
                    effective_tag = "tag:yaml.org,2002:str";
                }
            }
        }
    }
    return "scalar(" + json_quote(effective_tag) + "," + json_quote(normalized) + ")";
}

[[nodiscard]] std::string yaml_semantic(const YAML::Node& node, std::size_t depth, std::size_t& nodes,
                                        std::size_t& generated_bytes, std::vector<YAML::Node>& ancestors,
                                        std::stop_token cancellation) {
    check_work_limits(depth, nodes, cancellation);
    if (!node.IsDefined() || node.IsNull()) {
        return "null";
    }
    for (std::size_t index = 0; index < ancestors.size(); ++index) {
        if (ancestors[index].is(node)) {
            return "cycle(" + std::to_string(ancestors.size() - index) + ")";
        }
    }
    if (node.IsScalar()) {
        auto result = yaml_scalar_semantic(node);
        charge_intermediate_bytes(generated_bytes, result.size());
        check_output_growth(0U, result.size());
        return result;
    }
    if (node.IsSequence()) {
        ancestors.push_back(node);
        std::string result = "sequence[";
        for (const auto& value : node) {
            const auto semantic_value =
                yaml_semantic(value, depth + 1U, nodes, generated_bytes, ancestors, cancellation);
            const auto length = std::to_string(semantic_value.size());
            check_output_growth(result.size(), length.size() + 1U);
            result += length;
            result.push_back(':');
            check_output_growth(result.size(), semantic_value.size() + 1U);
            result += semantic_value;
            result.push_back(';');
        }
        ancestors.pop_back();
        check_output_growth(result.size(), 1U);
        result.push_back(']');
        charge_intermediate_bytes(generated_bytes, result.size());
        return result;
    }
    if (node.IsMap()) {
        ancestors.push_back(node);
        std::vector<std::pair<std::string, std::string>> entries;
        std::set<std::string, std::less<>> seen_keys;
        entries.reserve(node.size());
        std::size_t entry_bytes = 0U;
        for (const auto& item : node) {
            auto key = yaml_semantic(item.first, depth + 1U, nodes, generated_bytes, ancestors, cancellation);
            if (!seen_keys.insert(key).second) {
                const auto mark = item.first.Mark();
                throw DuplicateYamlKey{mark.pos < 0 ? 0U : static_cast<std::size_t>(mark.pos)};
            }
            auto value =
                yaml_semantic(item.second, depth + 1U, nodes, generated_bytes, ancestors, cancellation);
            charge_intermediate_bytes(entry_bytes, key.size());
            charge_intermediate_bytes(entry_bytes, value.size());
            entries.emplace_back(std::move(key), std::move(value));
        }
        ancestors.pop_back();
        std::sort(entries.begin(), entries.end());
        std::string result = "mapping{";
        for (const auto& [key, value] : entries) {
            const auto key_length = std::to_string(key.size());
            const auto value_length = std::to_string(value.size());
            check_output_growth(result.size(), key_length.size() + 1U);
            result += key_length;
            result.push_back(':');
            check_output_growth(result.size(), key.size());
            result += key;
            check_output_growth(result.size(), value_length.size());
            result += value_length;
            check_output_growth(result.size(), 1U);
            result.push_back(':');
            check_output_growth(result.size(), value.size());
            result += value;
            check_output_growth(result.size(), 1U);
            result.push_back(';');
        }
        check_output_growth(result.size(), 1U);
        result.push_back('}');
        charge_intermediate_bytes(generated_bytes, result.size());
        return result;
    }
    return "undefined";
}

[[nodiscard]] YAML::Node yaml_canonical_node(const YAML::Node& node, std::size_t depth, std::size_t& nodes,
                                             std::vector<std::pair<YAML::Node, YAML::Node>>& copies,
                                             std::size_t& scalar_copy_bytes, std::stop_token cancellation) {
    check_work_limits(depth, nodes, cancellation);
    if (!node.IsDefined() || node.IsNull()) {
        return YAML::Node(node);
    }
    if (node.IsScalar()) {
        const auto scalar = node.Scalar();
        check_output_growth(scalar_copy_bytes, scalar.size());
        scalar_copy_bytes += scalar.size();
        YAML::Node canonical(scalar);
        if (node.Tag() != "?") {
            canonical.SetTag(node.Tag());
        }
        canonical.SetStyle(YAML::EmitterStyle::Default);
        return canonical;
    }
    for (const auto& [original, canonical] : copies) {
        if (original.is(node)) {
            return canonical;
        }
    }

    YAML::Node canonical(node.IsSequence() ? YAML::NodeType::Sequence : YAML::NodeType::Map);
    if (!node.Tag().empty() && node.Tag() != "?") {
        canonical.SetTag(node.Tag());
    }
    canonical.SetStyle(YAML::EmitterStyle::Block);
    copies.emplace_back(node, canonical);
    if (node.IsSequence()) {
        for (const auto& value : node) {
            canonical.push_back(
                yaml_canonical_node(value, depth + 1U, nodes, copies, scalar_copy_bytes, cancellation));
        }
        return canonical;
    }

    struct Entry {
        std::string order_key;
        YAML::Node key;
        YAML::Node value;
    };
    std::vector<Entry> entries;
    entries.reserve(node.size());
    std::size_t key_nodes = 0;
    std::size_t key_generated_bytes = 0U;
    for (const auto& item : node) {
        std::vector<YAML::Node> ancestors;
        Entry entry;
        entry.order_key =
            yaml_semantic(item.first, 0U, key_nodes, key_generated_bytes, ancestors, cancellation);
        // Canonicalize while the iterator value is alive; iterated nodes alias the iterator's
        // temporary pair and must not be stored across iterations.
        entry.key = yaml_canonical_node(item.first, depth + 1U, nodes, copies, scalar_copy_bytes, cancellation);
        entry.value = yaml_canonical_node(item.second, depth + 1U, nodes, copies, scalar_copy_bytes, cancellation);
        entries.push_back(std::move(entry));
    }
    std::vector<std::size_t> order(entries.size());
    for (std::size_t index = 0U; index < order.size(); ++index) {
        order[index] = index;
    }
    // Sort indices rather than the entries themselves: moving YAML::Node values through
    // std::sort's swap-based algorithm corrupts their handles.
    std::sort(order.begin(), order.end(), [&entries](std::size_t left, std::size_t right) {
        return entries[left].order_key < entries[right].order_key;
    });
    for (const auto index : order) {
        const auto& entry = entries[index];
        // A map key passed as a temporary Node is not owned by the map, so a scalar key must be
        // inserted by value; otherwise later insertions reuse the freed node and duplicate it.
        if (entry.key.IsScalar()) {
            canonical[entry.key.Scalar()] = entry.value;
        } else {
            canonical[entry.key] = entry.value;
        }
    }
    return canonical;
}

[[nodiscard]] ParseOutcome parse_yaml(std::string_view input, std::stop_token cancellation) {
    ParseOutcome outcome;
    try {
        const auto documents = YAML::LoadAll(std::string(input));
        if (cancellation.stop_requested()) {
            throw Cancelled{};
        }
        outcome.semantic = "yaml-stream[";
        YAML::Emitter emitter;
        emitter.SetIndent(2U);
        emitter.SetMapFormat(YAML::Block);
        emitter.SetSeqFormat(YAML::Block);
        std::size_t nodes = 0;
        std::size_t semantic_bytes = 0U;
        std::size_t canonical_scalar_bytes = 0U;
        for (std::size_t index = 0; index < documents.size(); ++index) {
            std::vector<YAML::Node> ancestors;
            const auto document_semantic =
                yaml_semantic(documents[index], 0U, nodes, semantic_bytes, ancestors, cancellation);
            const auto document_length = std::to_string(document_semantic.size());
            check_output_growth(outcome.semantic.size(), document_length.size() + 1U);
            outcome.semantic += document_length;
            outcome.semantic.push_back(':');
            check_output_growth(outcome.semantic.size(), document_semantic.size() + 1U);
            outcome.semantic += document_semantic;
            outcome.semantic.push_back(';');
            std::size_t canonical_nodes = 0;
            std::vector<std::pair<YAML::Node, YAML::Node>> copies;
            const auto canonical_document = yaml_canonical_node(documents[index], 0U, canonical_nodes, copies,
                                                                canonical_scalar_bytes, cancellation);
            if (documents.size() > 1U) {
                emitter << YAML::BeginDoc;
            }
            emitter << canonical_document;
            if (documents.size() > 1U) {
                emitter << YAML::EndDoc;
            }
        }
        outcome.semantic.push_back(']');
        if (!emitter.good()) {
            outcome.error = syntax_error(input, 0U, StructuredDataFormat::yaml);
            return outcome;
        }
        if (!documents.empty()) {
            outcome.canonical = emitter.c_str();
            outcome.canonical.push_back('\n');
        }
    } catch (const DuplicateYamlKey& error) {
        outcome.error = syntax_error(input, std::min(error.offset, input.size()), StructuredDataFormat::yaml);
    } catch (const Cancelled&) {
        throw;
    } catch (const ResourceLimit&) {
        throw;
    } catch (const YAML::Exception& error) {
        const auto offset = error.mark.pos < 0
                                ? input.size()
                                : std::min(static_cast<std::size_t>(error.mark.pos), input.size());
        outcome.error = syntax_error(input, offset, StructuredDataFormat::yaml);
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception&) {
        outcome.error = syntax_error(input, 0U, StructuredDataFormat::yaml);
    }
    return outcome;
}

[[nodiscard]] std::string xml_escape_text(std::string_view value, bool attribute) {
    std::string result;
    result.reserve(value.size());
    for (const auto character : value) {
        switch (character) {
        case '&':
            result += "&amp;";
            break;
        case '<':
            result += "&lt;";
            break;
        case '>':
            result += "&gt;";
            break;
        case '"':
            if (attribute) {
                result += "&quot;";
            } else {
                result.push_back(character);
            }
            break;
        case '\t':
            if (attribute) {
                result += "&#9;";
            } else {
                result.push_back(character);
            }
            break;
        case '\n':
            if (attribute) {
                result += "&#10;";
            } else {
                result.push_back(character);
            }
            break;
        case '\r':
            if (attribute) {
                result += "&#13;";
            } else {
                result.push_back(character);
            }
            break;
        default:
            result.push_back(character);
            break;
        }
    }
    return result;
}

void append_indent(std::string& output, std::size_t depth) { output.append(depth * 2U, ' '); }

[[nodiscard]] bool xml_preserve_space(pugi::xml_node node) {
    for (auto current = node; current; current = current.parent()) {
        const auto space = current.attribute("xml:space");
        if (space) {
            const std::string_view value(space.value());
            if (value == "preserve") {
                return true;
            }
            if (value == "default") {
                return false;
            }
        }
    }
    return false;
}

[[nodiscard]] bool xml_has_significant_text(pugi::xml_node node) {
    for (auto child : node.children()) {
        if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata) {
            return true;
        }
    }
    return false;
}

void append_xml_node(std::string& output, pugi::xml_node node, std::size_t depth, std::size_t& nodes,
                     std::stop_token cancellation, bool pretty, bool semantic_mode) {
    check_work_limits(depth, nodes, cancellation);
    switch (node.type()) {
    case pugi::node_document: {
        for (auto child : node.children()) {
            if (semantic_mode && child.type() == pugi::node_declaration) {
                continue;
            }
            if (child.type() == pugi::node_pcdata &&
                std::all_of(std::string_view(child.value()).begin(), std::string_view(child.value()).end(),
                            [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; })) {
                continue;
            }
            append_xml_node(output, child, depth, nodes, cancellation, pretty, semantic_mode);
            if (pretty && child.type() != pugi::node_pcdata && child.type() != pugi::node_cdata) {
                output.push_back('\n');
            }
        }
        break;
    }
    case pugi::node_element: {
        const bool preserve_space = xml_preserve_space(node);
        bool has_element_child = false;
        for (auto child : node.children()) {
            has_element_child = has_element_child || child.type() == pugi::node_element ||
                                child.type() == pugi::node_comment || child.type() == pugi::node_pi;
        }
        const bool element_only = has_element_child && !xml_has_significant_text(node) && !preserve_space;
        if (pretty) {
            append_indent(output, depth);
        }
        output.push_back('<');
        output += node.name();
        std::vector<std::pair<std::string, std::string>> attributes;
        for (auto attribute : node.attributes()) {
            attributes.emplace_back(attribute.name(), attribute.value());
        }
        std::sort(attributes.begin(), attributes.end());
        for (const auto& [name, value] : attributes) {
            output.push_back(' ');
            output += name;
            output += "=\"";
            output += xml_escape_text(value, true);
            output.push_back('"');
        }
        const auto first_child = node.first_child();
        if (!first_child) {
            output += "/>";
            break;
        }
        output.push_back('>');
        if (element_only && pretty) {
            output.push_back('\n');
        }
        for (auto child : node.children()) {
            append_xml_node(output, child, depth + (element_only ? 1U : 0U), nodes, cancellation,
                            pretty && element_only, semantic_mode);
            if (element_only && pretty) {
                output.push_back('\n');
            }
        }
        if (element_only && pretty) {
            append_indent(output, depth);
        }
        output += "</";
        output += node.name();
        output.push_back('>');
        break;
    }
    case pugi::node_pcdata:
        output += xml_escape_text(node.value(), false);
        break;
    case pugi::node_cdata:
        if (semantic_mode) {
            // CDATA is a lexical spelling of character data in XML. Compare it as text so
            // equivalent escaped and CDATA representations do not produce false differences.
            output += xml_escape_text(node.value(), false);
        } else {
            output += "<![CDATA[";
            output += node.value();
            output += "]]>";
        }
        break;
    case pugi::node_comment:
        if (pretty) {
            append_indent(output, depth);
        }
        output += "<!--";
        output += node.value();
        output += "-->";
        break;
    case pugi::node_pi:
        if (pretty) {
            append_indent(output, depth);
        }
        output += "<?";
        output += node.name();
        if (node.value()[0] != '\0') {
            output.push_back(' ');
            output += node.value();
        }
        output += "?>";
        break;
    case pugi::node_declaration: {
        if (pretty) {
            append_indent(output, depth);
        }
        output += "<?xml";
        std::vector<std::pair<std::string, std::string>> attributes;
        for (auto attribute : node.attributes()) {
            attributes.emplace_back(attribute.name(), attribute.value());
        }
        const auto declaration_rank = [](std::string_view name) {
            if (name == "version") {
                return 0;
            }
            if (name == "encoding") {
                return 1;
            }
            if (name == "standalone") {
                return 2;
            }
            return 3;
        };
        std::sort(attributes.begin(), attributes.end(), [&](const auto& left, const auto& right) {
            const auto left_rank = declaration_rank(left.first);
            const auto right_rank = declaration_rank(right.first);
            return left_rank == right_rank ? left.first < right.first : left_rank < right_rank;
        });
        for (const auto& [name, value] : attributes) {
            output.push_back(' ');
            output += name;
            output += "=\"";
            output += xml_escape_text(value, true);
            output.push_back('"');
        }
        output += "?>";
        break;
    }
    case pugi::node_doctype:
        if (pretty) {
            append_indent(output, depth);
        }
        output += "<!DOCTYPE";
        if (node.value()[0] != '\0') {
            output.push_back(' ');
            output += node.value();
        }
        output.push_back('>');
        break;
    case pugi::node_null:
    default:
        break;
    }
}

[[nodiscard]] ParseOutcome parse_xml(std::string_view input, std::stop_token cancellation) {
    ParseOutcome outcome;
    pugi::xml_document document;
    constexpr unsigned int parse_options = pugi::parse_default | pugi::parse_declaration |
                                           pugi::parse_doctype | pugi::parse_comments | pugi::parse_ws_pcdata;
    const auto* data = input.empty() ? static_cast<const void*>("") : static_cast<const void*>(input.data());
    const auto parsed = document.load_buffer(data, input.size(), parse_options, pugi::encoding_utf8);
    if (!parsed) {
        if (parsed.status == pugi::status_out_of_memory) {
            throw std::bad_alloc{};
        }
        const auto offset = parsed.offset < 0
                                ? input.size()
                                : std::min(static_cast<std::size_t>(parsed.offset), input.size());
        outcome.error = syntax_error(input, offset, StructuredDataFormat::xml);
        return outcome;
    }
    if (cancellation.stop_requested()) {
        throw Cancelled{};
    }
    for (auto child : document.children()) {
        if (child.type() == pugi::node_declaration) {
            auto encoding = child.attribute("encoding");
            if (encoding && !encoding.set_value("UTF-8")) {
                // The input contract is UTF-8; keep the normalized declaration truthful.
                throw std::bad_alloc{};
            }
            break;
        }
    }
    std::size_t format_nodes = 0;
    append_xml_node(outcome.canonical, document, 0U, format_nodes, cancellation, true, false);
    if (!outcome.canonical.empty() && outcome.canonical.back() != '\n') {
        outcome.canonical.push_back('\n');
    }
    std::size_t semantic_nodes = 0;
    append_xml_node(outcome.semantic, document, 0U, semantic_nodes, cancellation, false, true);
    return outcome;
}

[[nodiscard]] ParseOutcome parse_one(std::string_view input, StructuredDataFormat format,
                                     std::stop_token cancellation) {
    switch (format) {
    case StructuredDataFormat::json:
        return parse_json(input, cancellation);
    case StructuredDataFormat::yaml:
        return parse_yaml(input, cancellation);
    case StructuredDataFormat::toml:
        return parse_toml(input, cancellation);
    case StructuredDataFormat::xml:
        return parse_xml(input, cancellation);
    case StructuredDataFormat::ini:
        return parse_ini(input, cancellation);
    }
    return ParseOutcome{};
}

} // namespace

std::string_view to_string(StructuredDataFormat format) noexcept {
    switch (format) {
    case StructuredDataFormat::json:
        return "json";
    case StructuredDataFormat::yaml:
        return "yaml";
    case StructuredDataFormat::toml:
        return "toml";
    case StructuredDataFormat::xml:
        return "xml";
    case StructuredDataFormat::ini:
        return "ini";
    }
    return "unknown";
}

OperationResult<StructuredDataWorkbenchReport>
inspect_structured_data(std::string_view input, StructuredDataFormat format,
                        std::optional<std::string_view> comparison_text, std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Structured data inspection was cancelled."};
    }
    if (to_string(format) == "unknown") {
        return invalid_input("Unsupported structured data format.");
    }
    if (input.size() > kStructuredDataMaximumInputBytes) {
        return invalid_input("Input exceeds the 1048576 byte limit.");
    }
    try {
        if (const auto issue = invalid_utf8(input, cancellation); issue.has_value()) {
            return invalid_input("Input is not valid UTF-8 at byte offset " + std::to_string(issue->offset) +
                                 ".");
        }
        if (const auto nul_offset = input.find('\0'); nul_offset != std::string_view::npos) {
            return invalid_input("Input contains an unsupported NUL byte at byte offset " +
                                 std::to_string(nul_offset) + ".");
        }
        StructuredDataWorkbenchReport report;
        report.format = format;
        report.input_bytes = input.size();
        report.comparison_requested = comparison_text.has_value();

        auto primary = parse_one(input, format, cancellation);
        if (cancellation.stop_requested()) {
            throw Cancelled{};
        }
        if (primary.canonical.size() > kStructuredDataMaximumOutputBytes) {
            throw ResourceLimit{};
        }
        report.valid = !primary.error.has_value();
        report.error = std::move(primary.error);
        if (report.valid) {
            report.canonical_text = std::move(primary.canonical);
            report.canonical_bytes = report.canonical_text.size();
        }

        if (comparison_text.has_value()) {
            report.comparison_input_bytes = comparison_text->size();
            if (comparison_text->size() > kStructuredDataMaximumInputBytes) {
                const auto offset = kStructuredDataMaximumInputBytes;
                report.comparison_error =
                    make_error(*comparison_text, offset, "Comparison input exceeds the 1048576 byte limit.");
            } else if (const auto issue = invalid_utf8(*comparison_text, cancellation); issue.has_value()) {
                report.comparison_error =
                    make_error(*comparison_text, issue->offset, "Comparison input is not valid UTF-8.");
            } else if (const auto nul_offset = comparison_text->find('\0');
                       nul_offset != std::string_view::npos) {
                report.comparison_error = make_error(*comparison_text, nul_offset,
                    "Comparison input contains an unsupported NUL byte.");
            } else if (report.valid) {
                auto comparison = parse_one(*comparison_text, format, cancellation);
                if (comparison.canonical.size() > kStructuredDataMaximumOutputBytes) {
                    throw ResourceLimit{};
                }
                if (comparison.error.has_value()) {
                    report.comparison_error = std::move(comparison.error);
                } else if (format == StructuredDataFormat::json) {
                    report.semantically_equal = primary.json_value.has_value() &&
                                                comparison.json_value.has_value() &&
                                                *primary.json_value == *comparison.json_value;
                } else {
                    report.semantically_equal = primary.semantic == comparison.semantic;
                }
            }
        }
        if (cancellation.stop_requested()) {
            throw Cancelled{};
        }
        return report;
    } catch (const Cancelled&) {
        return OperationError{OperationErrorCode::cancelled, "Structured data inspection was cancelled."};
    } catch (const ResourceLimit&) {
        return invalid_input("Structured data exceeded the bounded node, depth, or output limit.");
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error,
                              "Unable to allocate structured data report memory."};
    } catch (const std::exception&) {
        return OperationError{OperationErrorCode::internal_error,
                              "Structured data inspection failed safely."};
    }
}

} // namespace nudglet::diagnostics
