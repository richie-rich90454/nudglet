// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workflows/workflow_composer.h"

#include "../app/workflow_composer_adapters.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <optional>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using namespace nudglet::workflows;

[[nodiscard]] WorkflowValueReference input_reference(std::string name) {
    return {WorkflowReferenceScope::workflow_input, std::move(name), {}};
}

[[nodiscard]] WorkflowValueReference output_reference(std::string step, std::string port) {
    return {WorkflowReferenceScope::step_output, std::move(step), std::move(port)};
}

[[nodiscard]] WorkflowBinding constant_text(std::string value) {
    return {WorkflowValue{WorkflowText{std::move(value)}}};
}

[[nodiscard]] WorkflowBinding constant_number(double value) {
    return {WorkflowValue{WorkflowNumber{value}}};
}

[[nodiscard]] WorkflowBinding constant_boolean(bool value) {
    return {WorkflowValue{WorkflowBoolean{value}}};
}

[[nodiscard]] WorkflowBinding bind_input(std::string name) {
    return {input_reference(std::move(name))};
}

[[nodiscard]] WorkflowBinding bind_output(std::string step, std::string port) {
    return {output_reference(std::move(step), std::move(port))};
}

[[nodiscard]] WorkflowStepMetadata metadata(std::string id,
                                            std::optional<WorkflowBooleanGuard> guard = std::nullopt,
                                            WorkflowFailurePolicy policy = WorkflowFailurePolicy::stop_workflow) {
    return {std::move(id), std::move(guard), policy};
}

[[nodiscard]] WorkflowOperationDefinition message_operation() {
    return {"message", {}, {{"text", WorkflowValueType::text, true}}};
}

[[nodiscard]] WorkflowOperationDefinition consume_operation() {
    return {"consume", {{"value", WorkflowValueType::text, true}},
            {{"accepted", WorkflowValueType::boolean, true}}};
}

struct TemporaryWorkflowCatalog {
    std::filesystem::path directory;
    std::filesystem::path file;

    TemporaryWorkflowCatalog() {
        static std::atomic<std::uint64_t> sequence{};
        directory = std::filesystem::temp_directory_path() /
            ("nudglet-workflow-catalog-test-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
             std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed)));
        if (!std::filesystem::create_directory(directory)) throw std::runtime_error("Could not create catalog test directory.");
        file = directory / "catalog.json";
    }

    ~TemporaryWorkflowCatalog() {
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
};

[[nodiscard]] WorkflowDefinition conditional_workflow() {
    WorkflowDefinition workflow;
    workflow.workflow_id = "conditional-example";
    workflow.name = "Conditional example";
    workflow.inputs = {{"enabled", WorkflowValueType::boolean, true}};
    workflow.steps.emplace_back(WorkflowConditionStep{
        metadata("choose"), bind_input("enabled"), WorkflowComparisonOperator::equal, std::nullopt});
    const WorkflowBooleanGuard true_guard{output_reference("choose", "result"), true};
    const WorkflowBooleanGuard false_guard{output_reference("choose", "result"), false};
    workflow.steps.emplace_back(WorkflowOperationStep{
        metadata("true-branch", true_guard), "message", {}});
    workflow.steps.emplace_back(WorkflowOperationStep{
        metadata("false-branch", false_guard), "message", {}});
    workflow.outputs.push_back({"message", WorkflowValueType::text,
                                output_reference("true-branch", "text"),
                                {output_reference("false-branch", "text")}, true});
    return workflow;
}

[[nodiscard]] WorkflowExecutor message_executor(std::vector<std::string>* invoked_steps = nullptr) {
    return {{message_operation()}, [invoked_steps](const WorkflowOperationInvocation& invocation)
        -> OperationResult<WorkflowValueMap> {
        if (invoked_steps != nullptr) invoked_steps->push_back(invocation.step_id);
        return WorkflowValueMap{{"text", WorkflowText{invocation.step_id}}};
    }};
}

[[nodiscard]] const WorkflowStepResult& step_result(const WorkflowRunReport& report, std::string_view id) {
    const auto found = std::find_if(report.steps.begin(), report.steps.end(), [id](const auto& step) {
        return step.step_id == id;
    });
    REQUIRE(found != report.steps.end());
    return *found;
}

TEST_CASE("workflow values have stable explicit types") {
    CHECK(workflow_value_type(WorkflowText{"hello"}) == WorkflowValueType::text);
    CHECK(workflow_value_type(WorkflowNumber{1.25}) == WorkflowValueType::number);
    CHECK(workflow_value_type(WorkflowBoolean{true}) == WorkflowValueType::boolean);
    CHECK(workflow_value_type(WorkflowFilePath{std::filesystem::path("file.pdf")}) == WorkflowValueType::file_path);
    CHECK(to_string(WorkflowValueType::file_path) == "file_path");
    CHECK(to_string(WorkflowStepState::cancelled) == "cancelled");
    CHECK(to_string(WorkflowPreviewState::validation_failed) == "validation_failed");
}

