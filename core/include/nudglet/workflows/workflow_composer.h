// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace nudglet::workflows {

inline constexpr std::size_t kWorkflowComposerMaximumSteps = 128U;
inline constexpr std::size_t kWorkflowComposerMaximumInputs = 64U;
inline constexpr std::size_t kWorkflowComposerMaximumOutputs = 64U;
inline constexpr std::size_t kWorkflowComposerMaximumOperations = 1'024U;
inline constexpr std::size_t kWorkflowComposerMaximumPortsPerOperation = 32U;
inline constexpr std::size_t kWorkflowComposerMaximumTemplates = 64U;
inline constexpr std::size_t kWorkflowComposerMaximumCatalogBytes = 16U << 20U;
inline constexpr std::size_t kWorkflowComposerMaximumTextBytes = 1U << 20U;
inline constexpr std::size_t kWorkflowComposerMaximumPathUnits = 4'096U;
inline constexpr std::size_t kWorkflowComposerMaximumIdentifierBytes = 128U;
inline constexpr std::size_t kWorkflowComposerMaximumNameBytes = 256U;
inline constexpr std::size_t kWorkflowComposerMaximumMessageBytes = 1'024U;
inline constexpr std::size_t kWorkflowComposerMaximumAggregateRuntimeBytes = 8U << 20U;
inline constexpr std::size_t kWorkflowComposerMaximumValidationIssues = 256U;

struct WorkflowText { std::string value; };
struct WorkflowNumber { double value{}; };
struct WorkflowBoolean { bool value{}; };
struct WorkflowFilePath { std::filesystem::path value; };
using WorkflowValue = std::variant<WorkflowText, WorkflowNumber, WorkflowBoolean, WorkflowFilePath>;
using WorkflowValueMap = std::map<std::string, WorkflowValue, std::less<>>;

enum class WorkflowValueType { text, number, boolean, file_path };
[[nodiscard]] WorkflowValueType workflow_value_type(const WorkflowValue& value) noexcept;
[[nodiscard]] std::string_view to_string(WorkflowValueType type) noexcept;

struct WorkflowPortDefinition {
    std::string name;
    WorkflowValueType type{WorkflowValueType::text};
    bool required{true};
};

struct WorkflowInputDefinition {
    std::string name;
    WorkflowValueType type{WorkflowValueType::text};
    bool required{true};
};

struct WorkflowOperationDefinition {
    // This is a registry identifier, never a command line, script, or expression.
    std::string operation_id;
    std::vector<WorkflowPortDefinition> inputs;
    std::vector<WorkflowPortDefinition> outputs;
};

enum class WorkflowReferenceScope { workflow_input, step_output };
struct WorkflowValueReference {
    WorkflowReferenceScope scope{WorkflowReferenceScope::workflow_input};
    // workflow_input: name is the input name and output_name must be empty.
    // step_output: name is the earlier step ID and output_name is that step's port name.
    std::string name;
    std::string output_name;
};

struct WorkflowBinding {
    std::variant<WorkflowValue, WorkflowValueReference> value;
};

struct WorkflowBooleanGuard {
    WorkflowValueReference reference;
    bool run_when{true};
};

enum class WorkflowFailurePolicy {
    stop_workflow,
    continue_independent_steps
};

struct WorkflowStepMetadata {
    std::string step_id;
    std::optional<WorkflowBooleanGuard> guard;
    WorkflowFailurePolicy on_failure{WorkflowFailurePolicy::stop_workflow};
};

struct WorkflowOperationStep {
    WorkflowStepMetadata metadata;
    std::string operation_id;
    std::map<std::string, WorkflowBinding, std::less<>> inputs;
};

enum class WorkflowComparisonOperator {
    equal,
    not_equal,
    less_than,
    less_than_or_equal,
    greater_than,
    greater_than_or_equal,
    contains
};

struct WorkflowConditionStep {
    WorkflowStepMetadata metadata;
    WorkflowBinding left;
    WorkflowComparisonOperator comparison{WorkflowComparisonOperator::equal};
    std::optional<WorkflowBinding> right;
};

enum class WorkflowValidationKind {
    non_empty_text,
    maximum_text_bytes,
    number_range,
    allowed_file_extension
};

struct WorkflowValidationRule {
    WorkflowValidationKind kind{WorkflowValidationKind::non_empty_text};
    std::size_t maximum_text_bytes{};
    double minimum_number{};
    double maximum_number{};
    std::vector<std::string> allowed_extensions;
};

struct WorkflowValidationStep {
    WorkflowStepMetadata metadata;
    WorkflowBinding value;
    WorkflowValidationRule rule;
};

using WorkflowStep = std::variant<WorkflowOperationStep, WorkflowConditionStep, WorkflowValidationStep>;

struct WorkflowOutputDefinition {
    std::string name;
    WorkflowValueType type{WorkflowValueType::text};
    WorkflowValueReference source;
    // Ordered fallback references allow a value to be produced by either side of a
    // guarded branch. The first reference available at runtime becomes the output.
    std::vector<WorkflowValueReference> alternative_sources;
    bool required{true};
};

struct WorkflowDefinition {
    std::string workflow_id;
    std::string name;
    std::vector<WorkflowInputDefinition> inputs;
    std::vector<WorkflowOutputDefinition> outputs;
    std::vector<WorkflowStep> steps;
};

struct WorkflowValidationIssue {
    std::string step_id;
    std::string message;
};

