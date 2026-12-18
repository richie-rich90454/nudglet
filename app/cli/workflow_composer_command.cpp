// SPDX-License-Identifier: GPL-3.0-only
#include "workflow_composer_command.h"

#include "../workflow_composer_adapters.h"

#include "nudglet/platform/process.h"
#include "nudglet/platform/user_directories.h"
#include "nudglet/diagnostics/link_rescue.h"
#include "nudglet/utility/utf8.h"
#include "nudglet/workflows/workflow_composer.h"

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace {

using json = nlohmann::json;
using namespace nudglet::workflows;
using AdapterDefinition = nudglet::workflow_adapters::Definition;
constexpr std::size_t kMaximumDefinitionBytes = 2U << 20U;
constexpr std::size_t kMaximumInputBytes = 1U << 20U;

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    std::u8string native;
    native.reserve(value.size());
    for (const auto character : value) native.push_back(static_cast<char8_t>(static_cast<unsigned char>(character)));
    return std::filesystem::path(native);
}

[[noreturn]] void invalid(std::string message);

[[nodiscard]] std::filesystem::path workflow_catalog_path(std::string_view override_path) {
    if (!override_path.empty()) return path_from_utf8(override_path);
    const auto directory = nudglet::platform::ensure_user_application_directory(
        nudglet::platform::ApplicationDirectoryKind::data);
    if (const auto* error = std::get_if<nudglet::OperationError>(&directory))
        invalid(error->message);
    return std::get<std::filesystem::path>(directory) / "workflow-template-catalog-v1.json";
}

[[nodiscard]] bool workflow_catalog_exists(const std::filesystem::path& path) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error == std::errc::no_such_file_or_directory) return false;
    if (error) invalid("The workflow catalog path could not be inspected.");
    return status.type() != std::filesystem::file_type::not_found;
}

[[noreturn]] void invalid(std::string message) { throw std::runtime_error(std::move(message)); }

[[nodiscard]] bool has_only_keys(const json& value, std::initializer_list<std::string_view> keys) {
    if (!value.is_object()) return false;
    for (const auto& item : value.items()) {
        if (std::find(keys.begin(), keys.end(), item.key()) == keys.end()) return false;
    }
    return true;
}

[[nodiscard]] bool schema_v1(const json& value) {
    if (value.is_number_unsigned()) return value.get<std::uint64_t>() == 1U;
    return value.is_number_integer() && value.get<std::int64_t>() == 1;
}

[[nodiscard]] std::string read_file(const std::filesystem::path& path, std::size_t maximum_bytes) {
    std::error_code error;
    const auto status = std::filesystem::status(path, error);
    if (error || !std::filesystem::is_regular_file(status))
        invalid("The selected workflow input must be a regular file.");
    const auto size = std::filesystem::file_size(path, error);
    if (error || size > maximum_bytes) invalid("The selected workflow input exceeds its byte limit.");
    std::ifstream stream(path, std::ios::binary);
    if (!stream) invalid("The selected workflow input could not be opened.");
    std::string contents(static_cast<std::size_t>(size), '\0');
    if (!contents.empty()) stream.read(contents.data(), static_cast<std::streamsize>(contents.size()));
    if (!stream || stream.peek() != std::char_traits<char>::eof())
        invalid("The selected workflow input changed while it was read.");
    return contents;
}

[[nodiscard]] json read_json_file(const std::string& path, std::size_t maximum_bytes) {
    const auto source = read_file(path_from_utf8(path), maximum_bytes);
    auto parsed = json::parse(source, nullptr, false);
    if (parsed.is_discarded()) invalid("The selected workflow file is not valid JSON.");
    return parsed;
}

[[nodiscard]] WorkflowValueType parse_type(const json& value) {
    if (!value.is_string()) invalid("A workflow value type must be a string.");
    const auto type = value.get<std::string>();
    if (type == "text") return WorkflowValueType::text;
    if (type == "number") return WorkflowValueType::number;
    if (type == "boolean") return WorkflowValueType::boolean;
    if (type == "file_path") return WorkflowValueType::file_path;
    invalid("Unsupported workflow value type: " + type);
}

[[nodiscard]] WorkflowValue parse_value(const json& value) {
    if (!has_only_keys(value, {"type", "value"}) || !value.contains("type") || !value.contains("value"))
        invalid("Typed workflow values require exactly the type and value properties.");
    const auto type = parse_type(value.at("type"));
    const auto& raw = value.at("value");
    switch (type) {
    case WorkflowValueType::text:
        if (!raw.is_string()) invalid("A text workflow value must contain a JSON string.");
        return WorkflowText{raw.get<std::string>()};
    case WorkflowValueType::number:
        if (!raw.is_number() || !std::isfinite(raw.get<double>()))
            invalid("A workflow number must be a finite JSON number.");
        return WorkflowNumber{raw.get<double>()};
    case WorkflowValueType::boolean:
        if (!raw.is_boolean()) invalid("A boolean workflow value must contain true or false.");
        return WorkflowBoolean{raw.get<bool>()};
    case WorkflowValueType::file_path:
        if (!raw.is_string()) invalid("A file_path workflow value must contain a JSON string.");
        return WorkflowFilePath{path_from_utf8(raw.get<std::string>())};
    }
    invalid("Unsupported workflow value type.");
}

[[nodiscard]] json value_json(const WorkflowValue& value) {
    if (const auto* text = std::get_if<WorkflowText>(&value))
        return {{"type", "text"}, {"value", text->value}};
    if (const auto* number = std::get_if<WorkflowNumber>(&value))
        return {{"type", "number"}, {"value", number->value}};
    if (const auto* boolean = std::get_if<WorkflowBoolean>(&value))
        return {{"type", "boolean"}, {"value", boolean->value}};
    const auto& path = std::get<WorkflowFilePath>(value).value;
    return {{"type", "file_path"}, {"value", nudglet::utility::to_utf8(path.u8string())}};
}

[[nodiscard]] WorkflowValueReference parse_reference(const json& value) {
    if (!has_only_keys(value, {"scope", "name", "output_name"}) || !value.contains("scope") ||
        !value.contains("name") || !value.at("scope").is_string() || !value.at("name").is_string())
        invalid("Workflow references require a scope and name.");
    const auto scope = value.at("scope").get<std::string>();
    const auto name = value.at("name").get<std::string>();
    if (scope == "workflow_input") {
        if (value.contains("output_name")) invalid("Workflow input references cannot name an output port.");
        return {WorkflowReferenceScope::workflow_input, name, {}};
    }
    if (scope == "step_output") {
        if (!value.contains("output_name") || !value.at("output_name").is_string())
            invalid("Step output references require an output_name.");
        return {WorkflowReferenceScope::step_output, name, value.at("output_name").get<std::string>()};
    }
    invalid("Workflow reference scope must be workflow_input or step_output.");
}

[[nodiscard]] WorkflowBinding parse_binding(const json& value) {
    if (!has_only_keys(value, {"literal", "reference"}) || value.size() != 1U)
        invalid("A workflow binding must contain exactly one literal or reference property.");
    if (value.contains("literal")) return {parse_value(value.at("literal"))};
    return {parse_reference(value.at("reference"))};
}

[[nodiscard]] std::optional<WorkflowBooleanGuard> parse_guard(const json& value) {
    if (value.is_null()) return std::nullopt;
    if (!has_only_keys(value, {"reference", "run_when"}) || !value.contains("reference") ||
        !value.contains("run_when") || !value.at("run_when").is_boolean())
        invalid("A step guard requires a reference and boolean run_when value.");
    return WorkflowBooleanGuard{parse_reference(value.at("reference")), value.at("run_when").get<bool>()};
}

[[nodiscard]] WorkflowFailurePolicy parse_failure_policy(const json& value) {
    if (!value.is_string()) invalid("Step on_failure must be a string.");
    const auto policy = value.get<std::string>();
    if (policy == "stop_workflow") return WorkflowFailurePolicy::stop_workflow;
    if (policy == "continue_independent_steps") return WorkflowFailurePolicy::continue_independent_steps;
    invalid("Unsupported workflow failure policy.");
}

[[nodiscard]] WorkflowStepMetadata parse_metadata(const json& value) {
    if (!value.contains("step_id") || !value.at("step_id").is_string())
        invalid("Every workflow step needs a string step_id.");
    WorkflowStepMetadata metadata;
    metadata.step_id = value.at("step_id").get<std::string>();
    if (value.contains("guard")) metadata.guard = parse_guard(value.at("guard"));
    if (value.contains("on_failure")) metadata.on_failure = parse_failure_policy(value.at("on_failure"));
    return metadata;
}

