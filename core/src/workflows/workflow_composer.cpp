// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workflows/workflow_composer.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace nudglet::workflows {
namespace {

using OperationIndex = std::map<std::string, const WorkflowOperationDefinition*, std::less<>>;
using TypeMap = std::map<std::string, WorkflowValueType, std::less<>>;
using StepOutputMap = std::map<std::string, WorkflowValueMap, std::less<>>;

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] bool valid_utf8(std::string_view value) noexcept {
    std::size_t index = 0U;
    while (index < value.size()) {
        const auto first = static_cast<unsigned char>(value[index]);
        if (first <= 0x7fU) {
            if (first == 0U) return false;
            ++index;
            continue;
        }

        std::size_t continuation_count = 0U;
        std::uint32_t code_point = 0U;
        if (first >= 0xc2U && first <= 0xdfU) {
            continuation_count = 1U;
            code_point = static_cast<std::uint32_t>(first & 0x1fU);
        } else if (first >= 0xe0U && first <= 0xefU) {
            continuation_count = 2U;
            code_point = static_cast<std::uint32_t>(first & 0x0fU);
        } else if (first >= 0xf0U && first <= 0xf4U) {
            continuation_count = 3U;
            code_point = static_cast<std::uint32_t>(first & 0x07U);
        } else {
            return false;
        }
        if (continuation_count > value.size() - index - 1U) return false;
        for (std::size_t offset = 1U; offset <= continuation_count; ++offset) {
            const auto next = static_cast<unsigned char>(value[index + offset]);
            if ((next & 0xc0U) != 0x80U) return false;
            code_point = (code_point << 6U) | static_cast<std::uint32_t>(next & 0x3fU);
        }
        if ((continuation_count == 2U && code_point < 0x800U) ||
            (continuation_count == 3U && code_point < 0x10000U) ||
            (code_point >= 0xd800U && code_point <= 0xdfffU) || code_point > 0x10ffffU)
            return false;
        index += continuation_count + 1U;
    }
    return true;
}

[[nodiscard]] bool valid_name(std::string_view value, std::size_t maximum) noexcept {
    if (value.empty() || value.size() > maximum || !valid_utf8(value)) return false;
    return std::none_of(value.begin(), value.end(), [](unsigned char character) {
        return character < 0x20U || character == 0x7fU;
    });
}

[[nodiscard]] bool valid_value_type(WorkflowValueType type) noexcept {
    switch (type) {
    case WorkflowValueType::text:
    case WorkflowValueType::number:
    case WorkflowValueType::boolean:
    case WorkflowValueType::file_path:
        return true;
    }
    return false;
}

[[nodiscard]] bool valid_reference_scope(WorkflowReferenceScope scope) noexcept {
    return scope == WorkflowReferenceScope::workflow_input || scope == WorkflowReferenceScope::step_output;
}

[[nodiscard]] bool valid_failure_policy(WorkflowFailurePolicy policy) noexcept {
    return policy == WorkflowFailurePolicy::stop_workflow ||
           policy == WorkflowFailurePolicy::continue_independent_steps;
}

[[nodiscard]] bool valid_value(const WorkflowValue& value, std::string* reason = nullptr) {
    const auto fail = [reason](const char* message) {
        if (reason != nullptr) *reason = message;
        return false;
    };
    if (const auto* text = std::get_if<WorkflowText>(&value)) {
        if (text->value.size() > kWorkflowComposerMaximumTextBytes)
            return fail("Text value exceeds the 1 MiB limit.");
        if (!valid_utf8(text->value)) return fail("Text value is not valid UTF-8 or contains a NUL byte.");
        return true;
    }
    if (const auto* number = std::get_if<WorkflowNumber>(&value)) {
        if (!std::isfinite(number->value)) return fail("Number values must be finite.");
        return true;
    }
    if (std::holds_alternative<WorkflowBoolean>(value)) return true;
    const auto& path = std::get<WorkflowFilePath>(value).value;
    if (path.empty()) return fail("File path values must not be empty.");
    const auto& native = path.native();
    if (native.size() > kWorkflowComposerMaximumPathUnits)
        return fail("File path exceeds the configured path-unit limit.");
    if (native.find(std::filesystem::path::value_type{}) != std::filesystem::path::string_type::npos)
        return fail("File path contains a NUL code unit.");
    return true;
}

[[nodiscard]] std::size_t value_cost(const WorkflowValue& value) noexcept {
    constexpr std::size_t fixed_cost = 32U;
    if (const auto* text = std::get_if<WorkflowText>(&value)) {
        return text->value.size() > std::numeric_limits<std::size_t>::max() - fixed_cost
                   ? std::numeric_limits<std::size_t>::max()
                   : fixed_cost + text->value.size();
    }
    if (const auto* path = std::get_if<WorkflowFilePath>(&value)) {
        const auto units = path->value.native().size();
        constexpr auto unit_size = sizeof(std::filesystem::path::value_type);
        if (units > (std::numeric_limits<std::size_t>::max() - fixed_cost) / unit_size)
            return std::numeric_limits<std::size_t>::max();
        return fixed_cost + units * unit_size;
    }
    return fixed_cost + sizeof(double);
}

[[nodiscard]] bool add_cost(std::size_t& total, std::size_t cost, std::size_t limit) noexcept {
    if (cost > limit || total > limit - cost) return false;
    total += cost;
    return true;
}

[[nodiscard]] bool valid_value_map(const WorkflowValueMap& values, std::size_t maximum_values,
                                  std::size_t maximum_bytes, std::string* reason = nullptr) {
    const auto fail = [reason](std::string message) {
        if (reason != nullptr) *reason = std::move(message);
        return false;
    };
    if (values.size() > maximum_values) return fail("Value map exceeds its item limit.");
    std::size_t total_bytes = 0U;
    for (const auto& [name, value] : values) {
        if (!valid_name(name, kWorkflowComposerMaximumNameBytes))
            return fail("Value map contains an invalid or oversized name.");
        std::string value_reason;
        if (!valid_value(value, &value_reason)) return fail("Value '" + name + "': " + value_reason);
        if (!add_cost(total_bytes, value_cost(value), maximum_bytes))
            return fail("Value map exceeds its aggregate storage limit.");
    }
    return true;
}

[[nodiscard]] bool same_type(const WorkflowValue& value, WorkflowValueType type) noexcept {
    return workflow_value_type(value) == type;
}

[[nodiscard]] bool valid_input_definitions(const WorkflowDefinition& workflow,
                                           WorkflowValidationReport* report = nullptr) {
    bool valid = true;
    std::set<std::string, std::less<>> names;
    if (workflow.inputs.size() > kWorkflowComposerMaximumInputs) {
        valid = false;
        if (report != nullptr) report->issues.push_back({{}, "Workflow declares too many inputs."});
    }
    const auto count = std::min(workflow.inputs.size(), kWorkflowComposerMaximumInputs);
    for (std::size_t index = 0U; index < count; ++index) {
        const auto& input = workflow.inputs[index];
        if (!valid_name(input.name, kWorkflowComposerMaximumNameBytes) || !valid_value_type(input.type) ||
            !names.insert(input.name).second) {
            valid = false;
            if (report != nullptr) report->issues.push_back({{}, "Workflow input names or types are invalid or duplicated."});
        }
    }
    return valid;
}

[[nodiscard]] const WorkflowOperationDefinition* find_operation(const OperationIndex& index,
                                                                std::string_view id) noexcept {
    const auto found = index.find(id);
    return found == index.end() ? nullptr : found->second;
}

[[nodiscard]] OperationIndex index_operations(const std::vector<WorkflowOperationDefinition>& operations,
                                              WorkflowValidationReport& report) {
    OperationIndex result;
    if (operations.size() > kWorkflowComposerMaximumOperations) {
        report.issues.push_back({{}, "Operation registry exceeds the configured limit."});
        return result;
    }
    for (const auto& operation : operations) {
        bool operation_valid = valid_name(operation.operation_id, kWorkflowComposerMaximumIdentifierBytes) &&
                               operation.inputs.size() <= kWorkflowComposerMaximumPortsPerOperation &&
                               operation.outputs.size() <= kWorkflowComposerMaximumPortsPerOperation;
        std::set<std::string, std::less<>> port_names;
        const auto input_count = std::min(operation.inputs.size(), kWorkflowComposerMaximumPortsPerOperation);
        for (std::size_t index = 0U; index < input_count; ++index) {
            const auto& port = operation.inputs[index];
            operation_valid = operation_valid && valid_name(port.name, kWorkflowComposerMaximumNameBytes) &&
                              valid_value_type(port.type) && port_names.insert(port.name).second;
        }
        port_names.clear();
        const auto output_count = std::min(operation.outputs.size(), kWorkflowComposerMaximumPortsPerOperation);
        for (std::size_t index = 0U; index < output_count; ++index) {
            const auto& port = operation.outputs[index];
            operation_valid = operation_valid && valid_name(port.name, kWorkflowComposerMaximumNameBytes) &&
                              valid_value_type(port.type) && port_names.insert(port.name).second;
        }
        if (!operation_valid) {
            report.issues.push_back({{}, "Registered operation or one of its ports is invalid."});
            continue;
        }
        if (!result.emplace(operation.operation_id, &operation).second)
            report.issues.push_back({{}, "Operation registry contains a duplicate operation ID."});
    }
    return result;
}

void add_issue(WorkflowValidationReport& report, std::string step_id, std::string message) {
    if (report.issues.size() >= kWorkflowComposerMaximumValidationIssues) {
        report.issues_truncated = true;
        return;
    }
    if (step_id.size() > kWorkflowComposerMaximumIdentifierBytes)
        step_id.resize(kWorkflowComposerMaximumIdentifierBytes);
    if (message.size() > kWorkflowComposerMaximumMessageBytes)
        message.resize(kWorkflowComposerMaximumMessageBytes);
    report.issues.push_back({std::move(step_id), std::move(message)});
}

[[nodiscard]] bool valid_comparison_operator(WorkflowComparisonOperator operation) noexcept {
    switch (operation) {
    case WorkflowComparisonOperator::equal:
    case WorkflowComparisonOperator::not_equal:
    case WorkflowComparisonOperator::less_than:
    case WorkflowComparisonOperator::less_than_or_equal:
    case WorkflowComparisonOperator::greater_than:
    case WorkflowComparisonOperator::greater_than_or_equal:
    case WorkflowComparisonOperator::contains:
        return true;
    }
    return false;
}

[[nodiscard]] bool valid_extension(std::string_view extension) noexcept {
    if (extension.size() < 2U || extension.size() > 32U || extension.front() != '.') return false;
    bool previous_dot = false;
    for (std::size_t index = 1U; index < extension.size(); ++index) {
        const auto character = static_cast<unsigned char>(extension[index]);
        const bool dot = character == static_cast<unsigned char>('.');
        const bool alpha_numeric = (character >= static_cast<unsigned char>('a') &&
                                    character <= static_cast<unsigned char>('z')) ||
                                   (character >= static_cast<unsigned char>('A') &&
                                    character <= static_cast<unsigned char>('Z')) ||
                                   (character >= static_cast<unsigned char>('0') &&
                                    character <= static_cast<unsigned char>('9'));
        if (!dot && !alpha_numeric) return false;
        if (dot && (previous_dot || index + 1U == extension.size())) return false;
        previous_dot = dot;
    }
    return true;
}

