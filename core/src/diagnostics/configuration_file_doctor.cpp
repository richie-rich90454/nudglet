// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/configuration_file_doctor.h"

#include "nudglet/diagnostics/structured_data_workbench.h"

#include <nlohmann/json.hpp>
#include <toml++/toml.hpp>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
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

constexpr std::size_t kMaximumPathBytes = 4'096U;
constexpr std::size_t kMaximumOptionNames = 100'000U;
constexpr std::size_t kMaximumOptionBytes = 8U << 20U;
constexpr std::size_t kMaximumCancellationStride = 1'024U;

struct Cancelled final {};
struct ResourceLimit final {};

enum class ValueType { object, array, string, boolean, number, null_value, date_time, other };

struct ConfigValue {
    std::size_t document_index{};
    std::string key_path;
    std::string terminal_key;
    std::string text;
    ValueType type{ValueType::other};
    std::size_t line{1U};
    std::size_t column{1U};
};

struct DocumentParseState {
    std::vector<ConfigValue> values;
    std::size_t duplicate_count{};
    bool parsed{};
    bool malformed{};
};

struct RetainedValueBudget {
    std::size_t nodes{};
    std::size_t bytes{};
};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled_error() {
    return OperationError{OperationErrorCode::cancelled, "Configuration inspection was cancelled."};
}

[[nodiscard]] bool valid_utf8(std::string_view text) noexcept {
    for (std::size_t index = 0U; index < text.size();) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7FU) {
            ++index;
            continue;
        }
        std::size_t length = 0U;
        std::uint32_t code_point = 0U;
        if (first >= 0xC2U && first <= 0xDFU) {
            length = 2U;
            code_point = static_cast<std::uint32_t>(first & 0x1FU);
        } else if (first >= 0xE0U && first <= 0xEFU) {
            length = 3U;
            code_point = static_cast<std::uint32_t>(first & 0x0FU);
        } else if (first >= 0xF0U && first <= 0xF4U) {
            length = 4U;
            code_point = static_cast<std::uint32_t>(first & 0x07U);
        } else {
            return false;
        }
        if (index + length > text.size()) {
            return false;
        }
        for (std::size_t offset = 1U; offset < length; ++offset) {
            const auto next = static_cast<unsigned char>(text[index + offset]);
            if ((next & 0xC0U) != 0x80U) {
                return false;
            }
            code_point = (code_point << 6U) | static_cast<std::uint32_t>(next & 0x3FU);
        }
        if ((length == 2U && code_point < 0x80U) || (length == 3U && code_point < 0x800U) ||
            (length == 4U && code_point < 0x10000U) || code_point > 0x10FFFFU ||
            (code_point >= 0xD800U && code_point <= 0xDFFFU)) {
            return false;
        }
        index += length;
    }
    return true;
}

