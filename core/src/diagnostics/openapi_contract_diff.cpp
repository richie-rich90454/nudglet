// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/openapi_contract_diff.h"

#include "nudglet/diagnostics/structured_data_workbench.h"

#include <nlohmann/json.hpp>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <map>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

using Json = nlohmann::json;

constexpr std::size_t kMaximumConvertedYamlBytes = 8U << 20U;
constexpr std::array<std::string_view, 8> kHttpMethods{"get",     "put",  "post",  "delete",
                                                       "options", "head", "patch", "trace"};

struct ParsedContract {
    Json document;
    std::string format;
    std::string version;
};

struct ResourceLimit final {};
struct Cancelled final {};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] bool valid_utf8(std::string_view text) noexcept {
    for (std::size_t index = 0U; index < text.size();) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7FU) {
            ++index;
            continue;
        }
        std::size_t width = 0U;
        std::uint32_t value = 0U;
        if (first >= 0xC2U && first <= 0xDFU) {
            width = 2U;
            value = first & 0x1FU;
        } else if (first >= 0xE0U && first <= 0xEFU) {
            width = 3U;
            value = first & 0x0FU;
        } else if (first >= 0xF0U && first <= 0xF4U) {
            width = 4U;
            value = first & 0x07U;
        } else {
            return false;
        }
        if (width > text.size() - index) {
            return false;
        }
        for (std::size_t offset = 1U; offset < width; ++offset) {
            const auto byte = static_cast<unsigned char>(text[index + offset]);
            if ((byte & 0xC0U) != 0x80U) {
                return false;
            }
            value = (value << 6U) | (byte & 0x3FU);
        }
        if ((width == 3U && value < 0x800U) || (width == 4U && value < 0x10000U) ||
            (value >= 0xD800U && value <= 0xDFFFU) || value > 0x10FFFFU) {
            return false;
        }
        index += width;
    }
    return true;
}

[[nodiscard]] std::string_view trim(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' || value.front() == '\r' ||
                              value.front() == '\n')) {
        value.remove_prefix(1U);
    }
    while (!value.empty() &&
           (value.back() == ' ' || value.back() == '\t' || value.back() == '\r' || value.back() == '\n')) {
        value.remove_suffix(1U);
    }
    return value;
}

[[nodiscard]] bool valid_openapi_version(const Json& value) {
    if (!value.is_string()) {
        return false;
    }
    const auto version = value.get_ref<const std::string&>();
    std::array<std::string_view, 3> parts{};
    std::size_t part = 0U;
    std::size_t start = 0U;
    while (start <= version.size() && part < parts.size()) {
        const auto dot = version.find('.', start);
        const auto end = dot == std::string::npos ? version.size() : dot;
        if (end == start) {
            return false;
        }
        parts[part++] = std::string_view(version).substr(start, end - start);
        if (dot == std::string::npos) {
            start = version.size() + 1U;
        } else {
            start = dot + 1U;
        }
    }
    if (part != parts.size() || start <= version.size() || parts[0] != "3") {
        return false;
    }
    for (std::size_t index = 1U; index < parts.size(); ++index) {
        std::uint32_t component = 0U;
        const auto parsed =
            std::from_chars(parts[index].data(), parts[index].data() + parts[index].size(), component);
        if (parsed.ec != std::errc{} || parsed.ptr != parts[index].data() + parts[index].size()) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] Json yaml_to_json(const YAML::Node& node, std::size_t depth, std::size_t& count,
                                std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        throw Cancelled{};
    }
    if (depth > kOpenApiDiffMaximumDepth || ++count > kOpenApiDiffMaximumNodes) {
        if (cancellation.stop_requested()) {
            throw Cancelled{};
        }
        throw ResourceLimit{};
    }
    if (node.IsNull()) {
        return nullptr;
    }
    if (node.IsSequence()) {
        Json result = Json::array();
        for (const auto& child : node) {
            result.push_back(yaml_to_json(child, depth + 1U, count, cancellation));
        }
        return result;
    }
    if (node.IsMap()) {
        Json result = Json::object();
        for (const auto& item : node) {
            if (!item.first.IsScalar()) {
                throw ResourceLimit{};
            }
            const auto key = item.first.Scalar();
            if (!valid_utf8(key) || result.contains(key)) {
                throw ResourceLimit{};
            }
            result[key] = yaml_to_json(item.second, depth + 1U, count, cancellation);
        }
        return result;
    }
    if (!node.IsScalar()) {
        throw ResourceLimit{};
    }

    const auto& scalar = node.Scalar();
    if (!valid_utf8(scalar)) {
        throw ResourceLimit{};
    }
    const auto tag = node.Tag();
    if (tag == "!" || tag == "tag:yaml.org,2002:str") {
        return scalar;
    }
    if (scalar == "null" || scalar == "Null" || scalar == "NULL" || scalar == "~") {
        return nullptr;
    }
    if (scalar == "true" || scalar == "True" || scalar == "TRUE") {
        return true;
    }
    if (scalar == "false" || scalar == "False" || scalar == "FALSE") {
        return false;
    }
    // Only JSON's unambiguous decimal number syntax is converted. YAML-specific numeric forms
    // remain strings so this structural comparison does not silently reinterpret them.
    if (!scalar.empty() && scalar.front() != '+' && scalar.find_first_of("_xXoObB") == std::string::npos) {
        const auto parsed = Json::parse(scalar, nullptr, false);
        if (!parsed.is_discarded() && parsed.is_number()) {
            return parsed;
        }
    }
    return scalar;
}