[[nodiscard]] bool valid_rule_for_type(const WorkflowValidationRule& rule, WorkflowValueType type,
                                       std::string& message) {
    switch (rule.kind) {
    case WorkflowValidationKind::non_empty_text:
        if (type != WorkflowValueType::text) {
            message = "Non-empty text validation requires a text value.";
            return false;
        }
        return true;
    case WorkflowValidationKind::maximum_text_bytes:
        if (type != WorkflowValueType::text || rule.maximum_text_bytes == 0U ||
            rule.maximum_text_bytes > kWorkflowComposerMaximumTextBytes) {
            message = "Maximum text validation requires text and a limit from 1 byte through 1 MiB.";
            return false;
        }
        return true;
    case WorkflowValidationKind::number_range:
        if (type != WorkflowValueType::number || !std::isfinite(rule.minimum_number) ||
            !std::isfinite(rule.maximum_number) || rule.minimum_number > rule.maximum_number) {
            message = "Number range validation requires finite ordered bounds and a number value.";
            return false;
        }
        return true;
    case WorkflowValidationKind::allowed_file_extension:
        if (type != WorkflowValueType::file_path || rule.allowed_extensions.empty() ||
            rule.allowed_extensions.size() > 64U ||
            !std::all_of(rule.allowed_extensions.begin(), rule.allowed_extensions.end(), valid_extension)) {
            message = "File extension validation requires one or more simple bounded extensions.";
            return false;
        }
        return true;
    }
    message = "Validation rule kind is invalid.";
    return false;
}

[[nodiscard]] bool contains_text(std::string_view text, std::string_view pattern) {
    if (pattern.empty()) return true;
    std::vector<std::size_t> prefix(pattern.size(), 0U);
    for (std::size_t index = 1U, matched = 0U; index < pattern.size();) {
        if (pattern[index] == pattern[matched]) {
            prefix[index++] = ++matched;
        } else if (matched != 0U) {
            matched = prefix[matched - 1U];
        } else {
            prefix[index++] = 0U;
        }
    }
    for (std::size_t index = 0U, matched = 0U; index < text.size();) {
        if (text[index] == pattern[matched]) {
            ++index;
            if (++matched == pattern.size()) return true;
        } else if (matched != 0U) {
            matched = prefix[matched - 1U];
        } else {
            ++index;
        }
    }
    return false;
}

[[nodiscard]] std::optional<WorkflowValueType> binding_type(
    const WorkflowBinding& binding, const TypeMap& workflow_inputs, const TypeMap& known_step_outputs,
    std::string& message) {
    if (const auto* value = std::get_if<WorkflowValue>(&binding.value)) {
        if (!valid_value(*value, &message)) return std::nullopt;
        return workflow_value_type(*value);
    }
    const auto& reference = std::get<WorkflowValueReference>(binding.value);
    if (!valid_reference_scope(reference.scope) ||
        !valid_name(reference.name, reference.scope == WorkflowReferenceScope::workflow_input
                                       ? kWorkflowComposerMaximumNameBytes
                                       : kWorkflowComposerMaximumIdentifierBytes)) {
        message = "Value reference has an invalid scope or name.";
        return std::nullopt;
    }
    if (reference.scope == WorkflowReferenceScope::workflow_input) {
        if (!reference.output_name.empty()) {
            message = "Workflow input references must not name an output port.";
            return std::nullopt;
        }
        const auto found = workflow_inputs.find(reference.name);
        if (found == workflow_inputs.end()) {
            message = "Value reference names an undeclared workflow input.";
            return std::nullopt;
        }
        return found->second;
    }
    if (!valid_name(reference.output_name, kWorkflowComposerMaximumNameBytes)) {
        message = "Step output reference has an invalid port name.";
        return std::nullopt;
    }
    const auto found = known_step_outputs.find(reference.name + "\n" + reference.output_name);
    if (found == known_step_outputs.end()) {
        message = "Step output reference must name an output from an earlier step.";
        return std::nullopt;
    }
    return found->second;
}

[[nodiscard]] std::optional<WorkflowValueType> reference_type(
    const WorkflowValueReference& reference, const TypeMap& workflow_inputs, const TypeMap& all_step_outputs,
    std::string& message) {
    WorkflowBinding binding{reference};
    return binding_type(binding, workflow_inputs, all_step_outputs, message);
}

[[nodiscard]] bool compare_values(const WorkflowValue& left, WorkflowComparisonOperator operation,
                                  const std::optional<WorkflowValue>& right, bool& result,
                                  std::string& message) {
    if (!right.has_value()) {
        const auto* boolean = std::get_if<WorkflowBoolean>(&left);
        if (boolean == nullptr || (operation != WorkflowComparisonOperator::equal &&
                                   operation != WorkflowComparisonOperator::not_equal)) {
            message = "A condition without a right value must test a boolean using equal or not_equal.";
            return false;
        }
        result = operation == WorkflowComparisonOperator::equal ? boolean->value : !boolean->value;
        return true;
    }
    if (workflow_value_type(left) != workflow_value_type(*right)) {
        message = "Condition operands must have matching types.";
        return false;
    }
    switch (operation) {
    case WorkflowComparisonOperator::equal:
        if (const auto* l = std::get_if<WorkflowText>(&left)) result = l->value == std::get<WorkflowText>(*right).value;
        else if (const auto* l = std::get_if<WorkflowNumber>(&left)) result = l->value == std::get<WorkflowNumber>(*right).value;
        else if (const auto* l = std::get_if<WorkflowBoolean>(&left)) result = l->value == std::get<WorkflowBoolean>(*right).value;
        else result = std::get<WorkflowFilePath>(left).value == std::get<WorkflowFilePath>(*right).value;
        return true;
    case WorkflowComparisonOperator::not_equal:
        if (!compare_values(left, WorkflowComparisonOperator::equal, right, result, message)) return false;
        result = !result;
        return true;
    case WorkflowComparisonOperator::less_than:
    case WorkflowComparisonOperator::less_than_or_equal:
    case WorkflowComparisonOperator::greater_than:
    case WorkflowComparisonOperator::greater_than_or_equal: {
        bool less = false;
        bool equal = false;
        if (const auto* l = std::get_if<WorkflowNumber>(&left)) {
            const auto r = std::get<WorkflowNumber>(*right).value;
            less = l->value < r;
            equal = l->value == r;
        } else if (const auto* l = std::get_if<WorkflowText>(&left)) {
            const auto& r = std::get<WorkflowText>(*right).value;
            less = l->value < r;
            equal = l->value == r;
        } else {
            message = "Ordered comparisons are supported only for text and numbers.";
            return false;
        }
        switch (operation) {
        case WorkflowComparisonOperator::less_than: result = less; break;
        case WorkflowComparisonOperator::less_than_or_equal: result = less || equal; break;
        case WorkflowComparisonOperator::greater_than: result = !less && !equal; break;
        case WorkflowComparisonOperator::greater_than_or_equal: result = !less; break;
        default: return false;
        }
        return true;
    }
    case WorkflowComparisonOperator::contains:
        if (const auto* l = std::get_if<WorkflowText>(&left))
            result = contains_text(l->value, std::get<WorkflowText>(*right).value);
        else {
            message = "Contains comparisons are supported only for text.";
            return false;
        }
        return true;
    }
    message = "Condition comparison operator is invalid.";
    return false;
}

[[nodiscard]] std::optional<WorkflowValue> resolve_reference(const WorkflowValueReference& reference,
                                                              const WorkflowValueMap& inputs,
                                                              const StepOutputMap& outputs) {
    if (reference.scope == WorkflowReferenceScope::workflow_input) {
        const auto found = inputs.find(reference.name);
        if (found == inputs.end()) return std::nullopt;
        return found->second;
    }
    if (reference.scope != WorkflowReferenceScope::step_output) return std::nullopt;
    const auto step = outputs.find(reference.name);
    if (step == outputs.end()) return std::nullopt;
    const auto output = step->second.find(reference.output_name);
    if (output == step->second.end()) return std::nullopt;
    return output->second;
}

[[nodiscard]] std::optional<WorkflowValue> resolve_binding(const WorkflowBinding& binding,
                                                           const WorkflowValueMap& inputs,
                                                           const StepOutputMap& outputs) {
    if (const auto* value = std::get_if<WorkflowValue>(&binding.value)) return *value;
    return resolve_reference(std::get<WorkflowValueReference>(binding.value), inputs, outputs);
}

[[nodiscard]] std::string bounded_message(std::string_view message, std::string_view fallback) {
    if (!valid_utf8(message) || message.empty()) message = fallback;
    std::size_t length = std::min(message.size(), kWorkflowComposerMaximumMessageBytes);
    while (length > 0U && length < message.size() &&
           (static_cast<unsigned char>(message[length]) & 0xc0U) == 0x80U)
        --length;
    return std::string(message.substr(0U, length));
}

[[nodiscard]] std::string join_issues(const WorkflowValidationReport& report) {
    if (report.issues.empty()) return "Workflow validation failed.";
    auto message = report.issues.front().message;
    if (report.issues_truncated) message += " (additional validation issues were omitted)";
    return bounded_message(message, "Workflow validation failed.");
}

