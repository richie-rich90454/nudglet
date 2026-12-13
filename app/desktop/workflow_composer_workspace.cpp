// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#endif

#include "workflow_composer_workspace.h"

#include "../workflow_composer_adapters.h"

#include "nudglet/platform/private_temporary_workspace.h"
#include "nudglet/platform/process.h"
#include "nudglet/platform/user_directories.h"
#include "nudglet/utility/utf8.h"
#include "nudglet/workflows/workflow_composer.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Scroll.H>
#include <FL/Fl_Tabs.H>
#include <FL/fl_ask.H>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace workflow = nudglet::workflows;
using Json = nlohmann::json;
using Adapter = nudglet::workflow_adapters::Definition;
using workflow::WorkflowBinding;
using workflow::WorkflowDefinition;
using workflow::WorkflowOperationDefinition;
using workflow::WorkflowValue;
using workflow::WorkflowValueMap;
using workflow::WorkflowValueReference;
using workflow::WorkflowValueType;

constexpr std::size_t kMaximumDefinitionBytes = 2U << 20U;
constexpr std::size_t kMaximumInputRows = workflow::kWorkflowComposerMaximumInputs;
constexpr std::size_t kMaximumOutputRows = workflow::kWorkflowComposerMaximumOutputs;
constexpr std::size_t kMaximumStepRows = workflow::kWorkflowComposerMaximumSteps;
constexpr double kPollIntervalSeconds = 0.10;

[[nodiscard]] const std::vector<Adapter>& registered_adapters() {
    return nudglet::workflow_adapters::registered_adapters();
}

[[nodiscard]] const std::vector<WorkflowOperationDefinition>& operation_definitions() {
    static const std::vector<WorkflowOperationDefinition> values = [] {
        std::vector<WorkflowOperationDefinition> result;
        result.reserve(registered_adapters().size());
        for (const auto& adapter : registered_adapters())
            result.push_back({std::string(adapter.id), adapter.inputs, adapter.outputs});
        return result;
    }();
    return values;
}

[[nodiscard]] std::string path_utf8(const std::filesystem::path& path) {
    return nudglet::utility::to_utf8(path.u8string());
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    std::u8string native;
    native.reserve(value.size());
    for (const unsigned char byte : value) native.push_back(static_cast<char8_t>(byte));
    return std::filesystem::path(native);
}

[[nodiscard]] std::string_view type_name(WorkflowValueType type) noexcept {
    return workflow::to_string(type);
}

[[nodiscard]] bool has_only_keys(const Json& value, std::initializer_list<std::string_view> allowed) {
    if (!value.is_object()) return false;
    for (auto item = value.begin(); item != value.end(); ++item)
        if (std::find(allowed.begin(), allowed.end(), item.key()) == allowed.end()) return false;
    return true;
}

[[nodiscard]] WorkflowValueType parse_type(std::string_view type) {
    if (type == "text") return WorkflowValueType::text;
    if (type == "number") return WorkflowValueType::number;
    if (type == "boolean") return WorkflowValueType::boolean;
    if (type == "file_path") return WorkflowValueType::file_path;
    throw std::runtime_error("Unsupported workflow value type.");
}

[[nodiscard]] WorkflowValue parse_literal(WorkflowValueType type, std::string_view value) {
    switch (type) {
    case WorkflowValueType::text: return workflow::WorkflowText{std::string(value)};
    case WorkflowValueType::number: {
        double parsed{};
        const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
        if (error != std::errc{} || end != value.data() + value.size() || !std::isfinite(parsed))
            throw std::runtime_error("Enter a finite number for this typed value.");
        return workflow::WorkflowNumber{parsed};
    }
    case WorkflowValueType::boolean:
        if (value == "true") return workflow::WorkflowBoolean{true};
        if (value == "false") return workflow::WorkflowBoolean{false};
        throw std::runtime_error("Boolean values must be true or false.");
    case WorkflowValueType::file_path:
        if (value.empty() || value.size() > workflow::kWorkflowComposerMaximumPathUnits)
            throw std::runtime_error("A file path value is empty or too long.");
        return workflow::WorkflowFilePath{path_from_utf8(value)};
    }
    throw std::runtime_error("Unsupported workflow value type.");
}

[[nodiscard]] std::string value_text(const WorkflowValue& value) {
    if (const auto* item = std::get_if<workflow::WorkflowText>(&value)) return item->value;
    if (const auto* item = std::get_if<workflow::WorkflowNumber>(&value)) return std::to_string(item->value);
    if (const auto* item = std::get_if<workflow::WorkflowBoolean>(&value)) return item->value ? "true" : "false";
    return path_utf8(std::get<workflow::WorkflowFilePath>(value).value);
}

[[nodiscard]] Json value_json(const WorkflowValue& value) {
    if (const auto* item = std::get_if<workflow::WorkflowText>(&value))
        return {{"type", "text"}, {"value", item->value}};
    if (const auto* item = std::get_if<workflow::WorkflowNumber>(&value))
        return {{"type", "number"}, {"value", item->value}};
    if (const auto* item = std::get_if<workflow::WorkflowBoolean>(&value))
        return {{"type", "boolean"}, {"value", item->value}};
    return {{"type", "file_path"},
            {"value", path_utf8(std::get<workflow::WorkflowFilePath>(value).value)}};
}

[[nodiscard]] Json reference_json(const WorkflowValueReference& reference) {
    if (reference.scope == workflow::WorkflowReferenceScope::workflow_input)
        return {{"scope", "workflow_input"}, {"name", reference.name}};
    return {{"scope", "step_output"}, {"name", reference.name}, {"output_name", reference.output_name}};
}

[[nodiscard]] WorkflowValueReference parse_reference(std::string_view text) {
    if (text.starts_with("input:")) {
        const auto name = text.substr(6U);
        if (name.empty()) throw std::runtime_error("Workflow input references use input:<name>.");
        return {workflow::WorkflowReferenceScope::workflow_input, std::string(name), {}};
    }
    if (text.starts_with("step:")) {
        const auto target = text.substr(5U);
        const auto separator = target.find('.');
        if (separator == std::string_view::npos || separator == 0U || separator + 1U == target.size())
            throw std::runtime_error("Step references use step:<step_id>.<output_name>.");
        return {workflow::WorkflowReferenceScope::step_output,
                std::string(target.substr(0U, separator)), std::string(target.substr(separator + 1U))};
    }
    throw std::runtime_error("References use input:<name> or step:<step_id>.<output_name>.");
}

[[nodiscard]] WorkflowBinding parse_binding(std::string_view text) {
    if (text.starts_with("input:") || text.starts_with("step:")) return {parse_reference(text)};
    if (!text.starts_with("literal:"))
        throw std::runtime_error("Bindings use input:<name>, step:<step_id>.<output_name>, or literal:<type>:<value>.");
    const auto type_separator = text.find(':', 8U);
    if (type_separator == std::string_view::npos)
        throw std::runtime_error("Literal bindings use literal:<text|number|boolean|file_path>:<value>.");
    const auto literal_type = parse_type(text.substr(8U, type_separator - 8U));
    return {parse_literal(literal_type, text.substr(type_separator + 1U))};
}

[[nodiscard]] Json binding_json(const WorkflowBinding& binding) {
    if (const auto* literal = std::get_if<WorkflowValue>(&binding.value)) return {{"literal", value_json(*literal)}};
    return {{"reference", reference_json(std::get<WorkflowValueReference>(binding.value))}};
}

[[nodiscard]] WorkflowValue parse_json_value(const Json& value) {
    if (!value.is_object() || !value.contains("type") || !value.contains("value") || value.size() != 2U ||
        !value.at("type").is_string())
        throw std::runtime_error("Typed workflow values need a type and value.");
    const auto type = parse_type(value.at("type").get<std::string>());
    switch (type) {
    case WorkflowValueType::text:
        if (!value.at("value").is_string()) throw std::runtime_error("A text value must be a string.");
        return workflow::WorkflowText{value.at("value").get<std::string>()};
    case WorkflowValueType::number:
        if (!value.at("value").is_number() || !std::isfinite(value.at("value").get<double>()))
            throw std::runtime_error("A numeric value must be finite.");
        return workflow::WorkflowNumber{value.at("value").get<double>()};
    case WorkflowValueType::boolean:
        if (!value.at("value").is_boolean()) throw std::runtime_error("A boolean value must be true or false.");
        return workflow::WorkflowBoolean{value.at("value").get<bool>()};
    case WorkflowValueType::file_path:
        if (!value.at("value").is_string()) throw std::runtime_error("A file_path value must be a string.");
        return workflow::WorkflowFilePath{path_from_utf8(value.at("value").get<std::string>())};
    }
    throw std::runtime_error("Unsupported typed workflow value.");
}

[[nodiscard]] WorkflowValueReference parse_json_reference(const Json& value) {
    if (!value.is_object() || !value.contains("scope") || !value.contains("name") ||
        !value.at("scope").is_string() || !value.at("name").is_string())
        throw std::runtime_error("A workflow reference is malformed.");
    const auto scope = value.at("scope").get<std::string>();
    const auto name = value.at("name").get<std::string>();
    if (scope == "workflow_input") {
        if (value.size() != 2U) throw std::runtime_error("A workflow input reference has unexpected fields.");
        return {workflow::WorkflowReferenceScope::workflow_input, name, {}};
    }
    if (scope == "step_output" && value.contains("output_name") && value.size() == 3U &&
        value.at("output_name").is_string())
        return {workflow::WorkflowReferenceScope::step_output, name,
                value.at("output_name").get<std::string>()};
    throw std::runtime_error("A workflow reference scope is unsupported.");
}

[[nodiscard]] WorkflowBinding parse_json_binding(const Json& value) {
    if (!value.is_object() || value.size() != 1U) throw std::runtime_error("A workflow binding is malformed.");
    if (value.contains("literal")) return {parse_json_value(value.at("literal"))};
    if (value.contains("reference")) return {parse_json_reference(value.at("reference"))};
    throw std::runtime_error("A workflow binding must be a literal or reference.");
}

[[nodiscard]] std::string_view comparison_name(workflow::WorkflowComparisonOperator value) noexcept {
    switch (value) {
    case workflow::WorkflowComparisonOperator::equal: return "equal";
    case workflow::WorkflowComparisonOperator::not_equal: return "not_equal";
    case workflow::WorkflowComparisonOperator::less_than: return "less_than";
    case workflow::WorkflowComparisonOperator::less_than_or_equal: return "less_than_or_equal";
    case workflow::WorkflowComparisonOperator::greater_than: return "greater_than";
    case workflow::WorkflowComparisonOperator::greater_than_or_equal: return "greater_than_or_equal";
    case workflow::WorkflowComparisonOperator::contains: return "contains";
    }
    return "equal";
}