TEST_CASE("core workflow validation accepts typed media and email adapter bindings") {
    std::vector<WorkflowOperationDefinition> operations;
    for (const auto& adapter : nudglet::workflow_adapters::registered_adapters())
        operations.push_back({std::string(adapter.id), adapter.inputs, adapter.outputs});
    REQUIRE(operations.size() == 35U);

    WorkflowDefinition workflow;
    workflow.workflow_id = "typed-local-diagnostics";
    workflow.name = "Typed local diagnostics";
    workflow.inputs = {{"media_file", WorkflowValueType::file_path, true},
                       {"header_file", WorkflowValueType::file_path, true},
                       {"raw_sample_rate", WorkflowValueType::number, true}};
    workflow.steps.emplace_back(WorkflowOperationStep{
        metadata("loudness"), "nudglet.capability.085",
        {{"file", bind_input("media_file")}, {"source", constant_text("raw")},
         {"layout", constant_text("stereo")}, {"sample_format", constant_text("s16le")},
         {"sample_rate", bind_input("raw_sample_rate")}}});
    workflow.steps.emplace_back(WorkflowOperationStep{
        metadata("email-auth"), "nudglet.capability.096", {{"file", bind_input("header_file")}}});
    workflow.outputs = {{"loudness_report", WorkflowValueType::text,
                         output_reference("loudness", "report_json"), {}, true},
                        {"email_report", WorkflowValueType::text,
                         output_reference("email-auth", "report_json"), {}, true}};
    CHECK(validate_workflow_definition(workflow, operations).valid());

    workflow.inputs.back().type = WorkflowValueType::text;
    CHECK_FALSE(validate_workflow_definition(workflow, operations).valid());
}

TEST_CASE("workflow validation accepts the bounded local review adapter bindings") {
    using nudglet::workflow_adapters::registered_adapters;
    using nudglet::workflows::WorkflowValueType;
    const auto& adapters = registered_adapters();
    REQUIRE(adapters.size() == 35U);
    std::vector<WorkflowOperationDefinition> operations;
    for (const auto& adapter : adapters)
        operations.push_back({std::string(adapter.id), adapter.inputs, adapter.outputs});

    WorkflowDefinition workflow{"web-and-file-review", "Web and file review",
        {{"url", WorkflowValueType::text, true},
         {"links_file", WorkflowValueType::file_path, true},
         {"har_file", WorkflowValueType::file_path, true},
         {"left_directory", WorkflowValueType::file_path, true},
         {"right_directory", WorkflowValueType::file_path, true},
         {"duplicates_directory", WorkflowValueType::file_path, true}}, {}, {}};
    workflow.steps.emplace_back(WorkflowOperationStep{
        metadata("link-rescue"), "nudglet.capability.061", {{"url", bind_input("url")}}});
    workflow.steps.emplace_back(WorkflowOperationStep{
        metadata("extract-links"), "nudglet.capability.064", {{"file", bind_input("links_file")}}});
    workflow.steps.emplace_back(WorkflowOperationStep{
        metadata("har-timeline"), "nudglet.capability.067", {{"file", bind_input("har_file")}}});
    workflow.steps.emplace_back(WorkflowOperationStep{
        metadata("tree-diff"), "nudglet.capability.072",
        {{"left_directory", bind_input("left_directory")},
         {"right_directory", bind_input("right_directory")}}});
    workflow.steps.emplace_back(WorkflowOperationStep{
        metadata("exact-duplicates"), "nudglet.capability.077",
        {{"directory", bind_input("duplicates_directory")}}});
    workflow.outputs = {
        {"link_report", WorkflowValueType::text, output_reference("link-rescue", "report_json"), {}, true},
        {"extract_report", WorkflowValueType::text, output_reference("extract-links", "report_json"), {}, true},
        {"har_report", WorkflowValueType::text, output_reference("har-timeline", "report_json"), {}, true},
        {"diff_report", WorkflowValueType::text, output_reference("tree-diff", "report_json"), {}, true},
        {"duplicates_report", WorkflowValueType::text,
         output_reference("exact-duplicates", "report_json"), {}, true}};
    CHECK(validate_workflow_definition(workflow, operations).valid());

    auto* tree_diff = std::get_if<WorkflowOperationStep>(&workflow.steps[3]);
    REQUIRE(tree_diff != nullptr);
    tree_diff->inputs.erase("right_directory");
    CHECK_FALSE(validate_workflow_definition(workflow, operations).valid());
}

