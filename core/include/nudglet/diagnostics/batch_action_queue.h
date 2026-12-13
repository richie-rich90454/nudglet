// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_model.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kBatchActionQueueMaximumWorkItems = 10'000U;
inline constexpr std::size_t kBatchActionQueueMaximumInputsPerItem = 32U;
inline constexpr std::size_t kBatchActionQueueMaximumOutputsPerItem = 1'000U;
inline constexpr std::size_t kBatchActionQueueMaximumTotalOutputs = 100'000U;
inline constexpr std::size_t kBatchActionQueueMaximumConcurrency = 32U;
inline constexpr std::size_t kBatchActionQueueMaximumAttempts = 5U;
inline constexpr std::size_t kBatchActionQueueMaximumOptionsPerItem = 64U;
inline constexpr std::size_t kBatchActionQueueMaximumOptionBytes = 16U << 20U;
inline constexpr std::size_t kBatchActionQueueMaximumRequestMetadataBytes = 32U << 20U;
inline constexpr std::size_t kBatchActionQueueMaximumOutputMetadataBytes = 64U << 20U;
inline constexpr std::uintmax_t kBatchActionQueueMaximumDeclaredOutputBytes = 1ULL << 40U;
inline constexpr std::uint32_t kBatchActionQueueResultManifestSchemaVersion = 2U;

struct BatchActionInput {
    // Stable privacy-safe reference used in the manifest and to serialize work on the same input.
    // Reuse the same reference for the same underlying file across work items.
    std::string reference;
    std::filesystem::path path;
};

struct BatchActionWorkItem {
    std::string work_id;
    // Identifier for an installed/registered action handled by the executor. This is not a command.
    std::string operation_id;
    std::vector<BatchActionInput> inputs;
    std::map<std::string, std::string, std::less<>> options;
    // Canonical identifiers for shared outputs or external resources; conflicting keys serialize.
    std::vector<std::string> resource_keys;
};

struct BatchActionInvocation {
    std::string work_id;
    std::string operation_id;
    std::vector<std::filesystem::path> input_paths;
    std::map<std::string, std::string, std::less<>> options;
    std::size_t attempt{}; // One-based.
    std::stop_token cancellation;
    // Synchronous, bounded phase updates from an executor. Executors must not retain this callback.
    std::function<void(std::string_view)> report_phase;
};

struct BatchActionExecutionSuccess {
    std::vector<OutputArtifact> outputs;
};

struct BatchActionExecutionFailure {
    OperationError error{OperationErrorCode::internal_error, "The action failed."};
    // Retry is honored only when this is true, the failure is not cancellation, and attempts remain.
    // The executor must set this only when repeating the action is safe/idempotent.
    bool retry_is_safe{};
};

using BatchActionExecutorResult =
    std::variant<BatchActionExecutionSuccess, BatchActionExecutionFailure>;
using BatchActionExecutionCallback =
    std::function<BatchActionExecutorResult(const BatchActionInvocation&)>;

struct BatchActionExecutor {
    // Caller attests that concurrent callback invocations are safe up to this limit.
    std::size_t maximum_safe_concurrency{1U};
    BatchActionExecutionCallback execute;
};

enum class BatchActionItemState { queued, running, succeeded, failed, cancelled };

struct BatchActionManifestItem {
    std::string work_id;
    std::string operation_id;
    std::vector<std::string> input_references;
    BatchActionItemState state{BatchActionItemState::queued};
    std::size_t attempts{};
    // Executor-reported metadata. The queue does not reopen or independently verify these files.
    std::vector<OutputArtifact> outputs;
    std::optional<OperationErrorCode> error_code;
    std::string failure_summary;
    // True only when the executor explicitly attested that replaying the last outcome is safe.
    bool retry_is_safe{};
    struct PriorOutcome {
        BatchActionItemState state{BatchActionItemState::failed};
        std::size_t attempts{};
        std::optional<OperationErrorCode> error_code;
        std::string failure_summary;
    };
    // Bounded history of prior outcomes that were explicitly replayed.
    std::vector<PriorOutcome> prior_outcomes;
};

struct BatchActionManifest {
    std::uint32_t schema_version{kBatchActionQueueResultManifestSchemaVersion};
    std::vector<BatchActionManifestItem> items; // Stable request order.
};

struct BatchActionQueueReport {
    BatchActionManifest manifest;
    std::size_t succeeded_count{};
    std::size_t failed_count{};
    std::size_t cancelled_count{};
    std::size_t output_count{};
    std::uintmax_t declared_output_bytes{};
    bool cancellation_requested{};
};

struct BatchActionQueueProgress {
    std::size_t total_items{};
    std::size_t completed_items{};
    std::size_t running_items{};
    // Terminal outcome coverage at this serialized queue event; their sum equals completed_items.
    std::size_t succeeded_items{};
    std::size_t failed_items{};
    std::size_t cancelled_items{};
    double fraction_complete{};
    std::string work_id; // Empty for queue-level cancellation/completion events.
    BatchActionItemState state{BatchActionItemState::queued};
    std::size_t attempt{};
    std::string phase;
    std::string message;
};

struct BatchActionQueueOptions {
    std::size_t maximum_concurrency{1U};
    std::size_t maximum_attempts{1U};
    std::chrono::milliseconds retry_backoff{0};
};

using BatchActionProgressCallback = std::function<void(const BatchActionQueueProgress&)>;

// Runs bounded registered actions over caller-selected files. The executor is the only action
// mechanism; this queue does not evaluate scripts, shell commands, or arbitrary expressions.
// Inputs sharing a stable reference and work items sharing an explicit resource key never overlap.
// The executor must attest its safe concurrency and mark a failure retry-safe only when replay is
// safe. Progress notifications are serialized; exceptions from the progress observer are ignored.
[[nodiscard]] OperationResult<BatchActionQueueReport>
run_batch_action_queue(const std::vector<BatchActionWorkItem>& work_items,
                       const BatchActionExecutor& executor,
                       const BatchActionQueueOptions& options = {},
                       BatchActionProgressCallback progress = {},
                       std::stop_token cancellation = {});

// Resume from an explicitly selected, version-2 result manifest. Stable work IDs, operation IDs,
// and input references must match in order. Successful and permanent outcomes are retained;
// queued or pre-start-cancelled work, or entries with an executor retry-safety attestation, may run again.
// maximum_attempts is a per-item lifetime limit across the original run and all resumes.
[[nodiscard]] OperationResult<BatchActionQueueReport>
resume_batch_action_queue(const std::vector<BatchActionWorkItem>& work_items,
                          const BatchActionManifest& previous_manifest,
                          const BatchActionExecutor& executor,
                          const BatchActionQueueOptions& options = {},
                          BatchActionProgressCallback progress = {},
                          std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(BatchActionItemState state) noexcept;

} // namespace nudglet::diagnostics