[[nodiscard]] bool validate_operation_values(const WorkflowValueMap& values,
                                             const std::vector<WorkflowPortDefinition>& ports,
                                             bool require_required, std::string& message) {
    if (values.size() > ports.size()) {
        message = "Operation returned or received an undeclared port.";
        return false;
    }
    for (const auto& [name, value] : values) {
        const auto port = std::find_if(ports.begin(), ports.end(), [&name](const auto& item) {
            return item.name == name;
        });
        if (port == ports.end() || !same_type(value, port->type) || !valid_value(value, &message)) {
            if (message.empty()) message = "Operation value does not match its declared port type.";
            return false;
        }
    }
    if (require_required) {
        for (const auto& port : ports) {
            if (port.required && !values.contains(port.name)) {
                message = "Operation omitted required output '" + port.name + "'.";
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] bool apply_validation(const WorkflowValue& value, const WorkflowValidationRule& rule,
                                    std::string& message) {
    switch (rule.kind) {
    case WorkflowValidationKind::non_empty_text:
        if (std::get<WorkflowText>(value).value.empty()) {
            message = "Text must not be empty.";
            return false;
        }
        return true;
    case WorkflowValidationKind::maximum_text_bytes:
        if (std::get<WorkflowText>(value).value.size() > rule.maximum_text_bytes) {
            message = "Text exceeds the configured byte limit.";
            return false;
        }
        return true;
    case WorkflowValidationKind::number_range: {
        const auto number = std::get<WorkflowNumber>(value).value;
        if (number < rule.minimum_number || number > rule.maximum_number) {
            message = "Number is outside the configured range.";
            return false;
        }
        return true;
    }
    case WorkflowValidationKind::allowed_file_extension: {
        const auto& path = std::get<WorkflowFilePath>(value).value;
        const auto filename = path.filename().native();
        for (const auto& allowed : rule.allowed_extensions) {
            if (filename.size() < allowed.size()) continue;
            const auto start = filename.size() - allowed.size();
            bool matches = true;
            for (std::size_t index = 0U; index < allowed.size(); ++index) {
                auto unit = static_cast<std::uint32_t>(filename[start + index]);
                auto expected = static_cast<unsigned char>(allowed[index]);
                if (unit >= static_cast<std::uint32_t>('A') && unit <= static_cast<std::uint32_t>('Z'))
                    unit += static_cast<std::uint32_t>('a' - 'A');
                if (expected >= static_cast<unsigned char>('A') && expected <= static_cast<unsigned char>('Z'))
                    expected = static_cast<unsigned char>(expected + static_cast<unsigned char>('a' - 'A'));
                if (unit != expected) {
                    matches = false;
                    break;
                }
            }
            if (matches) return true;
        }
        message = "File name does not have an allowed extension.";
        return false;
    }
    }
    message = "Validation rule kind is invalid.";
    return false;
}

[[nodiscard]] std::vector<WorkflowValueReference> output_sources(const WorkflowOutputDefinition& output) {
    std::vector<WorkflowValueReference> sources;
    sources.reserve(1U + std::min(output.alternative_sources.size(), kWorkflowComposerMaximumSteps));
    sources.push_back(output.source);
    const auto count = std::min(output.alternative_sources.size(), kWorkflowComposerMaximumSteps);
    sources.insert(sources.end(), output.alternative_sources.begin(),
                   output.alternative_sources.begin() + static_cast<std::ptrdiff_t>(count));
    return sources;
}

void append_unique(std::vector<std::string>& target, std::string value) {
    if (target.size() < kWorkflowComposerMaximumSteps * 4U &&
        std::find(target.begin(), target.end(), value) == target.end())
        target.push_back(std::move(value));
}

} // namespace

namespace {

using CatalogJson = nlohmann::json;

struct CatalogFailure {
    OperationError error;
};

[[noreturn]] void catalog_fail(OperationErrorCode code, std::string message) {
    throw CatalogFailure{{code, std::move(message)}};
}

[[nodiscard]] bool catalog_keys(const CatalogJson& value,
                                std::initializer_list<std::string_view> allowed) {
    if (!value.is_object()) return false;
    return std::all_of(value.begin(), value.end(), [&](const auto& item) {
        return std::find(allowed.begin(), allowed.end(), item.key()) != allowed.end();
    });
}

[[nodiscard]] CatalogJson catalog_value_json(const WorkflowValue& value) {
    if (const auto* text = std::get_if<WorkflowText>(&value)) return {{"type", "text"}, {"value", text->value}};
    if (const auto* number = std::get_if<WorkflowNumber>(&value)) return {{"type", "number"}, {"value", number->value}};
    if (const auto* boolean = std::get_if<WorkflowBoolean>(&value)) return {{"type", "boolean"}, {"value", boolean->value}};
    const auto encoded = std::get<WorkflowFilePath>(value).value.generic_u8string();
    return {{"type", "file_path"}, {"value", std::string(reinterpret_cast<const char*>(encoded.data()), encoded.size())}};
}

[[nodiscard]] WorkflowValue catalog_parse_value(const CatalogJson& value) {
    if (!catalog_keys(value, {"type", "value"}) || value.size() != 2U ||
        !value.contains("type") || !value.at("type").is_string() || !value.contains("value"))
        throw std::runtime_error("A catalog workflow value must contain exactly a type and value.");
    const auto type = value.at("type").get<std::string>();
    const auto& raw = value.at("value");
    if (type == "text" && raw.is_string()) return WorkflowText{raw.get<std::string>()};
    if (type == "number" && raw.is_number() && std::isfinite(raw.get<double>()))
        return WorkflowNumber{raw.get<double>()};
    if (type == "boolean" && raw.is_boolean()) return WorkflowBoolean{raw.get<bool>()};
    if (type == "file_path" && raw.is_string()) {
        const auto text = raw.get<std::string>();
        if (text.size() > kWorkflowComposerMaximumPathUnits || !valid_utf8(text))
            throw std::runtime_error("A catalog file path is invalid or too long.");
        std::u8string encoded;
        encoded.reserve(text.size());
        for (const unsigned char byte : text) encoded.push_back(static_cast<char8_t>(byte));
        return WorkflowFilePath{std::filesystem::path(encoded)};
    }
    throw std::runtime_error("A catalog workflow value does not match its declared type.");
}

[[nodiscard]] std::string_view catalog_type_name(WorkflowValueType type) noexcept {
    return to_string(type);
}

[[nodiscard]] WorkflowValueType catalog_parse_type(const CatalogJson& value) {
    if (!value.is_string()) throw std::runtime_error("A catalog workflow type must be a string.");
    const auto type = value.get<std::string>();
    if (type == "text") return WorkflowValueType::text;
    if (type == "number") return WorkflowValueType::number;
    if (type == "boolean") return WorkflowValueType::boolean;
    if (type == "file_path") return WorkflowValueType::file_path;
    throw std::runtime_error("A catalog workflow value type is unsupported.");
}

[[nodiscard]] CatalogJson catalog_reference_json(const WorkflowValueReference& reference) {
    if (reference.scope == WorkflowReferenceScope::workflow_input)
        return {{"scope", "workflow_input"}, {"name", reference.name}};
    return {{"scope", "step_output"}, {"name", reference.name}, {"output_name", reference.output_name}};
}

[[nodiscard]] WorkflowValueReference catalog_parse_reference(const CatalogJson& value) {
    if (!catalog_keys(value, {"scope", "name", "output_name"}) || !value.contains("scope") ||
        !value.contains("name") || !value.at("scope").is_string() || !value.at("name").is_string())
        throw std::runtime_error("A catalog workflow reference is malformed.");
    const auto scope = value.at("scope").get<std::string>();
    const auto name = value.at("name").get<std::string>();
    if (scope == "workflow_input") {
        if (value.size() != 2U) throw std::runtime_error("A workflow input reference has unexpected fields.");
        return {WorkflowReferenceScope::workflow_input, name, {}};
    }
    if (scope == "step_output" && value.contains("output_name") && value.size() == 3U &&
        value.at("output_name").is_string())
        return {WorkflowReferenceScope::step_output, name, value.at("output_name").get<std::string>()};
    throw std::runtime_error("A catalog workflow reference scope is invalid.");
}

[[nodiscard]] CatalogJson catalog_binding_json(const WorkflowBinding& binding) {
    if (const auto* literal = std::get_if<WorkflowValue>(&binding.value))
        return {{"literal", catalog_value_json(*literal)}};
    return {{"reference", catalog_reference_json(std::get<WorkflowValueReference>(binding.value))}};
}

[[nodiscard]] WorkflowBinding catalog_parse_binding(const CatalogJson& value) {
    if (!catalog_keys(value, {"literal", "reference"}) || value.size() != 1U)
        throw std::runtime_error("A catalog workflow binding must have one value source.");
    if (value.contains("literal")) return {catalog_parse_value(value.at("literal"))};
    return {catalog_parse_reference(value.at("reference"))};
}

[[nodiscard]] std::string_view catalog_comparison_name(WorkflowComparisonOperator value) noexcept {
    switch (value) {
    case WorkflowComparisonOperator::equal: return "equal";
    case WorkflowComparisonOperator::not_equal: return "not_equal";
    case WorkflowComparisonOperator::less_than: return "less_than";
    case WorkflowComparisonOperator::less_than_or_equal: return "less_than_or_equal";
    case WorkflowComparisonOperator::greater_than: return "greater_than";
    case WorkflowComparisonOperator::greater_than_or_equal: return "greater_than_or_equal";
    case WorkflowComparisonOperator::contains: return "contains";
    }
    return "equal";
}

[[nodiscard]] WorkflowComparisonOperator catalog_parse_comparison(const CatalogJson& value) {
    if (!value.is_string()) throw std::runtime_error("A catalog comparison operator must be a string.");
    const auto text = value.get<std::string>();
    if (text == "equal") return WorkflowComparisonOperator::equal;
    if (text == "not_equal") return WorkflowComparisonOperator::not_equal;
    if (text == "less_than") return WorkflowComparisonOperator::less_than;
    if (text == "less_than_or_equal") return WorkflowComparisonOperator::less_than_or_equal;
    if (text == "greater_than") return WorkflowComparisonOperator::greater_than;
    if (text == "greater_than_or_equal") return WorkflowComparisonOperator::greater_than_or_equal;
    if (text == "contains") return WorkflowComparisonOperator::contains;
    throw std::runtime_error("A catalog comparison operator is unsupported.");
}

[[nodiscard]] std::string_view catalog_failure_name(WorkflowFailurePolicy value) noexcept {
    return value == WorkflowFailurePolicy::stop_workflow ? "stop_workflow" : "continue_independent_steps";
}

[[nodiscard]] WorkflowFailurePolicy catalog_parse_failure(const CatalogJson& value) {
    if (!value.is_string()) throw std::runtime_error("A catalog failure policy must be a string.");
    const auto text = value.get<std::string>();
    if (text == "stop_workflow") return WorkflowFailurePolicy::stop_workflow;
    if (text == "continue_independent_steps") return WorkflowFailurePolicy::continue_independent_steps;
    throw std::runtime_error("A catalog failure policy is unsupported.");
}

[[nodiscard]] std::string_view catalog_rule_name(WorkflowValidationKind value) noexcept {
    switch (value) {
    case WorkflowValidationKind::non_empty_text: return "non_empty_text";
    case WorkflowValidationKind::maximum_text_bytes: return "maximum_text_bytes";
    case WorkflowValidationKind::number_range: return "number_range";
    case WorkflowValidationKind::allowed_file_extension: return "allowed_file_extension";
    }
    return "non_empty_text";
}

[[nodiscard]] CatalogJson catalog_workflow_json(const WorkflowDefinition& workflow) {
    CatalogJson inputs = CatalogJson::array();
    for (const auto& input : workflow.inputs)
        inputs.push_back({{"name", input.name}, {"type", catalog_type_name(input.type)}, {"required", input.required}});
    CatalogJson outputs = CatalogJson::array();
    for (const auto& output : workflow.outputs) {
        CatalogJson alternatives = CatalogJson::array();
        for (const auto& source : output.alternative_sources) alternatives.push_back(catalog_reference_json(source));
        outputs.push_back({{"name", output.name}, {"type", catalog_type_name(output.type)},
                           {"source", catalog_reference_json(output.source)},
                           {"alternative_sources", std::move(alternatives)}, {"required", output.required}});
    }
    CatalogJson steps = CatalogJson::array();
    for (const auto& step : workflow.steps) {
        CatalogJson encoded;
        std::visit([&](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            encoded = {{"step_id", item.metadata.step_id}, {"on_failure", catalog_failure_name(item.metadata.on_failure)}};
            if (item.metadata.guard.has_value())
                encoded["guard"] = {{"reference", catalog_reference_json(item.metadata.guard->reference)},
                                    {"run_when", item.metadata.guard->run_when}};
            if constexpr (std::is_same_v<T, WorkflowOperationStep>) {
                encoded["type"] = "operation";
                encoded["operation_id"] = item.operation_id;
                encoded["inputs"] = CatalogJson::object();
                for (const auto& [name, binding] : item.inputs) encoded["inputs"][name] = catalog_binding_json(binding);
            } else if constexpr (std::is_same_v<T, WorkflowConditionStep>) {
                encoded["type"] = "condition";
                encoded["left"] = catalog_binding_json(item.left);
                encoded["comparison"] = catalog_comparison_name(item.comparison);
                if (item.right.has_value()) encoded["right"] = catalog_binding_json(*item.right);
            } else {
                encoded["type"] = "validation";
                encoded["value"] = catalog_binding_json(item.value);
                CatalogJson rule{{"kind", catalog_rule_name(item.rule.kind)}};
                if (item.rule.kind == WorkflowValidationKind::maximum_text_bytes)
                    rule["maximum_text_bytes"] = item.rule.maximum_text_bytes;
                else if (item.rule.kind == WorkflowValidationKind::number_range) {
                    rule["minimum_number"] = item.rule.minimum_number;
                    rule["maximum_number"] = item.rule.maximum_number;
                } else if (item.rule.kind == WorkflowValidationKind::allowed_file_extension)
                    rule["allowed_extensions"] = item.rule.allowed_extensions;
                encoded["rule"] = std::move(rule);
            }
        }, step);
        steps.push_back(std::move(encoded));
    }
    return {{"schema_version", 1}, {"workflow_id", workflow.workflow_id}, {"name", workflow.name},
            {"inputs", std::move(inputs)}, {"outputs", std::move(outputs)}, {"steps", std::move(steps)}};
}

[[nodiscard]] WorkflowValidationRule catalog_parse_rule(const CatalogJson& value) {
    if (!catalog_keys(value, {"kind", "maximum_text_bytes", "minimum_number", "maximum_number", "allowed_extensions"}) ||
        !value.contains("kind") || !value.at("kind").is_string())
        throw std::runtime_error("A catalog validation rule is malformed.");
    const auto kind = value.at("kind").get<std::string>();
    WorkflowValidationRule rule;
    if (kind == "non_empty_text") rule.kind = WorkflowValidationKind::non_empty_text;
    else if (kind == "maximum_text_bytes") rule.kind = WorkflowValidationKind::maximum_text_bytes;
    else if (kind == "number_range") rule.kind = WorkflowValidationKind::number_range;
    else if (kind == "allowed_file_extension") rule.kind = WorkflowValidationKind::allowed_file_extension;
    else throw std::runtime_error("A catalog validation rule kind is unsupported.");
    if (value.contains("maximum_text_bytes")) {
        if (!value.at("maximum_text_bytes").is_number_unsigned() ||
            value.at("maximum_text_bytes").get<std::uint64_t>() > kWorkflowComposerMaximumTextBytes)
            throw std::runtime_error("A catalog text limit is invalid.");
        rule.maximum_text_bytes = value.at("maximum_text_bytes").get<std::size_t>();
    }
    if (value.contains("minimum_number")) {
        if (!value.at("minimum_number").is_number() || !std::isfinite(value.at("minimum_number").get<double>()))
            throw std::runtime_error("A catalog numeric minimum is invalid.");
        rule.minimum_number = value.at("minimum_number").get<double>();
    }
    if (value.contains("maximum_number")) {
        if (!value.at("maximum_number").is_number() || !std::isfinite(value.at("maximum_number").get<double>()))
            throw std::runtime_error("A catalog numeric maximum is invalid.");
        rule.maximum_number = value.at("maximum_number").get<double>();
    }
    if (value.contains("allowed_extensions")) {
        const auto& list = value.at("allowed_extensions");
        if (!list.is_array() || list.size() > 64U) throw std::runtime_error("A catalog extension list is too large.");
        for (const auto& extension : list) {
            if (!extension.is_string() || extension.get<std::string>().size() > 64U)
                throw std::runtime_error("A catalog file extension is invalid.");
            rule.allowed_extensions.push_back(extension.get<std::string>());
        }
    }
    return rule;
}

[[nodiscard]] WorkflowDefinition catalog_parse_workflow(const CatalogJson& value) {
    if (!catalog_keys(value, {"schema_version", "workflow_id", "name", "inputs", "outputs", "steps"}) ||
        value.size() != 6U || !value.contains("schema_version") || !value.at("schema_version").is_number_integer() ||
        value.at("schema_version").get<int>() != 1 || !value.contains("workflow_id") ||
        !value.at("workflow_id").is_string() || !value.contains("name") || !value.at("name").is_string() ||
        !value.contains("inputs") || !value.at("inputs").is_array() || !value.contains("outputs") ||
        !value.at("outputs").is_array() || !value.contains("steps") || !value.at("steps").is_array())
        throw std::runtime_error("A catalog workflow must use supported schema version 1.");
    if (value.at("inputs").size() > kWorkflowComposerMaximumInputs ||
        value.at("outputs").size() > kWorkflowComposerMaximumOutputs ||
        value.at("steps").size() > kWorkflowComposerMaximumSteps)
        throw std::runtime_error("A catalog workflow exceeds its item limits.");
    WorkflowDefinition workflow;
    workflow.workflow_id = value.at("workflow_id").get<std::string>();
    workflow.name = value.at("name").get<std::string>();
    for (const auto& item : value.at("inputs")) {
        if (!catalog_keys(item, {"name", "type", "required"}) || !item.contains("name") ||
            !item.at("name").is_string() || !item.contains("type") ||
            (item.contains("required") && !item.at("required").is_boolean()))
            throw std::runtime_error("A catalog workflow input is malformed.");
        workflow.inputs.push_back({item.at("name").get<std::string>(), catalog_parse_type(item.at("type")),
                                   item.value("required", true)});
    }
    for (const auto& item : value.at("outputs")) {
        if (!catalog_keys(item, {"name", "type", "source", "alternative_sources", "required"}) ||
            !item.contains("name") || !item.at("name").is_string() || !item.contains("type") ||
            !item.contains("source") || (item.contains("required") && !item.at("required").is_boolean()))
            throw std::runtime_error("A catalog workflow output is malformed.");
        WorkflowOutputDefinition output{item.at("name").get<std::string>(), catalog_parse_type(item.at("type")),
                                        catalog_parse_reference(item.at("source")), {}, item.value("required", true)};
        if (item.contains("alternative_sources")) {
            const auto& alternatives = item.at("alternative_sources");
            if (!alternatives.is_array() || alternatives.size() > kWorkflowComposerMaximumSteps)
                throw std::runtime_error("A catalog workflow has too many alternative output sources.");
            for (const auto& source : alternatives) output.alternative_sources.push_back(catalog_parse_reference(source));
        }
        workflow.outputs.push_back(std::move(output));
    }
    for (const auto& item : value.at("steps")) {
        if (!item.is_object() || !item.contains("type") || !item.at("type").is_string() ||
            !item.contains("step_id") || !item.at("step_id").is_string())
            throw std::runtime_error("A catalog workflow step is malformed.");
        if ((item.contains("on_failure") && !item.at("on_failure").is_string()) ||
            (item.contains("guard") && !item.at("guard").is_null() &&
             (!catalog_keys(item.at("guard"), {"reference", "run_when"}) ||
              !item.at("guard").contains("reference") || !item.at("guard").contains("run_when") ||
              !item.at("guard").at("run_when").is_boolean())))
            throw std::runtime_error("A catalog workflow step policy or guard is malformed.");
        WorkflowStepMetadata metadata;
        metadata.step_id = item.at("step_id").get<std::string>();
        if (item.contains("on_failure")) metadata.on_failure = catalog_parse_failure(item.at("on_failure"));
        if (item.contains("guard") && !item.at("guard").is_null())
            metadata.guard = WorkflowBooleanGuard{catalog_parse_reference(item.at("guard").at("reference")),
                                                   item.at("guard").at("run_when").get<bool>()};
        const auto kind = item.at("type").get<std::string>();
        if (kind == "operation") {
            if (!catalog_keys(item, {"type", "step_id", "operation_id", "inputs", "guard", "on_failure"}) ||
                !item.contains("operation_id") || !item.at("operation_id").is_string() ||
                !item.contains("inputs") || !item.at("inputs").is_object() ||
                item.at("inputs").size() > kWorkflowComposerMaximumPortsPerOperation)
                throw std::runtime_error("A catalog operation step is malformed.");
            WorkflowOperationStep operation{metadata, item.at("operation_id").get<std::string>(), {}};
            for (auto binding = item.at("inputs").begin(); binding != item.at("inputs").end(); ++binding)
                operation.inputs.emplace(binding.key(), catalog_parse_binding(binding.value()));
            workflow.steps.emplace_back(std::move(operation));
        } else if (kind == "condition") {
            if (!catalog_keys(item, {"type", "step_id", "left", "comparison", "right", "guard", "on_failure"}) ||
                !item.contains("left") || !item.contains("comparison"))
                throw std::runtime_error("A catalog condition step is malformed.");
            WorkflowConditionStep condition{metadata, catalog_parse_binding(item.at("left")),
                catalog_parse_comparison(item.at("comparison")), std::nullopt};
            if (item.contains("right")) condition.right = catalog_parse_binding(item.at("right"));
            workflow.steps.emplace_back(std::move(condition));
        } else if (kind == "validation") {
            if (!catalog_keys(item, {"type", "step_id", "value", "rule", "guard", "on_failure"}) ||
                !item.contains("value") || !item.contains("rule"))
                throw std::runtime_error("A catalog validation step is malformed.");
            workflow.steps.emplace_back(WorkflowValidationStep{metadata, catalog_parse_binding(item.at("value")),
                                                                catalog_parse_rule(item.at("rule"))});
        } else throw std::runtime_error("A catalog workflow step type is unsupported.");
    }
    return workflow;
}

[[nodiscard]] CatalogJson catalog_template_json(const WorkflowTemplate& item) {
    CatalogJson defaults = CatalogJson::object();
    for (const auto& [name, value] : item.default_inputs) defaults[name] = catalog_value_json(value);
    return {{"template_id", item.template_id}, {"title", item.title},
            {"description", item.description}, {"workflow", catalog_workflow_json(item.workflow)},
            {"default_inputs", std::move(defaults)}};
}

[[nodiscard]] WorkflowTemplateLibrary catalog_decode(const CatalogJson& value,
        const std::vector<WorkflowOperationDefinition>& operations) {
    if (!catalog_keys(value, {"schema_version", "templates"}) || value.size() != 2U ||
        !value.contains("schema_version") || !value.at("schema_version").is_number_integer() ||
        value.at("schema_version").get<int>() != 1 || !value.contains("templates") ||
        !value.at("templates").is_array())
        throw std::runtime_error("A workflow catalog must use schema version 1.");
    if (value.at("templates").size() > kWorkflowComposerMaximumTemplates)
        throw std::runtime_error("The workflow catalog exceeds its template count limit.");
    WorkflowTemplateLibrary library;
    library.templates.reserve(value.at("templates").size());
    for (const auto& item : value.at("templates")) {
        if (!catalog_keys(item, {"template_id", "title", "description", "workflow", "default_inputs"}) ||
            item.size() != 5U || !item.contains("template_id") || !item.at("template_id").is_string() ||
            !item.contains("title") || !item.at("title").is_string() || !item.contains("description") ||
            !item.at("description").is_string() || !item.contains("workflow") ||
            !item.contains("default_inputs") || !item.at("default_inputs").is_object() ||
            item.at("default_inputs").size() > kWorkflowComposerMaximumInputs)
            throw std::runtime_error("A workflow catalog template record is malformed.");
        WorkflowValueMap defaults;
        for (auto entry = item.at("default_inputs").begin(); entry != item.at("default_inputs").end(); ++entry)
            defaults.emplace(entry.key(), catalog_parse_value(entry.value()));
        WorkflowTemplate parsed{item.at("template_id").get<std::string>(), item.at("title").get<std::string>(),
            item.at("description").get<std::string>(), catalog_parse_workflow(item.at("workflow")), std::move(defaults)};
        if (std::any_of(library.templates.begin(), library.templates.end(), [&](const auto& known) {
                return known.template_id == parsed.template_id;
            })) throw std::runtime_error("The workflow catalog contains a duplicate template ID.");
        const auto saved = save_workflow_template(library, std::move(parsed), operations);
        if (const auto* error = std::get_if<OperationError>(&saved)) throw std::runtime_error(error->message);
    }
    return library;
}

[[nodiscard]] bool bounded_json_depth(std::string_view input) noexcept {
    bool in_string = false;
    bool escaped = false;
    std::size_t depth = 0U;
    for (const char character : input) {
        if (in_string) {
            if (escaped) escaped = false;
            else if (character == '\\') escaped = true;
            else if (character == '"') in_string = false;
        } else if (character == '"') in_string = true;
        else if (character == '{' || character == '[') {
            if (++depth > 64U) return false;
        } else if (character == '}' || character == ']') {
            if (depth == 0U) return false;
            --depth;
        }
    }
    return !in_string && depth == 0U;
}

[[nodiscard]] std::string catalog_temporary_name() {
    static std::atomic<std::uint64_t> sequence{};
#if defined(_WIN32)
    const auto process = static_cast<std::uint64_t>(GetCurrentProcessId());
#else
    const auto process = static_cast<std::uint64_t>(::getpid());
#endif
    const auto clock = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    return ".nudglet-workflow-catalog-" + std::to_string(process) + "-" + std::to_string(clock) + "-" +
           std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed)) + ".tmp";
}

[[nodiscard]] std::string catalog_read_file(const std::filesystem::path& path) {
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) catalog_fail(GetLastError() == ERROR_ACCESS_DENIED ?
        OperationErrorCode::permission_denied : OperationErrorCode::io_error,
        "The local workflow catalog could not be opened safely.");
    FILE_ATTRIBUTE_TAG_INFO tag{};
    LARGE_INTEGER size{};
    const bool safe = GetFileInformationByHandleEx(file, FileAttributeTagInfo, &tag, sizeof(tag)) != 0 &&
        GetFileSizeEx(file, &size) != 0 && (tag.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0 &&
        size.QuadPart >= 0 && static_cast<std::uint64_t>(size.QuadPart) <= kWorkflowComposerMaximumCatalogBytes;
    if (!safe) { CloseHandle(file); catalog_fail(OperationErrorCode::invalid_input,
        "The local workflow catalog is not a bounded regular file."); }
    std::string contents(static_cast<std::size_t>(size.QuadPart), '\0');
    std::size_t offset = 0U;
    while (offset < contents.size()) {
        DWORD received{};
        const auto request = static_cast<DWORD>(std::min<std::size_t>(contents.size() - offset, 1U << 20U));
        if (!ReadFile(file, contents.data() + offset, request, &received, nullptr) || received == 0U) {
            CloseHandle(file); catalog_fail(OperationErrorCode::io_error, "The local workflow catalog changed while being read.");
        }
        offset += received;
    }
    char extra{}; DWORD received{};
    const bool unchanged = ReadFile(file, &extra, 1U, &received, nullptr) != 0 && received == 0U;
    CloseHandle(file);
    if (!unchanged) catalog_fail(OperationErrorCode::invalid_input, "The local workflow catalog changed while being read.");
    return contents;
#else
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
#ifdef O_NONBLOCK
    flags |= O_NONBLOCK;
#endif
    const int descriptor = ::open(path.c_str(), flags);
    if (descriptor < 0) catalog_fail(errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied :
        OperationErrorCode::io_error, "The local workflow catalog could not be opened safely.");
    struct stat before{};
    if (::fstat(descriptor, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size < 0 ||
        static_cast<std::uint64_t>(before.st_size) > kWorkflowComposerMaximumCatalogBytes) {
        (void)::close(descriptor);
        catalog_fail(OperationErrorCode::invalid_input, "The local workflow catalog is not a bounded regular file.");
    }
    std::string contents(static_cast<std::size_t>(before.st_size), '\0');
    std::size_t offset = 0U;
    while (offset < contents.size()) {
        const auto received = ::read(descriptor, contents.data() + offset, contents.size() - offset);
        if (received < 0 && errno == EINTR) continue;
        if (received <= 0) { (void)::close(descriptor); catalog_fail(OperationErrorCode::io_error,
            "The local workflow catalog changed while being read."); }
        offset += static_cast<std::size_t>(received);
    }
    char extra{};
    const auto extra_count = ::read(descriptor, &extra, 1U);
    struct stat after{};
    const bool unchanged = extra_count == 0 && ::fstat(descriptor, &after) == 0 &&
        before.st_dev == after.st_dev && before.st_ino == after.st_ino && before.st_size == after.st_size &&
        before.st_mtime == after.st_mtime;
    (void)::close(descriptor);
    if (!unchanged) catalog_fail(OperationErrorCode::invalid_input, "The local workflow catalog changed while being read.");
    return contents;
#endif
}

void catalog_publish(const std::filesystem::path& target, std::string_view contents, bool replace_existing) {
    if (target.empty() || target.filename().empty() || target.filename() == "." || target.filename() == "..")
        catalog_fail(OperationErrorCode::invalid_input, "The workflow catalog path is invalid.");
#if defined(_WIN32)
    const auto attributes = GetFileAttributesW(target.c_str());
    const bool exists = attributes != INVALID_FILE_ATTRIBUTES;
    if (exists && ((attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0U))
        catalog_fail(OperationErrorCode::invalid_input, "The workflow catalog target must be a regular non-reparse file.");
    if (exists && !replace_existing)
        catalog_fail(OperationErrorCode::invalid_input, "The workflow catalog already exists; explicit replacement is required.");
    std::filesystem::path temporary;
    HANDLE file = INVALID_HANDLE_VALUE;
    for (std::size_t attempt = 0U; attempt < 32U; ++attempt) {
        temporary = target.parent_path() / catalog_temporary_name();
        file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file != INVALID_HANDLE_VALUE) break;
        const auto error = GetLastError();
        if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS)
            catalog_fail(error == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied : OperationErrorCode::io_error,
                         "A private workflow catalog staging file could not be created.");
    }
    if (file == INVALID_HANDLE_VALUE) catalog_fail(OperationErrorCode::io_error,
        "A unique workflow catalog staging file could not be reserved.");
    bool success = true;
    std::size_t offset = 0U;
    while (offset < contents.size()) {
        DWORD written{};
        const auto request = static_cast<DWORD>(std::min<std::size_t>(contents.size() - offset, 1U << 20U));
        if (!WriteFile(file, contents.data() + offset, request, &written, nullptr) || written == 0U) { success = false; break; }
        offset += written;
    }
    if (success && !FlushFileBuffers(file)) success = false;
    if (!CloseHandle(file)) success = false;
    if (!success) {
        DeleteFileW(temporary.c_str());
        catalog_fail(OperationErrorCode::io_error, "The workflow catalog could not be written completely.");
    }
    try {
        if (catalog_read_file(temporary) != contents)
            catalog_fail(OperationErrorCode::io_error, "The staged workflow catalog failed exact-byte readback.");
        const DWORD flags = MOVEFILE_WRITE_THROUGH | (replace_existing && exists ? MOVEFILE_REPLACE_EXISTING : 0U);
        if (!MoveFileExW(temporary.c_str(), target.c_str(), flags))
            catalog_fail(GetLastError() == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied :
                OperationErrorCode::io_error, "The workflow catalog could not be atomically published.");
    } catch (...) { DeleteFileW(temporary.c_str()); throw; }
#else
    auto parent = target.parent_path();
    if (parent.empty()) parent = ".";
    int directory_flags = O_RDONLY;
#ifdef O_CLOEXEC
    directory_flags |= O_CLOEXEC;
#endif
#ifdef O_DIRECTORY
    directory_flags |= O_DIRECTORY;
#endif
#ifdef O_NOFOLLOW
    directory_flags |= O_NOFOLLOW;
#endif
    const int directory = ::open(parent.c_str(), directory_flags);
    if (directory < 0) catalog_fail(errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied :
        OperationErrorCode::io_error, "The workflow catalog directory could not be opened safely.");
    struct DirectoryCloser { int value; ~DirectoryCloser() { if (value >= 0) (void)::close(value); } } closer{directory};
    const auto filename = target.filename().native();
    struct stat existing{};
    const bool exists = ::fstatat(directory, filename.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0;
    if (!exists && errno != ENOENT) catalog_fail(OperationErrorCode::io_error, "The workflow catalog target could not be inspected.");
    if (exists && !S_ISREG(existing.st_mode))
        catalog_fail(OperationErrorCode::invalid_input, "The workflow catalog target must be a regular file.");
    if (exists && !replace_existing)
        catalog_fail(OperationErrorCode::invalid_input, "The workflow catalog already exists; explicit replacement is required.");
    std::string temporary_name;
    int file = -1;
    for (std::size_t attempt = 0U; attempt < 32U; ++attempt) {
        temporary_name = catalog_temporary_name();
        int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
        flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
        file = ::openat(directory, temporary_name.c_str(), flags, S_IRUSR | S_IWUSR);
        if (file >= 0) break;
        if (errno != EEXIST) catalog_fail(errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied :
            OperationErrorCode::io_error, "A private workflow catalog staging file could not be created.");
    }
    if (file < 0) catalog_fail(OperationErrorCode::io_error, "A unique workflow catalog staging file could not be reserved.");
    bool success = true;
    std::size_t offset = 0U;
    while (offset < contents.size()) {
        const auto written = ::write(file, contents.data() + offset, contents.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) { success = false; break; }
        offset += static_cast<std::size_t>(written);
    }
    if (success && ::fsync(file) != 0) success = false;
    if (::close(file) != 0) success = false;
    if (!success) {
        (void)::unlinkat(directory, temporary_name.c_str(), 0);
        catalog_fail(OperationErrorCode::io_error, "The workflow catalog could not be written completely.");
    }
    try {
        const auto staged_path = parent / temporary_name;
        if (catalog_read_file(staged_path) != contents)
            catalog_fail(OperationErrorCode::io_error, "The staged workflow catalog failed exact-byte readback.");
        if (replace_existing && exists) {
            if (::renameat(directory, temporary_name.c_str(), directory, filename.c_str()) != 0)
                catalog_fail(errno == EACCES || errno == EPERM ? OperationErrorCode::permission_denied :
                    OperationErrorCode::io_error, "The workflow catalog could not be atomically replaced.");
        } else {
            if (::linkat(directory, temporary_name.c_str(), directory, filename.c_str(), 0) != 0)
                catalog_fail(errno == EEXIST ? OperationErrorCode::invalid_input :
                    OperationErrorCode::io_error, "The new workflow catalog could not be published without replacement.");
            if (::unlinkat(directory, temporary_name.c_str(), 0) != 0)
                catalog_fail(OperationErrorCode::io_error, "The workflow catalog staging file could not be finalized.");
        }
        if (::fsync(directory) != 0)
            catalog_fail(OperationErrorCode::io_error, "The workflow catalog directory could not be synchronized.");
    } catch (...) { (void)::unlinkat(directory, temporary_name.c_str(), 0); throw; }
#endif
}

[[nodiscard]] std::string catalog_bytes(const WorkflowTemplateLibrary& library,
        const std::vector<WorkflowOperationDefinition>& operations) {
    if (library.templates.size() > kWorkflowComposerMaximumTemplates)
        catalog_fail(OperationErrorCode::invalid_input, "The workflow catalog exceeds its template count limit.");
    CatalogJson templates = CatalogJson::array();
    std::set<std::string, std::less<>> identifiers;
    std::size_t aggregate_bytes = 64U;
    for (const auto& item : library.templates) {
        WorkflowTemplateLibrary single_template;
        const auto saved = save_workflow_template(single_template, item, operations);
        if (const auto* error = std::get_if<OperationError>(&saved))
            catalog_fail(error->code, error->message);
        if (!identifiers.insert(single_template.templates.front().template_id).second)
            catalog_fail(OperationErrorCode::invalid_input, "The workflow catalog contains duplicate template IDs.");
        auto encoded_template = catalog_template_json(single_template.templates.front());
        const auto template_bytes = encoded_template.dump();
        if (template_bytes.size() > kWorkflowComposerMaximumCatalogBytes - aggregate_bytes)
            catalog_fail(OperationErrorCode::invalid_input, "The workflow catalog exceeds its byte limit.");
        aggregate_bytes += template_bytes.size();
        templates.push_back(std::move(encoded_template));
    }
    auto encoded = CatalogJson{{"schema_version", 1}, {"templates", std::move(templates)}}.dump() + "\n";
    if (encoded.size() > kWorkflowComposerMaximumCatalogBytes)
        catalog_fail(OperationErrorCode::invalid_input, "The workflow catalog exceeds its byte limit.");
    return encoded;
}

} // namespace

OperationResult<WorkflowTemplateLibrary> load_workflow_template_catalog(
    const std::filesystem::path& catalog_path,
    const std::vector<WorkflowOperationDefinition>& operations) {
    try {
        const auto bytes = catalog_read_file(catalog_path);
        if (!bounded_json_depth(bytes))
            catalog_fail(OperationErrorCode::invalid_input, "The workflow catalog JSON nesting is invalid or too deep.");
        auto parsed = CatalogJson::parse(bytes, nullptr, false);
        if (parsed.is_discarded()) catalog_fail(OperationErrorCode::invalid_input,
            "The local workflow catalog is not valid JSON.");
        return catalog_decode(parsed, operations);
    } catch (const CatalogFailure& error) { return error.error; }
    catch (const std::exception& error) {
        return OperationError{OperationErrorCode::invalid_input,
            std::string("The local workflow catalog is invalid: ") + error.what()};
    }
}

OperationResult<bool> save_workflow_template_catalog(
    const std::filesystem::path& catalog_path,
    const WorkflowTemplateLibrary& library,
    const std::vector<WorkflowOperationDefinition>& operations,
    bool replace_existing) {
    try {
        const auto contents = catalog_bytes(library, operations);
        catalog_publish(catalog_path, contents, replace_existing);
        return true;
    } catch (const CatalogFailure& error) { return error.error; }
    catch (const std::exception& error) {
        return OperationError{OperationErrorCode::io_error,
            std::string("The local workflow catalog could not be saved: ") + error.what()};
    }
}

OperationResult<bool> remove_workflow_template_from_catalog(
    const std::filesystem::path& catalog_path,
    std::string_view template_id,
    const std::vector<WorkflowOperationDefinition>& operations) {
    const auto loaded = load_workflow_template_catalog(catalog_path, operations);
    if (const auto* error = std::get_if<OperationError>(&loaded)) return *error;
    auto library = std::get<WorkflowTemplateLibrary>(loaded);
    const auto removed = remove_workflow_template(library, template_id);
    if (const auto* error = std::get_if<OperationError>(&removed)) return *error;
    if (!std::get<bool>(removed)) return false;
    return save_workflow_template_catalog(catalog_path, library, operations, true);
}

WorkflowValueType workflow_value_type(const WorkflowValue& value) noexcept {
    switch (value.index()) {
    case 0U: return WorkflowValueType::text;
    case 1U: return WorkflowValueType::number;
    case 2U: return WorkflowValueType::boolean;
    case 3U: return WorkflowValueType::file_path;
    }
    return WorkflowValueType::text;
}

std::string_view to_string(WorkflowValueType type) noexcept {
    switch (type) {
    case WorkflowValueType::text: return "text";
    case WorkflowValueType::number: return "number";
    case WorkflowValueType::boolean: return "boolean";
    case WorkflowValueType::file_path: return "file_path";
    }
    return "unknown";
}

WorkflowValidationReport validate_workflow_definition(
    const WorkflowDefinition& workflow, const std::vector<WorkflowOperationDefinition>& operations) {
    WorkflowValidationReport report;
    const auto add = [&report](std::string step, std::string message) {
        add_issue(report, std::move(step), std::move(message));
    };
    if (!valid_name(workflow.workflow_id, kWorkflowComposerMaximumIdentifierBytes))
        add({}, "Workflow ID is empty, invalid UTF-8, or too long.");
    if (!valid_name(workflow.name, kWorkflowComposerMaximumNameBytes))
        add({}, "Workflow name is empty, invalid UTF-8, or too long.");
    if (workflow.steps.size() > kWorkflowComposerMaximumSteps)
        add({}, "Workflow exceeds the maximum ordered step count.");
    if (workflow.outputs.size() > kWorkflowComposerMaximumOutputs)
        add({}, "Workflow declares too many outputs.");
    (void)valid_input_definitions(workflow, &report);

    std::set<std::string, std::less<>> output_names;
    const auto output_count = std::min(workflow.outputs.size(), kWorkflowComposerMaximumOutputs);
    for (std::size_t output_index = 0U; output_index < output_count; ++output_index) {
        const auto& output = workflow.outputs[output_index];
        if (!valid_name(output.name, kWorkflowComposerMaximumNameBytes) || !valid_value_type(output.type) ||
            !output_names.insert(output.name).second)
            add({}, "Workflow output names or types are invalid or duplicated.");
        if (output.alternative_sources.size() > kWorkflowComposerMaximumSteps)
            add({}, "Workflow output has too many branch fallback sources.");
    }

    WorkflowValidationReport operation_issues;
    const auto operation_index = index_operations(operations, operation_issues);
    for (const auto& issue : operation_issues.issues) add(issue.step_id, issue.message);
    if (operation_issues.issues_truncated) report.issues_truncated = true;

    TypeMap workflow_input_types;
    const auto input_count = std::min(workflow.inputs.size(), kWorkflowComposerMaximumInputs);
    for (std::size_t input_index = 0U; input_index < input_count; ++input_index) {
        const auto& input = workflow.inputs[input_index];
        if (valid_name(input.name, kWorkflowComposerMaximumNameBytes) && valid_value_type(input.type))
            workflow_input_types.emplace(input.name, input.type);
    }
    TypeMap prior_outputs;
    std::set<std::string, std::less<>> step_ids;
    const auto step_count = std::min(workflow.steps.size(), kWorkflowComposerMaximumSteps);
    for (std::size_t step_index = 0U; step_index < step_count; ++step_index) {
        const auto& step = workflow.steps[step_index];
        const auto& metadata = std::visit([](const auto& item) -> const WorkflowStepMetadata& {
            return item.metadata;
        }, step);
        const auto& step_id = metadata.step_id;
        const bool step_id_valid = valid_name(step_id, kWorkflowComposerMaximumIdentifierBytes);
        if (!step_id_valid || !step_ids.insert(step_id).second)
            add(step_id, "Step ID is empty, invalid UTF-8, too long, or duplicated.");
        if (!valid_failure_policy(metadata.on_failure)) add(step_id, "Step failure policy is invalid.");

        if (metadata.guard.has_value()) {
            std::string message;
            const auto guard_type = reference_type(metadata.guard->reference, workflow_input_types,
                                                   prior_outputs, message);
            if (!guard_type.has_value()) add(step_id, "Invalid guard: " + message);
            else if (*guard_type != WorkflowValueType::boolean)
                add(step_id, "Step guard must reference a boolean value.");
        }

        std::visit([&](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, WorkflowOperationStep>) {
                if (!valid_name(item.operation_id, kWorkflowComposerMaximumIdentifierBytes)) {
                    add(step_id, "Operation ID is invalid.");
                    return;
                }
                const auto* operation = find_operation(operation_index, item.operation_id);
                if (operation == nullptr) {
                    add(step_id, "Workflow step names an unregistered operation.");
                    return;
                }
                if (item.inputs.size() > kWorkflowComposerMaximumPortsPerOperation) {
                    add(step_id, "Operation step exceeds the configured input binding limit.");
                    return;
                }
                if (item.inputs.size() > operation->inputs.size())
                    add(step_id, "Operation step binds more inputs than the operation declares.");
                std::size_t binding_count = 0U;
                for (const auto& [input_name, binding] : item.inputs) {
                    if (binding_count++ >= kWorkflowComposerMaximumPortsPerOperation) break;
                    const auto port = std::find_if(operation->inputs.begin(), operation->inputs.end(),
                                                   [&input_name](const auto& value) { return value.name == input_name; });
                    if (port == operation->inputs.end()) {
                        add(step_id, "Operation step binds an undeclared input port.");
                        continue;
                    }
                    std::string message;
                    const auto type = binding_type(binding, workflow_input_types, prior_outputs, message);
                    if (!type.has_value()) add(step_id, "Invalid operation input binding: " + message);
                    else if (*type != port->type) add(step_id, "Operation input binding has the wrong value type.");
                }
                for (const auto& port : operation->inputs) {
                    if (port.required && !item.inputs.contains(port.name))
                        add(step_id, "Required operation input '" + port.name + "' is not bound.");
                }
                for (const auto& port : operation->outputs) {
                    const auto key = step_id + "\n" + port.name;
                    if (step_id_valid && !prior_outputs.emplace(key, port.type).second)
                        add(step_id, "Step output identifier is ambiguous.");
                }
            } else if constexpr (std::is_same_v<T, WorkflowConditionStep>) {
                std::string message;
                const auto left_type = binding_type(item.left, workflow_input_types, prior_outputs, message);
                if (!left_type.has_value()) add(step_id, "Invalid condition left operand: " + message);
                if (!valid_comparison_operator(item.comparison)) add(step_id, "Condition comparison operator is invalid.");
                if (item.right.has_value()) {
                    const auto right_type = binding_type(*item.right, workflow_input_types, prior_outputs, message);
                    if (!right_type.has_value()) add(step_id, "Invalid condition right operand: " + message);
                    else if (left_type.has_value() && *left_type != *right_type)
                        add(step_id, "Condition operands must have matching types.");
                    if ((item.comparison == WorkflowComparisonOperator::less_than ||
                         item.comparison == WorkflowComparisonOperator::less_than_or_equal ||
                         item.comparison == WorkflowComparisonOperator::greater_than ||
                         item.comparison == WorkflowComparisonOperator::greater_than_or_equal) &&
                        left_type.has_value() && *left_type != WorkflowValueType::text &&
                        *left_type != WorkflowValueType::number)
                        add(step_id, "Ordered comparisons are supported only for text and numbers.");
                    if (item.comparison == WorkflowComparisonOperator::contains && left_type.has_value() &&
                        *left_type != WorkflowValueType::text)
                        add(step_id, "Contains comparisons are supported only for text.");
                } else if (left_type.has_value() &&
                           (*left_type != WorkflowValueType::boolean ||
                            (item.comparison != WorkflowComparisonOperator::equal &&
                             item.comparison != WorkflowComparisonOperator::not_equal))) {
                    add(step_id, "A condition without a right operand must test a boolean using equal or not_equal.");
                }
                if (step_id_valid && !prior_outputs.emplace(step_id + "\nresult", WorkflowValueType::boolean).second)
                    add(step_id, "Condition result output identifier is ambiguous.");
            } else if constexpr (std::is_same_v<T, WorkflowValidationStep>) {
                std::string message;
                const auto value_type = binding_type(item.value, workflow_input_types, prior_outputs, message);
                if (!value_type.has_value()) add(step_id, "Invalid validation value: " + message);
                else if (!valid_rule_for_type(item.rule, *value_type, message))
                    add(step_id, "Invalid validation rule: " + message);
            }
        }, step);
    }

    TypeMap all_outputs;
    // Rebuild output types without relying on the temporal map used to enforce step order.
    for (std::size_t step_index = 0U; step_index < step_count; ++step_index) {
        const auto& step = workflow.steps[step_index];
        const auto& metadata = std::visit([](const auto& item) -> const WorkflowStepMetadata& {
            return item.metadata;
        }, step);
        if (const auto* operation_step = std::get_if<WorkflowOperationStep>(&step)) {
            if (const auto* operation = find_operation(operation_index, operation_step->operation_id))
                for (const auto& port : operation->outputs)
                    all_outputs.emplace(metadata.step_id + "\n" + port.name, port.type);
        } else if (std::holds_alternative<WorkflowConditionStep>(step)) {
            all_outputs.emplace(metadata.step_id + "\nresult", WorkflowValueType::boolean);
        }
    }
    for (std::size_t output_index = 0U; output_index < output_count; ++output_index) {
        const auto& output = workflow.outputs[output_index];
        const auto sources = output_sources(output);
        std::set<std::string, std::less<>> seen_sources;
        for (const auto& source : sources) {
            std::string message;
            const auto type = reference_type(source, workflow_input_types, all_outputs, message);
            if (!type.has_value()) add({}, "Invalid workflow output source: " + message);
            else if (*type != output.type) add({}, "Workflow output source has the wrong type.");
            const auto key = std::to_string(static_cast<int>(source.scope)) + "\n" + source.name + "\n" + source.output_name;
            if (!seen_sources.insert(key).second) add({}, "Workflow output repeats a fallback source.");
        }
        if (output.alternative_sources.size() > kWorkflowComposerMaximumSteps)
            continue;
    }
    return report;
}