[[nodiscard]] OperationResult<ParsedContract> parse_contract(std::string_view input,
                                                             std::stop_token cancellation) {
    if (input.empty() || input.size() > kOpenApiDiffMaximumInputBytes) {
        return invalid_input("OpenAPI documents must contain between 1 byte and 1 MiB.");
    }
    if (!valid_utf8(input)) {
        return invalid_input("OpenAPI documents must be valid UTF-8.");
    }
    const auto inspected_format = trim(input);
    const auto first = !inspected_format.empty() && inspected_format.starts_with("\xEF\xBB\xBF")
                           ? trim(inspected_format.substr(3U))
                           : inspected_format;
    const bool json_input = !first.empty() && (first.front() == '{' || first.front() == '[');
    const auto format = json_input ? StructuredDataFormat::json : StructuredDataFormat::yaml;
    const auto inspection = inspect_structured_data(input, format, std::nullopt, cancellation);
    if (const auto* error = std::get_if<OperationError>(&inspection)) {
        return *error;
    }
    const auto& inspected = std::get<StructuredDataWorkbenchReport>(inspection);
    if (!inspected.valid) {
        return invalid_input("An OpenAPI document is not valid JSON or YAML.");
    }

    Json document;
    try {
        if (json_input) {
            document = Json::parse(inspected.canonical_text);
        } else {
            const auto yaml = YAML::Load(std::string(input));
            std::size_t nodes = 0U;
            document = yaml_to_json(yaml, 0U, nodes, cancellation);
            if (document.dump().size() > kMaximumConvertedYamlBytes) {
                return invalid_input("The converted OpenAPI document exceeds the 8 MiB processing limit.");
            }
        }
    } catch (const Cancelled&) {
        return OperationError{OperationErrorCode::cancelled, "OpenAPI inspection was cancelled."};
    } catch (const ResourceLimit&) {
        return invalid_input("The OpenAPI document exceeds a structural processing limit.");
    } catch (const YAML::Exception&) {
        return invalid_input("The OpenAPI YAML document could not be parsed safely.");
    } catch (const Json::exception&) {
        return invalid_input("The OpenAPI document could not be parsed safely.");
    } catch (const std::bad_alloc&) {
        return invalid_input("The OpenAPI document exceeded available bounded memory.");
    }

    if (!document.is_object()) {
        return invalid_input("An OpenAPI document must have an object at its root.");
    }
    const auto openapi = document.find("openapi");
    const auto paths = document.find("paths");
    const auto info = document.find("info");
    if (openapi == document.end() || !valid_openapi_version(*openapi) || paths == document.end() ||
        !paths->is_object() || info == document.end() || !info->is_object()) {
        return invalid_input("A supported OpenAPI 3.x document must include object-valued info and paths.");
    }
    const auto title = info->find("title");
    std::string version;
    const auto info_version = info->find("version");
    if (title == info->end() || !title->is_string() || title->get_ref<const std::string&>().empty() ||
        info_version == info->end() || !info_version->is_string() ||
        info_version->get_ref<const std::string&>().empty()) {
        return invalid_input("OpenAPI info must include non-empty string title and version fields.");
    }
    version = info_version->get<std::string>();
    return ParsedContract{std::move(document), json_input ? "json" : "yaml", std::move(version)};
}

[[nodiscard]] bool is_http_method(std::string_view value) noexcept {
    return std::find(kHttpMethods.begin(), kHttpMethods.end(), value) != kHttpMethods.end();
}

[[nodiscard]] std::string pointer_escape(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (const char byte : value) {
        if (byte == '~') {
            result += "~0";
        } else if (byte == '/') {
            result += "~1";
        } else {
            result.push_back(byte);
        }
    }
    return result;
}

using EndpointMap = std::map<std::string, Json, std::less<>>;

[[nodiscard]] OperationResult<EndpointMap> collect_endpoints(const Json& document,
                                                             std::stop_token cancellation) {
    EndpointMap endpoints;
    std::size_t count = 0U;
    for (auto path = document.at("paths").begin(); path != document.at("paths").end(); ++path) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "OpenAPI inspection was cancelled."};
        }
        if (!path.value().is_object()) {
            return invalid_input("Every OpenAPI path item must be an object.");
        }
        for (auto method = path.value().begin(); method != path.value().end(); ++method) {
            if (!is_http_method(method.key())) {
                continue;
            }
            if (path.key().size() > 4'096U) {
                return invalid_input("An OpenAPI path exceeds the 4 KiB path safety limit.");
            }
            if (!method.value().is_object()) {
                return invalid_input("Every OpenAPI operation must be an object.");
            }
            if (++count > kOpenApiDiffMaximumNodes) {
                return invalid_input("The OpenAPI document has too many operations.");
            }
            const auto key = method.key() + " " + path.key();
            endpoints.emplace(key, method.value());
        }
    }
    return endpoints;
}