[[nodiscard]] WorkflowComparisonOperator parse_comparison(const json& value) {
    if (!value.is_string()) invalid("Condition comparison must be a string.");
    const auto operation = value.get<std::string>();
    if (operation == "equal") return WorkflowComparisonOperator::equal;
    if (operation == "not_equal") return WorkflowComparisonOperator::not_equal;
    if (operation == "less_than") return WorkflowComparisonOperator::less_than;
    if (operation == "less_than_or_equal") return WorkflowComparisonOperator::less_than_or_equal;
    if (operation == "greater_than") return WorkflowComparisonOperator::greater_than;
    if (operation == "greater_than_or_equal") return WorkflowComparisonOperator::greater_than_or_equal;
    if (operation == "contains") return WorkflowComparisonOperator::contains;
    invalid("Unsupported workflow comparison operator.");
}

[[nodiscard]] WorkflowValidationKind parse_validation_kind(const json& value) {
    if (!value.is_string()) invalid("Validation kind must be a string.");
    const auto kind = value.get<std::string>();
    if (kind == "non_empty_text") return WorkflowValidationKind::non_empty_text;
    if (kind == "maximum_text_bytes") return WorkflowValidationKind::maximum_text_bytes;
    if (kind == "number_range") return WorkflowValidationKind::number_range;
    if (kind == "allowed_file_extension") return WorkflowValidationKind::allowed_file_extension;
    invalid("Unsupported workflow validation kind.");
}

[[nodiscard]] WorkflowValidationRule parse_validation_rule(const json& value) {
    if (!value.is_object() || !value.contains("kind")) invalid("A workflow validation rule needs a kind.");
    WorkflowValidationRule rule;
    rule.kind = parse_validation_kind(value.at("kind"));
    if (value.contains("maximum_text_bytes")) {
        if (!value.at("maximum_text_bytes").is_number_unsigned())
            invalid("maximum_text_bytes must be a nonnegative integer.");
        rule.maximum_text_bytes = value.at("maximum_text_bytes").get<std::size_t>();
    }
    if (value.contains("minimum_number")) {
        if (!value.at("minimum_number").is_number()) invalid("minimum_number must be numeric.");
        rule.minimum_number = value.at("minimum_number").get<double>();
    }
    if (value.contains("maximum_number")) {
        if (!value.at("maximum_number").is_number()) invalid("maximum_number must be numeric.");
        rule.maximum_number = value.at("maximum_number").get<double>();
    }
    if (value.contains("allowed_extensions")) {
        if (!value.at("allowed_extensions").is_array() || value.at("allowed_extensions").size() > 64U)
            invalid("allowed_extensions must be a bounded array.");
        for (const auto& extension : value.at("allowed_extensions")) {
            if (!extension.is_string()) invalid("Each allowed extension must be a string.");
            rule.allowed_extensions.push_back(extension.get<std::string>());
        }
    }
    for (auto property = value.begin(); property != value.end(); ++property) {
        if (property.key() != "kind" && property.key() != "maximum_text_bytes" &&
            property.key() != "minimum_number" && property.key() != "maximum_number" &&
            property.key() != "allowed_extensions")
            invalid("Unknown workflow validation rule property: " + property.key());
    }
    return rule;
}

[[nodiscard]] WorkflowDefinition parse_definition(const json& value,
                                                   WorkflowValueMap* default_inputs = nullptr) {
    if (!has_only_keys(value, {"schema_version", "workflow_id", "name", "inputs", "outputs", "steps", "default_inputs"}) ||
        !value.contains("schema_version") || !schema_v1(value.at("schema_version")) ||
        !value.contains("workflow_id") || !value.at("workflow_id").is_string() ||
        !value.contains("name") || !value.at("name").is_string() ||
        !value.contains("inputs") || !value.at("inputs").is_array() ||
        !value.contains("outputs") || !value.at("outputs").is_array() ||
        !value.contains("steps") || !value.at("steps").is_array())
        invalid("A workflow definition must use schema version 1 and provide its identity, inputs, outputs, and steps.");
    WorkflowDefinition workflow;
    workflow.workflow_id = value.at("workflow_id").get<std::string>();
    workflow.name = value.at("name").get<std::string>();
    if (value.at("inputs").size() > kWorkflowComposerMaximumInputs ||
        value.at("outputs").size() > kWorkflowComposerMaximumOutputs ||
        value.at("steps").size() > kWorkflowComposerMaximumSteps)
        invalid("Workflow inputs, outputs, or steps exceed their configured limits.");
    for (const auto& input : value.at("inputs")) {
        if (!has_only_keys(input, {"name", "type", "required"}) || !input.contains("name") ||
            !input.at("name").is_string() || !input.contains("type"))
            invalid("Workflow input declarations are malformed.");
        const bool required = input.contains("required") ? input.at("required").get<bool>() : true;
        workflow.inputs.push_back({input.at("name").get<std::string>(), parse_type(input.at("type")), required});
    }
    for (const auto& output : value.at("outputs")) {
        if (!has_only_keys(output, {"name", "type", "source", "alternative_sources", "required"}) ||
            !output.contains("name") || !output.at("name").is_string() || !output.contains("type") ||
            !output.contains("source"))
            invalid("Workflow output declarations are malformed.");
        WorkflowOutputDefinition definition;
        definition.name = output.at("name").get<std::string>();
        definition.type = parse_type(output.at("type"));
        definition.source = parse_reference(output.at("source"));
        if (output.contains("required")) definition.required = output.at("required").get<bool>();
        if (output.contains("alternative_sources")) {
            if (!output.at("alternative_sources").is_array() ||
                output.at("alternative_sources").size() > kWorkflowComposerMaximumSteps)
                invalid("Workflow alternative sources must be a bounded array.");
            for (const auto& reference : output.at("alternative_sources"))
                definition.alternative_sources.push_back(parse_reference(reference));
        }
        workflow.outputs.push_back(std::move(definition));
    }
    for (const auto& step : value.at("steps")) {
        if (!step.is_object() || !step.contains("type") || !step.at("type").is_string())
            invalid("Workflow steps need a string type.");
        const auto kind = step.at("type").get<std::string>();
        const auto metadata = parse_metadata(step);
        if (kind == "operation") {
            if (!has_only_keys(step, {"type", "step_id", "operation_id", "inputs", "guard", "on_failure"}) ||
                !step.contains("operation_id") || !step.at("operation_id").is_string() ||
                !step.contains("inputs") || !step.at("inputs").is_object())
                invalid("Workflow operation steps are malformed.");
            WorkflowOperationStep operation;
            operation.metadata = metadata;
            operation.operation_id = step.at("operation_id").get<std::string>();
            if (step.at("inputs").size() > kWorkflowComposerMaximumPortsPerOperation)
                invalid("Workflow operation has too many input bindings.");
            for (auto binding = step.at("inputs").begin(); binding != step.at("inputs").end(); ++binding)
                operation.inputs.emplace(binding.key(), parse_binding(binding.value()));
            workflow.steps.emplace_back(std::move(operation));
        } else if (kind == "condition") {
            if (!has_only_keys(step, {"type", "step_id", "left", "comparison", "right", "guard", "on_failure"}) ||
                !step.contains("left") || !step.contains("comparison"))
                invalid("Workflow condition steps are malformed.");
            WorkflowConditionStep condition{metadata, parse_binding(step.at("left")),
                                             parse_comparison(step.at("comparison")), std::nullopt};
            if (step.contains("right")) condition.right = parse_binding(step.at("right"));
            workflow.steps.emplace_back(std::move(condition));
        } else if (kind == "validation") {
            if (!has_only_keys(step, {"type", "step_id", "value", "rule", "guard", "on_failure"}) ||
                !step.contains("value") || !step.contains("rule"))
                invalid("Workflow validation steps are malformed.");
            workflow.steps.emplace_back(WorkflowValidationStep{
                metadata, parse_binding(step.at("value")), parse_validation_rule(step.at("rule"))});
        } else {
            invalid("Unsupported workflow step type: " + kind);
        }
    }
    WorkflowValueMap parsed_defaults;
    if (value.contains("default_inputs")) {
        if (!value.at("default_inputs").is_object() ||
            value.at("default_inputs").size() > kWorkflowComposerMaximumInputs)
            invalid("Workflow default_inputs must be a bounded object.");
        for (auto item = value.at("default_inputs").begin(); item != value.at("default_inputs").end(); ++item)
            parsed_defaults.emplace(item.key(), parse_value(item.value()));
    }
    if (default_inputs != nullptr) *default_inputs = std::move(parsed_defaults);
    return workflow;
}