WorkflowValidationReport validate_workflow_inputs(const WorkflowDefinition& workflow,
                                                  const WorkflowValueMap& inputs,
                                                  bool require_all_required) {
    WorkflowValidationReport report;
    (void)valid_input_definitions(workflow, &report);
    if (inputs.size() > kWorkflowComposerMaximumInputs)
        add_issue(report, {}, "Input values exceed the configured count limit.");
    std::size_t aggregate_text_bytes = 0U;
    std::size_t input_value_count = 0U;
    for (const auto& [name, value] : inputs) {
        if (input_value_count++ >= kWorkflowComposerMaximumInputs) break;
        const auto definition = std::find_if(workflow.inputs.begin(), workflow.inputs.end(),
                                             [&name](const auto& input) { return input.name == name; });
        if (definition == workflow.inputs.end()) {
            add_issue(report, {}, "Input values contain an undeclared workflow input.");
            continue;
        }
        std::string message;
        if (!valid_value(value, &message)) {
            add_issue(report, {}, "Input '" + name + "' is invalid: " + message);
            continue;
        }
        if (!same_type(value, definition->type)) {
            add_issue(report, {}, "Input '" + name + "' has the wrong type.");
            continue;
        }
        if (const auto* text = std::get_if<WorkflowText>(&value)) {
            if (!add_cost(aggregate_text_bytes, text->value.size(), kWorkflowComposerMaximumTextBytes))
                add_issue(report, {}, "Workflow text inputs exceed the aggregate 1 MiB limit.");
        }
    }
    if (require_all_required) {
        const auto input_count = std::min(workflow.inputs.size(), kWorkflowComposerMaximumInputs);
        for (std::size_t index = 0U; index < input_count; ++index) {
            const auto& input = workflow.inputs[index];
            if (input.required && !inputs.contains(input.name))
                add_issue(report, {}, "Required workflow input '" + input.name + "' is missing.");
        }
    }
    return report;
}

