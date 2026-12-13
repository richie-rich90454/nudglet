// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workflows/workflow_composer.h"

#include "../app/workflow_composer_adapters.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

using nudglet::workflows::WorkflowPortDefinition;
using nudglet::workflows::WorkflowValueType;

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

[[nodiscard]] bool valid_port_name(std::string_view name) noexcept {
    if (name.empty() || name.size() > nudglet::workflows::kWorkflowComposerMaximumNameBytes) return false;
    return std::all_of(name.begin(), name.end(), [](unsigned char character) {
        return std::isalnum(character) != 0 || character == '_';
    });
}

[[nodiscard]] const WorkflowPortDefinition* find_port(const std::vector<WorkflowPortDefinition>& ports,
                                                      std::string_view name) {
    const auto found = std::find_if(ports.begin(), ports.end(),
        [name](const auto& port) { return port.name == name; });
    return found == ports.end() ? nullptr : &*found;
}

[[nodiscard]] bool ports_valid(const std::vector<WorkflowPortDefinition>& ports) {
    if (ports.empty() || ports.size() > nudglet::workflows::kWorkflowComposerMaximumPortsPerOperation)
        return false;
    std::set<std::string, std::less<>> names;
    for (const auto& port : ports) {
        if (!valid_port_name(port.name) || !valid_value_type(port.type)) return false;
        if (!names.insert(port.name).second) return false;
    }
    return true;
}

} // namespace

TEST_CASE("workflow adapter catalog identifiers are unique and well formed") {
    const auto& adapters = nudglet::workflow_adapters::registered_adapters();
    REQUIRE(!adapters.empty());

    std::set<std::string_view> identifiers;
    std::set<std::string_view> labels;
    for (const auto& adapter : adapters) {
        INFO(adapter.id);
        REQUIRE(adapter.id.rfind("nudglet.capability.", 0) == 0);
        REQUIRE(adapter.id.size() == std::string_view("nudglet.capability.").size() + 3U);
        REQUIRE(std::all_of(adapter.id.begin() + static_cast<std::ptrdiff_t>(std::string_view("nudglet.capability.").size()),
                            adapter.id.end(), [](unsigned char character) { return std::isdigit(character) != 0; }));
        REQUIRE(identifiers.insert(adapter.id).second);
        REQUIRE(!adapter.label.empty());
        REQUIRE(adapter.label.rfind(adapter.id, 0) == 0);
        REQUIRE(labels.insert(adapter.label).second);
    }
}

TEST_CASE("workflow adapter ports are unique, bounded, and typed") {
    for (const auto& adapter : nudglet::workflow_adapters::registered_adapters()) {
        INFO(adapter.id);
        REQUIRE(ports_valid(adapter.inputs));
        REQUIRE(ports_valid(adapter.outputs));

        const auto* report = find_port(adapter.outputs, "report_json");
        REQUIRE(report != nullptr);
        REQUIRE(report->type == WorkflowValueType::text);
        REQUIRE(report->required);

        const auto* exit_code = find_port(adapter.outputs, "exit_code");
        REQUIRE(exit_code != nullptr);
        REQUIRE(exit_code->type == WorkflowValueType::number);
        REQUIRE(exit_code->required);

        const auto required_inputs = std::count_if(adapter.inputs.begin(), adapter.inputs.end(),
            [](const auto& port) { return port.required; });
        REQUIRE(required_inputs >= 1);
    }
}

TEST_CASE("workflow adapter operation definitions are accepted by the composer") {
    using namespace nudglet::workflows;

    std::vector<WorkflowOperationDefinition> operations;
    std::vector<WorkflowInputDefinition> inputs;
    WorkflowDefinition workflow;
    workflow.workflow_id = "adapter-catalog-check";
    workflow.name = "Adapter catalog check";

    std::size_t adapter_index = 0U;
    for (const auto& adapter : nudglet::workflow_adapters::registered_adapters()) {
        operations.push_back({std::string(adapter.id), adapter.inputs, adapter.outputs});

        WorkflowOperationStep step;
        step.metadata.step_id = "step_" + std::to_string(adapter_index);
        step.operation_id = std::string(adapter.id);
        for (const auto& port : adapter.inputs) {
            if (!port.required) continue;
            const auto input_name = "in_" + std::to_string(adapter_index) + "_" + port.name;
            inputs.push_back({input_name, port.type, true});
            step.inputs.emplace(port.name, WorkflowBinding{WorkflowValueReference{
                WorkflowReferenceScope::workflow_input, input_name, {}}});
        }
        workflow.steps.emplace_back(std::move(step));
        ++adapter_index;
    }
    workflow.inputs = std::move(inputs);

    const auto report = validate_workflow_definition(workflow, operations);
    INFO([&] {
        std::string messages;
        for (const auto& issue : report.issues) messages += issue.message + "\n";
        return messages;
    }());
    REQUIRE(report.valid());
}