[[nodiscard]] WorkflowValueMap parse_values(const json& value) {
    if (!value.is_object() || value.size() > kWorkflowComposerMaximumInputs)
        invalid("Workflow inputs must be a bounded object of typed values.");
    WorkflowValueMap result;
    for (auto item = value.begin(); item != value.end(); ++item)
        result.emplace(item.key(), parse_value(item.value()));
    return result;
}

[[nodiscard]] const std::vector<WorkflowOperationDefinition>& registered_operations() {
    static const std::vector<WorkflowOperationDefinition> operations = [] {
        std::vector<WorkflowOperationDefinition> result;
        result.reserve(nudglet::workflow_adapters::registered_adapters().size());
        for (const auto& adapter : nudglet::workflow_adapters::registered_adapters())
            result.push_back({std::string(adapter.id), adapter.inputs, adapter.outputs});
        return result;
    }();
    return operations;
}

[[nodiscard]] std::string path_argument(const WorkflowValueMap& inputs, std::string_view name) {
    const auto found = inputs.find(name);
    if (found == inputs.end() || !std::holds_alternative<WorkflowFilePath>(found->second))
        invalid("A registered workflow operation received a missing file_path input.");
    return nudglet::utility::to_utf8(std::get<WorkflowFilePath>(found->second).value.u8string());
}

[[nodiscard]] std::optional<std::string> optional_text_argument(const WorkflowValueMap& inputs,
                                                                 std::string_view name) {
    const auto found = inputs.find(name);
    if (found == inputs.end()) return std::nullopt;
    if (!std::holds_alternative<WorkflowText>(found->second))
        invalid("A registered workflow operation received a non-text configuration input.");
    return std::get<WorkflowText>(found->second).value;
}

[[nodiscard]] std::optional<double> optional_number_argument(const WorkflowValueMap& inputs,
                                                             std::string_view name) {
    const auto found = inputs.find(name);
    if (found == inputs.end()) return std::nullopt;
    if (!std::holds_alternative<WorkflowNumber>(found->second))
        invalid("A registered workflow operation received a non-number configuration input.");
    return std::get<WorkflowNumber>(found->second).value;
}

[[nodiscard]] std::optional<bool> optional_boolean_argument(const WorkflowValueMap& inputs,
                                                             std::string_view name) {
    const auto found = inputs.find(name);
    if (found == inputs.end()) return std::nullopt;
    if (!std::holds_alternative<WorkflowBoolean>(found->second))
        invalid("A registered workflow operation received a non-boolean configuration input.");
    return std::get<WorkflowBoolean>(found->second).value;
}

[[nodiscard]] std::optional<std::string> optional_path_argument(const WorkflowValueMap& inputs,
                                                                std::string_view name) {
    const auto found = inputs.find(name);
    if (found == inputs.end()) return std::nullopt;
    if (!std::holds_alternative<WorkflowFilePath>(found->second))
        invalid("A registered workflow operation received a non-file_path configuration input.");
    return nudglet::utility::to_utf8(std::get<WorkflowFilePath>(found->second).value.u8string());
}

[[nodiscard]] bool is_csv_delimiter(std::string_view value) noexcept {
    if (value == "auto" || value == "comma" || value == "semicolon" || value == "tab" || value == "pipe")
        return true;
    return value.size() == 1U && static_cast<unsigned char>(value.front()) >= 0x20U &&
           static_cast<unsigned char>(value.front()) <= 0x7eU;
}

[[nodiscard]] bool is_csv_locale(std::string_view value, bool allow_auto) noexcept {
    if (allow_auto && value == "auto") return true;
    return value == "en-US" || value == "en-GB" || value == "de-DE" || value == "fr-FR" ||
           value == "es-ES" || value == "it-IT" || value == "pt-PT" || value == "nl-NL";
}

[[nodiscard]] bool is_encoding_name(std::string_view value) noexcept {
    return value == "auto" || value == "utf-8" || value == "utf-16le" || value == "utf-16be" ||
           value == "utf-32le" || value == "utf-32be" || value == "windows-1250" ||
           value == "windows-1251" || value == "windows-1252" || value == "iso-8859-1" ||
           value == "iso-8859-2" || value == "shift-jis" || value == "gb18030" || value == "big5";
}

[[nodiscard]] bool is_line_ending_style(std::string_view value) noexcept {
    return value == "preserve" || value == "lf" || value == "crlf" || value == "cr";
}

[[nodiscard]] bool has_only_operation_inputs(const WorkflowValueMap& inputs,
                                             std::initializer_list<std::string_view> names) {
    return std::all_of(inputs.begin(), inputs.end(), [&](const auto& item) {
        return std::find(names.begin(), names.end(), item.first) != names.end();
    });
}

[[nodiscard]] bool is_channel_layout(std::string_view value) noexcept {
    return value == "mono" || value == "stereo" || value == "3.0" || value == "3.1" || value == "quad" ||
           value == "5.0" || value == "5.1";
}

[[nodiscard]] bool is_sample_format(std::string_view value) noexcept {
    return value == "u8" || value == "s16le" || value == "s24le" || value == "s32le" || value == "f32le" ||
           value == "f64le";
}