OperationResult<WorkflowRunReport> run_workflow(const WorkflowDefinition& workflow,
                                                const WorkflowValueMap& inputs,
                                                const WorkflowExecutor& executor,
                                                WorkflowProgressCallback progress,
                                                std::stop_token cancellation) {
    const auto definition = validate_workflow_definition(workflow, executor.registered_operations);
    if (!definition.valid()) return invalid(join_issues(definition));
    const auto input_report = validate_workflow_inputs(workflow, inputs, true);
    if (!input_report.valid()) return invalid(join_issues(input_report));
    const bool has_operation = std::any_of(workflow.steps.begin(), workflow.steps.end(),
                                           [](const auto& step) { return std::holds_alternative<WorkflowOperationStep>(step); });
    if (has_operation && !executor.execute)
        return OperationError{OperationErrorCode::unsupported, "Workflow executor callback is not configured."};

    WorkflowRunReport report;
    report.workflow_id = workflow.workflow_id;
    report.cancellation_requested = cancellation.stop_requested();
    report.steps.reserve(workflow.steps.size());
    StepOutputMap available_outputs;
    std::size_t runtime_bytes = 0U;
    for (const auto& [unused_name, value] : inputs) {
        (void)unused_name;
        if (!add_cost(runtime_bytes, value_cost(value), kWorkflowComposerMaximumAggregateRuntimeBytes))
            return invalid("Workflow inputs exceed the aggregate runtime storage limit.");
    }

    const auto notify_progress = [&progress, &report, &workflow](const WorkflowStepResult& result) noexcept {
        if (!progress) return;
        try {
            const auto completed = report.steps.size();
            progress({workflow.steps.size(), completed,
                      workflow.steps.empty() ? 1.0 : static_cast<double>(completed) /
                                                    static_cast<double>(workflow.steps.size()),
                      result.step_id, result.state, result.message});
        } catch (...) {
            // UI progress handlers must not interrupt or change the workflow result.
        }
    };
    const auto append_result = [&report, &notify_progress](WorkflowStepResult result) {
        switch (result.state) {
        case WorkflowStepState::succeeded: ++report.succeeded_count; break;
        case WorkflowStepState::failed: ++report.failed_count; break;
        case WorkflowStepState::skipped: ++report.skipped_count; break;
        case WorkflowStepState::cancelled: ++report.cancelled_count; break;
        }
        report.steps.push_back(std::move(result));
        notify_progress(report.steps.back());
    };

    bool stop_after_failure = false;
    for (const auto& step : workflow.steps) {
        const auto& metadata = std::visit([](const auto& item) -> const WorkflowStepMetadata& {
            return item.metadata;
        }, step);
        WorkflowStepResult result{metadata.step_id, WorkflowStepState::skipped, {}, {}};
        if (cancellation.stop_requested()) {
            report.cancellation_requested = true;
            result.state = WorkflowStepState::cancelled;
            result.message = "Workflow cancellation was requested.";
            append_result(std::move(result));
            continue;
        }
        if (stop_after_failure) {
            result.state = WorkflowStepState::skipped;
            result.message = "Step was not run because an earlier step stopped the workflow.";
            append_result(std::move(result));
            continue;
        }

        if (metadata.guard.has_value()) {
            const auto guard_value = resolve_reference(metadata.guard->reference, inputs, available_outputs);
            if (!guard_value.has_value()) {
                result.state = WorkflowStepState::skipped;
                result.message = "Step was skipped because its guard value is unavailable.";
                append_result(std::move(result));
                continue;
            }
            const auto* boolean = std::get_if<WorkflowBoolean>(&*guard_value);
            if (boolean == nullptr) {
                result.state = WorkflowStepState::failed;
                result.message = "Step guard did not resolve to a boolean value.";
            } else if (boolean->value != metadata.guard->run_when) {
                result.state = WorkflowStepState::skipped;
                result.message = "Step guard selected the other conditional branch.";
                append_result(std::move(result));
                continue;
            }
        }

        bool failed = result.state == WorkflowStepState::failed;
        if (!failed) {
            std::visit([&](const auto& item) {
                using T = std::decay_t<decltype(item)>;
                if constexpr (std::is_same_v<T, WorkflowOperationStep>) {
                    WorkflowValueMap resolved_inputs;
                    for (const auto& [name, binding] : item.inputs) {
                        auto value = resolve_binding(binding, inputs, available_outputs);
                        if (!value.has_value()) {
                            result.state = WorkflowStepState::skipped;
                            result.message = "Step was skipped because an upstream or optional input is unavailable.";
                            return;
                        }
                        resolved_inputs.emplace(name, std::move(*value));
                    }
                    const auto operation = std::find_if(executor.registered_operations.begin(),
                                                        executor.registered_operations.end(),
                                                        [&item](const auto& candidate) {
                                                            return candidate.operation_id == item.operation_id;
                                                        });
                    if (operation == executor.registered_operations.end()) {
                        result.state = WorkflowStepState::failed;
                        result.message = "Registered operation disappeared before execution.";
                        return;
                    }
                    std::string input_message;
                    if (!validate_operation_values(resolved_inputs, operation->inputs, false, input_message)) {
                        result.state = WorkflowStepState::failed;
                        result.message = bounded_message(input_message, "Operation inputs are invalid.");
                        return;
                    }
                    OperationResult<WorkflowValueMap> operation_result;
                    try {
                        operation_result = executor.execute({workflow.workflow_id, item.metadata.step_id,
                                                             item.operation_id, std::move(resolved_inputs), cancellation});
                    } catch (const std::exception& exception) {
                        if (cancellation.stop_requested()) {
                            result.state = WorkflowStepState::cancelled;
                            result.message = "Workflow cancellation was requested.";
                            report.cancellation_requested = true;
                        } else {
                            result.state = WorkflowStepState::failed;
                            result.message = bounded_message(exception.what(), "Operation callback threw an exception.");
                        }
                        return;
                    } catch (...) {
                        if (cancellation.stop_requested()) {
                            result.state = WorkflowStepState::cancelled;
                            result.message = "Workflow cancellation was requested.";
                            report.cancellation_requested = true;
                        } else {
                            result.state = WorkflowStepState::failed;
                            result.message = "Operation callback threw an unknown exception.";
                        }
                        return;
                    }
                    if (const auto* error = std::get_if<OperationError>(&operation_result)) {
                        if (error->code == OperationErrorCode::cancelled || cancellation.stop_requested()) {
                            result.state = WorkflowStepState::cancelled;
                            result.message = bounded_message(error->message, "Operation was cancelled.");
                            report.cancellation_requested = true;
                        } else {
                            result.state = WorkflowStepState::failed;
                            result.message = bounded_message(error->message, "Operation failed.");
                        }
                        return;
                    }
                    if (cancellation.stop_requested()) {
                        result.state = WorkflowStepState::cancelled;
                        result.message = "Operation completed after workflow cancellation was requested.";
                        report.cancellation_requested = true;
                        return;
                    }
                    auto outputs = std::get<WorkflowValueMap>(std::move(operation_result));
                    std::string output_message;
                    if (!validate_operation_values(outputs, operation->outputs, true, output_message)) {
                        result.state = WorkflowStepState::failed;
                        result.message = bounded_message(output_message, "Operation outputs are invalid.");
                        return;
                    }
                    std::size_t cost = 0U;
                    if (!valid_value_map(outputs, kWorkflowComposerMaximumPortsPerOperation,
                                         kWorkflowComposerMaximumAggregateRuntimeBytes, &output_message)) {
                        result.state = WorkflowStepState::failed;
                        result.message = bounded_message(output_message, "Operation outputs exceed resource limits.");
                        return;
                    }
                    for (const auto& [unused_output_name, output_value] : outputs) {
                        (void)unused_output_name;
                        if (!add_cost(cost, value_cost(output_value), kWorkflowComposerMaximumAggregateRuntimeBytes)) {
                            result.state = WorkflowStepState::failed;
                            result.message = "Operation outputs exceed the runtime storage limit.";
                            return;
                        }
                    }
                    if (!add_cost(runtime_bytes, cost, kWorkflowComposerMaximumAggregateRuntimeBytes)) {
                        result.state = WorkflowStepState::failed;
                        result.message = "Workflow output values exceed the aggregate runtime storage limit.";
                        return;
                    }
                    result.outputs = std::move(outputs);
                    result.state = WorkflowStepState::succeeded;
                } else if constexpr (std::is_same_v<T, WorkflowConditionStep>) {
                    auto left = resolve_binding(item.left, inputs, available_outputs);
                    if (!left.has_value()) {
                        result.state = WorkflowStepState::skipped;
                        result.message = "Condition was skipped because its input is unavailable.";
                        return;
                    }
                    std::optional<WorkflowValue> right;
                    if (item.right.has_value()) {
                        right = resolve_binding(*item.right, inputs, available_outputs);
                        if (!right.has_value()) {
                            result.state = WorkflowStepState::skipped;
                            result.message = "Condition was skipped because its right operand is unavailable.";
                            return;
                        }
                    }
                    bool condition = false;
                    std::string message;
                    if (!compare_values(*left, item.comparison, right, condition, message)) {
                        result.state = WorkflowStepState::failed;
                        result.message = bounded_message(message, "Condition could not be evaluated.");
                        return;
                    }
                    result.outputs.emplace("result", WorkflowBoolean{condition});
                    result.state = WorkflowStepState::succeeded;
                } else if constexpr (std::is_same_v<T, WorkflowValidationStep>) {
                    const auto value = resolve_binding(item.value, inputs, available_outputs);
                    if (!value.has_value()) {
                        result.state = WorkflowStepState::skipped;
                        result.message = "Validation was skipped because its value is unavailable.";
                        return;
                    }
                    std::string message;
                    if (!apply_validation(*value, item.rule, message)) {
                        result.state = WorkflowStepState::failed;
                        result.message = bounded_message(message, "Workflow validation failed.");
                    } else {
                        result.state = WorkflowStepState::succeeded;
                        result.message = "Validation passed.";
                    }
                }
            }, step);
        }

        failed = result.state == WorkflowStepState::failed;
        const bool was_cancelled = result.state == WorkflowStepState::cancelled;
        if (result.state == WorkflowStepState::succeeded && !result.outputs.empty())
            available_outputs.emplace(result.step_id, result.outputs);
        append_result(std::move(result));
        if (was_cancelled) {
            report.cancellation_requested = true;
            for (std::size_t remaining = report.steps.size(); remaining < workflow.steps.size(); ++remaining) {
                const auto& remaining_metadata = std::visit([](const auto& item) -> const WorkflowStepMetadata& {
                    return item.metadata;
                }, workflow.steps[remaining]);
                append_result({remaining_metadata.step_id, WorkflowStepState::cancelled, {},
                               "Step was cancelled with the workflow."});
            }
            break;
        }
        if (failed && metadata.on_failure == WorkflowFailurePolicy::stop_workflow) {
            stop_after_failure = true;
            report.stopped_after_failure = true;
        }
    }

    for (const auto& output : workflow.outputs) {
        std::optional<WorkflowValue> resolved;
        for (const auto& source : output_sources(output)) {
            resolved = resolve_reference(source, inputs, available_outputs);
            if (resolved.has_value()) break;
        }
        if (resolved.has_value()) {
            report.outputs.emplace(output.name, std::move(*resolved));
        } else if (output.required) {
            report.terminal_error = OperationError{OperationErrorCode::invalid_input,
                "Required workflow output '" + output.name + "' was not produced by the selected execution path."};
            break;
        }
    }
    return report;
}