[[nodiscard]] workflow::WorkflowComparisonOperator parse_comparison(std::string_view value) {
    if (value == "not_equal") return workflow::WorkflowComparisonOperator::not_equal;
    if (value == "less_than") return workflow::WorkflowComparisonOperator::less_than;
    if (value == "less_than_or_equal") return workflow::WorkflowComparisonOperator::less_than_or_equal;
    if (value == "greater_than") return workflow::WorkflowComparisonOperator::greater_than;
    if (value == "greater_than_or_equal") return workflow::WorkflowComparisonOperator::greater_than_or_equal;
    if (value == "contains") return workflow::WorkflowComparisonOperator::contains;
    return workflow::WorkflowComparisonOperator::equal;
}

[[nodiscard]] std::string_view validation_name(workflow::WorkflowValidationKind value) noexcept {
    switch (value) {
    case workflow::WorkflowValidationKind::non_empty_text: return "non_empty_text";
    case workflow::WorkflowValidationKind::maximum_text_bytes: return "maximum_text_bytes";
    case workflow::WorkflowValidationKind::number_range: return "number_range";
    case workflow::WorkflowValidationKind::allowed_file_extension: return "allowed_file_extension";
    }
    return "non_empty_text";
}

[[nodiscard]] std::string_view failure_name(workflow::WorkflowFailurePolicy value) noexcept {
    return value == workflow::WorkflowFailurePolicy::continue_independent_steps
        ? "continue_independent_steps" : "stop_workflow";
}

[[nodiscard]] Json definition_json(const WorkflowDefinition& definition, const WorkflowValueMap& defaults) {
    Json inputs = Json::array();
    for (const auto& input : definition.inputs)
        inputs.push_back({{"name", input.name}, {"type", type_name(input.type)}, {"required", input.required}});
    Json outputs = Json::array();
    for (const auto& output : definition.outputs) {
        Json alternatives = Json::array();
        for (const auto& item : output.alternative_sources) alternatives.push_back(reference_json(item));
        outputs.push_back({{"name", output.name}, {"type", type_name(output.type)},
                           {"source", reference_json(output.source)},
                           {"alternative_sources", std::move(alternatives)}, {"required", output.required}});
    }
    Json steps = Json::array();
    for (const auto& step : definition.steps) {
        Json value;
        std::visit([&](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            value = {{"step_id", item.metadata.step_id}, {"on_failure", failure_name(item.metadata.on_failure)}};
            if (item.metadata.guard.has_value())
                value["guard"] = {{"reference", reference_json(item.metadata.guard->reference)},
                                  {"run_when", item.metadata.guard->run_when}};
            if constexpr (std::is_same_v<T, workflow::WorkflowOperationStep>) {
                value["type"] = "operation";
                value["operation_id"] = item.operation_id;
                value["inputs"] = Json::object();
                for (const auto& [name, binding] : item.inputs) value["inputs"][name] = binding_json(binding);
            } else if constexpr (std::is_same_v<T, workflow::WorkflowConditionStep>) {
                value["type"] = "condition";
                value["left"] = binding_json(item.left);
                value["comparison"] = comparison_name(item.comparison);
                if (item.right.has_value()) value["right"] = binding_json(*item.right);
            } else {
                value["type"] = "validation";
                value["value"] = binding_json(item.value);
                Json rule{{"kind", validation_name(item.rule.kind)}};
                if (item.rule.kind == workflow::WorkflowValidationKind::maximum_text_bytes)
                    rule["maximum_text_bytes"] = item.rule.maximum_text_bytes;
                else if (item.rule.kind == workflow::WorkflowValidationKind::number_range) {
                    rule["minimum_number"] = item.rule.minimum_number;
                    rule["maximum_number"] = item.rule.maximum_number;
                } else if (item.rule.kind == workflow::WorkflowValidationKind::allowed_file_extension)
                    rule["allowed_extensions"] = item.rule.allowed_extensions;
                value["rule"] = std::move(rule);
            }
        }, step);
        steps.push_back(std::move(value));
    }
    Json typed_defaults = Json::object();
    for (const auto& [name, item] : defaults) typed_defaults[name] = value_json(item);
    return {{"schema_version", 1}, {"workflow_id", definition.workflow_id}, {"name", definition.name},
            {"inputs", std::move(inputs)}, {"outputs", std::move(outputs)},
            {"steps", std::move(steps)}, {"default_inputs", std::move(typed_defaults)}};
}

[[nodiscard]] std::pair<WorkflowDefinition, WorkflowValueMap> parse_definition_json(const Json& value) {
    if (!has_only_keys(value, {"schema_version", "workflow_id", "name", "inputs", "outputs", "steps", "default_inputs"}) ||
        !value.contains("schema_version") || !value.at("schema_version").is_number_integer() ||
        value.at("schema_version").get<int>() != 1 ||
        !value.contains("workflow_id") || !value.at("workflow_id").is_string() ||
        !value.contains("name") || !value.at("name").is_string() ||
        !value.contains("inputs") || !value.at("inputs").is_array() ||
        !value.contains("outputs") || !value.at("outputs").is_array() ||
        !value.contains("steps") || !value.at("steps").is_array())
        throw std::runtime_error("This is not a supported version 1 workflow definition.");
    if (value.at("inputs").size() > workflow::kWorkflowComposerMaximumInputs ||
        value.at("outputs").size() > workflow::kWorkflowComposerMaximumOutputs ||
        value.at("steps").size() > workflow::kWorkflowComposerMaximumSteps)
        throw std::runtime_error("The selected workflow exceeds the configured item limits.");
    WorkflowDefinition definition;
    definition.workflow_id = value.at("workflow_id").get<std::string>();
    definition.name = value.at("name").get<std::string>();
    for (const auto& input : value.at("inputs")) {
        if (!has_only_keys(input, {"name", "type", "required"}) ||
            !input.contains("name") || !input.at("name").is_string() ||
            !input.contains("type") || !input.at("type").is_string())
            throw std::runtime_error("A workflow input definition is malformed.");
        if (input.contains("required") && !input.at("required").is_boolean())
            throw std::runtime_error("Workflow input required must be true or false.");
        definition.inputs.push_back({input.at("name").get<std::string>(),
            parse_type(input.at("type").get<std::string>()), input.value("required", true)});
    }
    for (const auto& output : value.at("outputs")) {
        if (!has_only_keys(output, {"name", "type", "source", "alternative_sources", "required"}) ||
            !output.contains("name") || !output.at("name").is_string() ||
            !output.contains("type") || !output.at("type").is_string() || !output.contains("source"))
            throw std::runtime_error("A workflow output definition is malformed.");
        if (output.contains("required") && !output.at("required").is_boolean())
            throw std::runtime_error("Workflow output required must be true or false.");
        workflow::WorkflowOutputDefinition item{output.at("name").get<std::string>(),
            parse_type(output.at("type").get<std::string>()), parse_json_reference(output.at("source")), {},
            output.value("required", true)};
        if (output.contains("alternative_sources")) {
            if (!output.at("alternative_sources").is_array() || output.at("alternative_sources").size() > 64U)
                throw std::runtime_error("Workflow output fallbacks exceed their configured limit.");
            for (const auto& source : output.at("alternative_sources"))
                item.alternative_sources.push_back(parse_json_reference(source));
        }
        definition.outputs.push_back(std::move(item));
    }
    for (const auto& value_step : value.at("steps")) {
        if (!value_step.is_object() || !value_step.contains("type") || !value_step.at("type").is_string() ||
            !value_step.contains("step_id") || !value_step.at("step_id").is_string())
            throw std::runtime_error("A workflow step is malformed.");
        workflow::WorkflowStepMetadata metadata;
        metadata.step_id = value_step.at("step_id").get<std::string>();
        if (value_step.contains("on_failure") && !value_step.at("on_failure").is_string())
            throw std::runtime_error("A workflow failure policy must be text.");
        const auto failure = value_step.value("on_failure", "stop_workflow");
        if (failure == "continue_independent_steps")
            metadata.on_failure = workflow::WorkflowFailurePolicy::continue_independent_steps;
        else if (failure == "stop_workflow") metadata.on_failure = workflow::WorkflowFailurePolicy::stop_workflow;
        else throw std::runtime_error("A workflow failure policy is unsupported.");
        if (value_step.contains("guard") && !value_step.at("guard").is_null()) {
            const auto& guard = value_step.at("guard");
            if (!has_only_keys(guard, {"reference", "run_when"}) ||
                !guard.contains("reference") || !guard.contains("run_when") ||
                !guard.at("run_when").is_boolean()) throw std::runtime_error("A workflow guard is malformed.");
            metadata.guard = workflow::WorkflowBooleanGuard{parse_json_reference(guard.at("reference")),
                                                            guard.at("run_when").get<bool>()};
        }
        const auto kind = value_step.at("type").get<std::string>();
        if (kind == "operation") {
            if (!has_only_keys(value_step, {"type", "step_id", "operation_id", "inputs", "guard", "on_failure"}))
                throw std::runtime_error("An operation step contains an unsupported property.");
            if (!value_step.contains("operation_id") || !value_step.at("operation_id").is_string() ||
                !value_step.contains("inputs") || !value_step.at("inputs").is_object())
                throw std::runtime_error("An operation step is malformed.");
            workflow::WorkflowOperationStep step{metadata, value_step.at("operation_id").get<std::string>(), {}};
            if (value_step.at("inputs").size() > workflow::kWorkflowComposerMaximumPortsPerOperation)
                throw std::runtime_error("An operation step exceeds its port limit.");
            for (auto iterator = value_step.at("inputs").begin(); iterator != value_step.at("inputs").end(); ++iterator)
                step.inputs.emplace(iterator.key(), parse_json_binding(iterator.value()));
            definition.steps.emplace_back(std::move(step));
        } else if (kind == "condition") {
            if (!has_only_keys(value_step, {"type", "step_id", "left", "comparison", "right", "guard", "on_failure"}))
                throw std::runtime_error("A condition step contains an unsupported property.");
            if (!value_step.contains("left") || !value_step.contains("comparison"))
                throw std::runtime_error("A condition step is malformed.");
            const auto comparison = value_step.at("comparison").get<std::string>();
            if (comparison != "equal" && comparison != "not_equal" && comparison != "less_than" &&
                comparison != "less_than_or_equal" && comparison != "greater_than" &&
                comparison != "greater_than_or_equal" && comparison != "contains")
                throw std::runtime_error("A condition comparison is unsupported.");
            workflow::WorkflowConditionStep step{metadata, parse_json_binding(value_step.at("left")),
                parse_comparison(comparison), std::nullopt};
            if (value_step.contains("right")) step.right = parse_json_binding(value_step.at("right"));
            definition.steps.emplace_back(std::move(step));
        } else if (kind == "validation") {
            if (!has_only_keys(value_step, {"type", "step_id", "value", "rule", "guard", "on_failure"}))
                throw std::runtime_error("A validation step contains an unsupported property.");
            if (!value_step.contains("value") || !value_step.contains("rule") ||
                !value_step.at("rule").is_object() || !value_step.at("rule").contains("kind"))
                throw std::runtime_error("A validation step is malformed.");
            const auto& raw_rule = value_step.at("rule");
            const auto rule_kind = raw_rule.at("kind").get<std::string>();
            workflow::WorkflowValidationRule rule;
            if (rule_kind == "non_empty_text") {
                if (!has_only_keys(raw_rule, {"kind"})) throw std::runtime_error("A text validation rule has unexpected fields.");
                rule.kind = workflow::WorkflowValidationKind::non_empty_text;
            }
            else if (rule_kind == "maximum_text_bytes") {
                if (!has_only_keys(raw_rule, {"kind", "maximum_text_bytes"}))
                    throw std::runtime_error("A maximum text rule has unexpected fields.");
                rule.kind = workflow::WorkflowValidationKind::maximum_text_bytes;
                rule.maximum_text_bytes = raw_rule.value("maximum_text_bytes", std::size_t{});
            } else if (rule_kind == "number_range") {
                if (!has_only_keys(raw_rule, {"kind", "minimum_number", "maximum_number"}))
                    throw std::runtime_error("A number range rule has unexpected fields.");
                rule.kind = workflow::WorkflowValidationKind::number_range;
                rule.minimum_number = raw_rule.value("minimum_number", 0.0);
                rule.maximum_number = raw_rule.value("maximum_number", 0.0);
            } else if (rule_kind == "allowed_file_extension") {
                if (!has_only_keys(raw_rule, {"kind", "allowed_extensions"}))
                    throw std::runtime_error("An extension rule has unexpected fields.");
                rule.kind = workflow::WorkflowValidationKind::allowed_file_extension;
                if (raw_rule.contains("allowed_extensions") && raw_rule.at("allowed_extensions").is_array())
                    for (const auto& extension : raw_rule.at("allowed_extensions")) {
                        if (!extension.is_string()) throw std::runtime_error("An allowed extension must be text.");
                        rule.allowed_extensions.push_back(extension.get<std::string>());
                    }
            } else throw std::runtime_error("A validation rule kind is unsupported.");
            definition.steps.emplace_back(workflow::WorkflowValidationStep{
                metadata, parse_json_binding(value_step.at("value")), std::move(rule)});
        } else throw std::runtime_error("The selected workflow contains an unsupported step kind.");
    }
    WorkflowValueMap defaults;
    if (value.contains("default_inputs")) {
        if (!value.at("default_inputs").is_object() || value.at("default_inputs").size() > kMaximumInputRows)
            throw std::runtime_error("Workflow defaults must be a bounded typed-value object.");
        for (auto iterator = value.at("default_inputs").begin(); iterator != value.at("default_inputs").end(); ++iterator)
            defaults.emplace(iterator.key(), parse_json_value(iterator.value()));
    }
    return {std::move(definition), std::move(defaults)};
}