[[nodiscard]] bool valid_relative_path(std::string_view path) noexcept {
    if (path.empty() || path.size() > kMaximumPathBytes || !valid_utf8(path) || path.front() == '/' ||
        path.back() == '/' || path.find('\\') != std::string_view::npos ||
        (path.size() >= 2U && path[1] == ':')) {
        return false;
    }
    std::size_t segment_start = 0U;
    for (std::size_t index = 0U; index <= path.size(); ++index) {
        if (index == path.size() || path[index] == '/') {
            const auto segment = path.substr(segment_start, index - segment_start);
            if (segment.empty() || segment == "." || segment == "..") {
                return false;
            }
            segment_start = index + 1U;
            continue;
        }
        const auto byte = static_cast<unsigned char>(path[index]);
        if (byte < 0x20U || byte == 0x7FU) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool has_forbidden_control(std::string_view value) noexcept {
    return std::any_of(value.begin(), value.end(), [](char character) {
        const auto byte = static_cast<unsigned char>(character);
        return byte == 0U || (byte < 0x20U && byte != '\t') || byte == 0x7FU;
    });
}

[[nodiscard]] std::string trim_ascii(std::string_view text) {
    const auto is_space = [](char value) {
        return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\f' ||
               value == '\v';
    };
    std::size_t begin = 0U;
    std::size_t end = text.size();
    while (begin < end && is_space(text[begin])) {
        ++begin;
    }
    while (end > begin && is_space(text[end - 1U])) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

[[nodiscard]] std::string lower_ascii(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (const char value : text) {
        result.push_back(value >= 'A' && value <= 'Z' ? static_cast<char>(value + ('a' - 'A')) : value);
    }
    return result;
}

[[nodiscard]] std::string pointer_child(std::string_view parent, std::string_view segment) {
    if (parent.size() >= kMaximumPathBytes) {
        throw ResourceLimit{};
    }
    std::size_t escaped_size = 0U;
    for (const char value : segment) {
        const std::size_t increment = value == '~' || value == '/' ? 2U : 1U;
        if (increment > kMaximumPathBytes - parent.size() - 1U - escaped_size) {
            throw ResourceLimit{};
        }
        escaped_size += increment;
    }
    std::string result(parent);
    result.reserve(parent.size() + 1U + escaped_size);
    result.push_back('/');
    for (const char value : segment) {
        if (value == '~') {
            result += "~0";
        } else if (value == '/') {
            result += "~1";
        } else {
            result.push_back(value);
        }
    }
    return result;
}

class FindingCollector {
  public:
    FindingCollector(ConfigurationFileDoctorReport& report, const ConfigurationFileDoctorOptions& options)
        : report_(report), max_findings_(options.maximum_findings),
          max_result_bytes_(options.maximum_result_bytes) {}

    void add(ConfigurationFindingKind kind, ConfigurationFindingSeverity severity, std::string_view path,
             std::size_t line, std::size_t column, std::string_view key_path, std::string message) {
        if (report_.findings.size() >= max_findings_) {
            report_.findings_truncated = true;
            return;
        }
        const auto charged = path.size() + key_path.size() + message.size() + 64U;
        if (charged > max_result_bytes_ - std::min(max_result_bytes_, report_.result_bytes)) {
            report_.result_truncated = true;
            report_.findings_truncated = true;
            return;
        }
        report_.result_bytes += charged;
        report_.findings.push_back(ConfigurationFileFinding{kind, severity, std::string(path), line, column,
                                                            std::string(key_path), std::move(message)});
    }

  private:
    ConfigurationFileDoctorReport& report_;
    std::size_t max_findings_{};
    std::size_t max_result_bytes_{};
};

void add_value(DocumentParseState& state, std::size_t document_index, std::string key_path,
               std::string terminal_key, std::string text, ValueType type, std::size_t line,
               std::size_t column, RetainedValueBudget& budget) {
    // Account for vector capacity growth as well as each retained string's terminator/allocation slack.
    const std::size_t retained_bytes = 2U * sizeof(ConfigValue) + key_path.size() + terminal_key.size() +
                                       text.size() + 3U;
    if (budget.nodes >= kConfigurationDoctorMaximumNodes ||
        retained_bytes > kConfigurationDoctorMaximumRetainedBytes - budget.bytes) {
        throw ResourceLimit{};
    }
    ++budget.nodes;
    budget.bytes += retained_bytes;
    state.values.push_back(ConfigValue{document_index, std::move(key_path), std::move(terminal_key),
                                       std::move(text), type, std::max<std::size_t>(line, 1U),
                                       std::max<std::size_t>(column, 1U)});
}

[[nodiscard]] ValueType json_type(const Json& value) noexcept {
    if (value.is_object()) {
        return ValueType::object;
    }
    if (value.is_array()) {
        return ValueType::array;
    }
    if (value.is_string()) {
        return ValueType::string;
    }
    if (value.is_boolean()) {
        return ValueType::boolean;
    }
    if (value.is_number()) {
        return ValueType::number;
    }
    return ValueType::null_value;
}

// The document has already passed the structured-data JSON parser. This bounded lexical walk
// retains repeated object names and source positions that a normal JSON object cannot represent.
class JsonDocumentWalker {
  public:
    JsonDocumentWalker(std::string_view input, std::size_t document_index, DocumentParseState& state,
                       FindingCollector& findings, std::string_view source_path, std::stop_token cancellation,
                       RetainedValueBudget& budget)
        : input_(input), document_index_(document_index), state_(state), findings_(findings),
          source_path_(source_path), cancellation_(cancellation), budget_(budget) {}

    void walk() {
        skip_space();
        parse_value("", "", 0U);
        skip_space();
        if (offset_ != input_.size()) {
            throw ResourceLimit{};
        }
    }

  private:
    [[nodiscard]] char peek() const noexcept { return offset_ < input_.size() ? input_[offset_] : '\0'; }

    void advance() {
        if (offset_ >= input_.size()) {
            return;
        }
        const auto byte = static_cast<unsigned char>(input_[offset_]);
        if (byte == '\r') {
            ++line_;
            column_ = 1U;
            after_cr_ = true;
        } else if (byte == '\n') {
            if (!after_cr_) {
                ++line_;
            }
            column_ = 1U;
            after_cr_ = false;
        } else {
            after_cr_ = false;
            if ((byte & 0xC0U) != 0x80U) {
                ++column_;
            }
        }
        ++offset_;
    }

    void skip_space() {
        while (peek() == ' ' || peek() == '\t' || peek() == '\r' || peek() == '\n') {
            advance();
        }
    }

    [[nodiscard]] std::string parse_string() {
        const auto start = offset_;
        advance();
        bool escaped = false;
        while (offset_ < input_.size()) {
            const char value = peek();
            advance();
            if (escaped) {
                escaped = false;
            } else if (value == '\\') {
                escaped = true;
            } else if (value == '"') {
                const auto token = input_.substr(start, offset_ - start);
                const auto decoded = Json::parse(token.begin(), token.end());
                return decoded.get<std::string>();
            }
        }
        throw ResourceLimit{};
    }

    void parse_value(std::string key_path, std::string terminal_key, std::size_t depth) {
        if ((++nodes_ % kMaximumCancellationStride) == 0U && cancellation_.stop_requested()) {
            throw Cancelled{};
        }
        if (depth > kConfigurationDoctorMaximumDepth || nodes_ > kConfigurationDoctorMaximumNodes) {
            throw ResourceLimit{};
        }
        skip_space();
        const auto line = line_;
        const auto column = column_;
        if (peek() == '{') {
            add_value(state_, document_index_, key_path, terminal_key, {}, ValueType::object, line, column,
                      budget_);
            advance();
            skip_space();
            std::set<std::string, std::less<>> keys;
            if (peek() == '}') {
                advance();
                return;
            }
            for (;;) {
                skip_space();
                const auto key_line = line_;
                const auto key_column = column_;
                auto key = parse_string();
                if (!keys.insert(key).second) {
                    ++state_.duplicate_count;
                    findings_.add(ConfigurationFindingKind::duplicate_key,
                                  ConfigurationFindingSeverity::error, source_path_, key_line, key_column,
                                  pointer_child(key_path, key), "Object contains a duplicate key.");
                }
                skip_space();
                advance(); // ':'; syntax was validated by the structured-data parser.
                auto child_path = pointer_child(key_path, key);
                parse_value(std::move(child_path), std::move(key), depth + 1U);
                skip_space();
                if (peek() == '}') {
                    advance();
                    return;
                }
                advance(); // ','
            }
        }
        if (peek() == '[') {
            add_value(state_, document_index_, key_path, terminal_key, {}, ValueType::array, line, column,
                      budget_);
            advance();
            skip_space();
            std::size_t index = 0U;
            if (peek() == ']') {
                advance();
                return;
            }
            for (;;) {
                parse_value(pointer_child(key_path, std::to_string(index)), terminal_key, depth + 1U);
                ++index;
                skip_space();
                if (peek() == ']') {
                    advance();
                    return;
                }
                advance(); // ','
            }
        }
        if (peek() == '"') {
            auto value = parse_string();
            add_value(state_, document_index_, std::move(key_path), std::move(terminal_key), std::move(value),
                      ValueType::string, line, column, budget_);
            return;
        }
        const auto start = offset_;
        while (peek() != '\0' && peek() != ',' && peek() != ']' && peek() != '}' && peek() != ' ' &&
               peek() != '\t' && peek() != '\r' && peek() != '\n') {
            advance();
        }
        const auto token = input_.substr(start, offset_ - start);
        ValueType type = ValueType::null_value;
        if (token == "true" || token == "false") {
            type = ValueType::boolean;
        } else if (token != "null") {
            type = ValueType::number;
        }
        add_value(state_, document_index_, std::move(key_path), std::move(terminal_key), std::string(token),
                  type, line, column, budget_);
    }

    std::string_view input_;
    std::size_t document_index_{};
    DocumentParseState& state_;
    FindingCollector& findings_;
    std::string_view source_path_;
    std::stop_token cancellation_;
    RetainedValueBudget& budget_;
    std::size_t offset_{};
    std::size_t line_{1U};
    std::size_t column_{1U};
    std::size_t nodes_{};
    bool after_cr_{};
};

[[nodiscard]] ValueType yaml_scalar_type(const YAML::Node& node, std::string_view text) {
    const std::string tag = node.Tag();
    if (tag == "tag:yaml.org,2002:bool") {
        return ValueType::boolean;
    }
    if (tag == "tag:yaml.org,2002:int" || tag == "tag:yaml.org,2002:float") {
        return ValueType::number;
    }
    if (tag == "tag:yaml.org,2002:null") {
        return ValueType::null_value;
    }
    if (tag == "tag:yaml.org,2002:str" || tag == "!") {
        return ValueType::string;
    }
    const auto lowered = lower_ascii(text);
    if (lowered == "true" || lowered == "false") {
        return ValueType::boolean;
    }
    if (lowered == "null" || lowered == "~") {
        return ValueType::null_value;
    }
    if (!text.empty()) {
        double number = 0.0;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), number);
        if (parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && std::isfinite(number)) {
            return ValueType::number;
        }
    }
    return ValueType::string;
}

void walk_yaml(const YAML::Node& node, std::size_t document_index, std::string key_path,
               std::string terminal_key, DocumentParseState& state, FindingCollector& findings,
               std::string_view source_path, std::size_t depth, std::size_t& nodes,
               std::vector<YAML::Node>& ancestors, std::stop_token cancellation,
               RetainedValueBudget& budget) {
    if (cancellation.stop_requested()) {
        throw Cancelled{};
    }
    if (depth > kConfigurationDoctorMaximumDepth || ++nodes > kConfigurationDoctorMaximumNodes) {
        throw ResourceLimit{};
    }
    const auto mark = node.Mark();
    const auto line = mark.line < 0 ? 1U : static_cast<std::size_t>(mark.line) + 1U;
    const auto column = mark.column < 0 ? 1U : static_cast<std::size_t>(mark.column) + 1U;
    if (node.IsMap()) {
        add_value(state, document_index, key_path, terminal_key, {}, ValueType::object, line, column,
                  budget);
        for (const auto& ancestor : ancestors) {
            if (ancestor.is(node)) {
                return;
            }
        }
        ancestors.push_back(node);
        std::set<std::string, std::less<>> keys;
        std::size_t complex_key_index = 0U;
        for (const auto& entry : node) {
            const auto key_node = entry.first;
            std::string key;
            bool scalar_key = key_node.IsScalar();
            if (key_node.IsScalar()) {
                key = key_node.Scalar();
            } else {
                key = "[complex-key-" + std::to_string(++complex_key_index) + "]";
            }
            const auto key_mark = key_node.Mark();
            const auto key_line = key_mark.line < 0 ? 1U : static_cast<std::size_t>(key_mark.line) + 1U;
            const auto key_column = key_mark.column < 0 ? 1U : static_cast<std::size_t>(key_mark.column) + 1U;
            std::string identity;
            if (scalar_key) {
                const auto scalar_type = yaml_scalar_type(key_node, key);
                identity = std::to_string(static_cast<int>(scalar_type));
                identity.push_back('\0');
                identity += key_node.Tag();
                identity.push_back('\0');
                identity += key;
            }
            if (scalar_key && !keys.insert(std::move(identity)).second) {
                ++state.duplicate_count;
                findings.add(ConfigurationFindingKind::duplicate_key, ConfigurationFindingSeverity::error,
                             source_path, key_line, key_column, pointer_child(key_path, key),
                             "Mapping contains a duplicate key.");
            }
            walk_yaml(entry.second, document_index, pointer_child(key_path, key), key, state, findings,
                      source_path, depth + 1U, nodes, ancestors, cancellation, budget);
        }
        ancestors.pop_back();
    } else if (node.IsSequence()) {
        add_value(state, document_index, key_path, terminal_key, {}, ValueType::array, line, column,
                  budget);
        for (std::size_t index = 0U; index < node.size(); ++index) {
            walk_yaml(node[index], document_index, pointer_child(key_path, std::to_string(index)),
                      terminal_key, state, findings, source_path, depth + 1U, nodes, ancestors, cancellation,
                      budget);
        }
    } else if (node.IsScalar()) {
        const auto text = node.Scalar();
        add_value(state, document_index, std::move(key_path), std::move(terminal_key), text,
                  yaml_scalar_type(node, text), line, column, budget);
    } else {
        add_value(state, document_index, std::move(key_path), std::move(terminal_key), {},
                  ValueType::null_value, line, column, budget);
    }
}

[[nodiscard]] std::string toml_node_text(const toml::node& node) {
    if (const auto value = node.value_exact<std::string>()) {
        return *value;
    }
    if (const auto value = node.value_exact<std::int64_t>()) {
        return std::to_string(*value);
    }
    if (const auto value = node.value_exact<bool>()) {
        return *value ? "true" : "false";
    }
    if (const auto value = node.value_exact<double>()) {
        return std::to_string(*value);
    }
    std::ostringstream formatted;
    formatted << toml::toml_formatter{node};
    return formatted.str();
}

void walk_toml(const toml::node& node, std::size_t document_index, std::string key_path,
               std::string terminal_key, DocumentParseState& state, std::size_t depth, std::size_t& nodes,
               std::stop_token cancellation, RetainedValueBudget& budget) {
    if ((++nodes % kMaximumCancellationStride) == 0U && cancellation.stop_requested()) {
        throw Cancelled{};
    }
    if (depth > kConfigurationDoctorMaximumDepth || nodes > kConfigurationDoctorMaximumNodes) {
        throw ResourceLimit{};
    }
    const auto line = std::max<std::size_t>(node.source().begin.line, 1U);
    const auto column = std::max<std::size_t>(node.source().begin.column, 1U);
    if (node.is_table()) {
        add_value(state, document_index, key_path, terminal_key, {}, ValueType::object, line, column,
                  budget);
        for (const auto& [key, child] : *node.as_table()) {
            const std::string child_key{key.str()};
            walk_toml(child, document_index, pointer_child(key_path, child_key), child_key, state, depth + 1U,
                      nodes, cancellation, budget);
        }
    } else if (node.is_array()) {
        add_value(state, document_index, key_path, terminal_key, {}, ValueType::array, line, column,
                  budget);
        const auto& array = *node.as_array();
        for (std::size_t index = 0U; index < array.size(); ++index) {
            walk_toml(array[index], document_index, pointer_child(key_path, std::to_string(index)),
                      terminal_key, state, depth + 1U, nodes, cancellation, budget);
        }
    } else {
        ValueType type = ValueType::other;
        if (node.is_string()) {
            type = ValueType::string;
        } else if (node.is_boolean()) {
            type = ValueType::boolean;
        } else if (node.is_integer() || node.is_floating_point()) {
            type = ValueType::number;
        } else if (node.is_date() || node.is_time() || node.is_date_time()) {
            type = ValueType::date_time;
        }
        add_value(state, document_index, std::move(key_path), std::move(terminal_key), toml_node_text(node),
                  type, line, column, budget);
    }
}

[[nodiscard]] bool env_key_valid(std::string_view key) noexcept {
    if (key.empty()) {
        return false;
    }
    const auto first = static_cast<unsigned char>(key.front());
    if (!((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') || first == '_')) {
        return false;
    }
    return std::all_of(key.begin() + 1, key.end(), [](char value) {
        const auto byte = static_cast<unsigned char>(value);
        return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') ||
               byte == '_';
    });
}

[[nodiscard]] bool well_formed_quoted_env_value(std::string_view value, char quote) noexcept {
    if (value.size() < 2U || value.front() != quote) {
        return false;
    }
    for (std::size_t index = 1U; index < value.size(); ++index) {
        if (value[index] != quote) {
            continue;
        }
        if (quote == '"') {
            std::size_t preceding_backslashes = 0U;
            for (auto offset = index; offset > 1U && value[offset - 1U] == '\\'; --offset) {
                ++preceding_backslashes;
            }
            if (preceding_backslashes % 2U != 0U) {
                continue;
            }
        }
        return index + 1U == value.size();
    }
    return false;
}

void parse_env_document(std::string_view input, std::size_t document_index, DocumentParseState& state,
                        FindingCollector& findings, std::string_view source_path,
                        std::stop_token cancellation, RetainedValueBudget& budget) {
    std::set<std::string, std::less<>> keys;
    std::size_t line_number = 1U;
    for (std::size_t start = 0U; start <= input.size();) {
        if ((line_number % kMaximumCancellationStride) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const auto line_end = input.find_first_of("\r\n", start);
        const auto end = line_end == std::string_view::npos ? input.size() : line_end;
        auto line = input.substr(start, end - start);
        if (line_number == 1U && line.size() >= 3U && static_cast<unsigned char>(line[0]) == 0xEFU &&
            static_cast<unsigned char>(line[1]) == 0xBBU && static_cast<unsigned char>(line[2]) == 0xBFU) {
            line.remove_prefix(3U);
        }
        auto trimmed = trim_ascii(line);
        if (!trimmed.empty() && trimmed.front() != '#') {
            if (trimmed.starts_with("export ")) {
                trimmed = trim_ascii(std::string_view(trimmed).substr(7U));
            }
            const auto equals = trimmed.find('=');
            const auto key = equals == std::string::npos ? std::string_view{}
                                                         : std::string_view(trimmed).substr(0U, equals);
            const auto key_trimmed = trim_ascii(key);
            const auto value = equals == std::string::npos
                                   ? std::string{}
                                   : trim_ascii(std::string_view(trimmed).substr(equals + 1U));
            const auto column = static_cast<std::size_t>(std::max<std::ptrdiff_t>(
                1, key.data() == nullptr ? 1 : key.data() - std::string_view(trimmed).data() + 1));
            if (equals == std::string::npos || !env_key_valid(key_trimmed) || has_forbidden_control(value)) {
                findings.add(ConfigurationFindingKind::malformed_value, ConfigurationFindingSeverity::error,
                             source_path, line_number, column, "",
                             ".env assignment must use a valid KEY=value form without control characters.");
            } else {
                const auto quote = value.empty() ? '\0' : value.front();
                bool malformed_quote = false;
                std::string scalar = value;
                if (quote == '\'' || quote == '"') {
                    if (!well_formed_quoted_env_value(value, quote)) {
                        malformed_quote = true;
                    } else {
                        scalar = value.substr(1U, value.size() - 2U);
                    }
                } else if (value.find_first_of("\r\n") != std::string::npos) {
                    malformed_quote = true;
                }
                if (malformed_quote) {
                    findings.add(ConfigurationFindingKind::malformed_value,
                                 ConfigurationFindingSeverity::error, source_path, line_number, column,
                                 pointer_child("", key_trimmed),
                                 ".env value has an unterminated or multiline quote.");
                }
                const std::string key_string(key_trimmed);
                if (!keys.insert(key_string).second) {
                    ++state.duplicate_count;
                    findings.add(ConfigurationFindingKind::duplicate_key, ConfigurationFindingSeverity::error,
                                 source_path, line_number, column, pointer_child("", key_trimmed),
                                 ".env file defines the same key more than once.");
                }
                add_value(state, document_index, pointer_child("", key_trimmed), key_string,
                          std::move(scalar), ValueType::string, line_number, column, budget);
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
    state.parsed = true;
}

void parse_ini_document(std::string_view input, std::size_t document_index, DocumentParseState& state,
                        FindingCollector& findings, std::string_view source_path,
                        std::stop_token cancellation, RetainedValueBudget& budget) {
    std::map<std::string, std::set<std::string, std::less<>>, std::less<>> seen;
    std::string section;
    std::size_t line_number = 1U;
    std::size_t start = input.size() >= 3U && static_cast<unsigned char>(input[0]) == 0xEFU &&
                                static_cast<unsigned char>(input[1]) == 0xBBU &&
                                static_cast<unsigned char>(input[2]) == 0xBFU
                            ? 3U
                            : 0U;
    for (; start <= input.size();) {
        if ((line_number % kMaximumCancellationStride) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const auto line_end = input.find_first_of("\r\n", start);
        const auto end = line_end == std::string_view::npos ? input.size() : line_end;
        const auto line = input.substr(start, end - start);
        const auto trimmed = trim_ascii(line);
        if (!trimmed.empty() && trimmed.front() != '#' && trimmed.front() != ';') {
            if (trimmed.front() == '[' && trimmed.back() == ']') {
                section = trim_ascii(std::string_view(trimmed).substr(1U, trimmed.size() - 2U));
                if (section.empty() || has_forbidden_control(section) ||
                    section.find_first_of("[]\r\n") != std::string::npos) {
                    state.malformed = true;
                    findings.add(ConfigurationFindingKind::malformed_value,
                                 ConfigurationFindingSeverity::error, source_path, line_number, 1U, "",
                                 "INI section header is malformed.");
                }
            } else {
                const auto equals = trimmed.find('=');
                const auto colon = trimmed.find(':');
                const auto separator = equals == std::string::npos
                                           ? colon
                                           : colon == std::string::npos ? equals : std::min(equals, colon);
                if (separator == std::string::npos) {
                    state.malformed = true;
                    findings.add(ConfigurationFindingKind::malformed_value,
                                 ConfigurationFindingSeverity::error, source_path, line_number, 1U, "",
                                 "INI line must be a section or key/value assignment.");
                } else {
                    const auto key = trim_ascii(std::string_view(trimmed).substr(0U, separator));
                    const auto value = trim_ascii(std::string_view(trimmed).substr(separator + 1U));
                    const auto key_pos = line.find(key);
                    const auto column = key_pos == std::string_view::npos ? 1U : key_pos + 1U;
                    if (key.empty() || has_forbidden_control(key) || has_forbidden_control(value) ||
                        has_forbidden_control(section) ||
                        section.find_first_of("[]\r\n") != std::string::npos ||
                        key.find_first_of("[] =\r\n") != std::string::npos) {
                        state.malformed = true;
                        findings.add(ConfigurationFindingKind::malformed_value,
                                     ConfigurationFindingSeverity::error, source_path, line_number, column,
                                     "", "INI section or key name is malformed.");
                    } else {
                        auto& names = seen[section];
                        if (!names.insert(key).second) {
                            ++state.duplicate_count;
                            findings.add(ConfigurationFindingKind::duplicate_key,
                                         ConfigurationFindingSeverity::error, source_path, line_number,
                                         column, pointer_child(pointer_child("", section), key),
                                         "INI section contains a duplicate key.");
                        }
                        std::string path = section.empty() ? pointer_child("", key)
                                                           : pointer_child(pointer_child("", section), key);
                        add_value(state, document_index, path, key, value, ValueType::string, line_number,
                                  column, budget);
                    }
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
    state.parsed = true;
}

void add_structured_parse_error(const ConfigurationFileDocument& document,
                                const StructuredDataWorkbenchReport& parse_report,
                                FindingCollector& findings) {
    const auto line = parse_report.error ? parse_report.error->location.line : 1U;
    const auto column = parse_report.error ? parse_report.error->location.column : 1U;
    findings.add(ConfigurationFindingKind::malformed_value, ConfigurationFindingSeverity::error,
                 document.relative_path, line, column, "", "Configuration document is malformed.");
}

void parse_yaml_document(std::string_view input, std::size_t document_index, DocumentParseState& state,
                         FindingCollector& findings, std::string_view source_path,
                         std::stop_token cancellation, RetainedValueBudget& budget) {
    std::vector<YAML::Node> documents;
    try {
        documents = YAML::LoadAll(std::string(input));
    } catch (const YAML::Exception&) {
        return;
    }
    std::size_t nodes = 0U;
    std::vector<YAML::Node> ancestors;
    for (const auto& root : documents) {
        walk_yaml(root, document_index, "", "", state, findings, source_path, 0U, nodes, ancestors,
                  cancellation, budget);
    }
    state.parsed = true;
}

[[nodiscard]] bool duplicate_toml_error(const toml::parse_error& error) {
    const auto description = lower_ascii(error.description());
    return description.find("duplicate") != std::string::npos ||
           description.find("already defined") != std::string::npos ||
           description.find("already exists") != std::string::npos ||
           description.find("previously defined") != std::string::npos ||
           description.find("redefin") != std::string::npos;
}

void parse_toml_document(std::string_view input, std::size_t document_index, DocumentParseState& state,
                         FindingCollector& findings, std::string_view source_path,
                         std::stop_token cancellation, bool& malformed, RetainedValueBudget& budget) {
    try {
        const toml::table parsed = toml::parse(std::string(input));
        std::size_t nodes = 0U;
        walk_toml(parsed, document_index, "", "", state, 0U, nodes, cancellation, budget);
        state.parsed = true;
    } catch (const toml::parse_error& error) {
        if (duplicate_toml_error(error)) {
            ++state.duplicate_count;
            const auto& begin = error.source().begin;
            findings.add(ConfigurationFindingKind::duplicate_key, ConfigurationFindingSeverity::error,
                         source_path, std::max<std::size_t>(begin.line, 1U),
                         std::max<std::size_t>(begin.column, 1U), "",
                         "TOML document contains a duplicate key.");
        } else {
            malformed = true;
        }
    }
}

void parse_json_document(std::string_view input, std::size_t document_index, DocumentParseState& state,
                         FindingCollector& findings, std::string_view source_path,
                         std::stop_token cancellation, RetainedValueBudget& budget) {
    JsonDocumentWalker(input, document_index, state, findings, source_path, cancellation, budget).walk();
    state.parsed = true;
}

[[nodiscard]] std::string terminal_path_segment(std::string_view pointer) {
    const auto slash = pointer.rfind('/');
    auto value = slash == std::string_view::npos ? pointer : pointer.substr(slash + 1U);
    std::string decoded;
    decoded.reserve(value.size());
    for (std::size_t index = 0U; index < value.size(); ++index) {
        if (value[index] == '~' && index + 1U < value.size()) {
            if (value[index + 1U] == '0') {
                decoded.push_back('~');
                ++index;
                continue;
            }
            if (value[index + 1U] == '1') {
                decoded.push_back('/');
                ++index;
                continue;
            }
        }
        decoded.push_back(value[index]);
    }
    return lower_ascii(decoded);
}

[[nodiscard]] bool ends_with(std::string_view value, std::string_view suffix) noexcept {
    return value.size() >= suffix.size() && value.substr(value.size() - suffix.size()) == suffix;
}

[[nodiscard]] bool key_is_boolean(std::string_view key) noexcept {
    return key == "debug" || key == "enabled" || key == "disabled" || key == "secure" || key == "ssl" ||
           key == "tls" || key == "readonly" || key == "read_only" || key == "optional" ||
           ends_with(key, "_enabled") || ends_with(key, "_disabled") || ends_with(key, "_secure") ||
           ends_with(key, "_ssl") || ends_with(key, "_tls") || ends_with(key, "_readonly") ||
           ends_with(key, "_read_only") || ends_with(key, "_optional");
}

[[nodiscard]] bool key_is_port(std::string_view key) noexcept {
    return key == "port" || ends_with(key, "_port");
}

[[nodiscard]] bool key_is_timeout(std::string_view key) noexcept {
    return key == "timeout" || ends_with(key, "_timeout") || key == "retries" || ends_with(key, "_retries");
}

[[nodiscard]] bool key_is_url(std::string_view key) noexcept {
    return key == "url" || key == "uri" || ends_with(key, "_url") || ends_with(key, "_uri");
}

[[nodiscard]] bool key_is_path(std::string_view key) noexcept {
    return key == "path" || key == "file" || key == "directory" || key == "dir" || key == "root" ||
           ends_with(key, "_path") || ends_with(key, "_file") || ends_with(key, "_directory") ||
           ends_with(key, "_dir") || ends_with(key, "_root");
}

[[nodiscard]] std::optional<double> parse_finite_number(std::string_view text) noexcept {
    double value = 0.0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || !std::isfinite(value)) {
        return std::nullopt;
    }
    return value;
}

[[nodiscard]] bool is_true_or_false(std::string_view value) noexcept {
    const auto lowered = lower_ascii(value);
    return lowered == "true" || lowered == "false";
}

[[nodiscard]] bool valid_url_shape(std::string_view value) noexcept {
    const auto delimiter = value.find("://");
    if (delimiter == std::string_view::npos || delimiter == 0U || delimiter + 3U >= value.size()) {
        return false;
    }
    const auto scheme = value.substr(0U, delimiter);
    if (!((scheme.front() >= 'A' && scheme.front() <= 'Z') ||
          (scheme.front() >= 'a' && scheme.front() <= 'z'))) {
        return false;
    }
    if (!std::all_of(scheme.begin() + 1, scheme.end(), [](char character) {
            const auto byte = static_cast<unsigned char>(character);
            return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
                   (byte >= '0' && byte <= '9') || character == '+' || character == '.' || character == '-';
        }) || value.find_first_of(" \t\r\n") != std::string_view::npos) {
        return false;
    }

    const auto authority_start = delimiter + 3U;
    const auto authority_end = value.find_first_of("/?#", authority_start);
    auto authority = value.substr(authority_start, authority_end == std::string_view::npos
                                                       ? value.size() - authority_start
                                                       : authority_end - authority_start);
    const auto user_info = authority.rfind('@');
    if (user_info != std::string_view::npos) {
        authority.remove_prefix(user_info + 1U);
    }
    if (authority.empty()) {
        const bool file_scheme = scheme.size() == 4U &&
                                 (scheme[0] == 'f' || scheme[0] == 'F') &&
                                 (scheme[1] == 'i' || scheme[1] == 'I') &&
                                 (scheme[2] == 'l' || scheme[2] == 'L') &&
                                 (scheme[3] == 'e' || scheme[3] == 'E');
        return file_scheme && authority_end != std::string_view::npos && value[authority_end] == '/';
    }
    if (authority.front() == '[') {
        const auto closing_bracket = authority.find(']');
        if (closing_bracket == std::string_view::npos || closing_bracket == 1U) {
            return false;
        }
        if (closing_bracket + 1U == authority.size()) {
            return true;
        }
        if (authority[closing_bracket + 1U] != ':') {
            return false;
        }
        const auto port = authority.substr(closing_bracket + 2U);
        return !port.empty() && std::all_of(port.begin(), port.end(), [](char character) {
                   return character >= '0' && character <= '9';
               });
    }
    const auto colon = authority.rfind(':');
    const auto host = authority.substr(0U, colon);
    if (host.empty() || host.find_first_of("[]@") != std::string_view::npos) {
        return false;
    }
    if (authority.find(':') != colon) {
        return false;
    }
    if (colon == std::string_view::npos) {
        return true;
    }
    const auto port = authority.substr(colon + 1U);
    return !port.empty() && std::all_of(port.begin(), port.end(), [](char character) {
               return character >= '0' && character <= '9';
           });
}

[[nodiscard]] std::optional<std::string> normalize_project_path(std::string_view config_path,
                                                                std::string_view configured_value,
                                                                bool& escapes_root, bool& invalid_chars) {
    escapes_root = false;
    invalid_chars = false;
    for (const auto byte : configured_value) {
        const auto value = static_cast<unsigned char>(byte);
        if (value == 0U || value < 0x20U || value == 0x7FU) {
            invalid_chars = true;
            return std::nullopt;
        }
    }
    if (configured_value.empty() || configured_value.front() == '/' || configured_value.front() == '\\' ||
        (configured_value.size() >= 2U && configured_value[1U] == ':') || configured_value.front() == '~' ||
        configured_value.find("://") != std::string_view::npos ||
        configured_value.find("${") != std::string_view::npos ||
        configured_value.find('$') != std::string_view::npos) {
        return std::nullopt;
    }
    std::vector<std::string> segments;
    const auto slash = config_path.rfind('/');
    if (slash != std::string_view::npos) {
        std::size_t start = 0U;
        while (start < slash) {
            const auto end = config_path.find('/', start);
            const auto stop = end == std::string_view::npos || end > slash ? slash : end;
            const auto segment = config_path.substr(start, stop - start);
            if (!segment.empty() && segment != ".") {
                segments.emplace_back(segment);
            }
            start = stop + 1U;
        }
    }
    std::string normalized_value(configured_value);
    std::replace(normalized_value.begin(), normalized_value.end(), '\\', '/');
    std::size_t start = 0U;
    while (start <= normalized_value.size()) {
        const auto end = normalized_value.find('/', start);
        const auto stop = end == std::string::npos ? normalized_value.size() : end;
        const auto segment = std::string_view(normalized_value).substr(start, stop - start);
        if (segment == "..") {
            if (segments.empty()) {
                escapes_root = true;
                return std::nullopt;
            }
            segments.pop_back();
        } else if (!segment.empty() && segment != ".") {
            segments.emplace_back(segment);
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1U;
    }
    std::string result;
    for (const auto& segment : segments) {
        if (!result.empty()) {
            result.push_back('/');
        }
        result += segment;
    }
    return result;
}

[[nodiscard]] std::string environment_marker(std::string_view path) {
    const auto basename_start = path.find_last_of('/');
    const auto lowered =
        lower_ascii(path.substr(basename_start == std::string_view::npos ? 0U : basename_start + 1U));
    const auto is_marker = [](std::string_view token) -> std::string {
        if (token == "dev" || token == "development") {
            return "development";
        }
        if (token == "prod" || token == "production") {
            return "production";
        }
        if (token == "test" || token == "testing") {
            return "test";
        }
        if (token == "stage" || token == "staging") {
            return "staging";
        }
        if (token == "local") {
            return "local";
        }
        return {};
    };
    std::size_t start = 0U;
    while (start <= lowered.size()) {
        auto end = lowered.find_first_of("._-/", start);
        if (end == std::string::npos) {
            end = lowered.size();
        }
        const auto token = std::string_view(lowered).substr(start, end - start);
        if (auto marker = is_marker(token); !marker.empty()) {
            return marker;
        }
        if (end == lowered.size()) {
            break;
        }
        start = end + 1U;
    }
    return {};
}

[[nodiscard]] std::string normalize_environment_value(std::string_view value) {
    auto lowered = lower_ascii(trim_ascii(value));
    if (lowered == "dev") {
        return "development";
    }
    if (lowered == "prod") {
        return "production";
    }
    if (lowered == "stage") {
        return "staging";
    }
    if (lowered == "testing") {
        return "test";
    }
    if (lowered == "local") {
        return "development";
    }
    return lowered;
}

[[nodiscard]] bool environment_key(std::string_view key) noexcept {
    return key == "node_env" || key == "app_env" || key == "environment" || key == "env";
}

void inspect_environment_references(const ConfigurationFileDocument& document, const ConfigValue& value,
                                   const std::set<std::string, std::less<>>& defined_environment_names,
                                   FindingCollector& findings) {
    const std::string_view text = value.text;
    const auto report_missing = [&](std::string_view name) {
        if (!defined_environment_names.contains(std::string(name))) {
            findings.add(ConfigurationFindingKind::missing_reference,
                         ConfigurationFindingSeverity::warning, document.relative_path, value.line,
                         value.column, value.key_path,
                         "Referenced environment variable is not declared in the supplied inputs.");
        }
    };
    const auto escaped = [&](std::size_t position) {
        std::size_t backslashes = 0U;
        while (position > backslashes && text[position - backslashes - 1U] == '\\') {
            ++backslashes;
        }
        return backslashes % 2U != 0U;
    };

    for (std::size_t cursor = 0U; cursor < text.size();) {
        const auto dollar = text.find('$', cursor);
        if (dollar == std::string_view::npos) {
            break;
        }
        cursor = dollar + 1U;
        if (escaped(dollar)) {
            continue;
        }
        if (cursor < text.size() && text[cursor] == '$') {
            ++cursor; // Treat $$ as a literal dollar in common dotenv/Compose syntax.
            continue;
        }
        if (cursor < text.size() && text[cursor] == '{') {
            const auto close = text.find('}', cursor + 1U);
            if (close == std::string_view::npos) {
                findings.add(ConfigurationFindingKind::malformed_value,
                             ConfigurationFindingSeverity::warning, document.relative_path, value.line,
                             value.column, value.key_path,
                             "Configuration contains an unterminated ${...} reference.");
                break;
            }
            const auto expression = text.substr(cursor + 1U, close - cursor - 1U);
            const auto operator_start = expression.find_first_of(":-?+");
            const auto name = expression.substr(0U, operator_start);
            if (name.empty()) {
                findings.add(ConfigurationFindingKind::malformed_value,
                             ConfigurationFindingSeverity::warning, document.relative_path, value.line,
                             value.column, value.key_path,
                             "Configuration contains an empty environment variable reference.");
                cursor = close + 1U;
                continue;
            }
            const auto suffix = operator_start == std::string_view::npos
                                    ? std::string_view{}
                                    : expression.substr(operator_start);
            const bool supported_operator =
                suffix.empty() || suffix.starts_with(":-") || suffix.starts_with('-') ||
                suffix.starts_with(":?") || suffix.starts_with('?') || suffix.starts_with(":+") ||
                suffix.starts_with('+');
            const bool reference_required =
                suffix.empty() || suffix.starts_with(":?") || suffix.starts_with('?');
            if (env_key_valid(name) && supported_operator && reference_required) {
                report_missing(name);
            }
            cursor = close + 1U;
            continue;
        }
        const auto first = static_cast<unsigned char>(text[cursor]);
        if (!((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') || first == '_')) {
            continue;
        }
        const auto name_start = cursor;
        while (cursor < text.size()) {
            const auto byte = static_cast<unsigned char>(text[cursor]);
            if (!((byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
                  (byte >= '0' && byte <= '9') || byte == '_')) {
                break;
            }
            ++cursor;
        }
        report_missing(text.substr(name_start, cursor - name_start));
    }
}

void inspect_references_and_types(std::span<const ConfigurationFileDocument> documents,
                                  const ConfigurationFileDoctorOptions& options,
                                  std::vector<DocumentParseState>& states, FindingCollector& findings,
                                  std::stop_token cancellation) {
    std::set<std::string, std::less<>> defined_environment_names;
    for (const auto& value_list : states) {
        for (const auto& value : value_list.values) {
            if (documents[value.document_index].format == ConfigurationFileFormat::env &&
                env_key_valid(value.terminal_key)) {
                defined_environment_names.insert(value.terminal_key);
            }
        }
    }
    for (const auto& name : options.known_environment_variable_names) {
        defined_environment_names.insert(name);
    }

    std::set<std::string, std::less<>> project_paths;
    if (options.project_file_inventory_complete) {
        for (const auto& path : options.project_relative_paths) {
            std::string normalized = path;
            std::replace(normalized.begin(), normalized.end(), '\\', '/');
            project_paths.insert(std::move(normalized));
        }
    }

    for (const auto& state : states) {
        for (const auto& value : state.values) {
            if (cancellation.stop_requested()) {
                throw Cancelled{};
            }
            if (value.type == ValueType::string) {
                inspect_environment_references(documents[value.document_index], value,
                                               defined_environment_names, findings);
            }

            const auto key = terminal_path_segment(value.key_path);
            const auto source_path = documents[value.document_index].relative_path;
            const auto report_type_error = [&](std::string message) {
                findings.add(ConfigurationFindingKind::incorrect_type, ConfigurationFindingSeverity::warning,
                             source_path, value.line, value.column, value.key_path, std::move(message));
            };
            const auto value_as_number = value.type == ValueType::number || value.type == ValueType::string
                                             ? parse_finite_number(value.text)
                                             : std::optional<double>{};
            if (key_is_boolean(key) && value.type != ValueType::boolean &&
                !(value.type == ValueType::string && is_true_or_false(value.text))) {
                report_type_error(
                    "Setting name indicates a boolean value, but the value is not true or false.");
            } else if (key_is_port(key)) {
                if (!value_as_number.has_value() || std::floor(*value_as_number) != *value_as_number ||
                    *value_as_number < 1.0 || *value_as_number > 65'535.0) {
                    report_type_error("Port setting must be an integer from 1 through 65535.");
                }
            } else if (key_is_timeout(key)) {
                if (!value_as_number.has_value() || *value_as_number < 0.0 ||
                    (key.find("retry") != std::string::npos &&
                     std::floor(*value_as_number) != *value_as_number)) {
                    report_type_error("Timeout and retry settings must be non-negative numbers; retries must "
                                      "be whole numbers.");
                }
            } else if (key_is_url(key) && (value.type != ValueType::string || !valid_url_shape(value.text))) {
                report_type_error("URL setting must include a scheme and a non-empty authority.");
            }
            if (environment_key(key) && value.type != ValueType::string) {
                report_type_error("Environment setting must be a string value.");
            }

            if (key_is_path(key)) {
                if (value.type != ValueType::string) {
                    report_type_error("Path setting must be a string value.");
                    continue;
                }
                bool escapes_root = false;
                bool invalid_chars = false;
                const auto normalized =
                    normalize_project_path(source_path, value.text, escapes_root, invalid_chars);
                if (invalid_chars || escapes_root) {
                    findings.add(ConfigurationFindingKind::invalid_path,
                                 ConfigurationFindingSeverity::warning, source_path, value.line, value.column,
                                 value.key_path,
                                 invalid_chars ? "Path contains a control character."
                                               : "Relative path escapes the project root.");
                } else if (normalized && options.project_file_inventory_complete && !normalized->empty() &&
                           !project_paths.contains(*normalized)) {
                    findings.add(
                        ConfigurationFindingKind::missing_reference, ConfigurationFindingSeverity::warning,
                        source_path, value.line, value.column, value.key_path,
                        "Referenced project path is absent from the supplied complete file inventory.");
                }
            }
        }
    }

    for (const auto& state : states) {
        for (const auto& value : state.values) {
            if (environment_key(lower_ascii(value.terminal_key)) && value.type == ValueType::string) {
                const auto marker = normalize_environment_value(
                    environment_marker(documents[value.document_index].relative_path));
                const auto configured = normalize_environment_value(value.text);
                if (!marker.empty() && marker != "example" && configured != marker) {
                    findings.add(ConfigurationFindingKind::inconsistent_environment_setting,
                                 ConfigurationFindingSeverity::warning,
                                 documents[value.document_index].relative_path, value.line, value.column,
                                 value.key_path,
                                 "Environment setting conflicts with the environment named by this file.");
                }
            }
        }
    }
}

[[nodiscard]] bool is_known_format(ConfigurationFileFormat format) noexcept {
    switch (format) {
    case ConfigurationFileFormat::env:
    case ConfigurationFileFormat::ini:
    case ConfigurationFileFormat::toml:
    case ConfigurationFileFormat::yaml:
    case ConfigurationFileFormat::json:
        return true;
    }
    return false;
}

[[nodiscard]] std::string kind_sort_key(ConfigurationFindingKind kind) {
    return std::string(to_string(kind));
}

} // namespace

OperationResult<ConfigurationFileDoctorReport>
inspect_configuration_files(std::span<const ConfigurationFileDocument> documents,
                            const ConfigurationFileDoctorOptions& options, std::stop_token cancellation) {
    if (documents.empty() || documents.size() > kConfigurationDoctorMaximumDocuments) {
        return invalid_input("Configuration inspection requires between 1 and 1000 documents.");
    }
    if (options.maximum_findings == 0U || options.maximum_findings > kConfigurationDoctorMaximumFindings ||
        options.maximum_result_bytes == 0U ||
        options.maximum_result_bytes > kConfigurationDoctorMaximumResultBytes) {
        return invalid_input("Configuration inspection limits are outside the supported range.");
    }
    if (options.project_relative_paths.size() > kMaximumOptionNames ||
        options.known_environment_variable_names.size() > kMaximumOptionNames) {
        return invalid_input("Configuration inspection options contain too many names or paths.");
    }
    std::size_t option_bytes = 0U;
    for (const auto& name : options.known_environment_variable_names) {
        if (name.size() > kMaximumPathBytes || name.size() > kMaximumOptionBytes - option_bytes) {
            return invalid_input("Configuration inspection options exceed the supported byte limit.");
        }
        option_bytes += name.size();
    }
    for (const auto& path : options.project_relative_paths) {
        if (path.size() > kMaximumPathBytes || path.size() > kMaximumOptionBytes - option_bytes) {
            return invalid_input("Configuration inspection options exceed the supported byte limit.");
        }
        option_bytes += path.size();
    }

    try {
        ConfigurationFileDoctorReport report;
        report.files_inspected = documents.size();
        FindingCollector findings(report, options);
        std::vector<DocumentParseState> states(documents.size());
        std::set<std::string, std::less<>> unique_document_paths;
        std::size_t total_bytes = 0U;
        RetainedValueBudget retained_budget;
        for (std::size_t index = 0U; index < documents.size(); ++index) {
            if (cancellation.stop_requested()) {
                return cancelled_error();
            }
            const auto& document = documents[index];
            if (!is_known_format(document.format) || !valid_relative_path(document.relative_path)) {
                return invalid_input("Configuration document path or format is invalid.");
            }
            const std::string path(document.relative_path);
            if (!unique_document_paths.insert(path).second) {
                return invalid_input("Configuration document paths must be unique.");
            }
            if (document.contents.size() > kConfigurationDoctorMaximumDocumentBytes) {
                return invalid_input("A configuration document exceeds the 1 MiB input limit.");
            }
            if (document.contents.size() > kConfigurationDoctorMaximumTotalInputBytes - total_bytes) {
                return invalid_input("Configuration documents exceed the 8 MiB total input limit.");
            }
            total_bytes += document.contents.size();
            if (!valid_utf8(document.contents)) {
                findings.add(ConfigurationFindingKind::malformed_value, ConfigurationFindingSeverity::error,
                             document.relative_path, 1U, 1U, "",
                             "Configuration document is not valid UTF-8.");
                continue;
            }
            report.input_bytes += document.contents.size();

            auto& state = states[index];
            switch (document.format) {
            case ConfigurationFileFormat::env:
                parse_env_document(document.contents, index, state, findings, document.relative_path,
                                   cancellation, retained_budget);
                break;
            case ConfigurationFileFormat::ini:
                parse_ini_document(document.contents, index, state, findings, document.relative_path,
                                   cancellation, retained_budget);
                break;
            case ConfigurationFileFormat::json: {
                const auto parsed = inspect_structured_data(document.contents, StructuredDataFormat::json,
                                                            std::nullopt, cancellation);
                if (const auto* error = std::get_if<OperationError>(&parsed)) {
                    return *error;
                }
                const auto& parse_report = std::get<StructuredDataWorkbenchReport>(parsed);
                if (!parse_report.valid) {
                    add_structured_parse_error(document, parse_report, findings);
                    break;
                }
                parse_json_document(document.contents, index, state, findings, document.relative_path,
                                    cancellation, retained_budget);
                break;
            }
            case ConfigurationFileFormat::yaml: {
                const auto parsed = inspect_structured_data(document.contents, StructuredDataFormat::yaml,
                                                            std::nullopt, cancellation);
                if (const auto* error = std::get_if<OperationError>(&parsed)) {
                    return *error;
                }
                const auto& parse_report = std::get<StructuredDataWorkbenchReport>(parsed);
                parse_yaml_document(document.contents, index, state, findings, document.relative_path,
                                    cancellation, retained_budget);
                if (!state.parsed) {
                    add_structured_parse_error(document, parse_report, findings);
                }
                break;
            }
            case ConfigurationFileFormat::toml: {
                const auto parsed = inspect_structured_data(document.contents, StructuredDataFormat::toml,
                                                            std::nullopt, cancellation);
                if (const auto* error = std::get_if<OperationError>(&parsed)) {
                    return *error;
                }
                const auto& parse_report = std::get<StructuredDataWorkbenchReport>(parsed);
                bool malformed = false;
                parse_toml_document(document.contents, index, state, findings, document.relative_path,
                                    cancellation, malformed, retained_budget);
                if (malformed) {
                    add_structured_parse_error(document, parse_report, findings);
                }
                break;
            }
            }
        }
        report.input_bytes = total_bytes;

        for (const auto& name : options.known_environment_variable_names) {
            if (!env_key_valid(name)) {
                return invalid_input("Known environment variable names must use shell identifier syntax.");
            }
        }
        for (const auto& path : options.project_relative_paths) {
            if (!valid_relative_path(path)) {
                return invalid_input("Project inventory paths must be safe relative paths.");
            }
        }
        inspect_references_and_types(documents, options, states, findings, cancellation);

        std::stable_sort(report.findings.begin(), report.findings.end(),
                         [](const auto& left, const auto& right) {
                             if (left.relative_path != right.relative_path) {
                                 return left.relative_path < right.relative_path;
                             }
                             if (left.line != right.line) {
                                 return left.line < right.line;
                             }
                             if (left.column != right.column) {
                                 return left.column < right.column;
                             }
                             if (left.kind != right.kind) {
                                 return kind_sort_key(left.kind) < kind_sort_key(right.kind);
                             }
                             if (left.key_path != right.key_path) {
                                 return left.key_path < right.key_path;
                             }
                             return left.message < right.message;
                         });
        return report;
    } catch (const Cancelled&) {
        return cancelled_error();
    } catch (const ResourceLimit&) {
        return invalid_input("Configuration structure exceeds a supported node, depth, or retained-memory limit.");
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error,
                              "Insufficient memory to inspect configurations."};
    } catch (const std::exception&) {
        return OperationError{OperationErrorCode::internal_error,
                              "A configuration parser failed unexpectedly."};
    }
}

std::string_view to_string(ConfigurationFileFormat format) noexcept {
    switch (format) {
    case ConfigurationFileFormat::env:
        return "env";
    case ConfigurationFileFormat::ini:
        return "ini";
    case ConfigurationFileFormat::toml:
        return "toml";
    case ConfigurationFileFormat::yaml:
        return "yaml";
    case ConfigurationFileFormat::json:
        return "json";
    }
    return "unknown";
}

std::string_view to_string(ConfigurationFindingKind kind) noexcept {
    switch (kind) {
    case ConfigurationFindingKind::malformed_value:
        return "malformed_value";
    case ConfigurationFindingKind::duplicate_key:
        return "duplicate_key";
    case ConfigurationFindingKind::missing_reference:
        return "missing_reference";
    case ConfigurationFindingKind::incorrect_type:
        return "incorrect_type";
    case ConfigurationFindingKind::invalid_path:
        return "invalid_path";
    case ConfigurationFindingKind::inconsistent_environment_setting:
        return "inconsistent_environment_setting";
    }
    return "unknown";
}

std::string_view to_string(ConfigurationFindingSeverity severity) noexcept {
    switch (severity) {
    case ConfigurationFindingSeverity::information:
        return "information";
    case ConfigurationFindingSeverity::warning:
        return "warning";
    case ConfigurationFindingSeverity::error:
        return "error";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