OperationResult<WorkflowPreviewReport> preview_workflow(const WorkflowDefinition& workflow,
                                                        const WorkflowValueMap& inputs,
                                                        const std::vector<WorkflowOperationDefinition>& operations) {
    const auto definition = validate_workflow_definition(workflow, operations);
    if (!definition.valid()) return invalid(join_issues(definition));
    const auto input_report = validate_workflow_inputs(workflow, inputs, false);
    if (!input_report.valid()) return invalid(join_issues(input_report));

    WorkflowPreviewReport report;
    report.workflow_id = workflow.workflow_id;
    report.steps.reserve(workflow.steps.size());
    StepOutputMap known_outputs;
    std::set<std::string, std::less<>> unavailable_operations;
    for (const auto& step : workflow.steps) {
        const auto& metadata = std::visit([](const auto& item) -> const WorkflowStepMetadata& {
            return item.metadata;
        }, step);
        WorkflowPreviewStep preview{metadata.step_id, WorkflowPreviewState::ready, {}, {}, {}};
        bool guard_known = true;
        if (metadata.guard.has_value()) {
            const auto value = resolve_reference(metadata.guard->reference, inputs, known_outputs);
            if (!value.has_value()) {
                guard_known = false;
                preview.state = WorkflowPreviewState::conditional;
                preview.explanation = "Guard depends on a value unavailable until an operation runs.";
            } else {
                const auto* boolean = std::get_if<WorkflowBoolean>(&*value);
                if (boolean == nullptr) return invalid("Validated workflow guard did not resolve to a boolean.");
                if (boolean->value != metadata.guard->run_when) {
                    preview.state = WorkflowPreviewState::skipped;
                    preview.explanation = "Guard selects the other conditional branch.";
                }
            }
        }
        if (preview.state == WorkflowPreviewState::skipped) {
            report.steps.push_back(std::move(preview));
            continue;
        }

        std::visit([&](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, WorkflowOperationStep>) {
                preview.operation_id = item.operation_id;
                ++report.operation_count;
                bool all_inputs_known = true;
                for (const auto& [name, binding] : item.inputs) {
                    auto value = resolve_binding(binding, inputs, known_outputs);
                    if (value.has_value()) preview.resolved_inputs.emplace(name, std::move(*value));
                    else {
                        all_inputs_known = false;
                        append_unique(report.unresolved_outputs, item.metadata.step_id + ".input." + name);
                    }
                }
                if (!all_inputs_known || !guard_known) {
                    preview.state = WorkflowPreviewState::conditional;
                    if (preview.explanation.empty())
                        preview.explanation = "Operation requires values that are unavailable until an earlier operation runs.";
                } else {
                    preview.explanation = "Operation is ready; preview does not execute operations.";
                }
                const auto operation = std::find_if(operations.begin(), operations.end(), [&item](const auto& value) {
                    return value.operation_id == item.operation_id;
                });
                if (operation != operations.end()) {
                    for (const auto& output : operation->outputs)
                        append_unique(report.unresolved_outputs, item.metadata.step_id + "." + output.name);
                }
                unavailable_operations.insert(item.metadata.step_id);
            } else if constexpr (std::is_same_v<T, WorkflowConditionStep>) {
                const auto left = resolve_binding(item.left, inputs, known_outputs);
                std::optional<WorkflowValue> right;
                if (item.right.has_value()) right = resolve_binding(*item.right, inputs, known_outputs);
                const bool operands_known = left.has_value() && (!item.right.has_value() || right.has_value());
                if (!operands_known || !guard_known) {
                    preview.state = WorkflowPreviewState::conditional;
                    preview.explanation = "Condition depends on a value unavailable until an operation runs.";
                    unavailable_operations.insert(item.metadata.step_id);
                    append_unique(report.unresolved_outputs, item.metadata.step_id + ".result");
                } else {
                    bool condition = false;
                    std::string message;
                    if (!compare_values(*left, item.comparison, right, condition, message)) {
                        preview.state = WorkflowPreviewState::validation_failed;
                        preview.explanation = bounded_message(message, "Condition could not be evaluated.");
                    } else {
                        known_outputs[item.metadata.step_id].emplace("result", WorkflowBoolean{condition});
                        preview.resolved_inputs.emplace("result", WorkflowBoolean{condition});
                        preview.explanation = "Condition was evaluated without running operations.";
                    }
                }
            } else if constexpr (std::is_same_v<T, WorkflowValidationStep>) {
                const auto value = resolve_binding(item.value, inputs, known_outputs);
                if (!value.has_value() || !guard_known) {
                    preview.state = WorkflowPreviewState::conditional;
                    preview.explanation = "Validation depends on a value unavailable until an operation runs.";
                } else {
                    std::string message;
                    if (!apply_validation(*value, item.rule, message)) {
                        preview.state = WorkflowPreviewState::validation_failed;
                        preview.explanation = bounded_message(message, "Workflow validation failed.");
                        ++report.validation_failure_count;
                    } else {
                        preview.explanation = "Validation passed.";
                    }
                }
            }
        }, step);
        if (preview.state == WorkflowPreviewState::conditional) ++report.conditional_count;
        report.steps.push_back(std::move(preview));
    }

    for (const auto& output : workflow.outputs) {
        std::optional<WorkflowValue> resolved;
        bool source_known_missing = false;
        for (const auto& source : output_sources(output)) {
            resolved = resolve_reference(source, inputs, known_outputs);
            if (resolved.has_value()) break;
            if (source.scope == WorkflowReferenceScope::workflow_input) source_known_missing = true;
            else if (!unavailable_operations.contains(source.name)) source_known_missing = true;
        }
        if (resolved.has_value()) report.resolved_outputs.emplace(output.name, std::move(*resolved));
        else if (output.required || !source_known_missing)
            append_unique(report.unresolved_outputs, output.name);
    }
    report.operations_executed = false;
    return report;
}