void append_change(OpenApiContractDiffReport& report, OpenApiChangeKind kind, OpenApiChangeSeverity severity,
                   std::string location, std::string message) {
    const auto result_cost = location.size() + message.size() + 64U;
    if (report.changes.size() >= kOpenApiDiffMaximumFindings ||
        result_cost >
            kOpenApiDiffMaximumResultBytes - std::min(report.result_bytes, kOpenApiDiffMaximumResultBytes)) {
        report.changes_truncated = true;
        return;
    }
    report.result_bytes += result_cost;
    report.changes.push_back(OpenApiContractChange{kind, severity, std::move(location), std::move(message)});
    switch (severity) {
    case OpenApiChangeSeverity::breaking:
        ++report.breaking_change_count;
        break;
    case OpenApiChangeSeverity::non_breaking:
        ++report.non_breaking_change_count;
        break;
    case OpenApiChangeSeverity::informational:
        ++report.informational_change_count;
        break;
    }
}

[[nodiscard]] bool json_bool(const Json& object, std::string_view name, bool default_value = false) {
    if (!object.is_object()) {
        return default_value;
    }
    const auto found = object.find(name);
    return found != object.end() && found->is_boolean() ? found->get<bool>() : default_value;
}

[[nodiscard]] std::set<Json> json_value_set(const Json* value) {
    std::set<Json> result;
    if (value == nullptr || !value->is_array()) {
        return result;
    }
    for (const auto& item : *value) {
        result.insert(item);
    }
    return result;
}

[[nodiscard]] std::set<std::string> string_set(const Json* value) {
    std::set<std::string> result;
    if (value == nullptr || !value->is_array()) {
        return result;
    }
    for (const auto& item : *value) {
        if (item.is_string()) result.insert(item.get<std::string>());
    }
    return result;
}