[[nodiscard]] WorkflowExecutor make_executor() {
    WorkflowExecutor executor;
    executor.registered_operations = registered_operations();
    executor.execute = [](const WorkflowOperationInvocation& invocation) -> nudglet::OperationResult<WorkflowValueMap> {
        try {
            const auto file = invocation.inputs.contains("file")
                                  ? path_argument(invocation.inputs, "file")
                                  : std::string{};
            std::vector<std::string> arguments;
            if (invocation.operation_id == "nudglet.capability.021") {
                if (!has_only_operation_inputs(invocation.inputs, {"file"}))
                    invalid("Image Metadata & Privacy Auditor accepts only its required image file.");
                // This CLI command only creates an in-memory preview unless an explicit write option is given.
                // The workflow adapter deliberately supplies no removal, correction, or output arguments.
                arguments = {"image", "metadata-audit", file};
            }
            else if (invocation.operation_id == "nudglet.capability.025") {
                if (!has_only_operation_inputs(invocation.inputs, {"file", "expected_space"}))
                    invalid("ICC Color Profile Inspector accepts only a profile and optional expected color space.");
                const auto expected_space = optional_text_argument(invocation.inputs, "expected_space");
                if (expected_space && *expected_space != "gray" && *expected_space != "rgb" &&
                    *expected_space != "cmyk" && *expected_space != "indexed" && *expected_space != "ycbcr" &&
                    *expected_space != "lab" && *expected_space != "other" && *expected_space != "unknown")
                    invalid("ICC expected_space must be gray, rgb, cmyk, indexed, ycbcr, lab, other, or unknown.");
                arguments = {"image", "color-profile", "inspect", file, "--json"};
                if (expected_space) arguments.insert(arguments.end(), {"--expected-space", *expected_space});
            }
            else if (invocation.operation_id == "nudglet.capability.027") {
                if (!has_only_operation_inputs(invocation.inputs, {"file"}))
                    invalid("Image Format Compatibility Doctor accepts only its required image file.");
                arguments = {"image", "compatibility", file, "--json"};
            }
            else if (invocation.operation_id == "nudglet.capability.028") {
                if (!has_only_operation_inputs(invocation.inputs, {"file"}))
                    invalid("Animated Image Integrity accepts only its required image file.");
                arguments = {"image", "animation-integrity", file, "--json"};
            }
            else if (invocation.operation_id == "nudglet.capability.014")
                arguments = {"pdf", "inspect-structure", file};
            else if (invocation.operation_id == "nudglet.capability.018")
                arguments = {"pdf", "audit-fonts", file};
            else if (invocation.operation_id == "nudglet.capability.019")
                arguments = {"pdf", "audit-forms", file};
            else if (invocation.operation_id == "nudglet.capability.020")
                arguments = {"pdf", "submission-preflight", file, "--profile",
                             path_argument(invocation.inputs, "profile")};
            else if (invocation.operation_id == "nudglet.capability.071")
                arguments = {"file", "identify", file, "--json"};
            else if (invocation.operation_id == "nudglet.capability.061") {
                if (!has_only_operation_inputs(invocation.inputs, {"url"}))
                    invalid("Link Rescue workflow input contains an unsupported configuration port.");
                const auto url = optional_text_argument(invocation.inputs, "url");
                if (!url || url->empty() || url->size() > nudglet::diagnostics::kLinkRescueMaximumUrlBytes)
                    invalid("Link Rescue requires one bounded URL text value.");
                arguments = {"project", "link-rescue", "--url", *url, "--json"};
            }
            else if (invocation.operation_id == "nudglet.capability.064") {
                if (!has_only_operation_inputs(invocation.inputs, {"file"}))
                    invalid("Batch Link Extractor workflow input accepts only one selected text file.");
                arguments = {"project", "extract-links", "--file", file, "--format", "json",
                             "--max-output-bytes", "524288", "--redact-source-paths"};
            }
            else if (invocation.operation_id == "nudglet.capability.067") {
                if (!has_only_operation_inputs(invocation.inputs, {"file"}))
                    invalid("HAR Timeline workflow input accepts only one selected HAR file.");
                arguments = {"project", "har-timeline", "--file", file, "--max-input-bytes", "16777216",
                             "--max-entries", "512", "--max-result-bytes", "262144", "--json"};
            }
            else if (invocation.operation_id == "nudglet.capability.070") {
                if (!has_only_operation_inputs(invocation.inputs, {"url", "compare_url"}))
                    invalid("URL Query Inspector accepts only a URL and optional comparison URL.");
                const auto url = optional_text_argument(invocation.inputs, "url");
                const auto compare_url = optional_text_argument(invocation.inputs, "compare_url");
                if (!url || url->empty() || url->size() > 8U << 10U ||
                    (compare_url && (compare_url->empty() || compare_url->size() > 8U << 10U)))
                    invalid("URL Query Inspector requires bounded nonempty URL inputs.");
                arguments = {"project", "inspect-query", "--url", *url, "--json"};
                if (compare_url) arguments.insert(arguments.end(), {"--compare", *compare_url});
            }
            else if (invocation.operation_id == "nudglet.capability.072") {
                if (!has_only_operation_inputs(invocation.inputs, {"left_directory", "right_directory"}))
                    invalid("File and Folder Content Diff accepts only its two directory inputs.");
                arguments = {"files", "diff", path_argument(invocation.inputs, "left_directory"),
                             path_argument(invocation.inputs, "right_directory"), "--max-depth", "24",
                             "--max-entries", "2000", "--max-file-bytes", "33554432",
                             "--max-total-bytes", "268435456", "--max-rename-comparisons", "20000",
                             "--max-result-bytes", "262144", "--json"};
            }
            else if (invocation.operation_id == "nudglet.capability.077") {
                if (!has_only_operation_inputs(invocation.inputs, {"directory"}))
                    invalid("Exact Duplicate Finder accepts only one selected directory.");
                arguments = {"files", "duplicates", path_argument(invocation.inputs, "directory"),
                             "--max-depth", "24", "--max-entries", "4096", "--max-file-bytes", "67108864",
                             "--max-read-bytes", "1073741824", "--max-comparisons", "10000",
                             "--max-result-bytes", "262144", "--json"};
            }
            else if (invocation.operation_id == "nudglet.capability.076") {
                if (!has_only_operation_inputs(invocation.inputs, {"directory", "target"}))
                    invalid("Filename portability accepts only a directory and optional target profile.");
                const auto target = optional_text_argument(invocation.inputs, "target").value_or("windows");
                if (target != "windows" && target != "macos" && target != "linux" && target != "fat32")
                    invalid("Filename portability target must be windows, macos, linux, or fat32.");
                arguments = {"files", "filename-preview", path_argument(invocation.inputs, "directory"),
                             "--target", target, "--max-entries", "4", "--json"};
            }
            else if (invocation.operation_id == "nudglet.capability.080") {
                if (!has_only_operation_inputs(invocation.inputs, {"directory", "sha256"}))
                    invalid("Folder Snapshot accepts only a directory and optional SHA-256 selection.");
                arguments = {"files", "snapshot", path_argument(invocation.inputs, "directory"),
                             "--max-depth", "24", "--max-entries", "2000", "--max-file-bytes", "33554432",
                             "--max-checksum-bytes", "268435456", "--max-result-bytes", "262144",
                             "--max-manifest-bytes", "262144", "--json"};
                if (optional_boolean_argument(invocation.inputs, "sha256").value_or(false))
                    arguments.emplace_back("--sha256");
            }
            else if (invocation.operation_id == "nudglet.capability.085") {
                if (!has_only_operation_inputs(invocation.inputs,
                        {"file", "source", "layout", "sample_format", "sample_rate"}))
                    invalid("Loudness workflow input contains an unsupported configuration port.");
                const auto source = optional_text_argument(invocation.inputs, "source").value_or("wave");
                const auto layout = optional_text_argument(invocation.inputs, "layout");
                const auto sample_format = optional_text_argument(invocation.inputs, "sample_format");
                const auto sample_rate = optional_number_argument(invocation.inputs, "sample_rate");
                if (source != "wave" && source != "raw" && source != "media")
                    invalid("Loudness source must be wave, raw, or media.");
                if (layout && !is_channel_layout(*layout))
                    invalid("Loudness layout is not one of the supported channel layouts.");
                if (source != "media" && !layout)
                    invalid("WAVE and raw PCM workflow inputs require a caller-confirmed layout.");

                arguments = {"media", "loudness", file, "--source", source};
                if (layout) arguments.insert(arguments.end(), {"--layout", *layout});
                if (source == "raw") {
                    if (!sample_format || !is_sample_format(*sample_format) || !sample_rate ||
                        !std::isfinite(*sample_rate) || *sample_rate < 8'000.0 || *sample_rate > 192'000.0 ||
                        std::floor(*sample_rate) != *sample_rate)
                        invalid("Raw PCM requires a supported sample_format and an integer sample_rate from 8000 to 192000 Hz.");
                    arguments.insert(arguments.end(), {"--sample-format", *sample_format, "--sample-rate",
                                                       std::to_string(static_cast<std::uint32_t>(*sample_rate))});
                } else if (sample_format || sample_rate) {
                    invalid("sample_format and sample_rate are accepted only for raw PCM.");
                }
                arguments.emplace_back("--json");
            }
            else if (invocation.operation_id == "nudglet.capability.086") {
                if (!has_only_operation_inputs(invocation.inputs, {"file", "target"}))
                    invalid("Media compatibility workflow input contains an unsupported configuration port.");
                const auto target = optional_text_argument(invocation.inputs, "target").value_or("mp4");
                if (target != "mp4" && target != "webm")
                    invalid("Media compatibility target must be mp4 or webm.");
                arguments = {"media", "compatibility", file, "--target", target, "--json"};
            }
            else if (invocation.operation_id == "nudglet.capability.082") {
                if (!has_only_operation_inputs(invocation.inputs, {"file", "format", "offset_ms"}))
                    invalid("Subtitle Synchronizer received an unsupported configuration input.");
                const auto format = optional_text_argument(invocation.inputs, "format");
                if (format && *format != "auto" && *format != "srt" && *format != "vtt")
                    invalid("Subtitle Synchronizer format must be auto, srt, or vtt.");
                const auto offset = optional_number_argument(invocation.inputs, "offset_ms");
                arguments = {"media", "subtitle-sync", file, "--max-input-bytes", "32768",
                             "--max-output-bytes", "262144", "--json"};
                if (format) arguments.insert(arguments.end(), {"--format", *format});
                if (offset) {
                    if (!std::isfinite(*offset) || std::floor(*offset) != *offset ||
                        *offset < -8'000'000'000'000.0 || *offset > 8'000'000'000'000.0)
                        invalid("Subtitle Synchronizer offset_ms must be an integer within the supported timestamp range.");
                    arguments.insert(arguments.end(), {"--transform", "offset", "--offset-ms",
                                                       std::to_string(static_cast<std::int64_t>(*offset))});
                }
            }
            else if (invocation.operation_id == "nudglet.capability.083") {
                if (!has_only_operation_inputs(invocation.inputs, {"file", "format", "encoding"}))
                    invalid("Subtitle Repair received an unsupported configuration input.");
                const auto format = optional_text_argument(invocation.inputs, "format");
                const auto encoding = optional_text_argument(invocation.inputs, "encoding");
                if (format && *format != "auto" && *format != "srt" && *format != "vtt" && *format != "ass")
                    invalid("Subtitle Repair format must be auto, srt, vtt, or ass.");
                if (encoding && *encoding != "auto" && *encoding != "utf-8" && *encoding != "utf-16le" &&
                    *encoding != "utf-16be" && *encoding != "windows-1252" && *encoding != "iso-8859-1")
                    invalid("Subtitle Repair encoding is not supported.");
                arguments = {"media", "subtitle-repair", file, "--max-input-bytes", "32768",
                             "--max-output-bytes", "262144", "--json"};
                if (format) arguments.insert(arguments.end(), {"--format", *format});
                if (encoding) arguments.insert(arguments.end(), {"--encoding", *encoding});
            }
            else if (invocation.operation_id == "nudglet.capability.088") {
                if (!has_only_operation_inputs(invocation.inputs, {"file"}))
                    invalid("Media Metadata Privacy Review accepts only its required image file.");
                arguments = {"media", "metadata-clean", file, "--max-input-bytes", "1048576", "--json"};
            }
            else if (invocation.operation_id == "nudglet.capability.089") {
                if (!has_only_operation_inputs(invocation.inputs, {"file"}))
                    invalid("Corrupt media triage accepts only the required file input.");
                arguments = {"media", "triage", file, "--max-boxes", "4096", "--max-tracks", "128",
                             "--max-depth", "16", "--max-table-entries", "65536", "--json"};
            }
            else if (invocation.operation_id == "nudglet.capability.096") {
                if (!has_only_operation_inputs(invocation.inputs, {"file"}))
                    invalid("Email authentication analysis accepts only the required file input.");
                arguments = {"project", "email-auth", "--file", file, "--max-input-bytes", "65536",
                             "--max-headers", "256", "--max-results", "256", "--max-findings", "256", "--json"};
            }
            else if (invocation.operation_id == "nudglet.capability.031") {
                if (!has_only_operation_inputs(invocation.inputs, {"file"}))
                    invalid("Unicode Detective accepts only its required text file.");
                arguments = {"text", "unicode-detect", "--file", file, "--json"};
            }
            else if (invocation.operation_id == "nudglet.capability.032") {
                if (!has_only_operation_inputs(invocation.inputs,
                        {"file", "quotes", "keep_copy_artifacts", "keep_duplicate_lines", "no_join_wrapped_lines"}))
                    invalid("Text Cleanup received an unsupported configuration input.");
                arguments = {"text", "cleanup", "--file", file, "--json"};
                if (const auto quotes = optional_text_argument(invocation.inputs, "quotes")) {
                    if (*quotes != "straight" && *quotes != "preserve")
                        invalid("Text Cleanup quotes must be straight or preserve.");
                    arguments.insert(arguments.end(), {"--quotes", *quotes});
                }
                if (optional_boolean_argument(invocation.inputs, "keep_copy_artifacts").value_or(false))
                    arguments.emplace_back("--keep-copy-artifacts");
                if (optional_boolean_argument(invocation.inputs, "keep_duplicate_lines").value_or(false))
                    arguments.emplace_back("--keep-duplicate-lines");
                if (optional_boolean_argument(invocation.inputs, "no_join_wrapped_lines").value_or(false))
                    arguments.emplace_back("--no-join-wrapped-lines");
            }
            else if (invocation.operation_id == "nudglet.capability.039") {
                if (!has_only_operation_inputs(invocation.inputs,
                        {"file", "keep_quoted_history", "keep_signatures", "keep_forwarding_headers",
                         "keep_duplicate_footers", "keep_mailing_list_boilerplate", "reveal_removed_text"}))
                    invalid("Email Thread Cleaner received an unsupported configuration input.");
                arguments = {"text", "email-clean", "--file", file, "--json"};
                if (optional_boolean_argument(invocation.inputs, "keep_quoted_history").value_or(false))
                    arguments.emplace_back("--keep-quoted-history");
                if (optional_boolean_argument(invocation.inputs, "keep_signatures").value_or(false))
                    arguments.emplace_back("--keep-signatures");
                if (optional_boolean_argument(invocation.inputs, "keep_forwarding_headers").value_or(false))
                    arguments.emplace_back("--keep-forwarding-headers");
                if (optional_boolean_argument(invocation.inputs, "keep_duplicate_footers").value_or(false))
                    arguments.emplace_back("--keep-duplicate-footers");
                if (optional_boolean_argument(invocation.inputs, "keep_mailing_list_boilerplate").value_or(false))
                    arguments.emplace_back("--keep-mailing-list-boilerplate");
                if (optional_boolean_argument(invocation.inputs, "reveal_removed_text").value_or(false))
                    arguments.emplace_back("--reveal-removed-text");
            }
            else if (invocation.operation_id == "nudglet.capability.041") {
                if (!has_only_operation_inputs(invocation.inputs, {"format", "file", "compare_file"}))
                    invalid("Structured Data Workbench accepts only a format, file, and optional comparison file.");
                const auto format = optional_text_argument(invocation.inputs, "format");
                if (!format || (*format != "json" && *format != "yaml" && *format != "toml" &&
                                *format != "xml" && *format != "ini"))
                    invalid("Structured Data Workbench format must be json, yaml, toml, xml, or ini.");
                arguments = {"data", "workbench", *format, "--file", file, "--json"};
                if (const auto compare_file = optional_path_argument(invocation.inputs, "compare_file"))
                    arguments.insert(arguments.end(), {"--compare-file", *compare_file});
            }
            else if (invocation.operation_id == "nudglet.capability.042") {
                if (!has_only_operation_inputs(invocation.inputs,
                        {"file", "delimiter", "no_header", "keep_bom", "hide_embedded_newlines"}))
                    invalid("CSV Repair accepts only a file and optional delimiter or review flags.");
                arguments = {"data", "csv-repair", "--file", file, "--json"};
                if (const auto delimiter = optional_text_argument(invocation.inputs, "delimiter")) {
                    if (!is_csv_delimiter(*delimiter))
                        invalid("CSV Repair delimiter must be auto, comma, semicolon, tab, pipe, or one printable ASCII character.");
                    arguments.insert(arguments.end(), {"--delimiter", *delimiter});
                }
                if (optional_boolean_argument(invocation.inputs, "no_header").value_or(false))
                    arguments.emplace_back("--no-header");
                if (optional_boolean_argument(invocation.inputs, "keep_bom").value_or(false))
                    arguments.emplace_back("--keep-bom");
                if (optional_boolean_argument(invocation.inputs, "hide_embedded_newlines").value_or(false))
                    arguments.emplace_back("--hide-embedded-newlines");
            }
            else if (invocation.operation_id == "nudglet.capability.043") {
                if (!has_only_operation_inputs(invocation.inputs,
                        {"file", "delimiter", "source_locale", "target_locale", "date_format",
                         "boolean_format", "no_header"}))
                    invalid("CSV Locale Normalizer received an unsupported configuration input.");
                arguments = {"data", "csv-normalize", "--file", file, "--json"};
                if (const auto delimiter = optional_text_argument(invocation.inputs, "delimiter")) {
                    if (!is_csv_delimiter(*delimiter))
                        invalid("CSV Locale Normalizer delimiter must be auto, comma, semicolon, tab, pipe, or one printable ASCII character.");
                    arguments.insert(arguments.end(), {"--delimiter", *delimiter});
                }
                if (const auto source_locale = optional_text_argument(invocation.inputs, "source_locale")) {
                    if (!is_csv_locale(*source_locale, true))
                        invalid("CSV Locale Normalizer source_locale is not a supported locale.");
                    arguments.insert(arguments.end(), {"--source-locale", *source_locale});
                }
                if (const auto target_locale = optional_text_argument(invocation.inputs, "target_locale")) {
                    if (!is_csv_locale(*target_locale, false))
                        invalid("CSV Locale Normalizer target_locale is not a supported locale.");
                    arguments.insert(arguments.end(), {"--target-locale", *target_locale});
                }
                if (const auto date_format = optional_text_argument(invocation.inputs, "date_format")) {
                    if (*date_format != "iso" && *date_format != "dmy-slash" && *date_format != "mdy-slash" &&
                        *date_format != "ymd-dash" && *date_format != "dmy-dot")
                        invalid("CSV Locale Normalizer date_format must be iso, dmy-slash, mdy-slash, ymd-dash, or dmy-dot.");
                    arguments.insert(arguments.end(), {"--date-format", *date_format});
                }
                if (const auto boolean_format = optional_text_argument(invocation.inputs, "boolean_format")) {
                    if (*boolean_format != "localized" && *boolean_format != "lowercase" &&
                        *boolean_format != "title" && *boolean_format != "uppercase")
                        invalid("CSV Locale Normalizer boolean_format must be localized, lowercase, title, or uppercase.");
                    arguments.insert(arguments.end(), {"--boolean-format", *boolean_format});
                }
                if (optional_boolean_argument(invocation.inputs, "no_header").value_or(false))
                    arguments.emplace_back("--no-header");
            }
            else if (invocation.operation_id == "nudglet.capability.044") {
                if (!has_only_operation_inputs(invocation.inputs, {"file"}))
                    invalid("JSONL Repair accepts only its required JSONL file.");
                arguments = {"data", "jsonl-repair", "--file", file, "--json"};
            }
            else if (invocation.operation_id == "nudglet.capability.045") {
                if (!has_only_operation_inputs(invocation.inputs, {"file", "schema_file"}))
                    invalid("JSON Schema Validator accepts only an instance file and a schema file.");
                arguments = {"data", "schema-validate", "--file", file, "--schema-file",
                             path_argument(invocation.inputs, "schema_file"), "--json"};
            }
            else if (invocation.operation_id == "nudglet.capability.046") {
                if (!has_only_operation_inputs(invocation.inputs,
                        {"pattern", "file", "replacement", "ignore_case", "dot_matches_newline", "max_matches"}))
                    invalid("Regex Workbench received an unsupported configuration input.");
                const auto pattern = optional_text_argument(invocation.inputs, "pattern");
                if (!pattern || pattern->empty()) invalid("Regex Workbench requires a nonempty pattern.");
                arguments = {"data", "regex-workbench", *pattern, "--file", file, "--json"};
                if (const auto replacement = optional_text_argument(invocation.inputs, "replacement"))
                    arguments.insert(arguments.end(), {"--replacement", *replacement});
                if (optional_boolean_argument(invocation.inputs, "ignore_case").value_or(false))
                    arguments.emplace_back("--ignore-case");
                if (optional_boolean_argument(invocation.inputs, "dot_matches_newline").value_or(false))
                    arguments.emplace_back("--dot-matches-newline");
                if (const auto max_matches = optional_number_argument(invocation.inputs, "max_matches")) {
                    if (!std::isfinite(*max_matches) || std::floor(*max_matches) != *max_matches ||
                        *max_matches < 1.0 || *max_matches > 10000.0)
                        invalid("Regex Workbench max_matches must be an integer from 1 to 10000.");
                    arguments.insert(arguments.end(), {"--max-matches",
                        std::to_string(static_cast<std::size_t>(*max_matches))});
                }
            }
            else if (invocation.operation_id == "nudglet.capability.047") {
                if (!has_only_operation_inputs(invocation.inputs,
                        {"file", "source_encoding", "line_endings", "minimum_confidence",
                         "replace_invalid_sequences", "preserve_bom", "no_mojibake_repair"}))
                    invalid("Encoding Doctor received an unsupported configuration input.");
                arguments = {"data", "encoding-doctor", "--file", file, "--json"};
                if (const auto source_encoding = optional_text_argument(invocation.inputs, "source_encoding")) {
                    if (!is_encoding_name(*source_encoding))
                        invalid("Encoding Doctor source_encoding is not a supported encoding.");
                    arguments.insert(arguments.end(), {"--source-encoding", *source_encoding});
                }
                if (const auto line_endings = optional_text_argument(invocation.inputs, "line_endings")) {
                    if (!is_line_ending_style(*line_endings))
                        invalid("Encoding Doctor line_endings must be preserve, lf, crlf, or cr.");
                    arguments.insert(arguments.end(), {"--line-endings", *line_endings});
                }
                if (const auto confidence = optional_number_argument(invocation.inputs, "minimum_confidence")) {
                    if (!std::isfinite(*confidence) || std::floor(*confidence) != *confidence ||
                        *confidence < 0.0 || *confidence > 100.0)
                        invalid("Encoding Doctor minimum_confidence must be an integer from 0 to 100.");
                    arguments.insert(arguments.end(), {"--minimum-confidence",
                        std::to_string(static_cast<int>(*confidence))});
                }
                if (optional_boolean_argument(invocation.inputs, "replace_invalid_sequences").value_or(false))
                    arguments.emplace_back("--replace-invalid-sequences");
                if (optional_boolean_argument(invocation.inputs, "preserve_bom").value_or(false))
                    arguments.emplace_back("--preserve-bom");
                if (optional_boolean_argument(invocation.inputs, "no_mojibake_repair").value_or(false))
                    arguments.emplace_back("--no-mojibake-repair");
            }
            else if (invocation.operation_id == "nudglet.capability.048") {
                if (!has_only_operation_inputs(invocation.inputs, {"file", "reveal_values"}))
                    invalid("JWT Inspector accepts only a token file and optional value-reveal selection.");
                arguments = {"data", "jwt-inspect", "--file", file, "--json"};
                if (optional_boolean_argument(invocation.inputs, "reveal_values").value_or(false))
                    arguments.emplace_back("--reveal-values");
            }
            else
                return nudglet::OperationError{nudglet::OperationErrorCode::unsupported,
                                               "No workflow adapter is registered for this operation."};

            const auto executable = nudglet::platform::current_executable_path();
            if (const auto* error = std::get_if<nudglet::OperationError>(&executable)) return *error;
            nudglet::platform::ProcessRunOptions options;
            options.maximum_stdout_bytes = 2U << 20U;
            options.capture_standard_error = true;
            options.maximum_stderr_bytes = 64U << 10U;
            const auto process = nudglet::platform::run_process(
                std::get<std::filesystem::path>(executable), arguments, options, invocation.cancellation);
            if (const auto* error = std::get_if<nudglet::OperationError>(&process)) return *error;
            const auto& result = std::get<nudglet::platform::ProcessRunResult>(process);
            if (result.standard_output.size() > kWorkflowComposerMaximumTextBytes)
                return nudglet::OperationError{nudglet::OperationErrorCode::unsupported,
                                               "The registered operation report exceeded the workflow text limit."};
            auto report = json::parse(result.standard_output, nullptr, false);
            if (report.is_discarded() || !report.is_object() || report.contains("error"))
                return nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                                               "The registered operation did not return structured JSON."};
            // Animation reports contain the selected input path. Do not copy that local path into
            // persisted workflow history or downstream workflow outputs.
            auto report_text = result.standard_output;
            if (invocation.operation_id == "nudglet.capability.028") {
                report.erase("input_path");
                report_text = report.dump(2);
            }
            return WorkflowValueMap{{"report_json", WorkflowText{report_text}},
                                    {"exit_code", WorkflowNumber{static_cast<double>(result.exit_code)}}};
        } catch (const std::exception& error) {
            return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input, error.what()};
        } catch (...) {
            return nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                                           "Unknown workflow adapter failure."};
        }
    };
    return executor;
}