TEST_CASE("image review adapters expose typed read-only schemas and instantiate reusable workflows") {
    using nudglet::workflow_adapters::registered_adapters;
    using nudglet::workflows::WorkflowValueType;
    const auto& adapters = registered_adapters();
    const auto find_adapter = [&](std::string_view id) -> const nudglet::workflow_adapters::Definition* {
        const auto found = std::find_if(adapters.begin(), adapters.end(), [id](const auto& adapter) {
            return adapter.id == id;
        });
        return found == adapters.end() ? nullptr : &*found;
    };
    const auto has_port = [](const auto& ports, std::string_view name,
                             WorkflowValueType type, bool required) {
        return std::any_of(ports.begin(), ports.end(), [&](const auto& port) {
            return port.name == name && port.type == type && port.required == required;
        });
    };

    const std::array<std::string_view, 4U> image_operations{
        "nudglet.capability.021", "nudglet.capability.025",
        "nudglet.capability.027", "nudglet.capability.028"};
    std::vector<WorkflowOperationDefinition> operations;
    operations.reserve(adapters.size());
    for (const auto& adapter : adapters)
        operations.push_back({std::string(adapter.id), adapter.inputs, adapter.outputs});
    for (const auto id : image_operations) {
        const auto* adapter = find_adapter(id);
        REQUIRE(adapter != nullptr);
        CHECK(has_port(adapter->inputs, "file", WorkflowValueType::file_path, true));
        CHECK(has_port(adapter->outputs, "report_json", WorkflowValueType::text, true));
        CHECK(has_port(adapter->outputs, "exit_code", WorkflowValueType::number, true));
    }

    const auto* profile = find_adapter("nudglet.capability.025");
    REQUIRE(profile != nullptr);
    CHECK(has_port(profile->inputs, "expected_space", WorkflowValueType::text, false));
    CHECK(profile->inputs.size() == 2U);
    for (const auto id : {"nudglet.capability.021", "nudglet.capability.027", "nudglet.capability.028"}) {
        const auto* adapter = find_adapter(id);
        REQUIRE(adapter != nullptr);
        CHECK(adapter->inputs.size() == 1U);
    }

    WorkflowDefinition workflow{"image-review-pipeline", "Image review pipeline",
        {{"image", WorkflowValueType::file_path, true},
         {"profile", WorkflowValueType::file_path, true}}, {}, {}};
    workflow.steps.emplace_back(WorkflowOperationStep{metadata("metadata"), "nudglet.capability.021",
        {{"file", bind_input("image")}}});
    workflow.steps.emplace_back(WorkflowOperationStep{metadata("profile"), "nudglet.capability.025",
        {{"file", bind_input("profile")}, {"expected_space", constant_text("rgb")}}});
    workflow.steps.emplace_back(WorkflowOperationStep{metadata("compatibility"), "nudglet.capability.027",
        {{"file", bind_input("image")}}});
    workflow.steps.emplace_back(WorkflowOperationStep{metadata("animation"), "nudglet.capability.028",
        {{"file", bind_input("image")}}});
    workflow.outputs = {
        {"metadata_report", WorkflowValueType::text, output_reference("metadata", "report_json"), {}, true},
        {"profile_report", WorkflowValueType::text, output_reference("profile", "report_json"), {}, true},
        {"compatibility_report", WorkflowValueType::text,
         output_reference("compatibility", "report_json"), {}, true},
        {"animation_report", WorkflowValueType::text, output_reference("animation", "report_json"), {}, true}};
    REQUIRE(validate_workflow_definition(workflow, operations).valid());

    WorkflowTemplateLibrary library;
    const auto saved = save_workflow_template(library,
        {"image-review-pipeline", "Image review pipeline", "Read-only image diagnostics",
         workflow, {{"image", WorkflowFilePath{std::filesystem::path("sample.png")}},
                    {"profile", WorkflowFilePath{std::filesystem::path("sample.icc")}}}}, operations);
    REQUIRE(std::holds_alternative<bool>(saved));
    REQUIRE(std::get<bool>(saved));
    const auto instantiated = instantiate_workflow_template(library, "image-review-pipeline", {}, operations);
    REQUIRE(std::holds_alternative<WorkflowTemplateInstance>(instantiated));
    CHECK(std::get<WorkflowTemplateInstance>(instantiated).workflow.steps.size() == 4U);

    SECTION("unknown CLI-like configuration ports are rejected by the schema") {
        auto unsafe = workflow;
        std::get<WorkflowOperationStep>(unsafe.steps.front()).inputs.emplace(
            "output", WorkflowBinding{WorkflowValue{WorkflowFilePath{std::filesystem::path("written.png")}}});
        CHECK_FALSE(validate_workflow_definition(unsafe, operations).valid());
    }

    SECTION("unknown operation IDs are rejected") {
        auto unknown = workflow;
        std::get<WorkflowOperationStep>(unknown.steps[2U]).operation_id = "nudglet.capability.999";
        CHECK_FALSE(validate_workflow_definition(unknown, operations).valid());
    }

    SECTION("profile color-space values remain typed as text and are validated by dispatch") {
        auto mistyped = workflow;
        std::get<WorkflowOperationStep>(mistyped.steps[1U]).inputs["expected_space"] = constant_number(1.0);
        CHECK_FALSE(validate_workflow_definition(mistyped, operations).valid());
    }
}

TEST_CASE("workflow definition validates typed ordered conditional branches and output fallbacks") {
    auto workflow = conditional_workflow();
    const auto report = validate_workflow_definition(workflow, {message_operation()});
    CHECK(report.valid());

    SECTION("references to later steps are rejected") {
        std::get<WorkflowOperationStep>(workflow.steps[1]).metadata.guard =
            WorkflowBooleanGuard{output_reference("false-branch", "text"), true};
        const auto invalid_report = validate_workflow_definition(workflow, {message_operation()});
        CHECK_FALSE(invalid_report.valid());
    }

    SECTION("input and output types must match their declarations") {
        std::get<WorkflowConditionStep>(workflow.steps[0]).left = constant_text("not boolean");
        const auto invalid_report = validate_workflow_definition(workflow, {message_operation()});
        CHECK_FALSE(invalid_report.valid());
    }

    SECTION("unregistered operations are rejected") {
        std::get<WorkflowOperationStep>(workflow.steps[1]).operation_id = "shell-command";
        const auto invalid_report = validate_workflow_definition(workflow, {message_operation()});
        CHECK_FALSE(invalid_report.valid());
    }
}

TEST_CASE("workflow execution selects one guarded branch and merges its typed output") {
    for (const bool enabled : {true, false}) {
        auto workflow = conditional_workflow();
        auto executor = message_executor();
        const WorkflowValueMap inputs{{"enabled", WorkflowBoolean{enabled}}};
        const auto outcome = run_workflow(workflow, inputs, executor);
        REQUIRE(std::holds_alternative<WorkflowRunReport>(outcome));
        const auto& report = std::get<WorkflowRunReport>(outcome);
        REQUIRE(report.succeeded_count == 2U);
        REQUIRE(report.skipped_count == 1U);
        REQUIRE(report.failed_count == 0U);
        REQUIRE(report.outputs.contains("message"));
        const auto& text = std::get<WorkflowText>(report.outputs.at("message"));
        CHECK(text.value == (enabled ? "true-branch" : "false-branch"));
        CHECK(step_result(report, enabled ? "true-branch" : "false-branch").state == WorkflowStepState::succeeded);
        CHECK(step_result(report, enabled ? "false-branch" : "true-branch").state == WorkflowStepState::skipped);
    }
}