void compare_schema(const Json& previous, const Json& current, std::string_view location, bool request,
                    OpenApiContractDiffReport& report, std::size_t depth, std::stop_token cancellation) {
    if (previous == current) {
        return;
    }
    if (cancellation.stop_requested()) {
        throw Cancelled{};
    }
    if (depth > kOpenApiDiffMaximumDepth) {
        throw ResourceLimit{};
    }
    if (!previous.is_object() || !current.is_object()) {
        append_change(report, OpenApiChangeKind::breaking_schema_change, OpenApiChangeSeverity::breaking,
                      std::string(location), "The schema contract changed.");
        return;
    }

    const auto previous_ref = previous.find("$ref");
    const auto current_ref = current.find("$ref");
    if (previous_ref != previous.end() || current_ref != current.end()) {
        const bool has_previous_ref = previous_ref != previous.end();
        const bool has_current_ref = current_ref != current.end();
        if (has_previous_ref != has_current_ref || *previous_ref != *current_ref) {
            append_change(report, OpenApiChangeKind::breaking_schema_change, OpenApiChangeSeverity::breaking,
                          std::string(location),
                          "A schema reference changed; referenced targets are not fetched.");
        }
        return;
    }

    const auto old_type = previous.find("type");
    const auto new_type = current.find("type");
    if (old_type != previous.end() && new_type != current.end() && *old_type != *new_type) {
        append_change(report,
                      request ? OpenApiChangeKind::breaking_schema_change
                              : OpenApiChangeKind::response_type_changed,
                      OpenApiChangeSeverity::breaking, std::string(location),
                      request ? "A request schema type changed." : "A response schema type changed.");
    } else if ((old_type == previous.end()) != (new_type == current.end())) {
        // Adding/removing a type assertion changes what is guaranteed or accepted. Report the
        // direction conservatively because OpenAPI permits composition and nullable schemas.
        append_change(report, OpenApiChangeKind::breaking_schema_change, OpenApiChangeSeverity::breaking,
                      std::string(location), "A schema type constraint changed.");
    }

    const auto old_properties = previous.find("properties");
    const auto new_properties = current.find("properties");
    const auto old_required = string_set(previous.contains("required") ? &previous.at("required") : nullptr);
    const auto new_required = string_set(current.contains("required") ? &current.at("required") : nullptr);
    if ((old_properties != previous.end() && old_properties->is_object()) ||
        (new_properties != current.end() && new_properties->is_object()) || !old_required.empty() ||
        !new_required.empty()) {
        const Json empty = Json::object();
        const Json& old_property_map =
            old_properties != previous.end() && old_properties->is_object() ? *old_properties : empty;
        const Json& new_property_map =
            new_properties != current.end() && new_properties->is_object() ? *new_properties : empty;
        for (auto property = old_property_map.begin(); property != old_property_map.end(); ++property) {
            if (cancellation.stop_requested()) {
                throw Cancelled{};
            }
            const auto now = new_property_map.find(property.key());
            if (now == new_property_map.end()) {
                append_change(report, OpenApiChangeKind::breaking_schema_change,
                              OpenApiChangeSeverity::breaking,
                              std::string(location) + "/properties/" + pointer_escape(property.key()),
                              "A previously declared schema property was removed.");
            } else {
                compare_schema(property.value(), now.value(),
                               std::string(location) + "/properties/" + pointer_escape(property.key()),
                               request, report, depth + 1U, cancellation);
            }
        }
        for (auto property = new_property_map.begin(); property != new_property_map.end(); ++property) {
            if (cancellation.stop_requested()) {
                throw Cancelled{};
            }
            if (old_property_map.contains(property.key())) {
                continue;
            }
            const bool newly_required =
                new_required.contains(property.key()) && !old_required.contains(property.key());
            if (!request || !newly_required) {
                append_change(
                    report, OpenApiChangeKind::breaking_schema_change, OpenApiChangeSeverity::non_breaking,
                    std::string(location) + "/properties/" + pointer_escape(property.key()),
                    request ? "An optional request field was added." : "A response schema field was added.");
            }
        }
        for (const auto& required : new_required) {
            if (old_required.contains(required)) {
                continue;
            }
            if (!new_property_map.contains(required)) {
                append_change(report, OpenApiChangeKind::new_required_field, OpenApiChangeSeverity::breaking,
                              std::string(location) + "/required/" + pointer_escape(required),
                              "A new required field has no matching declared property.");
            } else if (request) {
                append_change(report, OpenApiChangeKind::new_required_field, OpenApiChangeSeverity::breaking,
                              std::string(location) + "/properties/" + pointer_escape(required),
                              old_property_map.contains(required)
                                  ? "A previously optional request field is now required."
                                  : "A new request field is required.");
            }
        }
    }

    const auto old_items = previous.find("items");
    const auto new_items = current.find("items");
    if (old_items != previous.end() || new_items != current.end()) {
        const Json empty_schema = Json::object();
        const auto& old_item_schema = old_items == previous.end() ? empty_schema : *old_items;
        const auto& new_item_schema = new_items == current.end() ? empty_schema : *new_items;
        compare_schema(old_item_schema, new_item_schema, std::string(location) + "/items", request, report,
                       depth + 1U, cancellation);
    }

    const auto old_enum_value = previous.find("enum");
    const auto new_enum_value = current.find("enum");
    if ((old_enum_value != previous.end() && old_enum_value->is_array()) ||
        (new_enum_value != current.end() && new_enum_value->is_array())) {
        const auto old_enum = json_value_set(old_enum_value != previous.end() ? &*old_enum_value : nullptr);
        const auto new_enum = json_value_set(new_enum_value != current.end() ? &*new_enum_value : nullptr);
        if (old_enum != new_enum) {
            const bool narrowed = old_enum_value != previous.end() && old_enum_value->is_array() &&
                                  new_enum_value != current.end() && new_enum_value->is_array() &&
                                  std::any_of(old_enum.begin(), old_enum.end(),
                                              [&](const auto& value) { return !new_enum.contains(value); });
            const bool introduced = old_enum_value == previous.end() && new_enum_value != current.end() &&
                                    new_enum_value->is_array();
            const auto severity = narrowed || introduced ? OpenApiChangeSeverity::breaking
                                                         : OpenApiChangeSeverity::non_breaking;
            append_change(report, OpenApiChangeKind::breaking_schema_change, severity,
                          std::string(location) + "/enum",
                          severity == OpenApiChangeSeverity::breaking
                              ? (request ? "A request schema enum was narrowed or introduced."
                                         : "A response schema enum was narrowed or introduced.")
                              : "A schema enum was expanded or removed.");
        }
    }

    for (const auto keyword : {"minimum", "exclusiveMinimum", "maximum", "exclusiveMaximum", "minLength",
                               "maxLength", "minItems", "maxItems", "minProperties", "maxProperties"}) {
        const auto old_bound = previous.find(keyword);
        const auto new_bound = current.find(keyword);
        if (old_bound == previous.end() && new_bound == current.end()) {
            continue;
        }
        if ((old_bound != previous.end() && !old_bound->is_number()) ||
            (new_bound != current.end() && !new_bound->is_number()) ||
            (old_bound != previous.end() && new_bound != current.end() && *old_bound == *new_bound)) {
            continue;
        }
        if (old_bound == previous.end() || new_bound == current.end()) {
            const bool is_minimum =
                keyword == std::string_view("minimum") || keyword == std::string_view("exclusiveMinimum") ||
                keyword == std::string_view("minLength") || keyword == std::string_view("minItems") ||
                keyword == std::string_view("minProperties");
            const bool became_restrictive = new_bound != current.end() ? is_minimum : !is_minimum;
            append_change(report, OpenApiChangeKind::breaking_schema_change,
                          became_restrictive ? OpenApiChangeSeverity::breaking
                                             : OpenApiChangeSeverity::non_breaking,
                          std::string(location) + "/" + keyword,
                          became_restrictive ? "A schema bound was added and restricts valid values."
                                             : "A schema bound was removed and permits more values.");
            continue;
        }
        bool more_restrictive = false;
        if (keyword == std::string_view("minimum") || keyword == std::string_view("exclusiveMinimum") ||
            keyword == std::string_view("minLength") || keyword == std::string_view("minItems") ||
            keyword == std::string_view("minProperties")) {
            more_restrictive = *new_bound > *old_bound;
        } else {
            more_restrictive = *new_bound < *old_bound;
        }
        append_change(report, OpenApiChangeKind::breaking_schema_change,
                      more_restrictive ? OpenApiChangeSeverity::breaking
                                       : OpenApiChangeSeverity::non_breaking,
                      std::string(location) + "/" + keyword,
                      more_restrictive ? "A schema bound became more restrictive."
                                       : "A schema bound became less restrictive.");
    }

    const auto old_additional = previous.find("additionalProperties");
    const auto new_additional = current.find("additionalProperties");
    if (old_additional != previous.end() && new_additional != current.end() &&
        *old_additional != *new_additional) {
        if (old_additional->is_boolean() && new_additional->is_boolean()) {
            const bool restricted = old_additional->get<bool>() && !new_additional->get<bool>();
            append_change(report, OpenApiChangeKind::breaking_schema_change,
                          restricted ? OpenApiChangeSeverity::breaking : OpenApiChangeSeverity::non_breaking,
                          std::string(location) + "/additionalProperties",
                          restricted ? "Additional schema properties are no longer allowed."
                                     : "Additional schema properties are now allowed.");
        } else {
            compare_schema(*old_additional, *new_additional, std::string(location) + "/additionalProperties",
                           request, report, depth + 1U, cancellation);
        }
    } else if ((old_additional == previous.end()) != (new_additional == current.end())) {
        // OpenAPI/JSON Schema allows additional properties by default. An explicit false value
        // changes that default and is a breaking tightening of the accepted/returned shape.
        const auto& present = old_additional == previous.end() ? *new_additional : *old_additional;
        if (present.is_boolean() && !present.get<bool>()) {
            append_change(report, OpenApiChangeKind::breaking_schema_change,
                          old_additional == previous.end() ? OpenApiChangeSeverity::breaking
                                                           : OpenApiChangeSeverity::non_breaking,
                          std::string(location) + "/additionalProperties",
                          "The default additional-properties behavior changed.");
        }
    }

    for (const auto keyword : {"pattern", "const", "nullable", "allOf", "anyOf", "oneOf", "not"}) {
        const auto old_constraint = previous.find(keyword);
        const auto new_constraint = current.find(keyword);
        if (old_constraint == previous.end() && new_constraint == current.end()) {
            continue;
        }
        if (old_constraint != previous.end() && new_constraint != current.end() &&
            *old_constraint == *new_constraint) {
            continue;
        }
        const bool was_present = old_constraint != previous.end();
        const bool now_present = new_constraint != current.end();
        const auto severity = keyword == std::string_view("nullable") && was_present && now_present &&
                                      old_constraint->is_boolean() && new_constraint->is_boolean() &&
                                      !old_constraint->get<bool>() && new_constraint->get<bool>()
                                  ? OpenApiChangeSeverity::non_breaking
                                  : OpenApiChangeSeverity::breaking;
        append_change(report, OpenApiChangeKind::breaking_schema_change, severity,
                      std::string(location) + "/" + keyword,
                      severity == OpenApiChangeSeverity::breaking ? "A schema constraint changed."
                                                                  : "A schema constraint was relaxed.");
    }
}