[[nodiscard]] json validation_json(const WorkflowValidationReport& report) {
    json issues = json::array();
    for (const auto& issue : report.issues)
        issues.push_back({{"step_id", issue.step_id}, {"message", issue.message}});
    return {{"valid", report.valid()}, {"issues_truncated", report.issues_truncated}, {"issues", std::move(issues)}};
}

[[nodiscard]] WorkflowValidationReport validate_definition_and_defaults(
    const WorkflowDefinition& definition, const WorkflowValueMap& defaults) {
    auto report = validate_workflow_definition(definition, registered_operations());
    const auto default_report = validate_workflow_inputs(definition, defaults, false);
    for (const auto& issue : default_report.issues) {
        if (report.issues.size() >= kWorkflowComposerMaximumValidationIssues) {
            report.issues_truncated = true;
            break;
        }
        report.issues.push_back({"default_inputs", issue.message});
    }
    report.issues_truncated = report.issues_truncated || default_report.issues_truncated;
    return report;
}

[[nodiscard]] json run_json(const WorkflowRunReport& report) {
    json steps = json::array();
    for (const auto& step : report.steps) {
        json outputs = json::object();
        for (const auto& [name, value] : step.outputs) outputs[name] = value_json(value);
        steps.push_back({{"step_id", step.step_id}, {"state", to_string(step.state)},
                         {"message", step.message}, {"outputs", std::move(outputs)}});
    }
    json outputs = json::object();
    for (const auto& [name, value] : report.outputs) outputs[name] = value_json(value);
    json result{{"workflow_id", report.workflow_id}, {"steps", std::move(steps)},
                {"outputs", std::move(outputs)}, {"succeeded_count", report.succeeded_count},
                {"failed_count", report.failed_count}, {"skipped_count", report.skipped_count},
                {"cancelled_count", report.cancelled_count}, {"cancellation_requested", report.cancellation_requested},
                {"stopped_after_failure", report.stopped_after_failure}};
    if (report.terminal_error)
        result["terminal_error"] = {{"code", nudglet::to_string(report.terminal_error->code)},
                                    {"message", report.terminal_error->message}};
    return result;
}