TEST_CASE("workflow passes typed workflow inputs between registered capability ports") {
    WorkflowDefinition workflow{"typed-chain", "Typed chain",
        {{"source", WorkflowValueType::text, true}},
        {{"accepted", WorkflowValueType::boolean, output_reference("second", "accepted"), {}, true}}, {}};
    const WorkflowOperationDefinition forward_operation{
        "forward", {{"text", WorkflowValueType::text, true}}, {{"text", WorkflowValueType::text, true}}};
    workflow.steps.emplace_back(WorkflowOperationStep{
        metadata("first"), "forward", {{"text", bind_input("source")}}});
    workflow.steps.emplace_back(WorkflowOperationStep{
        metadata("second"), "consume", {{"value", bind_output("first", "text")}}});
    std::vector<std::string> observed_values;
    WorkflowExecutor executor{{forward_operation, consume_operation()},
        [&observed_values](const WorkflowOperationInvocation& call) -> OperationResult<WorkflowValueMap> {
            if (call.step_id == "first") {
                observed_values.push_back(std::get<WorkflowText>(call.inputs.at("text")).value);
                return WorkflowValueMap{{"text", WorkflowText{"forwarded"}}};
            }
            observed_values.push_back(std::get<WorkflowText>(call.inputs.at("value")).value);
            return WorkflowValueMap{{"accepted", WorkflowBoolean{true}}};
        }};
    const auto result = run_workflow(workflow, {{"source", WorkflowText{"initial"}}}, executor);
    REQUIRE(std::holds_alternative<WorkflowRunReport>(result));
    const auto& report = std::get<WorkflowRunReport>(result);
    CHECK(report.succeeded_count == 2U);
    CHECK((observed_values == std::vector<std::string>{"initial", "forwarded"}));
    REQUIRE(report.outputs.contains("accepted"));
    CHECK(std::get<WorkflowBoolean>(report.outputs.at("accepted")).value);
}

TEST_CASE("workflow preview evaluates known guards without invoking registered operations") {
    auto workflow = conditional_workflow();
    std::size_t invocation_count = 0U;
    auto operations = std::vector<WorkflowOperationDefinition>{message_operation()};
    const auto preview = preview_workflow(workflow, {{"enabled", WorkflowBoolean{true}}}, operations);
    REQUIRE(std::holds_alternative<WorkflowPreviewReport>(preview));
    const auto& report = std::get<WorkflowPreviewReport>(preview);
    CHECK_FALSE(report.operations_executed);
    CHECK(report.operation_count == 1U);
    CHECK(report.conditional_count == 0U);
    REQUIRE(report.steps.size() == 3U);
    CHECK(report.steps[0].state == WorkflowPreviewState::ready);
    CHECK(report.steps[1].state == WorkflowPreviewState::ready);
    CHECK(report.steps[2].state == WorkflowPreviewState::skipped);
    CHECK(invocation_count == 0U);

    const auto unresolved = preview_workflow(workflow, {}, operations);
    REQUIRE(std::holds_alternative<WorkflowPreviewReport>(unresolved));
    CHECK(std::get<WorkflowPreviewReport>(unresolved).conditional_count >= 1U);
}

TEST_CASE("workflow condition comparisons support ordered numbers and text containment") {
    WorkflowDefinition workflow{"conditions", "Condition comparisons", {}, {}, {}};
    workflow.steps.emplace_back(WorkflowConditionStep{
        metadata("number-check"), constant_number(4.0), WorkflowComparisonOperator::greater_than,
        constant_number(2.0)});
    workflow.steps.emplace_back(WorkflowConditionStep{
        metadata("text-check"), constant_text("file.pdf"), WorkflowComparisonOperator::contains,
        constant_text(".pdf")});
    workflow.steps.emplace_back(WorkflowConditionStep{
        metadata("overlap-check"), constant_text("aaaaaaaaab"), WorkflowComparisonOperator::contains,
        constant_text("aaaaab")});
    const auto validation = validate_workflow_definition(workflow, {});
    REQUIRE(validation.valid());
    const auto result = run_workflow(workflow, {}, {});
    REQUIRE(std::holds_alternative<WorkflowRunReport>(result));
    const auto& report = std::get<WorkflowRunReport>(result);
    CHECK(std::get<WorkflowBoolean>(step_result(report, "number-check").outputs.at("result")).value);
    CHECK(std::get<WorkflowBoolean>(step_result(report, "text-check").outputs.at("result")).value);
    CHECK(std::get<WorkflowBoolean>(step_result(report, "overlap-check").outputs.at("result")).value);
}