[[nodiscard]] std::string parameter_identity(const Json& parameter, std::size_t fallback_index) {
    if (!parameter.is_object()) {
        return "#" + std::to_string(fallback_index);
    }
    const auto ref = parameter.find("$ref");
    if (ref != parameter.end() && ref->is_string()) {
        return "ref:" + ref->get<std::string>();
    }
    const auto name = parameter.find("name");
    const auto in = parameter.find("in");
    if (name != parameter.end() && name->is_string() && in != parameter.end() && in->is_string()) {
        return in->get<std::string>() + ":" + name->get<std::string>();
    }
    return "#" + std::to_string(fallback_index);
}

[[nodiscard]] std::map<std::string, Json, std::less<>> parameter_map(const Json& path_item,
                                                                     const Json& operation) {
    std::map<std::string, Json, std::less<>> result;
    const auto add_parameters = [&](const Json& source) {
        const auto parameters = source.find("parameters");
        if (parameters == source.end() || !parameters->is_array()) {
            return;
        }
        std::size_t index = 0U;
        for (const auto& parameter : *parameters) {
            result[parameter_identity(parameter, index++)] = parameter;
        }
    };
    add_parameters(path_item);
    add_parameters(operation);
    return result;
}

void compare_parameters(const Json& previous_path_item, const Json& previous_operation,
                        const Json& current_path_item, const Json& current_operation,
                        std::string_view location, OpenApiContractDiffReport& report) {
    const auto old_parameters = parameter_map(previous_path_item, previous_operation);
    const auto new_parameters = parameter_map(current_path_item, current_operation);
    for (const auto& [identity, parameter] : old_parameters) {
        const auto found = new_parameters.find(identity);
        if (found == new_parameters.end()) {
            const auto severity = json_bool(parameter, "required") ? OpenApiChangeSeverity::breaking
                                                                   : OpenApiChangeSeverity::non_breaking;
            append_change(report, OpenApiChangeKind::parameter_changed, severity,
                          std::string(location) + "/parameters/" + pointer_escape(identity),
                          "A previously declared operation parameter was removed.");
        } else if (parameter != found->second) {
            const bool old_required = json_bool(parameter, "required");
            const bool new_required = json_bool(found->second, "required");
            auto old_without_required = parameter;
            auto new_without_required = found->second;
            if (old_without_required.is_object()) {
                old_without_required.erase("required");
            }
            if (new_without_required.is_object()) {
                new_without_required.erase("required");
            }
            const auto severity =
                old_without_required == new_without_required && old_required && !new_required
                    ? OpenApiChangeSeverity::non_breaking
                    : OpenApiChangeSeverity::breaking;
            append_change(report, OpenApiChangeKind::parameter_changed, severity,
                          std::string(location) + "/parameters/" + pointer_escape(identity),
                          "An operation parameter contract changed.");
        }
    }
    for (const auto& [identity, parameter] : new_parameters) {
        if (!old_parameters.contains(identity)) {
            const auto severity = json_bool(parameter, "required") ? OpenApiChangeSeverity::breaking
                                                                   : OpenApiChangeSeverity::non_breaking;
            append_change(report, OpenApiChangeKind::parameter_changed, severity,
                          std::string(location) + "/parameters/" + pointer_escape(identity),
                          json_bool(parameter, "required") ? "A new required operation parameter was added."
                                                           : "An optional operation parameter was added.");
        }
    }
}