[[nodiscard]] json preview_json(const WorkflowPreviewReport& report) {
    json steps = json::array();
    for (const auto& step : report.steps) {
        json inputs = json::object();
        for (const auto& [name, value] : step.resolved_inputs) inputs[name] = value_json(value);
        steps.push_back({{"step_id", step.step_id}, {"state", to_string(step.state)},
                         {"operation_id", step.operation_id}, {"explanation", step.explanation},
                         {"resolved_inputs", std::move(inputs)}});
    }
    json outputs = json::object();
    for (const auto& [name, value] : report.resolved_outputs) outputs[name] = value_json(value);
    return {{"workflow_id", report.workflow_id}, {"steps", std::move(steps)},
            {"resolved_outputs", std::move(outputs)}, {"unresolved_outputs", report.unresolved_outputs},
            {"operation_count", report.operation_count}, {"conditional_count", report.conditional_count},
            {"validation_failure_count", report.validation_failure_count},
            {"operations_executed", report.operations_executed}};
}

void print_error(std::string_view message, int& exit_code) {
    std::cout << json{{"error", message}}.dump(2) << '\n';
    exit_code = 2;
}

struct WorkflowComposerCliState {
    std::string validate_path;
    std::string preview_path;
    std::string preview_inputs_path;
    std::string run_path;
    std::string run_inputs_path;
    std::string template_path;
    std::string instance_template_path;
    std::string instance_inputs_path;
    std::string catalog_list_path;
    std::string catalog_save_path;
    std::string catalog_template_path;
    bool replace_template{};
    std::string catalog_remove_path;
    std::string catalog_remove_id;
    std::string catalog_instance_path;
    std::string catalog_instance_id;
    std::string catalog_instance_inputs;
};

} // namespace