OperationResult<bool> save_workflow_template(WorkflowTemplateLibrary& library,
                                             WorkflowTemplate workflow_template,
                                             const std::vector<WorkflowOperationDefinition>& operations) {
    if (library.templates.size() > kWorkflowComposerMaximumTemplates)
        return invalid("Template library exceeds the configured item limit.");
    if (!valid_name(workflow_template.template_id, kWorkflowComposerMaximumIdentifierBytes) ||
        !valid_name(workflow_template.title, kWorkflowComposerMaximumNameBytes) ||
        workflow_template.description.size() > 4'096U || !valid_utf8(workflow_template.description))
        return invalid("Workflow template metadata is invalid or too large.");
    const auto definition = validate_workflow_definition(workflow_template.workflow, operations);
    if (!definition.valid()) return invalid(join_issues(definition));
    const auto defaults = validate_workflow_inputs(workflow_template.workflow,
                                                  workflow_template.default_inputs, false);
    if (!defaults.valid()) return invalid(join_issues(defaults));
    const auto found = std::find_if(library.templates.begin(), library.templates.end(),
                                    [&workflow_template](const auto& item) {
                                        return item.template_id == workflow_template.template_id;
                                    });
    if (found == library.templates.end()) {
        if (library.templates.size() >= kWorkflowComposerMaximumTemplates)
            return invalid("Template library is full.");
        library.templates.push_back(std::move(workflow_template));
    } else {
        *found = std::move(workflow_template);
    }
    return true;
}

OperationResult<bool> remove_workflow_template(WorkflowTemplateLibrary& library,
                                               std::string_view template_id) {
    if (library.templates.size() > kWorkflowComposerMaximumTemplates)
        return invalid("Template library exceeds the configured item limit.");
    if (!valid_name(template_id, kWorkflowComposerMaximumIdentifierBytes))
        return invalid("Workflow template ID is invalid.");
    const auto found = std::find_if(library.templates.begin(), library.templates.end(),
                                    [template_id](const auto& item) { return item.template_id == template_id; });
    if (found == library.templates.end()) return false;
    library.templates.erase(found);
    return true;
}

OperationResult<WorkflowTemplateInstance> instantiate_workflow_template(
    const WorkflowTemplateLibrary& library, std::string_view template_id,
    const WorkflowValueMap& input_overrides,
    const std::vector<WorkflowOperationDefinition>& operations) {
    if (library.templates.size() > kWorkflowComposerMaximumTemplates)
        return invalid("Template library exceeds the configured item limit.");
    if (!valid_name(template_id, kWorkflowComposerMaximumIdentifierBytes))
        return invalid("Workflow template ID is invalid.");
    if (input_overrides.size() > kWorkflowComposerMaximumInputs)
        return invalid("Workflow template overrides exceed the input count limit.");
    const auto found = std::find_if(library.templates.begin(), library.templates.end(),
                                    [template_id](const auto& item) { return item.template_id == template_id; });
    if (found == library.templates.end())
        return OperationError{OperationErrorCode::not_found, "Workflow template was not found."};
    const auto definition = validate_workflow_definition(found->workflow, operations);
    if (!definition.valid()) return invalid(join_issues(definition));
    WorkflowTemplateInstance instance{found->workflow, found->default_inputs, {}};
    for (const auto& [name, value] : input_overrides) instance.inputs.insert_or_assign(name, value);
    const auto validation = validate_workflow_inputs(instance.workflow, instance.inputs, false);
    if (!validation.valid()) return invalid(join_issues(validation));
    for (const auto& input : instance.workflow.inputs) {
        if (input.required && !instance.inputs.contains(input.name))
            instance.missing_required_inputs.push_back(input.name);
    }
    return instance;
}

std::string_view to_string(WorkflowStepState state) noexcept {
    switch (state) {
    case WorkflowStepState::succeeded: return "succeeded";
    case WorkflowStepState::failed: return "failed";
    case WorkflowStepState::skipped: return "skipped";
    case WorkflowStepState::cancelled: return "cancelled";
    }
    return "unknown";
}

std::string_view to_string(WorkflowPreviewState state) noexcept {
    switch (state) {
    case WorkflowPreviewState::ready: return "ready";
    case WorkflowPreviewState::skipped: return "skipped";
    case WorkflowPreviewState::conditional: return "conditional";
    case WorkflowPreviewState::validation_failed: return "validation_failed";
    }
    return "unknown";
}

} // namespace nudglet::workflows