void compare_request_body(const Json& previous, const Json& current, std::string_view location,
                          OpenApiContractDiffReport& report, std::stop_token cancellation) {
    const auto old_body = previous.find("requestBody");
    const auto new_body = current.find("requestBody");
    if (old_body == previous.end() && new_body == current.end()) {
        return;
    }
    if (old_body == previous.end() || new_body == current.end()) {
        const bool newly_required =
            old_body == previous.end() && new_body != current.end() && json_bool(*new_body, "required");
        const bool removed_body = old_body != previous.end() && new_body == current.end();
        append_change(report, OpenApiChangeKind::breaking_schema_change,
                      newly_required || removed_body ? OpenApiChangeSeverity::breaking
                                                     : OpenApiChangeSeverity::non_breaking,
                      std::string(location) + "/requestBody",
                      newly_required ? "A required request body was added."
                      : removed_body ? "A previously declared request body was removed."
                                     : "The request body declaration changed.");
        return;
    }
    if (json_bool(*old_body, "required") != json_bool(*new_body, "required") &&
        json_bool(*new_body, "required")) {
        append_change(report, OpenApiChangeKind::breaking_schema_change, OpenApiChangeSeverity::breaking,
                      std::string(location) + "/requestBody/required", "The request body is now required.");
    }
    const auto old_content = old_body->find("content");
    const auto new_content = new_body->find("content");
    if (old_content == old_body->end() || new_content == new_body->end() || !old_content->is_object() ||
        !new_content->is_object()) {
        return;
    }
    for (auto media = old_content->begin(); media != old_content->end(); ++media) {
        const auto current_media = new_content->find(media.key());
        if (current_media == new_content->end()) {
            append_change(report, OpenApiChangeKind::breaking_schema_change, OpenApiChangeSeverity::breaking,
                          std::string(location) + "/requestBody/content/" + pointer_escape(media.key()),
                          "A request media type was removed.");
            continue;
        }
        const auto old_schema = media.value().find("schema");
        const auto new_schema = current_media->find("schema");
        if (old_schema != media.value().end() || new_schema != current_media->end()) {
            const Json empty_schema = Json::object();
            const auto& old_value = old_schema == media.value().end() ? empty_schema : *old_schema;
            const auto& new_value = new_schema == current_media->end() ? empty_schema : *new_schema;
            compare_schema(old_value, new_value,
                           std::string(location) + "/requestBody/content/" + pointer_escape(media.key()) +
                               "/schema",
                           true, report, 0U, cancellation);
        }
    }
    for (auto media = new_content->begin(); media != new_content->end(); ++media) {
        if (!old_content->contains(media.key())) {
            append_change(report, OpenApiChangeKind::breaking_schema_change,
                          OpenApiChangeSeverity::non_breaking,
                          std::string(location) + "/requestBody/content/" + pointer_escape(media.key()),
                          "A request media type was added.");
        }
    }
}

void compare_responses(const Json& previous, const Json& current, std::string_view location,
                       OpenApiContractDiffReport& report, std::stop_token cancellation) {
    const auto old_responses = previous.find("responses");
    const auto new_responses = current.find("responses");
    if (old_responses == previous.end() || new_responses == current.end() || !old_responses->is_object() ||
        !new_responses->is_object()) {
        return;
    }
    for (auto response = old_responses->begin(); response != old_responses->end(); ++response) {
        const auto new_response = new_responses->find(response.key());
        if (new_response == new_responses->end()) {
            append_change(report, OpenApiChangeKind::breaking_schema_change, OpenApiChangeSeverity::breaking,
                          std::string(location) + "/responses/" + pointer_escape(response.key()),
                          "A previously declared response was removed.");
            continue;
        }
        const auto old_content = response.value().find("content");
        const auto new_content = new_response->find("content");
        if (old_content == response.value().end() || new_content == new_response->end() ||
            !old_content->is_object() || !new_content->is_object()) {
            continue;
        }
        for (auto media = old_content->begin(); media != old_content->end(); ++media) {
            const auto new_media = new_content->find(media.key());
            if (new_media == new_content->end()) {
                append_change(report, OpenApiChangeKind::response_type_changed,
                              OpenApiChangeSeverity::breaking,
                              std::string(location) + "/responses/" + pointer_escape(response.key()) +
                                  "/content/" + pointer_escape(media.key()),
                              "A response media type was removed.");
                continue;
            }
            const auto old_schema = media.value().find("schema");
            const auto new_schema = new_media->find("schema");
            if (old_schema != media.value().end() || new_schema != new_media->end()) {
                const Json empty_schema = Json::object();
                const auto& old_value = old_schema == media.value().end() ? empty_schema : *old_schema;
                const auto& new_value = new_schema == new_media->end() ? empty_schema : *new_schema;
                compare_schema(old_value, new_value,
                               std::string(location) + "/responses/" + pointer_escape(response.key()) +
                                   "/content/" + pointer_escape(media.key()) + "/schema",
                               false, report, 0U, cancellation);
            }
        }
    }
    for (auto response = new_responses->begin(); response != new_responses->end(); ++response) {
        if (!old_responses->contains(response.key())) {
            append_change(report, OpenApiChangeKind::breaking_schema_change,
                          OpenApiChangeSeverity::non_breaking,
                          std::string(location) + "/responses/" + pointer_escape(response.key()),
                          "A response status was added.");
        }
    }
}