TEST_CASE("workflow validation steps enforce non-empty, byte-size, numeric and file rules") {
    WorkflowDefinition workflow{"validation", "Validation rules", {
        {"text", WorkflowValueType::text, true}, {"number", WorkflowValueType::number, true},
        {"path", WorkflowValueType::file_path, true}}, {}, {}};
    workflow.steps.emplace_back(WorkflowValidationStep{
        metadata("non-empty"), bind_input("text"), {WorkflowValidationKind::non_empty_text}});
    workflow.steps.emplace_back(WorkflowValidationStep{
        metadata("max-size"), bind_input("text"), {WorkflowValidationKind::maximum_text_bytes, 8U}});
    workflow.steps.emplace_back(WorkflowValidationStep{
        metadata("range"), bind_input("number"), {WorkflowValidationKind::number_range, 0U, 1.0, 10.0}});
    workflow.steps.emplace_back(WorkflowValidationStep{
        metadata("extension"), bind_input("path"),
        {WorkflowValidationKind::allowed_file_extension, 0U, 0.0, 0.0, {".pdf"}}});

    const auto valid_definition = validate_workflow_definition(workflow, {});
    REQUIRE(valid_definition.valid());
    auto result = run_workflow(workflow,
        {{"text", WorkflowText{"ok"}}, {"number", WorkflowNumber{5.0}},
         {"path", WorkflowFilePath{std::filesystem::path("Report.PDF")}}}, {});
    REQUIRE(std::holds_alternative<WorkflowRunReport>(result));
    CHECK(std::get<WorkflowRunReport>(result).succeeded_count == 4U);

    result = run_workflow(workflow,
        {{"text", WorkflowText{""}}, {"number", WorkflowNumber{11.0}},
         {"path", WorkflowFilePath{std::filesystem::path("Report.txt")}}}, {});
    REQUIRE(std::holds_alternative<WorkflowRunReport>(result));
    const auto& failed = std::get<WorkflowRunReport>(result);
    CHECK(failed.failed_count == 1U);
    CHECK(failed.stopped_after_failure);
    CHECK(step_result(failed, "non-empty").state == WorkflowStepState::failed);
    CHECK(step_result(failed, "max-size").state == WorkflowStepState::skipped);
}

TEST_CASE("workflow definition rejects unsupported comparison and malformed validation rules") {
    WorkflowDefinition workflow{"bad-rules", "Bad rules", {{"n", WorkflowValueType::number, true}}, {}, {}};
    workflow.steps.emplace_back(WorkflowConditionStep{
        metadata("contains-number"), bind_input("n"), WorkflowComparisonOperator::contains,
        constant_number(2.0)});
    workflow.steps.emplace_back(WorkflowValidationStep{
        metadata("bad-range"), bind_input("n"),
        {WorkflowValidationKind::number_range, 0U, 20.0, 10.0}});
    CHECK_FALSE(validate_workflow_definition(workflow, {}).valid());
}

TEST_CASE("continue-independent failure policy isolates failed steps and skips dependent work") {
    WorkflowDefinition workflow{"isolate", "Failure isolation", {}, {}, {}};
    workflow.steps.emplace_back(WorkflowOperationStep{
        metadata("fail", std::nullopt, WorkflowFailurePolicy::continue_independent_steps), "message", {}});
    workflow.steps.emplace_back(WorkflowOperationStep{
        metadata("dependent"), "consume", {{"value", bind_output("fail", "text")}}});
    workflow.steps.emplace_back(WorkflowOperationStep{metadata("independent"), "message", {}});
    std::vector<std::string> invoked;
    WorkflowExecutor executor{{message_operation(), consume_operation()},
        [&invoked](const WorkflowOperationInvocation& call) -> OperationResult<WorkflowValueMap> {
            invoked.push_back(call.step_id);
            if (call.step_id == "fail") return OperationError{OperationErrorCode::io_error, "intentional failure"};
            if (call.step_id == "dependent") return WorkflowValueMap{{"accepted", WorkflowBoolean{true}}};
            return WorkflowValueMap{{"text", WorkflowText{"independent"}}};
        }};
    const auto outcome = run_workflow(workflow, {}, executor);
    REQUIRE(std::holds_alternative<WorkflowRunReport>(outcome));
    const auto& report = std::get<WorkflowRunReport>(outcome);
    CHECK(report.failed_count == 1U);
    CHECK(report.skipped_count == 1U);
    CHECK(report.succeeded_count == 1U);
    CHECK((invoked == std::vector<std::string>{"fail", "independent"}));
}

TEST_CASE("stop-on-failure prevents later independent operations from running") {
    WorkflowDefinition workflow{"stop", "Stop on failure", {}, {}, {}};
    workflow.steps.emplace_back(WorkflowOperationStep{metadata("first"), "message", {}});
    workflow.steps.emplace_back(WorkflowOperationStep{metadata("second"), "message", {}});
    std::size_t invocations = 0U;
    WorkflowExecutor executor{{message_operation()}, [&invocations](const WorkflowOperationInvocation&)
        -> OperationResult<WorkflowValueMap> {
        ++invocations;
        return OperationError{OperationErrorCode::io_error, "failed"};
    }};
    const auto outcome = run_workflow(workflow, {}, executor);
    REQUIRE(std::holds_alternative<WorkflowRunReport>(outcome));
    const auto& report = std::get<WorkflowRunReport>(outcome);
    CHECK(report.stopped_after_failure);
    CHECK(report.failed_count == 1U);
    CHECK(report.skipped_count == 1U);
    CHECK(invocations == 1U);
}