struct WorkflowValidationReport {
    std::vector<WorkflowValidationIssue> issues;
    bool issues_truncated{};
    [[nodiscard]] bool valid() const noexcept { return issues.empty(); }
};

[[nodiscard]] WorkflowValidationReport validate_workflow_definition(
    const WorkflowDefinition& workflow,
    const std::vector<WorkflowOperationDefinition>& operations);

[[nodiscard]] WorkflowValidationReport validate_workflow_inputs(
    const WorkflowDefinition& workflow,
    const WorkflowValueMap& inputs,
    bool require_all_required = true);

struct WorkflowOperationInvocation {
    std::string workflow_id;
    std::string step_id;
    std::string operation_id;
    WorkflowValueMap inputs;
    std::stop_token cancellation;
};

using WorkflowOperationCallback =
    std::function<OperationResult<WorkflowValueMap>(const WorkflowOperationInvocation&)>;

struct WorkflowExecutor {
    std::vector<WorkflowOperationDefinition> registered_operations;
    WorkflowOperationCallback execute;
};

enum class WorkflowStepState { succeeded, failed, skipped, cancelled };

struct WorkflowStepResult {
    std::string step_id;
    WorkflowStepState state{WorkflowStepState::skipped};
    WorkflowValueMap outputs;
    std::string message;
};

struct WorkflowRunReport {
    std::string workflow_id;
    std::vector<WorkflowStepResult> steps;
    WorkflowValueMap outputs;
    std::size_t succeeded_count{};
    std::size_t failed_count{};
    std::size_t skipped_count{};
    std::size_t cancelled_count{};
    bool cancellation_requested{};
    bool stopped_after_failure{};
    std::optional<OperationError> terminal_error;
};

struct WorkflowProgress {
    std::size_t total_steps{};
    std::size_t completed_steps{};
    double fraction_complete{};
    std::string step_id;
    WorkflowStepState state{WorkflowStepState::skipped};
    std::string message;
};

using WorkflowProgressCallback = std::function<void(const WorkflowProgress&)>;

[[nodiscard]] OperationResult<WorkflowRunReport> run_workflow(
    const WorkflowDefinition& workflow,
    const WorkflowValueMap& inputs,
    const WorkflowExecutor& executor,
    WorkflowProgressCallback progress = {},
    std::stop_token cancellation = {});

enum class WorkflowPreviewState { ready, skipped, conditional, validation_failed };

struct WorkflowPreviewStep {
    std::string step_id;
    WorkflowPreviewState state{WorkflowPreviewState::ready};
    std::string operation_id;
    WorkflowValueMap resolved_inputs;
    std::string explanation;
};

struct WorkflowPreviewReport {
    std::string workflow_id;
    std::vector<WorkflowPreviewStep> steps;
    WorkflowValueMap resolved_outputs;
    std::vector<std::string> unresolved_outputs;
    std::size_t operation_count{};
    std::size_t conditional_count{};
    std::size_t validation_failure_count{};
    // Preview resolves known values and validation rules, but never calls an operation executor.
    bool operations_executed{};
};

[[nodiscard]] OperationResult<WorkflowPreviewReport> preview_workflow(
    const WorkflowDefinition& workflow,
    const WorkflowValueMap& inputs,
    const std::vector<WorkflowOperationDefinition>& operations);

struct WorkflowTemplate {
    std::string template_id;
    std::string title;
    std::string description;
    WorkflowDefinition workflow;
    WorkflowValueMap default_inputs;
};

struct WorkflowTemplateLibrary {
    std::vector<WorkflowTemplate> templates;
};

// A catalog is a single bounded, versioned local JSON file. Initial publication never
// overwrites an existing path. Replacing an existing catalog requires the caller to pass
// replace_existing=true after presenting an explicit update decision to the user.
[[nodiscard]] OperationResult<WorkflowTemplateLibrary> load_workflow_template_catalog(
    const std::filesystem::path& catalog_path,
    const std::vector<WorkflowOperationDefinition>& operations);

[[nodiscard]] OperationResult<bool> save_workflow_template_catalog(
    const std::filesystem::path& catalog_path,
    const WorkflowTemplateLibrary& library,
    const std::vector<WorkflowOperationDefinition>& operations,
    bool replace_existing = false);

[[nodiscard]] OperationResult<bool> remove_workflow_template_from_catalog(
    const std::filesystem::path& catalog_path,
    std::string_view template_id,
    const std::vector<WorkflowOperationDefinition>& operations);

struct WorkflowTemplateInstance {
    WorkflowDefinition workflow;
    WorkflowValueMap inputs;
    std::vector<std::string> missing_required_inputs;
};

[[nodiscard]] OperationResult<bool> save_workflow_template(
    WorkflowTemplateLibrary& library,
    WorkflowTemplate workflow_template,
    const std::vector<WorkflowOperationDefinition>& operations);

[[nodiscard]] OperationResult<bool> remove_workflow_template(
    WorkflowTemplateLibrary& library,
    std::string_view template_id);

[[nodiscard]] OperationResult<WorkflowTemplateInstance> instantiate_workflow_template(
    const WorkflowTemplateLibrary& library,
    std::string_view template_id,
    const WorkflowValueMap& input_overrides,
    const std::vector<WorkflowOperationDefinition>& operations);

[[nodiscard]] std::string_view to_string(WorkflowStepState state) noexcept;
[[nodiscard]] std::string_view to_string(WorkflowPreviewState state) noexcept;

} // namespace nudglet::workflows