[[nodiscard]] std::optional<std::string> read_bounded_file(const std::filesystem::path& path) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error || !std::filesystem::is_regular_file(status)) return std::nullopt;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size > kMaximumDefinitionBytes) return std::nullopt;
    std::ifstream stream(path, std::ios::binary);
    if (!stream) return std::nullopt;
    std::string contents(static_cast<std::size_t>(size), '\0');
    if (!contents.empty()) stream.read(contents.data(), static_cast<std::streamsize>(contents.size()));
    if (!stream || stream.peek() != std::char_traits<char>::eof()) return std::nullopt;
    return contents;
}

struct PrivateWorkflowDefinition {
    std::filesystem::path path;
    std::shared_ptr<nudglet::platform::PrivateTemporaryWorkspace> workspace;
};

[[nodiscard]] std::optional<PrivateWorkflowDefinition> write_exclusive_temp(std::string_view contents) {
    auto root = nudglet::platform::ensure_user_application_directory(
        nudglet::platform::ApplicationDirectoryKind::cache);
    const auto* root_path = std::get_if<std::filesystem::path>(&root);
    if (root_path == nullptr) return std::nullopt;
    auto created = nudglet::platform::PrivateTemporaryWorkspace::create(*root_path);
    auto* created_workspace = std::get_if<nudglet::platform::PrivateTemporaryWorkspace>(&created);
    if (created_workspace == nullptr) return std::nullopt;
    std::shared_ptr<nudglet::platform::PrivateTemporaryWorkspace> workspace;
    try {
        workspace = std::make_shared<nudglet::platform::PrivateTemporaryWorkspace>(
            std::move(*created_workspace));
    } catch (const std::exception&) {
        return std::nullopt;
    }
    auto allocated = workspace->allocate_file_path(nudglet::platform::TemporaryArtifactKind::json);
    auto* candidate_path = std::get_if<std::filesystem::path>(&allocated);
    if (candidate_path == nullptr) return std::nullopt;
    const auto candidate = *candidate_path;
#if defined(_WIN32)
    HANDLE file = CreateFileW(candidate.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_WRITE_THROUGH |
                                  FILE_FLAG_OPEN_REPARSE_POINT,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) return std::nullopt;
    std::size_t offset = 0U;
    bool success = true;
    while (offset < contents.size()) {
        const auto remaining = std::min<std::size_t>(contents.size() - offset, 1U << 20U);
        DWORD written{};
        if (!WriteFile(file, contents.data() + offset, static_cast<DWORD>(remaining), &written, nullptr) ||
            written == 0U) {
            success = false;
            break;
        }
        offset += written;
    }
    if (success && !FlushFileBuffers(file)) success = false;
    if (!CloseHandle(file)) success = false;
#else
    const int file = ::open(candidate.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                            S_IRUSR | S_IWUSR);
    if (file < 0) return std::nullopt;
    std::size_t offset = 0U;
    bool success = true;
    while (offset < contents.size()) {
        const auto written = ::write(file, contents.data() + offset, contents.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            success = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (::fsync(file) != 0) success = false;
    if (::close(file) != 0) success = false;
#endif
    if (!success) return std::nullopt;
    return PrivateWorkflowDefinition{candidate, std::move(workspace)};
}

[[nodiscard]] bool write_exclusive_user_file(const std::filesystem::path& path, std::string_view contents,
                                             std::string& message) {
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        message = GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS
            ? "That file already exists. Choose a new name to avoid replacing it."
            : "The workflow file could not be created.";
        return false;
    }
    std::size_t offset = 0U;
    bool success = true;
    while (offset < contents.size()) {
        const auto remaining = std::min<std::size_t>(contents.size() - offset, 1U << 20U);
        DWORD written{};
        if (!WriteFile(file, contents.data() + offset, static_cast<DWORD>(remaining), &written, nullptr) || written == 0U) {
            success = false;
            break;
        }
        offset += written;
    }
    if (!CloseHandle(file)) success = false;
    if (!success) { DeleteFileW(path.c_str()); message = "The workflow file could not be written completely."; }
    return success;
#else
    const int file = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (file < 0) {
        message = errno == EEXIST ? "That file already exists. Choose a new name to avoid replacing it."
                                  : "The workflow file could not be created.";
        return false;
    }
    std::size_t offset = 0U;
    bool success = true;
    while (offset < contents.size()) {
        const auto written = ::write(file, contents.data() + offset, contents.size() - offset);
        if (written <= 0) { success = false; break; }
        offset += static_cast<std::size_t>(written);
    }
    if (::close(file) != 0) success = false;
    if (!success) {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        message = "The workflow file could not be written completely.";
    }
    return success;
#endif
}

[[nodiscard]] std::string reference_help() {
    return "References: input:name or step:step_id.output. Literals: literal:text:value, literal:number:value, literal:boolean:true|false, or literal:file_path:path.";
}

enum class Action {
    add_input, remove_input, add_output, remove_output, add_step, replace_step, remove_step,
    move_step_up, move_step_down, validate, preview, save_definition, load_definition,
    save_template, load_template, list_catalog, save_catalog, load_catalog, remove_catalog,
    run, cancel, previous_page, next_page
};

struct ActionContext { void* owner{}; Action action{}; };

struct RunCompletion {
    std::variant<nudglet::platform::ProcessRunResult, nudglet::OperationError> result;
};

} // namespace

class WorkflowComposerWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) {
        contexts_.reserve(24U);
        build_page();
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) worker_.join();
        clear_temporary_definition();
    }