TEST_CASE("workflow rejects operation output type errors and catches callback exceptions") {
    WorkflowDefinition workflow{"callback", "Callback results", {}, {}, {}};
    workflow.steps.emplace_back(WorkflowOperationStep{metadata("call"), "message", {}});
    WorkflowExecutor invalid_output{{message_operation()}, [](const WorkflowOperationInvocation&)
        -> OperationResult<WorkflowValueMap> {
        return WorkflowValueMap{{"text", WorkflowBoolean{true}}};
    }};
    auto outcome = run_workflow(workflow, {}, invalid_output);
    REQUIRE(std::holds_alternative<WorkflowRunReport>(outcome));
    CHECK(std::get<WorkflowRunReport>(outcome).failed_count == 1U);

    WorkflowExecutor throwing{{message_operation()}, [](const WorkflowOperationInvocation&)
        -> OperationResult<WorkflowValueMap> { throw std::runtime_error("callback failure"); }};
    outcome = run_workflow(workflow, {}, throwing);
    REQUIRE(std::holds_alternative<WorkflowRunReport>(outcome));
    CHECK(std::get<WorkflowRunReport>(outcome).steps.front().message == "callback failure");
}

TEST_CASE("workflow callback progress is ordered, complete, and isolated from callback exceptions") {
    WorkflowDefinition workflow{"progress", "Progress", {}, {}, {}};
    workflow.steps.emplace_back(WorkflowOperationStep{metadata("one"), "message", {}});
    workflow.steps.emplace_back(WorkflowOperationStep{metadata("two"), "message", {}});
    auto executor = message_executor();
    std::vector<WorkflowProgress> events;
    const auto result = run_workflow(workflow, {}, executor, [&events](const WorkflowProgress& event) {
        events.push_back(event);
        if (event.completed_steps == 1U) throw std::runtime_error("UI closed");
    });
    REQUIRE(std::holds_alternative<WorkflowRunReport>(result));
    REQUIRE(events.size() == 2U);
    CHECK(events[0].completed_steps == 1U);
    CHECK(events[0].fraction_complete == 0.5);
    CHECK(events[1].completed_steps == 2U);
    CHECK(events[1].fraction_complete == 1.0);
}

TEST_CASE("workflow cancellation marks unstarted work cancelled and passes token to operations") {
    WorkflowDefinition workflow{"cancel", "Cancellation", {}, {}, {}};
    workflow.steps.emplace_back(WorkflowOperationStep{metadata("first"), "message", {}});
    workflow.steps.emplace_back(WorkflowOperationStep{metadata("second"), "message", {}});
    std::stop_source stop;
    stop.request_stop();
    std::size_t invocations = 0U;
    WorkflowExecutor executor{{message_operation()}, [&invocations](const WorkflowOperationInvocation&)
        -> OperationResult<WorkflowValueMap> {
        ++invocations;
        return WorkflowValueMap{{"text", WorkflowText{"unexpected"}}};
    }};
    const auto result = run_workflow(workflow, {}, executor, {}, stop.get_token());
    REQUIRE(std::holds_alternative<WorkflowRunReport>(result));
    const auto& report = std::get<WorkflowRunReport>(result);
    CHECK(report.cancellation_requested);
    CHECK(report.cancelled_count == 2U);
    CHECK(invocations == 0U);

    stop = std::stop_source{};
    executor.execute = [](const WorkflowOperationInvocation& call) -> OperationResult<WorkflowValueMap> {
        CHECK_FALSE(call.cancellation.stop_requested());
        return OperationError{OperationErrorCode::cancelled, "cancelled by operation"};
    };
    const auto callback_cancelled = run_workflow(workflow, {}, executor, {}, stop.get_token());
    REQUIRE(std::holds_alternative<WorkflowRunReport>(callback_cancelled));
    const auto& callback_report = std::get<WorkflowRunReport>(callback_cancelled);
    CHECK(callback_report.cancellation_requested);
    CHECK(callback_report.cancelled_count == 2U);
}

TEST_CASE("workflow classifies a callback exception after cancellation as cancelled") {
    WorkflowDefinition workflow{"cancel-throw", "Cancellation exception", {}, {}, {}};
    workflow.steps.emplace_back(WorkflowOperationStep{metadata("first"), "message", {}});
    workflow.steps.emplace_back(WorkflowOperationStep{metadata("second"), "message", {}});
    std::stop_source stop;
    WorkflowExecutor executor{{message_operation()}, [&stop](const WorkflowOperationInvocation&)
        -> OperationResult<WorkflowValueMap> {
        stop.request_stop();
        throw std::runtime_error("callback stopped while cancelling");
    }};

    const auto result = run_workflow(workflow, {}, executor, {}, stop.get_token());
    REQUIRE(std::holds_alternative<WorkflowRunReport>(result));
    const auto& report = std::get<WorkflowRunReport>(result);
    CHECK(report.cancellation_requested);
    CHECK(report.failed_count == 0U);
    CHECK(report.cancelled_count == 2U);
    CHECK(step_result(report, "first").state == WorkflowStepState::cancelled);
    CHECK(step_result(report, "second").state == WorkflowStepState::cancelled);
}

TEST_CASE("workflow required outputs report when every guarded source is unavailable") {
    auto workflow = conditional_workflow();
    WorkflowExecutor executor{{message_operation()}, [](const WorkflowOperationInvocation& call)
        -> OperationResult<WorkflowValueMap> {
        if (call.step_id == "true-branch") return OperationError{OperationErrorCode::io_error, "branch failed"};
        return WorkflowValueMap{{"text", WorkflowText{"other branch"}}};
    }};
    const auto result = run_workflow(workflow, {{"enabled", WorkflowBoolean{true}}}, executor);
    REQUIRE(std::holds_alternative<WorkflowRunReport>(result));
    const auto& report = std::get<WorkflowRunReport>(result);
    REQUIRE(report.terminal_error.has_value());
    CHECK(report.terminal_error->code == OperationErrorCode::invalid_input);
}