void register_workflow_composer_commands(CLI::App* app, int& operation_exit_code) {
    auto* workflow_command = app->add_subcommand("workflow", "Validate, preview, and run typed local workflows.");
    workflow_command->require_subcommand(1);
    // CLI11 stores references to these targets, so the state must outlive this registration function.
    auto state = std::make_shared<WorkflowComposerCliState>();

    auto* validate = workflow_command->add_subcommand("validate", "Validate a workflow definition without running steps.");
    validate->add_option("--definition", state->validate_path, "Version 1 workflow JSON file.")->required();
    validate->callback([state, &operation_exit_code]() {
        auto& validate_path = state->validate_path;
        try {
            WorkflowValueMap defaults;
            const auto definition = parse_definition(read_json_file(validate_path, kMaximumDefinitionBytes), &defaults);
            const auto report = validate_definition_and_defaults(definition, defaults);
            std::cout << validation_json(report).dump(2) << '\n';
            if (!report.valid()) operation_exit_code = 1;
        } catch (const std::exception& error) { print_error(error.what(), operation_exit_code); }
    });

    auto* preview = workflow_command->add_subcommand("preview", "Preview inputs, conditions, and outputs without invoking operations.");
    preview->add_option("--definition", state->preview_path, "Version 1 workflow JSON file.")->required();
    preview->add_option("--inputs", state->preview_inputs_path, "Optional JSON object of typed workflow inputs.");
    preview->callback([state, &operation_exit_code]() {
        auto& preview_path = state->preview_path;
        auto& preview_inputs_path = state->preview_inputs_path;
        try {
            WorkflowValueMap inputs;
            const auto definition = parse_definition(read_json_file(preview_path, kMaximumDefinitionBytes), &inputs);
            if (!preview_inputs_path.empty()) {
                const auto overrides = parse_values(read_json_file(preview_inputs_path, kMaximumInputBytes));
                for (const auto& [name, value] : overrides) inputs.insert_or_assign(name, value);
            }
            const auto validation = validate_workflow_definition(definition, registered_operations());
            if (!validation.valid()) {
                std::cout << json{{"validation", validation_json(validation)}}.dump(2) << '\n';
                operation_exit_code = 1;
                return;
            }
            const auto result = preview_workflow(definition, inputs, registered_operations());
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                print_error(error->message, operation_exit_code);
                return;
            }
            const auto output = preview_json(std::get<WorkflowPreviewReport>(result));
            std::cout << output.dump(2) << '\n';
            if (output.value("validation_failure_count", std::size_t{0U}) != 0U) operation_exit_code = 1;
        } catch (const std::exception& error) { print_error(error.what(), operation_exit_code); }
    });

    auto* run = workflow_command->add_subcommand("run", "Run registered local operations and return per-step results.");
    run->add_option("--definition", state->run_path, "Version 1 workflow JSON file.")->required();
    run->add_option("--inputs", state->run_inputs_path, "Optional JSON object of typed workflow inputs.");
    run->callback([state, &operation_exit_code]() {
        auto& run_path = state->run_path;
        auto& run_inputs_path = state->run_inputs_path;
        try {
            WorkflowValueMap inputs;
            const auto definition = parse_definition(read_json_file(run_path, kMaximumDefinitionBytes), &inputs);
            if (!run_inputs_path.empty()) {
                const auto overrides = parse_values(read_json_file(run_inputs_path, kMaximumInputBytes));
                for (const auto& [name, value] : overrides) inputs.insert_or_assign(name, value);
            }
            const auto validation = validate_workflow_definition(definition, registered_operations());
            if (!validation.valid()) {
                std::cout << json{{"validation", validation_json(validation)}}.dump(2) << '\n';
                operation_exit_code = 1;
                return;
            }
            const auto executor = make_executor();
            const auto result = run_workflow(definition, inputs, executor);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                print_error(error->message, operation_exit_code);
                return;
            }
            const auto& report = std::get<WorkflowRunReport>(result);
            std::cout << run_json(report).dump(2) << '\n';
            if (report.failed_count != 0U || report.cancelled_count != 0U || report.terminal_error.has_value())
                operation_exit_code = 1;
        } catch (const std::exception& error) { print_error(error.what(), operation_exit_code); }
    });

    auto* template_validate = workflow_command->add_subcommand(
        "template-validate", "Validate a reusable workflow template and its typed defaults.");
    template_validate->add_option("--definition", state->template_path,
        "Reusable template JSON containing default_inputs and a workflow definition.")->required();
    template_validate->callback([state, &operation_exit_code]() {
        auto& template_path = state->template_path;
        try {
            WorkflowValueMap defaults;
            auto definition = parse_definition(read_json_file(template_path, kMaximumDefinitionBytes), &defaults);
            WorkflowTemplateLibrary library;
            const auto saved = save_workflow_template(library,
                {definition.workflow_id, definition.name, {}, std::move(definition), std::move(defaults)},
                registered_operations());
            if (const auto* error = std::get_if<nudglet::OperationError>(&saved)) {
                print_error(error->message, operation_exit_code);
                return;
            }
            std::cout << json{{"valid", true}, {"template_id", library.templates.front().template_id},
                             {"default_input_count", library.templates.front().default_inputs.size()}}.dump(2) << '\n';
        } catch (const std::exception& error) { print_error(error.what(), operation_exit_code); }
    });

    auto* template_instantiate = workflow_command->add_subcommand(
        "template-instantiate", "Merge typed input overrides with a reusable template's defaults.");
    template_instantiate->add_option("--template", state->instance_template_path, "Reusable workflow template JSON file.")->required();
    template_instantiate->add_option("--inputs", state->instance_inputs_path, "Optional typed input overrides JSON.");
    template_instantiate->callback([state, &operation_exit_code]() {
        auto& instance_template_path = state->instance_template_path;
        auto& instance_inputs_path = state->instance_inputs_path;
        try {
            WorkflowValueMap defaults;
            auto definition = parse_definition(read_json_file(instance_template_path, kMaximumDefinitionBytes), &defaults);
            WorkflowTemplateLibrary library;
            const auto saved = save_workflow_template(library,
                {definition.workflow_id, definition.name, {}, std::move(definition), std::move(defaults)},
                registered_operations());
            if (const auto* error = std::get_if<nudglet::OperationError>(&saved)) {
                print_error(error->message, operation_exit_code);
                return;
            }
            WorkflowValueMap overrides;
            if (!instance_inputs_path.empty())
                overrides = parse_values(read_json_file(instance_inputs_path, kMaximumInputBytes));
            const auto instance = instantiate_workflow_template(
                library, library.templates.front().template_id, overrides, registered_operations());
            if (const auto* error = std::get_if<nudglet::OperationError>(&instance)) {
                print_error(error->message, operation_exit_code);
                return;
            }
            const auto& value = std::get<WorkflowTemplateInstance>(instance);
            json inputs = json::object();
            for (const auto& [name, item] : value.inputs) inputs[name] = value_json(item);
            std::cout << json{{"workflow_id", value.workflow.workflow_id}, {"inputs", std::move(inputs)},
                             {"missing_required_inputs", value.missing_required_inputs}}.dump(2) << '\n';
            if (!value.missing_required_inputs.empty()) operation_exit_code = 1;
        } catch (const std::exception& error) { print_error(error.what(), operation_exit_code); }
    });

    auto* template_catalog = workflow_command->add_subcommand(
        "template-catalog", "Manage reusable workflow templates in a bounded local catalog.");
    auto* catalog_list = template_catalog->add_subcommand("list", "List reusable templates in the local catalog.");
    catalog_list->add_option("--catalog", state->catalog_list_path, "Catalog path; defaults to Nudglet user data.");
    catalog_list->callback([state, &operation_exit_code]() {
        auto& catalog_list_path = state->catalog_list_path;
        try {
            const auto path = workflow_catalog_path(catalog_list_path);
            if (!workflow_catalog_exists(path)) {
                std::cout << json{{"schema_version", 1}, {"templates", json::array()}}.dump(2) << '\n';
                return;
            }
            const auto loaded = load_workflow_template_catalog(path, registered_operations());
            if (const auto* error = std::get_if<nudglet::OperationError>(&loaded)) {
                print_error(error->message, operation_exit_code); return;
            }
            json templates = json::array();
            for (const auto& item : std::get<WorkflowTemplateLibrary>(loaded).templates)
                templates.push_back({{"template_id", item.template_id}, {"title", item.title},
                    {"description", item.description}, {"workflow_id", item.workflow.workflow_id},
                    {"step_count", item.workflow.steps.size()}, {"default_input_count", item.default_inputs.size()}});
            std::cout << json{{"schema_version", 1}, {"catalog", nudglet::utility::to_utf8(path.u8string())},
                             {"templates", std::move(templates)}}.dump(2) << '\n';
        } catch (const std::exception& error) { print_error(error.what(), operation_exit_code); }
    });

    auto* catalog_save = template_catalog->add_subcommand(
        "save", "Save a validated template definition to the local catalog.");
    catalog_save->add_option("--template", state->catalog_template_path, "Reusable workflow JSON definition.")->required();
    catalog_save->add_option("--catalog", state->catalog_save_path, "Catalog path; defaults to Nudglet user data.");
    catalog_save->add_flag("--replace", state->replace_template, "Allow replacing an existing template with the same workflow ID.");
    catalog_save->callback([state, &operation_exit_code]() {
        auto& catalog_save_path = state->catalog_save_path;
        auto& catalog_template_path = state->catalog_template_path;
        auto& replace_template = state->replace_template;
        try {
            const auto path = workflow_catalog_path(catalog_save_path);
            const bool exists = workflow_catalog_exists(path);
            WorkflowTemplateLibrary library;
            if (exists) {
                const auto loaded = load_workflow_template_catalog(path, registered_operations());
                if (const auto* error = std::get_if<nudglet::OperationError>(&loaded)) {
                    print_error(error->message, operation_exit_code); return;
                }
                library = std::get<WorkflowTemplateLibrary>(loaded);
            }
            WorkflowValueMap defaults;
            auto definition = parse_definition(read_json_file(catalog_template_path, kMaximumDefinitionBytes), &defaults);
            const auto found = std::find_if(library.templates.begin(), library.templates.end(), [&](const auto& item) {
                return item.template_id == definition.workflow_id;
            });
            const bool replacing = found != library.templates.end();
            const auto saved_id = definition.workflow_id;
            if (replacing && !replace_template) {
                print_error("A catalog template with this workflow ID already exists. Pass --replace to update it.",
                            operation_exit_code); return;
            }
            const auto saved = save_workflow_template(library,
                {definition.workflow_id, definition.name, {}, std::move(definition), std::move(defaults)},
                registered_operations());
            if (const auto* error = std::get_if<nudglet::OperationError>(&saved)) {
                print_error(error->message, operation_exit_code); return;
            }
            const auto published = save_workflow_template_catalog(path, library, registered_operations(), exists);
            if (const auto* error = std::get_if<nudglet::OperationError>(&published)) {
                print_error(error->message, operation_exit_code); return;
            }
            std::cout << json{{"saved", true}, {"template_id", saved_id},
                {"replaced", replacing},
                {"catalog", nudglet::utility::to_utf8(path.u8string())}}.dump(2) << '\n';
        } catch (const std::exception& error) { print_error(error.what(), operation_exit_code); }
    });

    auto* catalog_remove = template_catalog->add_subcommand(
        "remove", "Remove a template from the local catalog using an atomic catalog update.");
    catalog_remove->add_option("--id", state->catalog_remove_id, "Template ID to remove.")->required();
    catalog_remove->add_option("--catalog", state->catalog_remove_path, "Catalog path; defaults to Nudglet user data.");
    catalog_remove->callback([state, &operation_exit_code]() {
        auto& catalog_remove_path = state->catalog_remove_path;
        auto& catalog_remove_id = state->catalog_remove_id;
        try {
            const auto path = workflow_catalog_path(catalog_remove_path);
            if (!workflow_catalog_exists(path)) {
                print_error("The local workflow catalog was not found.", operation_exit_code); return;
            }
            const auto removed = remove_workflow_template_from_catalog(path, catalog_remove_id, registered_operations());
            if (const auto* error = std::get_if<nudglet::OperationError>(&removed)) {
                print_error(error->message, operation_exit_code); return;
            }
            std::cout << json{{"removed", std::get<bool>(removed)}, {"template_id", catalog_remove_id}}.dump(2) << '\n';
        } catch (const std::exception& error) { print_error(error.what(), operation_exit_code); }
    });

    auto* catalog_instantiate = template_catalog->add_subcommand(
        "instantiate", "Instantiate a catalog template with typed input overrides.");
    catalog_instantiate->add_option("--id", state->catalog_instance_id, "Template ID to instantiate.")->required();
    catalog_instantiate->add_option("--inputs", state->catalog_instance_inputs, "Optional typed input overrides JSON.");
    catalog_instantiate->add_option("--catalog", state->catalog_instance_path, "Catalog path; defaults to Nudglet user data.");
    catalog_instantiate->callback([state, &operation_exit_code]() {
        auto& catalog_instance_path = state->catalog_instance_path;
        auto& catalog_instance_id = state->catalog_instance_id;
        auto& catalog_instance_inputs = state->catalog_instance_inputs;
        try {
            const auto path = workflow_catalog_path(catalog_instance_path);
            const auto loaded = load_workflow_template_catalog(path, registered_operations());
            if (const auto* error = std::get_if<nudglet::OperationError>(&loaded)) {
                print_error(error->message, operation_exit_code); return;
            }
            WorkflowValueMap overrides;
            if (!catalog_instance_inputs.empty())
                overrides = parse_values(read_json_file(catalog_instance_inputs, kMaximumInputBytes));
            const auto instance = instantiate_workflow_template(std::get<WorkflowTemplateLibrary>(loaded),
                catalog_instance_id, overrides, registered_operations());
            if (const auto* error = std::get_if<nudglet::OperationError>(&instance)) {
                print_error(error->message, operation_exit_code); return;
            }
            const auto& value = std::get<WorkflowTemplateInstance>(instance);
            json inputs = json::object();
            for (const auto& [name, item] : value.inputs) inputs[name] = value_json(item);
            std::cout << json{{"workflow_id", value.workflow.workflow_id}, {"inputs", std::move(inputs)},
                {"missing_required_inputs", value.missing_required_inputs}}.dump(2) << '\n';
            if (!value.missing_required_inputs.empty()) operation_exit_code = 1;
        } catch (const std::exception& error) { print_error(error.what(), operation_exit_code); }
    });
}