[[nodiscard]] std::set<std::string> security_requirement_scheme_names(const Json& requirement) {
    std::set<std::string> names;
    if (!requirement.is_array()) {
        return names;
    }
    for (const auto& alternative : requirement) {
        if (!alternative.is_object()) {
            continue;
        }
        for (auto scheme = alternative.begin(); scheme != alternative.end(); ++scheme) {
            names.insert(scheme.key());
        }
    }
    return names;
}

[[nodiscard]] Json canonical_security_requirements(const Json& requirement) {
    if (!requirement.is_array()) {
        return requirement;
    }
    Json alternatives = Json::array();
    for (const auto& alternative : requirement) {
        if (!alternative.is_object()) {
            alternatives.push_back(alternative);
            continue;
        }
        Json normalized = Json::object();
        for (auto scheme = alternative.begin(); scheme != alternative.end(); ++scheme) {
            if (!scheme.value().is_array()) {
                normalized[scheme.key()] = scheme.value();
                continue;
            }
            std::vector<Json> scopes(scheme.value().begin(), scheme.value().end());
            std::sort(scopes.begin(), scopes.end());
            scopes.erase(std::unique(scopes.begin(), scopes.end()), scopes.end());
            normalized[scheme.key()] = scopes;
        }
        alternatives.push_back(std::move(normalized));
    }
    std::sort(alternatives.begin(), alternatives.end());
    alternatives.erase(std::unique(alternatives.begin(), alternatives.end()), alternatives.end());
    return alternatives;
}

[[nodiscard]] Json security_scheme_signature(const Json& document, std::string_view name, bool& exists) {
    exists = false;
    const auto components = document.find("components");
    if (components == document.end() || !components->is_object()) {
        return Json::object();
    }
    const auto schemes = components->find("securitySchemes");
    if (schemes == components->end() || !schemes->is_object()) {
        return Json::object();
    }
    const auto scheme = schemes->find(std::string(name));
    if (scheme == schemes->end()) {
        return Json::object();
    }

    exists = true;
    Json signature = Json::object();
    if (!scheme->is_object()) {
        signature["$invalid_definition"] = *scheme;
        return signature;
    }
    constexpr std::array<std::string_view, 6U> security_fields{"type", "scheme",           "name",
                                                               "in",   "openIdConnectUrl", "flows"};
    for (const auto field : security_fields) {
        const auto value = scheme->find(field);
        if (value != scheme->end()) {
            signature[std::string(field)] = *value;
        }
    }
    return signature;
}

void compare_operation(const Json& previous, const Json& current, const Json& previous_document,
                       const Json& current_document, const Json& previous_path_item,
                       const Json& current_path_item, std::string_view endpoint,
                       OpenApiContractDiffReport& report, std::stop_token cancellation) {
    const auto separator = endpoint.find(' ');
    const auto location = std::string("/paths/") + pointer_escape(endpoint.substr(separator + 1U)) + "/" +
                          std::string(endpoint.substr(0U, separator));
    compare_parameters(previous_path_item, previous, current_path_item, current, location, report);
    compare_request_body(previous, current, location, report, cancellation);
    compare_responses(previous, current, location, report, cancellation);

    const auto old_security = previous.contains("security")            ? &previous.at("security")
                              : previous_document.contains("security") ? &previous_document.at("security")
                                                                       : nullptr;
    const auto new_security = current.contains("security")            ? &current.at("security")
                              : current_document.contains("security") ? &current_document.at("security")
                                                                      : nullptr;
    const Json empty_security = Json::array();
    const auto& old_security_value = old_security == nullptr ? empty_security : *old_security;
    const auto& new_security_value = new_security == nullptr ? empty_security : *new_security;
    if (canonical_security_requirements(old_security_value) !=
        canonical_security_requirements(new_security_value)) {
        append_change(report, OpenApiChangeKind::authentication_changed, OpenApiChangeSeverity::breaking,
                      location + "/security", "The effective authentication requirements changed.");
    }
    auto referenced_schemes = security_requirement_scheme_names(old_security_value);
    const auto current_schemes = security_requirement_scheme_names(new_security_value);
    referenced_schemes.insert(current_schemes.begin(), current_schemes.end());
    for (const auto& scheme_name : referenced_schemes) {
        if (cancellation.stop_requested()) {
            throw Cancelled{};
        }
        bool old_scheme_exists = false;
        bool new_scheme_exists = false;
        const auto old_scheme = security_scheme_signature(previous_document, scheme_name, old_scheme_exists);
        const auto new_scheme = security_scheme_signature(current_document, scheme_name, new_scheme_exists);
        if (old_scheme_exists != new_scheme_exists || old_scheme != new_scheme) {
            append_change(report, OpenApiChangeKind::authentication_changed, OpenApiChangeSeverity::breaking,
                          location + "/securitySchemes/" + pointer_escape(scheme_name),
                          "A referenced authentication scheme definition changed.");
        }
    }
    if (!json_bool(previous, "deprecated") && json_bool(current, "deprecated")) {
        append_change(report, OpenApiChangeKind::operation_deprecated, OpenApiChangeSeverity::informational,
                      location + "/deprecated", "The operation is now marked deprecated.");
    }
}

} // namespace