TEST_CASE("workflow inputs reject missing, unknown, wrongly typed, non-finite and oversized values") {
    WorkflowDefinition workflow{"inputs", "Inputs", {
        {"required", WorkflowValueType::text, true}, {"optional", WorkflowValueType::number, false}}, {}, {}};
    CHECK_FALSE(validate_workflow_inputs(workflow, {}, true).valid());
    CHECK(validate_workflow_inputs(workflow, {}, false).valid());
    CHECK_FALSE(validate_workflow_inputs(workflow, {{"unknown", WorkflowText{"x"}}}, false).valid());
    CHECK_FALSE(validate_workflow_inputs(workflow, {{"required", WorkflowBoolean{true}}}, false).valid());
    CHECK_FALSE(validate_workflow_inputs(workflow,
        {{"required", WorkflowText{"ok"}}, {"optional", WorkflowNumber{std::numeric_limits<double>::infinity()}}},
        false).valid());
    CHECK_FALSE(validate_workflow_inputs(workflow,
        {{"required", WorkflowText{std::string(kWorkflowComposerMaximumTextBytes + 1U, 'x')}}}, false).valid());
}

TEST_CASE("workflow previews known input and constant validations and identifies deferred outputs") {
    WorkflowDefinition workflow{"preview", "Preview", {{"text", WorkflowValueType::text, true}}, {}, {}};
    workflow.steps.emplace_back(WorkflowValidationStep{
        metadata("check"), bind_input("text"), {WorkflowValidationKind::non_empty_text}});
    workflow.steps.emplace_back(WorkflowOperationStep{metadata("operation"), "message", {}});
    workflow.outputs.push_back({"message", WorkflowValueType::text,
                                output_reference("operation", "text"), {}, true});
    const auto result = preview_workflow(workflow, {{"text", WorkflowText{"known"}}}, {message_operation()});
    REQUIRE(std::holds_alternative<WorkflowPreviewReport>(result));
    const auto& preview = std::get<WorkflowPreviewReport>(result);
    CHECK(preview.steps[0].state == WorkflowPreviewState::ready);
    CHECK(preview.steps[1].state == WorkflowPreviewState::ready);
    CHECK_FALSE(preview.operations_executed);
    CHECK(std::find(preview.unresolved_outputs.begin(), preview.unresolved_outputs.end(), "operation.text") !=
          preview.unresolved_outputs.end());

    const auto failed = preview_workflow(workflow, {{"text", WorkflowText{""}}}, {message_operation()});
    REQUIRE(std::holds_alternative<WorkflowPreviewReport>(failed));
    CHECK(std::get<WorkflowPreviewReport>(failed).steps[0].state == WorkflowPreviewState::validation_failed);
}

TEST_CASE("workflow template library saves, replaces, instantiates, and removes reusable templates") {
    WorkflowDefinition workflow{"template-workflow", "Templated", {{"message", WorkflowValueType::text, true}}, {}, {}};
    WorkflowTemplateLibrary library;
    WorkflowTemplate item{"greeting", "Greeting", "A reusable greeting workflow", workflow,
                          {{"message", WorkflowText{"Hello"}}}};
    auto saved = save_workflow_template(library, item, {});
    REQUIRE(std::holds_alternative<bool>(saved));
    CHECK(std::get<bool>(saved));
    CHECK(library.templates.size() == 1U);

    const auto instance = instantiate_workflow_template(library, "greeting", {}, {});
    REQUIRE(std::holds_alternative<WorkflowTemplateInstance>(instance));
    CHECK(std::get<WorkflowTemplateInstance>(instance).missing_required_inputs.empty());
    CHECK(std::get<WorkflowText>(std::get<WorkflowTemplateInstance>(instance).inputs.at("message")).value == "Hello");

    const auto overridden = instantiate_workflow_template(
        library, "greeting", {{"message", WorkflowText{"Welcome"}}}, {});
    REQUIRE(std::holds_alternative<WorkflowTemplateInstance>(overridden));
    CHECK(std::get<WorkflowText>(std::get<WorkflowTemplateInstance>(overridden).inputs.at("message")).value == "Welcome");

    item.title = "Greeting v2";
    CHECK(std::get<bool>(save_workflow_template(library, item, {})));
    CHECK(library.templates.size() == 1U);
    CHECK(library.templates.front().title == "Greeting v2");

    CHECK(std::get<bool>(remove_workflow_template(library, "greeting")));
    CHECK_FALSE(std::get<bool>(remove_workflow_template(library, "greeting")));
    CHECK(std::holds_alternative<OperationError>(instantiate_workflow_template(library, "missing", {}, {})));
}

TEST_CASE("workflow templates reject malformed defaults and overrides without changing the library") {
    WorkflowDefinition workflow{"template", "Template", {{"text", WorkflowValueType::text, true}}, {}, {}};
    WorkflowTemplateLibrary library;
    WorkflowTemplate invalid_template{"invalid", "Invalid", {}, workflow,
                                      {{"undeclared", WorkflowText{"value"}}}};
    CHECK(std::holds_alternative<OperationError>(save_workflow_template(library, invalid_template, {})));
    CHECK(library.templates.empty());

    WorkflowTemplate valid_template{"valid", "Valid", {}, workflow, {}};
    REQUIRE(std::get<bool>(save_workflow_template(library, valid_template, {})));
    const auto missing = instantiate_workflow_template(library, "valid", {}, {});
    REQUIRE(std::holds_alternative<WorkflowTemplateInstance>(missing));
    CHECK(std::get<WorkflowTemplateInstance>(missing).missing_required_inputs == std::vector<std::string>{"text"});
    CHECK(std::holds_alternative<OperationError>(instantiate_workflow_template(
        library, "valid", {{"text", WorkflowBoolean{true}}}, {})));
}