private:
    void clear_temporary_definition() noexcept {
        temporary_definition_.reset();
        if (temporary_definition_workspace_) {
            (void)temporary_definition_workspace_->cleanup();
            temporary_definition_workspace_.reset();
        }
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_worker();
        Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->handle(context->action);
    }

    static void list_callback(Fl_Widget* widget, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        if (widget == self->inputs_browser_) self->load_selected_input();
        else if (widget == self->outputs_browser_) self->load_selected_output();
        else if (widget == self->steps_browser_) self->load_selected_step();
    }

    void bind(Fl_Widget* widget, Action action) {
        contexts_.push_back({this, action});
        widget->callback(action_callback, &contexts_.back());
    }

    [[nodiscard]] static Fl_Button* button(int x, int y, int width, const char* label) {
        auto* value = new Fl_Button(x, y, width, 28, label);
        value->labelsize(11);
        return value;
    }

    [[nodiscard]] static Fl_Input* input(int x, int y, int width, const char* initial = "") {
        auto* value = new Fl_Input(x, y, width, 26);
        value->value(initial);
        value->textsize(11);
        value->maximum_size(static_cast<int>(workflow::kWorkflowComposerMaximumTextBytes));
        return value;
    }

    [[nodiscard]] static Fl_Choice* choice(int x, int y, int width, std::initializer_list<const char*> items) {
        auto* value = new Fl_Choice(x, y, width, 26);
        for (const auto* item : items) value->add(item);
        value->value(0);
        value->textsize(11);
        return value;
    }

    void caption(int x, int y, int width, const char* label) {
        auto* box = new Fl_Box(x, y, width, 18, label);
        box->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        box->labelsize(10);
        box->labelcolor(fl_rgb_color(78U, 89U, 95U));
    }

    void build_page() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 18;
        const int full = std::max(180, width - 36);

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Workflow Composer");
        page_->begin();
        auto* heading = new Fl_Box(left, y + 4, full, 26, "Workflow Composer — build reusable local workflows");
        heading->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        heading->labelfont(FL_BOLD);
        heading->labelsize(16);
        auto* privacy = new Fl_Box(left, y + 31, full, 38,
            "Definitions and previews stay on this device. Preview never runs operations. Execution uses the registered read-only adapters through the sibling Nudglet CLI. No scripts or shell commands are accepted.");
        privacy->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        privacy->labelsize(11);
        privacy->labelcolor(fl_rgb_color(79U, 91U, 96U));

        auto* scroll = new Fl_Scroll(left, y + 72, full, std::max(160, height - 82));
        scroll->type(Fl_Scroll::VERTICAL);
        scroll->begin();
        const int inner = left + 8;
        const int inner_width = std::max(160, full - 28);
        int row = y + 80;
        caption(inner, row, inner_width, "Workflow identity"); row += 19;
        const int half = (inner_width - 12) / 2;
        workflow_id_ = input(inner, row, half, "local-workflow");
        workflow_name_ = input(inner + half + 12, row, half, "Untitled workflow");
        caption(inner, row - 18, half, "Workflow ID");
        caption(inner + half + 12, row - 18, half, "Name"); row += 34;

        section(inner, row, inner_width, "Typed workflow inputs"); row += 26;
        const int quarter = (inner_width - 24) / 4;
        caption(inner, row - 1, quarter, "Input name"); input_name_ = input(inner, row + 17, quarter);
        caption(inner + quarter + 8, row - 1, quarter, "Type"); input_type_ = choice(inner + quarter + 8, row + 17, quarter,
            {"text", "number", "boolean", "file_path"});
        caption(inner + 2 * (quarter + 8), row - 1, quarter, "Default (blank = none)");
        input_default_ = input(inner + 2 * (quarter + 8), row + 17, quarter);
        input_required_ = new Fl_Check_Button(inner + 3 * (quarter + 8), row + 18, quarter, 24, "Required input");
        input_required_->value(1);
        input_required_->labelsize(11);
        row += 51;
        inputs_browser_ = new Fl_Hold_Browser(inner, row, inner_width - 120, 86);
        inputs_browser_->textsize(10);
        inputs_browser_->callback(list_callback, this);
        add_input_button_ = button(inner + inner_width - 112, row, 112, "Add / replace");
        remove_input_button_ = button(inner + inner_width - 112, row + 30, 112, "Remove selected");
        bind(add_input_button_, Action::add_input); bind(remove_input_button_, Action::remove_input);
        row += 98;

        section(inner, row, inner_width, "Typed workflow outputs"); row += 26;
        caption(inner, row - 1, quarter, "Output name"); output_name_ = input(inner, row + 17, quarter);
        caption(inner + quarter + 8, row - 1, quarter, "Type"); output_type_ = choice(inner + quarter + 8, row + 17, quarter,
            {"text", "number", "boolean", "file_path"});
        caption(inner + 2 * (quarter + 8), row - 1, inner_width - 2 * (quarter + 8) - quarter, "Source reference");
        output_source_ = input(inner + 2 * (quarter + 8), row + 17,
                               inner_width - 2 * (quarter + 8) - quarter);
        output_required_ = new Fl_Check_Button(inner + inner_width - quarter, row + 18, quarter, 24, "Required");
        output_required_->value(1); output_required_->labelsize(11);
        row += 51;
        caption(inner, row - 1, inner_width, "Alternative sources, semicolon separated (optional)");
        output_fallbacks_ = input(inner, row + 17, inner_width);
        row += 47;
        outputs_browser_ = new Fl_Hold_Browser(inner, row, inner_width - 120, 76);
        outputs_browser_->textsize(10); outputs_browser_->callback(list_callback, this);
        add_output_button_ = button(inner + inner_width - 112, row, 112, "Add / replace");
        remove_output_button_ = button(inner + inner_width - 112, row + 30, 112, "Remove selected");
        bind(add_output_button_, Action::add_output); bind(remove_output_button_, Action::remove_output);
        row += 90;

        section(inner, row, inner_width, "Ordered steps"); row += 26;
        const int third = (inner_width - 16) / 3;
        caption(inner, row - 1, third, "Step ID"); step_id_ = input(inner, row + 17, third);
        caption(inner + third + 8, row - 1, third, "Step kind");
        step_kind_ = choice(inner + third + 8, row + 17, third, {"operation", "condition", "validation"});
        caption(inner + 2 * (third + 8), row - 1, third, "Failure policy");
        failure_policy_ = choice(inner + 2 * (third + 8), row + 17, third,
            {"stop_workflow", "continue_independent_steps"});
        row += 50;
        caption(inner, row - 1, inner_width / 2, "Registered operation (operation steps)");
        adapter_choice_ = new Fl_Choice(inner, row + 17, inner_width / 2, 26);
        for (const auto& adapter : registered_adapters()) adapter_choice_->add(std::string(adapter.label).c_str());
        adapter_choice_->value(0); adapter_choice_->textsize(11);
        caption(inner + inner_width / 2 + 8, row - 1, inner_width / 2 - 8, "Operation port bindings, one per line: port = binding");
        operation_bindings_ = new Fl_Multiline_Input(inner + inner_width / 2 + 8, row + 17, inner_width / 2 - 8, 70);
        operation_bindings_->textsize(11); operation_bindings_->value("file = input:path");
        row += 96;
        caption(inner, row - 1, inner_width / 2 - 4, "Condition or validation value binding");
        left_binding_ = input(inner, row + 17, inner_width / 2 - 4);
        caption(inner + inner_width / 2 + 4, row - 1, inner_width / 2 - 4, "Condition comparison");
        comparison_ = choice(inner + inner_width / 2 + 4, row + 17, inner_width / 2 - 4,
            {"equal", "not_equal", "less_than", "less_than_or_equal", "greater_than", "greater_than_or_equal", "contains"});
        row += 50;
        caption(inner, row - 1, inner_width / 2 - 4, "Condition right binding (blank for boolean test)");
        right_binding_ = input(inner, row + 17, inner_width / 2 - 4);
        caption(inner + inner_width / 2 + 4, row - 1, inner_width / 2 - 4, "Validation rule");
        validation_kind_ = choice(inner + inner_width / 2 + 4, row + 17, inner_width / 2 - 4,
            {"non_empty_text", "maximum_text_bytes", "number_range", "allowed_file_extension"});
        row += 50;
        caption(inner, row - 1, inner_width / 2 - 4, "Validation parameter 1 (max bytes / minimum / extensions)");
        validation_parameter_1_ = input(inner, row + 17, inner_width / 2 - 4);
        caption(inner + inner_width / 2 + 4, row - 1, inner_width / 2 - 4, "Validation parameter 2 (maximum number)");
        validation_parameter_2_ = input(inner + inner_width / 2 + 4, row + 17, inner_width / 2 - 4);
        row += 50;
        caption(inner, row - 1, inner_width / 2 - 4, "Optional boolean guard reference");
        guard_reference_ = input(inner, row + 17, inner_width / 2 - 4);
        caption(inner + inner_width / 2 + 4, row - 1, inner_width / 2 - 4, "Run guarded step when");
        guard_when_ = choice(inner + inner_width / 2 + 4, row + 17, inner_width / 2 - 4, {"true", "false"});
        row += 50;
        auto* binding_help = new Fl_Box(inner, row, inner_width, 36, reference_help().c_str());
        binding_help->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); binding_help->labelsize(10);
        binding_help->labelcolor(fl_rgb_color(79U, 91U, 96U));
        row += 40;
        add_step_button_ = button(inner, row, 116, "Add step");
        replace_step_button_ = button(inner + 124, row, 124, "Replace selected");
        remove_step_button_ = button(inner + 256, row, 120, "Remove selected");
        move_step_up_button_ = button(inner + 384, row, 86, "Move up");
        move_step_down_button_ = button(inner + 478, row, 98, "Move down");
        bind(add_step_button_, Action::add_step); bind(replace_step_button_, Action::replace_step);
        bind(remove_step_button_, Action::remove_step); bind(move_step_up_button_, Action::move_step_up);
        bind(move_step_down_button_, Action::move_step_down);
        row += 34;
        steps_browser_ = new Fl_Hold_Browser(inner, row, inner_width, 116);
        steps_browser_->textsize(10); steps_browser_->callback(list_callback, this);
        row += 126;

        section(inner, row, inner_width, "Validate, preview, save as a reusable template, or run"); row += 26;
        const int action_width = (inner_width - 24) / 4;
        validate_button_ = button(inner, row, action_width, "Validate");
        preview_button_ = button(inner + action_width + 8, row, action_width, "Preview");
        save_button_ = button(inner + 2 * (action_width + 8), row, action_width, "Save definition...");
        load_button_ = button(inner + 3 * (action_width + 8), row, action_width, "Load definition...");
        row += 34;
        save_template_button_ = button(inner, row, action_width, "Save template...");
        load_template_button_ = button(inner + action_width + 8, row, action_width, "Load template...");
        run_button_ = button(inner + 2 * (action_width + 8), row, action_width, "Run locally");
        cancel_button_ = button(inner + 3 * (action_width + 8), row, action_width, "Cancel run"); cancel_button_->deactivate();
        bind(validate_button_, Action::validate); bind(preview_button_, Action::preview);
        bind(save_button_, Action::save_definition); bind(load_button_, Action::load_definition);
        bind(save_template_button_, Action::save_template); bind(load_template_button_, Action::load_template);
        bind(run_button_, Action::run); bind(cancel_button_, Action::cancel);
        row += 36;
        list_catalog_button_ = button(inner, row, action_width, "Catalog list");
        save_catalog_button_ = button(inner + action_width + 8, row, action_width, "Catalog save");
        load_catalog_button_ = button(inner + 2 * (action_width + 8), row, action_width, "Catalog load");
        remove_catalog_button_ = button(inner + 3 * (action_width + 8), row, action_width, "Catalog remove");
        bind(list_catalog_button_, Action::list_catalog); bind(save_catalog_button_, Action::save_catalog);
        bind(load_catalog_button_, Action::load_catalog); bind(remove_catalog_button_, Action::remove_catalog);
        row += 36;
        status_ = new Fl_Box(inner, row, inner_width, 34, "Start by defining typed inputs, then add ordered steps.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); status_->labelsize(11);
        row += 38;
        caption(inner, row, inner_width, "Validation, preview, or run report"); row += 20;
        report_ = new Fl_Multiline_Input(inner, row, inner_width, 180);
        report_->readonly(1); report_->textsize(10); report_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        report_->maximum_size(static_cast<int>(8U << 20U));
        row += 188;
        auto* footer = new Fl_Box(inner, row, inner_width, 42,
            "Reusable templates can be exported as version 1 JSON files or stored in the private per-user catalog. Catalog updates are atomic; replacing a matching template asks first. Port map: 061 accepts url; 064 / 067 accept file; 072 accepts left_directory and right_directory; 077 accepts directory; 014 / 018 / 019 / 071 / 085 / 086 / 089 / 096 accept file; 020 accepts file and profile.");
        footer->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); footer->labelsize(10);
        scroll->end();
        page_->end();
        parent_->end();
        scroll->scroll_to(0, 0);
    }

    void section(int x, int y, int width, const char* text) {
        auto* box = new Fl_Box(x, y, width, 22, text);
        box->box(FL_THIN_UP_BOX); box->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        box->labelfont(FL_BOLD); box->labelsize(11);
    }

    void set_status(std::string_view message) {
        const std::string safe(message);
        status_->copy_label(safe.c_str());
        status_->redraw();
    }

    void set_report(std::string text) {
        if (text.size() > (8U << 20U)) text.resize(8U << 20U);
        report_->value(text.c_str());
    }

    [[nodiscard]] std::string input_value(const Fl_Input* field) const {
        const char* value = field == nullptr ? nullptr : field->value();
        return value == nullptr ? std::string{} : std::string(value);
    }

    [[nodiscard]] std::string multi_value(const Fl_Multiline_Input* field) const {
        const char* value = field == nullptr ? nullptr : field->value();
        return value == nullptr ? std::string{} : std::string(value);
    }

    [[nodiscard]] WorkflowValueType selected_type(const Fl_Choice* selected) const {
        switch (selected->value()) {
        case 1: return WorkflowValueType::number;
        case 2: return WorkflowValueType::boolean;
        case 3: return WorkflowValueType::file_path;
        default: return WorkflowValueType::text;
        }
    }

    void refresh_input_browser(int selected = 0) {
        inputs_browser_->clear();
        for (const auto& input : definition_.inputs) {
            std::string line = input.name + " : " + std::string(type_name(input.type)) +
                (input.required ? " (required)" : " (optional)");
            const auto value = defaults_.find(input.name);
            if (value != defaults_.end()) line += " = " + value_text(value->second);
            inputs_browser_->add(line.c_str());
        }
        if (selected > 0 && selected <= inputs_browser_->size()) inputs_browser_->select(selected);
    }

    void refresh_output_browser(int selected = 0) {
        outputs_browser_->clear();
        for (const auto& output : definition_.outputs) {
            std::string line = output.name + " : " + std::string(type_name(output.type)) +
                " <- " + reference_display(output.source) + (output.required ? " (required)" : " (optional)");
            if (!output.alternative_sources.empty()) {
                line += " | fallback ";
                for (std::size_t i = 0U; i < output.alternative_sources.size(); ++i) {
                    if (i != 0U) line += "; ";
                    line += reference_display(output.alternative_sources[i]);
                }
            }
            outputs_browser_->add(line.c_str());
        }
        if (selected > 0 && selected <= outputs_browser_->size()) outputs_browser_->select(selected);
    }

    [[nodiscard]] static std::string reference_display(const WorkflowValueReference& reference) {
        if (reference.scope == workflow::WorkflowReferenceScope::workflow_input) return "input:" + reference.name;
        return "step:" + reference.name + "." + reference.output_name;
    }

    [[nodiscard]] std::string step_summary(const workflow::WorkflowStep& step) const {
        return std::visit([](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            std::string result = item.metadata.step_id + " — ";
            if constexpr (std::is_same_v<T, workflow::WorkflowOperationStep>) result += item.operation_id;
            else if constexpr (std::is_same_v<T, workflow::WorkflowConditionStep>) result += "condition";
            else result += "validation";
            result += " — on failure: "; result += failure_name(item.metadata.on_failure);
            if (item.metadata.guard.has_value()) result += " — guarded";
            return result;
        }, step);
    }

    void refresh_step_browser(int selected = 0) {
        steps_browser_->clear();
        for (const auto& step : definition_.steps) {
            const auto summary = step_summary(step);
            steps_browser_->add(summary.c_str());
        }
        if (selected > 0 && selected <= steps_browser_->size()) steps_browser_->select(selected);
    }

    [[nodiscard]] WorkflowValueMap current_defaults() const { return defaults_; }

    void refresh_identity() {
        workflow_id_->value(definition_.workflow_id.c_str());
        workflow_name_->value(definition_.name.c_str());
    }

    [[nodiscard]] bool sync_identity() {
        definition_.workflow_id = input_value(workflow_id_);
        definition_.name = input_value(workflow_name_);
        return true;
    }

    void add_or_replace_input() {
        const auto name = input_value(input_name_);
        if (name.empty() || name.size() > workflow::kWorkflowComposerMaximumNameBytes) {
            set_status("Input names must contain 1 to 256 bytes."); return;
        }
        const auto type = selected_type(input_type_);
        std::optional<WorkflowValue> default_value;
        const auto raw = input_value(input_default_);
        try { if (!raw.empty()) default_value = parse_literal(type, raw); }
        catch (const std::exception& error) { set_status(error.what()); return; }
        const auto found = std::find_if(definition_.inputs.begin(), definition_.inputs.end(),
            [&](const auto& item) { return item.name == name; });
        if (found == definition_.inputs.end() && definition_.inputs.size() >= kMaximumInputRows) {
            set_status("The workflow input limit has been reached."); return;
        }
        if (found == definition_.inputs.end()) definition_.inputs.push_back({name, type, input_required_->value() != 0});
        else *found = {name, type, input_required_->value() != 0};
        defaults_.erase(name);
        if (default_value.has_value()) defaults_.emplace(name, std::move(*default_value));
        refresh_input_browser(); set_status("Typed input saved in the workflow draft.");
    }

    void load_selected_input() {
        const int selected = inputs_browser_->value();
        if (selected <= 0 || static_cast<std::size_t>(selected) > definition_.inputs.size()) return;
        const auto& item = definition_.inputs[static_cast<std::size_t>(selected - 1)];
        input_name_->value(item.name.c_str());
        input_type_->value(static_cast<int>(item.type));
        input_required_->value(item.required ? 1 : 0);
        const auto value = defaults_.find(item.name);
        input_default_->value(value == defaults_.end() ? "" : value_text(value->second).c_str());
        set_status("Input loaded into the editor. Use Add / replace to apply changes.");
    }

    void remove_selected_input() {
        const int selected = inputs_browser_->value();
        if (selected <= 0 || static_cast<std::size_t>(selected) > definition_.inputs.size()) return;
        const auto name = definition_.inputs[static_cast<std::size_t>(selected - 1)].name;
        definition_.inputs.erase(definition_.inputs.begin() + selected - 1);
        defaults_.erase(name);
        refresh_input_browser(); set_status("Input removed. Validate the workflow to identify references that need updating.");
    }

    void add_or_replace_output() {
        const auto name = input_value(output_name_);
        if (name.empty() || name.size() > workflow::kWorkflowComposerMaximumNameBytes) {
            set_status("Output names must contain 1 to 256 bytes."); return;
        }
        workflow::WorkflowOutputDefinition output{name, selected_type(output_type_),
            parse_reference(input_value(output_source_)), {}, output_required_->value() != 0};
        const auto fallbacks = input_value(output_fallbacks_);
        std::size_t begin = 0U;
        while (begin < fallbacks.size()) {
            const auto end = fallbacks.find(';', begin);
            const auto token = std::string_view(fallbacks).substr(begin, end == std::string::npos ? end : end - begin);
            const auto first = token.find_first_not_of(" \t\r\n");
            const auto last = token.find_last_not_of(" \t\r\n");
            if (first != std::string_view::npos) output.alternative_sources.push_back(parse_reference(token.substr(first, last - first + 1U)));
            if (end == std::string::npos) break;
            begin = end + 1U;
        }
        if (output.alternative_sources.size() > 64U) throw std::runtime_error("A workflow output can have at most 64 fallback references.");
        auto found = std::find_if(definition_.outputs.begin(), definition_.outputs.end(),
            [&](const auto& item) { return item.name == name; });
        if (found == definition_.outputs.end() && definition_.outputs.size() >= kMaximumOutputRows) {
            set_status("The workflow output limit has been reached."); return;
        }
        if (found == definition_.outputs.end()) definition_.outputs.push_back(std::move(output));
        else *found = std::move(output);
        refresh_output_browser(); set_status("Typed output saved in the workflow draft.");
    }

    void load_selected_output() {
        const int selected = outputs_browser_->value();
        if (selected <= 0 || static_cast<std::size_t>(selected) > definition_.outputs.size()) return;
        const auto& item = definition_.outputs[static_cast<std::size_t>(selected - 1)];
        output_name_->value(item.name.c_str()); output_type_->value(static_cast<int>(item.type));
        output_source_->value(reference_display(item.source).c_str());
        std::string fallback;
        for (const auto& source : item.alternative_sources) {
            if (!fallback.empty()) fallback += "; ";
            fallback += reference_display(source);
        }
        output_fallbacks_->value(fallback.c_str()); output_required_->value(item.required ? 1 : 0);
        set_status("Output loaded into the editor. Use Add / replace to apply changes.");
    }

    void remove_selected_output() {
        const int selected = outputs_browser_->value();
        if (selected <= 0 || static_cast<std::size_t>(selected) > definition_.outputs.size()) return;
        definition_.outputs.erase(definition_.outputs.begin() + selected - 1);
        refresh_output_browser(); set_status("Output removed from the workflow draft.");
    }

    [[nodiscard]] workflow::WorkflowStepMetadata make_metadata() const {
        workflow::WorkflowStepMetadata metadata;
        metadata.step_id = input_value(step_id_);
        metadata.on_failure = failure_policy_->value() == 1
            ? workflow::WorkflowFailurePolicy::continue_independent_steps
            : workflow::WorkflowFailurePolicy::stop_workflow;
        const auto guard = input_value(guard_reference_);
        if (!guard.empty()) metadata.guard = workflow::WorkflowBooleanGuard{
            parse_reference(guard), guard_when_->value() == 0};
        return metadata;
    }

    [[nodiscard]] workflow::WorkflowValidationRule make_validation_rule() const {
        workflow::WorkflowValidationRule rule;
        switch (validation_kind_->value()) {
        case 1: {
            rule.kind = workflow::WorkflowValidationKind::maximum_text_bytes;
            const auto raw = input_value(validation_parameter_1_);
            const auto [end, error] = std::from_chars(raw.data(), raw.data() + raw.size(), rule.maximum_text_bytes);
            if (error != std::errc{} || end != raw.data() + raw.size() || rule.maximum_text_bytes == 0U)
                throw std::runtime_error("Maximum text bytes must be a positive whole number.");
            break;
        }
        case 2: {
            rule.kind = workflow::WorkflowValidationKind::number_range;
            const auto first = input_value(validation_parameter_1_);
            const auto second = input_value(validation_parameter_2_);
            auto [end1, error1] = std::from_chars(first.data(), first.data() + first.size(), rule.minimum_number);
            auto [end2, error2] = std::from_chars(second.data(), second.data() + second.size(), rule.maximum_number);
            if (error1 != std::errc{} || end1 != first.data() + first.size() ||
                error2 != std::errc{} || end2 != second.data() + second.size() ||
                !std::isfinite(rule.minimum_number) || !std::isfinite(rule.maximum_number))
                throw std::runtime_error("Enter finite minimum and maximum numeric limits.");
            break;
        }
        case 3: {
            rule.kind = workflow::WorkflowValidationKind::allowed_file_extension;
            const auto raw = input_value(validation_parameter_1_);
            std::size_t begin = 0U;
            while (begin < raw.size()) {
                const auto end = raw.find(',', begin);
                auto value = raw.substr(begin, end == std::string::npos ? end : end - begin);
                const auto first = value.find_first_not_of(" \t\r\n");
                const auto last = value.find_last_not_of(" \t\r\n");
                if (first != std::string::npos) rule.allowed_extensions.push_back(value.substr(first, last - first + 1U));
                if (end == std::string::npos) break;
                begin = end + 1U;
            }
            if (rule.allowed_extensions.empty() || rule.allowed_extensions.size() > 64U)
                throw std::runtime_error("Enter 1 to 64 comma-separated allowed file extensions.");
            break;
        }
        default: rule.kind = workflow::WorkflowValidationKind::non_empty_text; break;
        }
        return rule;
    }

    [[nodiscard]] workflow::WorkflowStep make_step() const {
        auto metadata = make_metadata();
        if (step_kind_->value() == 0) {
            const auto adapter_index = std::clamp(adapter_choice_->value(), 0,
                static_cast<int>(registered_adapters().size()) - 1);
            const auto& adapter = registered_adapters()[static_cast<std::size_t>(adapter_index)];
            workflow::WorkflowOperationStep operation{metadata, std::string(adapter.id), {}};
            const auto text = multi_value(operation_bindings_);
            std::size_t begin = 0U;
            while (begin < text.size()) {
                const auto end = text.find('\n', begin);
                auto row = std::string_view(text).substr(begin, end == std::string::npos ? end : end - begin);
                const auto first = row.find_first_not_of(" \t\r");
                const auto last = row.find_last_not_of(" \t\r");
                if (first != std::string_view::npos) {
                    row = row.substr(first, last - first + 1U);
                    const auto equal = row.find('=');
                    if (equal == std::string_view::npos) throw std::runtime_error("Each operation binding uses port = binding.");
                    const auto port_first = row.find_first_not_of(" \t");
                    const auto port_last = row.find_last_not_of(" \t", equal - 1U);
                    const auto port = std::string(row.substr(port_first, port_last - port_first + 1U));
                    const auto binding_first = row.find_first_not_of(" \t", equal + 1U);
                    if (binding_first == std::string_view::npos) throw std::runtime_error("An operation binding has no value.");
                    const auto binding = parse_binding(row.substr(binding_first));
                    if (!operation.inputs.emplace(port, binding).second)
                        throw std::runtime_error("An operation input port was bound more than once.");
                }
                if (end == std::string::npos) break;
                begin = end + 1U;
            }
            return operation;
        }
        if (step_kind_->value() == 1) {
            const auto right = input_value(right_binding_);
            std::optional<WorkflowBinding> right_value;
            if (!right.empty()) right_value = parse_binding(right);
            static constexpr std::array<std::string_view, 7U> comparisons{
                "equal", "not_equal", "less_than", "less_than_or_equal", "greater_than",
                "greater_than_or_equal", "contains"};
            const int index = std::clamp(comparison_->value(), 0, 6);
            return workflow::WorkflowConditionStep{metadata, parse_binding(input_value(left_binding_)),
                parse_comparison(comparisons[static_cast<std::size_t>(index)]), std::move(right_value)};
        }
        return workflow::WorkflowValidationStep{metadata, parse_binding(input_value(left_binding_)), make_validation_rule()};
    }

    void load_selected_step() {
        const int selected = steps_browser_->value();
        if (selected <= 0 || static_cast<std::size_t>(selected) > definition_.steps.size()) return;
        const auto& step = definition_.steps[static_cast<std::size_t>(selected - 1)];
        std::visit([&](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            step_id_->value(item.metadata.step_id.c_str());
            failure_policy_->value(item.metadata.on_failure == workflow::WorkflowFailurePolicy::continue_independent_steps ? 1 : 0);
            guard_reference_->value(item.metadata.guard ? reference_display(item.metadata.guard->reference).c_str() : "");
            guard_when_->value(item.metadata.guard && !item.metadata.guard->run_when ? 1 : 0);
            if constexpr (std::is_same_v<T, workflow::WorkflowOperationStep>) {
                step_kind_->value(0);
                const auto adapter = std::find_if(registered_adapters().begin(), registered_adapters().end(),
                    [&](const auto& value) { return value.id == item.operation_id; });
                if (adapter != registered_adapters().end())
                    adapter_choice_->value(static_cast<int>(std::distance(registered_adapters().begin(), adapter)));
                std::string bindings;
                for (const auto& [name, binding] : item.inputs) {
                    bindings += name + " = " + binding_display(binding) + "\n";
                }
                operation_bindings_->value(bindings.c_str());
            } else if constexpr (std::is_same_v<T, workflow::WorkflowConditionStep>) {
                step_kind_->value(1); left_binding_->value(binding_display(item.left).c_str());
                right_binding_->value(item.right ? binding_display(*item.right).c_str() : "");
                static constexpr std::array<std::string_view, 7U> comparisons{
                    "equal", "not_equal", "less_than", "less_than_or_equal", "greater_than",
                    "greater_than_or_equal", "contains"};
                const auto comparison = std::find(comparisons.begin(), comparisons.end(), comparison_name(item.comparison));
                comparison_->value(static_cast<int>(std::distance(comparisons.begin(), comparison)));
            } else {
                step_kind_->value(2); left_binding_->value(binding_display(item.value).c_str());
                validation_kind_->value(static_cast<int>(item.rule.kind));
                if (item.rule.kind == workflow::WorkflowValidationKind::maximum_text_bytes)
                    validation_parameter_1_->value(std::to_string(item.rule.maximum_text_bytes).c_str());
                else if (item.rule.kind == workflow::WorkflowValidationKind::number_range) {
                    validation_parameter_1_->value(std::to_string(item.rule.minimum_number).c_str());
                    validation_parameter_2_->value(std::to_string(item.rule.maximum_number).c_str());
                } else if (item.rule.kind == workflow::WorkflowValidationKind::allowed_file_extension) {
                    std::string extensions;
                    for (const auto& extension : item.rule.allowed_extensions) {
                        if (!extensions.empty()) extensions += ", "; extensions += extension;
                    }
                    validation_parameter_1_->value(extensions.c_str());
                }
            }
        }, step);
        set_status("Step loaded into the editor. Replace selected to apply changes.");
    }

    [[nodiscard]] static std::string binding_display(const WorkflowBinding& binding) {
        if (const auto* reference = std::get_if<WorkflowValueReference>(&binding.value))
            return reference_display(*reference);
        const auto& literal = std::get<WorkflowValue>(binding.value);
        return "literal:" + std::string(type_name(workflow::workflow_value_type(literal))) + ":" + value_text(literal);
    }

    void add_or_replace_step(bool replace) {
        auto step = make_step();
        if (definition_.steps.size() >= kMaximumStepRows && !replace) {
            set_status("The ordered step limit has been reached."); return;
        }
        const int selected = steps_browser_->value();
        if (replace) {
            if (selected <= 0 || static_cast<std::size_t>(selected) > definition_.steps.size()) {
                set_status("Select a step before replacing it."); return;
            }
            definition_.steps[static_cast<std::size_t>(selected - 1)] = std::move(step);
            refresh_step_browser(selected);
        } else {
            definition_.steps.push_back(std::move(step));
            refresh_step_browser(static_cast<int>(definition_.steps.size()));
        }
        set_status("Ordered workflow step updated. Run validation to check its references and port types.");
    }

    void remove_selected_step() {
        const int selected = steps_browser_->value();
        if (selected <= 0 || static_cast<std::size_t>(selected) > definition_.steps.size()) return;
        definition_.steps.erase(definition_.steps.begin() + selected - 1);
        refresh_step_browser(std::min(selected, static_cast<int>(definition_.steps.size())));
        set_status("Step removed. Review downstream references before preview or execution.");
    }

    void move_selected_step(int direction) {
        const int selected = steps_browser_->value();
        const int target = selected + direction;
        if (selected <= 0 || target <= 0 || static_cast<std::size_t>(target) > definition_.steps.size()) return;
        std::swap(definition_.steps[static_cast<std::size_t>(selected - 1)],
                  definition_.steps[static_cast<std::size_t>(target - 1)]);
        refresh_step_browser(target);
        set_status("Step order changed. Earlier-step references are checked during validation.");
    }

    [[nodiscard]] std::string definition_bytes() {
        sync_identity();
        return definition_json(definition_, current_defaults()).dump(2) + "\n";
    }

    [[nodiscard]] bool validate_current(bool include_defaults) {
        sync_identity();
        const auto validation = workflow::validate_workflow_definition(definition_, operation_definitions());
        const auto input_report = workflow::validate_workflow_inputs(definition_, defaults_, include_defaults);
        std::string text = validation.valid() ? "Definition: valid\n" : "Definition: invalid\n";
        for (const auto& issue : validation.issues)
            text += "Step " + issue.step_id + ": " + issue.message + "\n";
        if (validation.issues_truncated) text += "Additional definition issues were truncated.\n";
        text += input_report.valid() ? "Typed defaults: valid\n" : "Typed defaults: invalid\n";
        for (const auto& issue : input_report.issues) text += "Inputs: " + issue.message + "\n";
        if (input_report.issues_truncated) text += "Additional input issues were truncated.\n";
        set_report(std::move(text));
        const bool valid = validation.valid() && input_report.valid();
        set_status(valid ? "Workflow definition and typed defaults are valid." : "Fix the listed issues before previewing or running.");
        return valid;
    }

    void preview() {
        if (!validate_current(false)) return;
        const auto result = workflow::preview_workflow(definition_, defaults_, operation_definitions());
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            set_report("Preview could not be created: " + error->message); set_status(error->message); return;
        }
        const auto& preview = std::get<workflow::WorkflowPreviewReport>(result);
        std::string text = "Preview only. Operations executed: no\nWorkflow: " + preview.workflow_id +
            "\nOperations: " + std::to_string(preview.operation_count) +
            "  Conditional steps: " + std::to_string(preview.conditional_count) +
            "  Validation failures: " + std::to_string(preview.validation_failure_count) + "\n\n";
        for (const auto& step : preview.steps)
            text += step.step_id + " — " + std::string(workflow::to_string(step.state)) +
                (step.operation_id.empty() ? "" : " — " + step.operation_id) + "\n  " + step.explanation + "\n";
        if (!preview.unresolved_outputs.empty()) {
            text += "\nOutputs unresolved until execution: ";
            for (std::size_t index = 0U; index < preview.unresolved_outputs.size(); ++index) {
                if (index != 0U) text += ", "; text += preview.unresolved_outputs[index];
            }
            text += "\n";
        }
        set_report(std::move(text));
        set_status("Preview completed locally. No operation adapter was called.");
    }

    [[nodiscard]] std::optional<std::filesystem::path> choose_path(int type,
                                                                    const char* title) {
        Fl_Native_File_Chooser chooser;
        chooser.type(type); chooser.title(title); chooser.filter("Workflow JSON\t*.json");
        chooser.options(Fl_Native_File_Chooser::USE_FILTER_EXT);
        if (chooser.show() != 0 || chooser.filename() == nullptr || chooser.filename()[0] == '\0') return std::nullopt;
        return path_from_utf8(chooser.filename());
    }

    void save_definition(bool template_file) {
        if (!validate_current(false)) return;
        if (template_file) {
            workflow::WorkflowTemplate item;
            item.template_id = definition_.workflow_id;
            item.title = definition_.name;
            item.workflow = definition_;
            item.default_inputs = defaults_;
            const auto saved = workflow::save_workflow_template(template_library_, std::move(item), operation_definitions());
            if (const auto* error = std::get_if<nudglet::OperationError>(&saved)) {
                set_status("Template was not saved: " + error->message); return;
            }
        }
        const auto path = choose_path(Fl_Native_File_Chooser::BROWSE_SAVE_FILE,
            template_file ? "Save reusable workflow template" : "Save workflow definition");
        if (!path.has_value()) { set_status("Save cancelled; the workflow draft remains in memory."); return; }
        std::string message;
        const auto bytes = definition_bytes();
        if (bytes.size() > kMaximumDefinitionBytes) { set_status("The workflow definition exceeds the 2 MiB file limit."); return; }
        if (!write_exclusive_user_file(*path, bytes, message)) { set_status(message); return; }
        last_saved_path_ = *path;
        set_status(template_file ? "Reusable version 1 JSON template saved without replacing an existing file."
                                 : "Version 1 workflow definition saved without replacing an existing file.");
    }

    void load_definition(bool template_file) {
        const auto path = choose_path(Fl_Native_File_Chooser::BROWSE_FILE,
            template_file ? "Load reusable workflow template" : "Load workflow definition");
        if (!path.has_value()) { set_status("Load cancelled; the current draft is unchanged."); return; }
        const auto bytes = read_bounded_file(*path);
        if (!bytes.has_value()) { set_status("The selected definition is not a regular local file or exceeds 2 MiB."); return; }
        const auto parsed = Json::parse(*bytes, nullptr, false);
        if (parsed.is_discarded()) { set_status("The selected workflow file does not contain valid JSON."); return; }
        try {
            auto [definition, defaults] = parse_definition_json(parsed);
            const auto validation = workflow::validate_workflow_definition(definition, operation_definitions());
            if (!validation.valid()) {
                std::string details = "The workflow uses invalid or unregistered definitions:\n";
                for (const auto& issue : validation.issues) details += issue.step_id + ": " + issue.message + "\n";
                set_report(std::move(details));
                set_status("Workflow was not loaded because definition validation failed."); return;
            }
            if (template_file) {
                workflow::WorkflowTemplate item{definition.workflow_id, definition.name, {}, definition, defaults};
                const auto saved = workflow::save_workflow_template(template_library_, std::move(item), operation_definitions());
                if (const auto* error = std::get_if<nudglet::OperationError>(&saved)) {
                    set_status("Template could not be instantiated: " + error->message); return;
                }
                const auto instance = workflow::instantiate_workflow_template(
                    template_library_, definition.workflow_id, {}, operation_definitions());
                if (const auto* error = std::get_if<nudglet::OperationError>(&instance)) {
                    set_status("Template could not be loaded: " + error->message); return;
                }
                auto value = std::get<workflow::WorkflowTemplateInstance>(instance);
                definition = std::move(value.workflow); defaults = std::move(value.inputs);
            }
            definition_ = std::move(definition); defaults_ = std::move(defaults);
            refresh_identity(); refresh_input_browser(); refresh_output_browser(); refresh_step_browser();
            last_saved_path_ = *path;
            set_report(template_file ? "Template loaded and defaults merged. Validate inputs before running."
                                     : "Workflow definition loaded. Validate inputs before running.");
            set_status(template_file ? "Reusable template loaded locally." : "Workflow definition loaded locally.");
        } catch (const std::exception& error) { set_status(std::string("Workflow could not be loaded: ") + error.what()); }
    }

    [[nodiscard]] std::optional<std::filesystem::path> template_catalog_path() {
        const auto directory = nudglet::platform::ensure_user_application_directory(
            nudglet::platform::ApplicationDirectoryKind::data);
        if (const auto* error = std::get_if<nudglet::OperationError>(&directory)) {
            set_status("The private template catalog directory is unavailable: " + error->message);
            return std::nullopt;
        }
        return std::get<std::filesystem::path>(directory) / "workflow-template-catalog-v1.json";
    }

    [[nodiscard]] bool catalog_file_exists(const std::filesystem::path& path) {
        std::error_code error;
        const auto status = std::filesystem::symlink_status(path, error);
        if (error == std::errc::no_such_file_or_directory) return false;
        if (error) throw std::runtime_error("The template catalog path could not be inspected.");
        return status.type() != std::filesystem::file_type::not_found;
    }

    [[nodiscard]] std::string catalog_summary(const workflow::WorkflowTemplateLibrary& library) const {
        if (library.templates.empty()) return "No saved templates.";
        std::string report = "Private local template catalog — " + std::to_string(library.templates.size()) +
            " of " + std::to_string(workflow::kWorkflowComposerMaximumTemplates) + " entries\n\n";
        for (const auto& item : library.templates)
            report += item.template_id + " — " + item.title + " (" + std::to_string(item.workflow.steps.size()) +
                " steps, " + std::to_string(item.default_inputs.size()) + " defaults)\n";
        return report;
    }

    void list_catalog() {
        try {
            const auto path = template_catalog_path();
            if (!path) return;
            if (!catalog_file_exists(*path)) {
                set_report("Private local template catalog\n\nNo saved templates.");
                set_status("The local catalog is empty; save a template to create it.");
                return;
            }
            const auto loaded = workflow::load_workflow_template_catalog(*path, operation_definitions());
            if (const auto* error = std::get_if<nudglet::OperationError>(&loaded)) {
                set_status("The template catalog could not be loaded: " + error->message); return;
            }
            set_report(catalog_summary(std::get<workflow::WorkflowTemplateLibrary>(loaded)));
            set_status("Template catalog loaded from this device's private Nudglet data folder.");
        } catch (const std::exception& error) { set_status(std::string("The template catalog could not be listed: ") + error.what()); }
    }

    void save_catalog_template() {
        if (!validate_current(false)) return;
        try {
            const auto path = template_catalog_path();
            if (!path) return;
            const bool exists = catalog_file_exists(*path);
            workflow::WorkflowTemplateLibrary library;
            if (exists) {
                const auto loaded = workflow::load_workflow_template_catalog(*path, operation_definitions());
                if (const auto* error = std::get_if<nudglet::OperationError>(&loaded)) {
                    set_status("The existing catalog was left unchanged: " + error->message); return;
                }
                library = std::get<workflow::WorkflowTemplateLibrary>(loaded);
            }
            const auto existing = std::find_if(library.templates.begin(), library.templates.end(), [&](const auto& item) {
                return item.template_id == definition_.workflow_id;
            });
            if (existing != library.templates.end() &&
                fl_choice("A template with this workflow ID already exists. Replace it?", "Cancel", "Replace", nullptr) != 1) {
                set_status("Catalog save cancelled; the stored template was not changed."); return;
            }
            workflow::WorkflowTemplate item{definition_.workflow_id, definition_.name, {}, definition_, current_defaults()};
            const auto saved = workflow::save_workflow_template(library, std::move(item), operation_definitions());
            if (const auto* error = std::get_if<nudglet::OperationError>(&saved)) {
                set_status("The template was not saved: " + error->message); return;
            }
            const auto published = workflow::save_workflow_template_catalog(*path, library, operation_definitions(), exists);
            if (const auto* error = std::get_if<nudglet::OperationError>(&published)) {
                set_status("The catalog update failed; the previous catalog remains available: " + error->message); return;
            }
            set_report(catalog_summary(library));
            set_status("Template saved to the private local catalog with an atomic update.");
        } catch (const std::exception& error) { set_status(std::string("The template was not saved: ") + error.what()); }
    }

    void load_catalog_template() {
        try {
            const auto path = template_catalog_path();
            if (!path) return;
            if (!catalog_file_exists(*path)) { set_status("The local template catalog has not been created yet."); return; }
            const auto loaded = workflow::load_workflow_template_catalog(*path, operation_definitions());
            if (const auto* error = std::get_if<nudglet::OperationError>(&loaded)) {
                set_status("The template catalog could not be loaded: " + error->message); return;
            }
            const auto& library = std::get<workflow::WorkflowTemplateLibrary>(loaded);
            set_report(catalog_summary(library));
            if (library.templates.empty()) { set_status("The local template catalog is empty."); return; }
            const auto* entered = fl_input("Enter the template ID shown in the catalog list:", definition_.workflow_id.c_str());
            if (entered == nullptr) { set_status("Catalog load cancelled; the current workflow is unchanged."); return; }
            const std::string selected_id(entered);
            const auto instance = workflow::instantiate_workflow_template(library, selected_id, {}, operation_definitions());
            if (const auto* error = std::get_if<nudglet::OperationError>(&instance)) {
                set_status("The selected template was not loaded: " + error->message); return;
            }
            auto value = std::get<workflow::WorkflowTemplateInstance>(instance);
            definition_ = std::move(value.workflow); defaults_ = std::move(value.inputs);
            refresh_identity(); refresh_input_browser(); refresh_output_browser(); refresh_step_browser();
            last_saved_path_.reset();
            set_report(catalog_summary(library) + "\nLoaded: " + selected_id +
                       "\nValidate inputs before running.");
            set_status("Reusable template loaded from the private local catalog.");
        } catch (const std::exception& error) { set_status(std::string("The template could not be loaded: ") + error.what()); }
    }

    void remove_catalog_template() {
        try {
            const auto path = template_catalog_path();
            if (!path) return;
            if (!catalog_file_exists(*path)) { set_status("The local template catalog has not been created yet."); return; }
            const auto loaded = workflow::load_workflow_template_catalog(*path, operation_definitions());
            if (const auto* error = std::get_if<nudglet::OperationError>(&loaded)) {
                set_status("The template catalog could not be loaded: " + error->message); return;
            }
            const auto& library = std::get<workflow::WorkflowTemplateLibrary>(loaded);
            set_report(catalog_summary(library));
            if (library.templates.empty()) { set_status("The local template catalog is empty."); return; }
            const auto* entered = fl_input("Enter the template ID shown in the catalog list:", "");
            if (entered == nullptr) { set_status("Catalog removal cancelled."); return; }
            const std::string id(entered);
            if (fl_choice(("Remove template '" + id + "' from this device's catalog?").c_str(),
                          "Cancel", "Remove", nullptr) != 1) {
                set_status("Catalog removal cancelled; no templates were changed."); return;
            }
            const auto removed = workflow::remove_workflow_template_from_catalog(*path, id, operation_definitions());
            if (const auto* error = std::get_if<nudglet::OperationError>(&removed)) {
                set_status("The catalog was not changed: " + error->message); return;
            }
            if (!std::get<bool>(removed)) { set_status("No template with that ID exists in the catalog."); return; }
            const auto updated = workflow::load_workflow_template_catalog(*path, operation_definitions());
            if (const auto* error = std::get_if<nudglet::OperationError>(&updated)) {
                set_status("The template was removed, but the updated catalog could not be displayed: " + error->message); return;
            }
            set_report(catalog_summary(std::get<workflow::WorkflowTemplateLibrary>(updated)));
            set_status("Template removed from the private local catalog.");
        } catch (const std::exception& error) { set_status(std::string("The template could not be removed: ") + error.what()); }
    }

    void run() {
        if (busy_) return;
        if (!validate_current(true)) return;
        const auto executable = nudglet::platform::current_executable_path();
        if (const auto* error = std::get_if<nudglet::OperationError>(&executable)) {
            set_status("The local Nudglet executable could not be resolved: " + error->message); return;
        }
        auto cli = std::get<std::filesystem::path>(executable).parent_path();
#if defined(_WIN32)
        cli /= "nudglet.exe";
#else
        cli /= "nudglet";
#endif
        std::error_code file_error;
        if (!std::filesystem::is_regular_file(cli, file_error) || file_error) {
            set_status("Workflow execution is unavailable: the sibling Nudglet CLI was not found. Save or preview still works.");
            return;
        }
        const auto bytes = definition_bytes();
        if (bytes.size() > kMaximumDefinitionBytes) { set_status("The workflow exceeds the 2 MiB execution limit."); return; }
        auto staged_definition = write_exclusive_temp(bytes);
        if (!staged_definition) { set_status("A private temporary workflow definition could not be created."); return; }
        temporary_definition_ = staged_definition->path;
        temporary_definition_workspace_ = std::move(staged_definition->workspace);
        if (worker_.joinable()) worker_.join();
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        const auto definition_path = *temporary_definition_;
        busy_ = true;
        cancel_button_->activate(); run_button_->deactivate();
        set_status("Running registered local workflow adapters. Cancel is available.");
        set_report("Workflow is running through the sibling Nudglet CLI...\n");
        try {
            worker_ = std::jthread([this, cli, definition_path, token](std::stop_token) {
                nudglet::platform::ProcessRunOptions options;
                options.maximum_stdout_bytes = 8U << 20U;
                options.maximum_stderr_bytes = 1U << 20U;
                options.capture_standard_error = true;
                options.timeout = std::chrono::minutes{10};
                const std::array<std::string, 4U> arguments{"workflow", "run", "--definition", path_utf8(definition_path)};
                auto result = nudglet::platform::run_process(cli, arguments, options, token);
                RunCompletion completion{std::holds_alternative<nudglet::OperationError>(result)
                    ? std::variant<nudglet::platform::ProcessRunResult, nudglet::OperationError>{
                        std::get<nudglet::OperationError>(std::move(result))}
                    : std::variant<nudglet::platform::ProcessRunResult, nudglet::OperationError>{
                        std::get<nudglet::platform::ProcessRunResult>(std::move(result))}};
                {
                    std::lock_guard lock(completion_mutex_);
                    completion_ = std::move(completion);
                }
            });
        } catch (const std::exception& error) {
            busy_ = false; run_button_->activate(); cancel_button_->deactivate();
            clear_temporary_definition();
            set_status(std::string("The workflow worker could not start: ") + error.what());
        }
    }

    void poll_worker() {
        std::optional<RunCompletion> completed;
        {
            std::lock_guard lock(completion_mutex_);
            if (!completion_.has_value()) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        if (worker_.joinable()) worker_.join();
        busy_ = false; run_button_->activate(); cancel_button_->deactivate();
        clear_temporary_definition();
        if (const auto* error = std::get_if<nudglet::OperationError>(&completed->result)) {
            set_report(std::string("Execution error: ") + error->message);
            set_status(error->message); return;
        }
        const auto& result = std::get<nudglet::platform::ProcessRunResult>(completed->result);
        std::string text = result.standard_output;
        text += "\nExit code: " + std::to_string(result.exit_code);
        if (!result.standard_error.empty()) text += "\n\nCLI diagnostics:\n" + result.standard_error;
        set_report(std::move(text));
        set_status(result.exit_code == 0 ? "Workflow completed locally." :
                   "Workflow finished with a reported failure. Review each step result above.");
    }

    void handle(Action action) {
        if (busy_ && action != Action::cancel) return;
        try {
            switch (action) {
            case Action::add_input: add_or_replace_input(); break;
            case Action::remove_input: remove_selected_input(); break;
            case Action::add_output: add_or_replace_output(); break;
            case Action::remove_output: remove_selected_output(); break;
            case Action::add_step: add_or_replace_step(false); break;
            case Action::replace_step: add_or_replace_step(true); break;
            case Action::remove_step: remove_selected_step(); break;
            case Action::move_step_up: move_selected_step(-1); break;
            case Action::move_step_down: move_selected_step(1); break;
            case Action::validate: (void)validate_current(true); break;
            case Action::preview: preview(); break;
            case Action::save_definition: save_definition(false); break;
            case Action::load_definition: load_definition(false); break;
            case Action::save_template: save_definition(true); break;
            case Action::load_template: load_definition(true); break;
            case Action::list_catalog: list_catalog(); break;
            case Action::save_catalog: save_catalog_template(); break;
            case Action::load_catalog: load_catalog_template(); break;
            case Action::remove_catalog: remove_catalog_template(); break;
            case Action::run: run(); break;
            case Action::cancel: cancellation_.request_stop(); cancel_button_->deactivate();
                set_status("Cancellation requested. The active CLI process is being stopped and reaped."); break;
            case Action::previous_page: case Action::next_page: break;
            }
        } catch (const std::exception& error) { set_status(error.what()); }
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Input *workflow_id_{}, *workflow_name_{}, *input_name_{}, *input_default_{};
    Fl_Choice* input_type_{};
    Fl_Check_Button* input_required_{};
    Fl_Hold_Browser *inputs_browser_{}, *outputs_browser_{}, *steps_browser_{};
    Fl_Button *add_input_button_{}, *remove_input_button_{}, *add_output_button_{}, *remove_output_button_{};
    Fl_Input *output_name_{}, *output_source_{}, *output_fallbacks_{};
    Fl_Choice* output_type_{};
    Fl_Check_Button* output_required_{};
    Fl_Input* step_id_{};
    Fl_Choice *step_kind_{}, *failure_policy_{}, *adapter_choice_{}, *comparison_{}, *validation_kind_{}, *guard_when_{};
    Fl_Multiline_Input* operation_bindings_{};
    Fl_Input *left_binding_{}, *right_binding_{}, *validation_parameter_1_{}, *validation_parameter_2_{}, *guard_reference_{};
    Fl_Button *add_step_button_{}, *replace_step_button_{}, *remove_step_button_{}, *move_step_up_button_{}, *move_step_down_button_{};
    Fl_Button *validate_button_{}, *preview_button_{}, *save_button_{}, *load_button_{}, *save_template_button_{}, *load_template_button_{},
        *list_catalog_button_{}, *save_catalog_button_{}, *load_catalog_button_{}, *remove_catalog_button_{}, *run_button_{}, *cancel_button_{};
    Fl_Box* status_{};
    Fl_Multiline_Input* report_{};
    std::vector<ActionContext> contexts_;
    WorkflowDefinition definition_{"local-workflow", "Untitled workflow", {}, {}, {}};
    WorkflowValueMap defaults_;
    workflow::WorkflowTemplateLibrary template_library_;
    std::optional<std::filesystem::path> last_saved_path_;
    std::optional<std::filesystem::path> temporary_definition_;
    std::shared_ptr<nudglet::platform::PrivateTemporaryWorkspace> temporary_definition_workspace_;
    std::stop_source cancellation_;
    std::jthread worker_;
    std::mutex completion_mutex_;
    std::optional<RunCompletion> completion_;
    bool busy_{};
};

WorkflowComposerWorkspace::WorkflowComposerWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}
WorkflowComposerWorkspace::~WorkflowComposerWorkspace() = default;

} // namespace nudglet::desktop