OperationResult<OpenApiContractDiffReport> diff_openapi_contracts(std::string_view previous_document,
                                                                  std::string_view current_document,
                                                                  std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "OpenAPI diff was cancelled."};
    }
    auto previous_result = parse_contract(previous_document, cancellation);
    if (const auto* error = std::get_if<OperationError>(&previous_result)) {
        return *error;
    }
    auto current_result = parse_contract(current_document, cancellation);
    if (const auto* error = std::get_if<OperationError>(&current_result)) {
        return *error;
    }
    auto previous = std::get<ParsedContract>(std::move(previous_result));
    auto current = std::get<ParsedContract>(std::move(current_result));
    auto previous_endpoints = collect_endpoints(previous.document, cancellation);
    if (const auto* error = std::get_if<OperationError>(&previous_endpoints)) {
        return *error;
    }
    auto current_endpoints = collect_endpoints(current.document, cancellation);
    if (const auto* error = std::get_if<OperationError>(&current_endpoints)) {
        return *error;
    }

    auto old_map = std::get<EndpointMap>(std::move(previous_endpoints));
    auto new_map = std::get<EndpointMap>(std::move(current_endpoints));
    OpenApiContractDiffReport report;
    report.previous_format = previous.format;
    report.current_format = current.format;
    report.previous_version = previous.version;
    report.current_version = current.version;
    report.previous_endpoint_count = old_map.size();
    report.current_endpoint_count = new_map.size();
    try {
        for (const auto& [endpoint, operation] : old_map) {
            if (cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "OpenAPI diff was cancelled."};
            }
            const auto found = new_map.find(endpoint);
            if (found == new_map.end()) {
                append_change(report, OpenApiChangeKind::endpoint_removed, OpenApiChangeSeverity::breaking,
                              endpoint, "An operation endpoint was removed.");
            } else {
                const auto separator = endpoint.find(' ');
                const auto path_name = endpoint.substr(separator + 1U);
                const auto& old_paths = previous.document.at("paths");
                const auto& new_paths = current.document.at("paths");
                compare_operation(operation, found->second, previous.document, current.document,
                                  old_paths.at(std::string(path_name)), new_paths.at(std::string(path_name)),
                                  endpoint, report, cancellation);
            }
        }
        for (const auto& [endpoint, operation] : new_map) {
            (void)operation;
            if (!old_map.contains(endpoint)) {
                append_change(report, OpenApiChangeKind::endpoint_added, OpenApiChangeSeverity::non_breaking,
                              endpoint, "An operation endpoint was added.");
            }
        }
    } catch (const Cancelled&) {
        return OperationError{OperationErrorCode::cancelled, "OpenAPI diff was cancelled."};
    } catch (const ResourceLimit&) {
        return invalid_input("OpenAPI schema comparison exceeded its depth or node limit.");
    }
    if (previous.document.at("openapi") != current.document.at("openapi")) {
        append_change(report, OpenApiChangeKind::specification_version_changed,
                      OpenApiChangeSeverity::informational, "/openapi",
                      "The OpenAPI specification version changed.");
    }
    std::stable_sort(report.changes.begin(), report.changes.end(), [](const auto& left, const auto& right) {
        if (left.location != right.location) {
            return left.location < right.location;
        }
        if (left.kind != right.kind) {
            return left.kind < right.kind;
        }
        return left.severity < right.severity;
    });
    return report;
}

std::string_view to_string(OpenApiChangeKind kind) noexcept {
    switch (kind) {
    case OpenApiChangeKind::endpoint_added:
        return "endpoint_added";
    case OpenApiChangeKind::endpoint_removed:
        return "endpoint_removed";
    case OpenApiChangeKind::parameter_changed:
        return "parameter_changed";
    case OpenApiChangeKind::breaking_schema_change:
        return "breaking_schema_change";
    case OpenApiChangeKind::response_type_changed:
        return "response_type_changed";
    case OpenApiChangeKind::new_required_field:
        return "new_required_field";
    case OpenApiChangeKind::authentication_changed:
        return "authentication_changed";
    case OpenApiChangeKind::operation_deprecated:
        return "operation_deprecated";
    case OpenApiChangeKind::specification_version_changed:
        return "specification_version_changed";
    }
    return "unknown";
}

std::string_view to_string(OpenApiChangeSeverity severity) noexcept {
    switch (severity) {
    case OpenApiChangeSeverity::breaking:
        return "breaking";
    case OpenApiChangeSeverity::non_breaking:
        return "non_breaking";
    case OpenApiChangeSeverity::informational:
        return "informational";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