TEST_CASE("workflow template operations reject libraries beyond the configured bound") {
    WorkflowTemplateLibrary oversized;
    oversized.templates.resize(kWorkflowComposerMaximumTemplates + 1U);
    CHECK(std::holds_alternative<OperationError>(remove_workflow_template(oversized, "missing")));
    CHECK(std::holds_alternative<OperationError>(instantiate_workflow_template(oversized, "missing", {}, {})));
}

TEST_CASE("workflow template catalog round trips validated workflows with atomic explicit updates") {
    TemporaryWorkflowCatalog target;
    const auto workflow = conditional_workflow();
    WorkflowTemplateLibrary library;
    REQUIRE(std::get<bool>(save_workflow_template(library,
        {"conditional", "Conditional", "Local reusable flow", workflow,
         {{"enabled", WorkflowBoolean{true}}}}, {message_operation()})));

    const auto created = save_workflow_template_catalog(target.file, library, {message_operation()});
    REQUIRE(std::holds_alternative<bool>(created));
    CHECK(std::get<bool>(created));
    CHECK(std::holds_alternative<OperationError>(save_workflow_template_catalog(
        target.file, library, {message_operation()})));

    const auto loaded = load_workflow_template_catalog(target.file, {message_operation()});
    REQUIRE(std::holds_alternative<WorkflowTemplateLibrary>(loaded));
    const auto& restored = std::get<WorkflowTemplateLibrary>(loaded);
    REQUIRE(restored.templates.size() == 1U);
    CHECK(restored.templates.front().template_id == "conditional");
    CHECK(restored.templates.front().workflow.steps.size() == workflow.steps.size());
    CHECK(restored.templates.front().workflow.outputs.size() == workflow.outputs.size());
    CHECK(std::get<WorkflowBoolean>(restored.templates.front().default_inputs.at("enabled")).value);

    library.templates.front().title = "Conditional updated";
    const auto replaced = save_workflow_template_catalog(target.file, library, {message_operation()}, true);
    REQUIRE(std::holds_alternative<bool>(replaced));
    CHECK(std::get<bool>(replaced));
    const auto updated = load_workflow_template_catalog(target.file, {message_operation()});
    REQUIRE(std::holds_alternative<WorkflowTemplateLibrary>(updated));
    CHECK(std::get<WorkflowTemplateLibrary>(updated).templates.front().title == "Conditional updated");

    const auto removed = remove_workflow_template_from_catalog(target.file, "conditional", {message_operation()});
    REQUIRE(std::holds_alternative<bool>(removed));
    CHECK(std::get<bool>(removed));
    const auto empty = load_workflow_template_catalog(target.file, {message_operation()});
    REQUIRE(std::holds_alternative<WorkflowTemplateLibrary>(empty));
    CHECK(std::get<WorkflowTemplateLibrary>(empty).templates.empty());
}

TEST_CASE("workflow template catalog rejects malformed or invalid data without publishing partial updates") {
    TemporaryWorkflowCatalog target;
    WorkflowTemplateLibrary library;
    WorkflowDefinition workflow{"catalog-item", "Catalog item", {{"message", WorkflowValueType::text, true}}, {}, {}};
    REQUIRE(std::get<bool>(save_workflow_template(library,
        {"catalog-item", "Catalog item", {}, workflow, {{"message", WorkflowText{"saved"}}}}, {})));
    REQUIRE(std::get<bool>(save_workflow_template_catalog(target.file, library, {})));

    std::ifstream input(target.file, std::ios::binary);
    REQUIRE(input.good());
    const std::string original((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    input.close();

    WorkflowTemplateLibrary invalid_library;
    invalid_library.templates.push_back(
        {"invalid", "Invalid", {}, workflow, {{"undeclared", WorkflowText{"bad"}}}});
    CHECK(std::holds_alternative<OperationError>(save_workflow_template_catalog(
        target.file, invalid_library, {}, true)));
    std::ifstream unchanged_stream(target.file, std::ios::binary);
    REQUIRE(unchanged_stream.good());
    const std::string unchanged((std::istreambuf_iterator<char>(unchanged_stream)), std::istreambuf_iterator<char>());
    CHECK(unchanged == original);

    std::ofstream malformed(target.file, std::ios::binary | std::ios::trunc);
    REQUIRE(malformed.good());
    malformed << R"({"schema_version":9,"templates":[]})";
    malformed.close();
    CHECK(std::holds_alternative<OperationError>(load_workflow_template_catalog(target.file, {})));
    CHECK(std::holds_alternative<OperationError>(remove_workflow_template_from_catalog(target.file, "catalog-item", {})));
}

TEST_CASE("workflow template catalog enforces its aggregate byte bound") {
    TemporaryWorkflowCatalog target;
    WorkflowTemplateLibrary oversized;
    const std::string large_text(kWorkflowComposerMaximumTextBytes, 'x');
    for (std::size_t index = 0U; index < 17U; ++index) {
        const auto id = "catalog-" + std::to_string(index);
        WorkflowDefinition workflow{id, id, {{"value", WorkflowValueType::text, false}}, {}, {}};
        oversized.templates.push_back({id, id, {}, std::move(workflow), {{"value", WorkflowText{large_text}}}});
    }
    CHECK(std::holds_alternative<OperationError>(save_workflow_template_catalog(target.file, oversized, {})));
    CHECK_FALSE(std::filesystem::exists(target.file));
}

} // namespace
