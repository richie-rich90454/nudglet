// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/batch_action_queue.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

inline constexpr std::size_t kMaximumIdentifierLength = 128U;
inline constexpr std::size_t kMaximumOptionKeyLength = 64U;
inline constexpr std::size_t kMaximumOptionValueLength = 4'096U;
inline constexpr std::size_t kMaximumPathNativeUnits = 4'096U;
inline constexpr std::size_t kMaximumMediaTypeLength = 256U;
inline constexpr std::size_t kMaximumFailureSummaryLength = 1'024U;
inline constexpr std::size_t kMaximumProgressPhaseLength = 128U;
inline constexpr std::size_t kMaximumResourceKeysPerItem = 32U;
inline constexpr std::size_t kMaximumInputsPerQueue = 100'000U;
inline constexpr std::chrono::milliseconds kMaximumRetryBackoff{10'000};

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] bool ascii_alphanumeric(char character) noexcept {
    return (character >= 'a' && character <= 'z') ||
           (character >= 'A' && character <= 'Z') ||
           (character >= '0' && character <= '9');
}

[[nodiscard]] bool valid_identifier(std::string_view value,
                                    std::size_t maximum_length = kMaximumIdentifierLength) noexcept {
    if (value.empty() || value.size() > maximum_length || !ascii_alphanumeric(value.front())) return false;
    return std::all_of(value.begin() + 1, value.end(), [](char character) {
        return ascii_alphanumeric(character) || character == '.' || character == '_' || character == '-';
    });
}

[[nodiscard]] bool has_control_character(std::string_view value) noexcept {
    return std::any_of(value.begin(), value.end(), [](unsigned char character) {
        return character < 0x20U || character == 0x7FU;
    });
}

[[nodiscard]] char ascii_lower(char character) noexcept {
    return character >= 'A' && character <= 'Z'
        ? static_cast<char>(character - 'A' + 'a')
        : character;
}

[[nodiscard]] std::string lowercase_ascii(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), ascii_lower);
    return result;
}

[[nodiscard]] bool valid_path(const std::filesystem::path& path) noexcept {
    if (path.empty() || path.native().size() > kMaximumPathNativeUnits) return false;
    using Value = std::filesystem::path::value_type;
    return path.native().find(Value{}) == std::filesystem::path::string_type::npos;
}

[[nodiscard]] bool add_size(std::size_t& total, std::size_t amount,
                            std::size_t maximum) noexcept {
    if (amount > maximum || total > maximum - amount) return false;
    total += amount;
    return true;
}

[[nodiscard]] bool validate_work_items(const std::vector<BatchActionWorkItem>& work_items,
                                       const BatchActionExecutor& executor,
                                       const BatchActionQueueOptions& options) {
    if (work_items.empty() || work_items.size() > kBatchActionQueueMaximumWorkItems ||
        !executor.execute || executor.maximum_safe_concurrency == 0U ||
        executor.maximum_safe_concurrency > kBatchActionQueueMaximumConcurrency ||
        options.maximum_concurrency == 0U ||
        options.maximum_concurrency > kBatchActionQueueMaximumConcurrency ||
        options.maximum_concurrency > executor.maximum_safe_concurrency ||
        options.maximum_attempts == 0U ||
        options.maximum_attempts > kBatchActionQueueMaximumAttempts ||
        options.retry_backoff < std::chrono::milliseconds::zero() ||
        options.retry_backoff > kMaximumRetryBackoff) return false;

    std::set<std::string, std::less<>> work_ids;
    std::size_t total_input_count = 0U;
    std::size_t total_option_bytes = 0U;
    std::size_t total_request_metadata_bytes = 0U;
    for (const auto& item : work_items) {
        if (!valid_identifier(item.work_id) || !work_ids.insert(item.work_id).second ||
            !valid_identifier(item.operation_id) || item.inputs.empty() ||
            item.inputs.size() > kBatchActionQueueMaximumInputsPerItem ||
            !add_size(total_input_count, item.inputs.size(), kMaximumInputsPerQueue) ||
            item.options.size() > kBatchActionQueueMaximumOptionsPerItem ||
            item.resource_keys.size() > kMaximumResourceKeysPerItem) return false;
        if (!add_size(total_request_metadata_bytes, item.work_id.size(),
                      kBatchActionQueueMaximumRequestMetadataBytes) ||
            !add_size(total_request_metadata_bytes, item.operation_id.size(),
                      kBatchActionQueueMaximumRequestMetadataBytes)) return false;

        std::set<std::string, std::less<>> input_references;
        for (const auto& input : item.inputs) {
            if (!valid_identifier(input.reference) || !input_references.insert(input.reference).second ||
                !valid_path(input.path) ||
                !add_size(total_request_metadata_bytes, input.reference.size(),
                          kBatchActionQueueMaximumRequestMetadataBytes) ||
                !add_size(total_request_metadata_bytes,
                          input.path.native().size() * sizeof(std::filesystem::path::value_type),
                          kBatchActionQueueMaximumRequestMetadataBytes)) return false;
        }
        std::set<std::string, std::less<>> resource_keys;
        for (const auto& key : item.resource_keys) {
            if (!valid_identifier(key) || !resource_keys.insert(key).second ||
                !add_size(total_request_metadata_bytes, key.size(),
                          kBatchActionQueueMaximumRequestMetadataBytes)) return false;
        }
        for (const auto& [key, value] : item.options) {
            if (!valid_identifier(key, kMaximumOptionKeyLength) ||
                value.size() > kMaximumOptionValueLength || has_control_character(value) ||
                !add_size(total_request_metadata_bytes, key.size(),
                          kBatchActionQueueMaximumRequestMetadataBytes) ||
                !add_size(total_request_metadata_bytes, value.size(),
                          kBatchActionQueueMaximumRequestMetadataBytes) ||
                !add_size(total_option_bytes, key.size(), kBatchActionQueueMaximumOptionBytes) ||
                !add_size(total_option_bytes, value.size(), kBatchActionQueueMaximumOptionBytes)) return false;
        }
    }
    return true;
}

[[nodiscard]] std::optional<std::string> validate_outputs(const std::vector<OutputArtifact>& outputs,
                                                           std::uintmax_t& declared_bytes,
                                                           std::size_t& metadata_bytes);

[[nodiscard]] bool validate_resume_manifest(const std::vector<BatchActionWorkItem>& work_items,
                                            const BatchActionManifest& manifest) {
    if (manifest.schema_version != kBatchActionQueueResultManifestSchemaVersion ||
        manifest.items.size() != work_items.size()) return false;
    std::size_t output_count = 0U;
    std::size_t output_metadata_bytes = 0U;
    std::uintmax_t declared_output_bytes = 0U;
    for (std::size_t index = 0U; index < work_items.size(); ++index) {
        const auto& work = work_items[index];
        const auto& saved = manifest.items[index];
        if (saved.work_id != work.work_id || saved.operation_id != work.operation_id ||
            saved.input_references.size() != work.inputs.size() ||
            saved.attempts > kBatchActionQueueMaximumAttempts ||
            saved.failure_summary.size() > kMaximumFailureSummaryLength ||
            has_control_character(saved.failure_summary)) return false;
        for (std::size_t input = 0U; input < work.inputs.size(); ++input) {
            if (saved.input_references[input] != work.inputs[input].reference) return false;
        }
        const bool terminal = saved.state == BatchActionItemState::succeeded ||
                              saved.state == BatchActionItemState::failed ||
                              saved.state == BatchActionItemState::cancelled;
        if (!terminal && saved.state != BatchActionItemState::queued &&
            saved.state != BatchActionItemState::running) return false;
        if (saved.state == BatchActionItemState::succeeded) {
            if (saved.error_code.has_value() || saved.retry_is_safe || !saved.failure_summary.empty()) return false;
        } else if (terminal && !saved.error_code.has_value()) {
            return false;
        }
        if ((saved.state == BatchActionItemState::failed &&
             saved.error_code == OperationErrorCode::cancelled) ||
            (saved.state == BatchActionItemState::cancelled &&
             saved.error_code != OperationErrorCode::cancelled)) return false;
        if ((saved.state == BatchActionItemState::queued || saved.state == BatchActionItemState::running) &&
            (saved.error_code.has_value() || !saved.failure_summary.empty())) return false;
        if (saved.state == BatchActionItemState::queued &&
            (saved.attempts != 0U || saved.retry_is_safe)) return false;
        if (saved.retry_is_safe && saved.state != BatchActionItemState::failed &&
            saved.state != BatchActionItemState::running) return false;
        if (saved.prior_outcomes.size() > kBatchActionQueueMaximumAttempts) return false;
        std::size_t previous_outcome_attempt = 0U;
        bool first_prior_outcome = true;
        for (const auto& prior : saved.prior_outcomes) {
            const bool failed = prior.state == BatchActionItemState::failed && prior.attempts > 0U &&
                prior.error_code.has_value() && *prior.error_code != OperationErrorCode::cancelled;
            const bool cancelled_before_start = prior.state == BatchActionItemState::cancelled &&
                prior.attempts == 0U && prior.error_code == OperationErrorCode::cancelled;
            if ((!failed && !cancelled_before_start) ||
                prior.attempts > kBatchActionQueueMaximumAttempts ||
                (!first_prior_outcome && prior.attempts <= previous_outcome_attempt) ||
                prior.attempts >= saved.attempts ||
                !prior.error_code.has_value() ||
                prior.failure_summary.size() > kMaximumFailureSummaryLength ||
                has_control_character(prior.failure_summary)) return false;
            previous_outcome_attempt = prior.attempts;
            first_prior_outcome = false;
        }
        if ((saved.state == BatchActionItemState::queued || saved.state == BatchActionItemState::running) &&
            !saved.outputs.empty()) return false;
        if (saved.state != BatchActionItemState::succeeded && !saved.outputs.empty()) return false;
        std::uintmax_t item_declared_bytes = 0U;
        std::size_t item_metadata_bytes = 0U;
        if (validate_outputs(saved.outputs, item_declared_bytes, item_metadata_bytes).has_value() ||
            !add_size(output_count, saved.outputs.size(), kBatchActionQueueMaximumTotalOutputs) ||
            !add_size(output_metadata_bytes, item_metadata_bytes,
                      kBatchActionQueueMaximumOutputMetadataBytes) ||
            item_declared_bytes > kBatchActionQueueMaximumDeclaredOutputBytes - declared_output_bytes) {
            return false;
        }
        declared_output_bytes += item_declared_bytes;
    }
    return true;
}

[[nodiscard]] std::string bounded_summary(std::string_view message, OperationErrorCode code) {
    std::string fallback;
    if (message.empty()) {
        fallback = to_string(code);
        message = fallback;
    }
    const auto count = std::min(message.size(), kMaximumFailureSummaryLength);
    std::string summary;
    summary.reserve(count);
    for (std::size_t index = 0U; index < count; ++index) {
        const auto character = static_cast<unsigned char>(message[index]);
        summary.push_back(character < 0x20U || character == 0x7FU ? ' ' : static_cast<char>(character));
    }
    return summary;
}

[[nodiscard]] std::optional<std::string> validate_outputs(const std::vector<OutputArtifact>& outputs,
                                                           std::uintmax_t& declared_bytes,
                                                           std::size_t& metadata_bytes) {
    if (outputs.size() > kBatchActionQueueMaximumOutputsPerItem)
        return "An action returned more outputs than the per-item manifest limit.";
    declared_bytes = 0U;
    metadata_bytes = 0U;
    for (const auto& output : outputs) {
        if (!valid_path(output.path) ||
            output.media_type.size() > kMaximumMediaTypeLength ||
            has_control_character(output.media_type)) {
            return "An action returned invalid output manifest metadata.";
        }
        if (!add_size(metadata_bytes,
                      output.path.native().size() * sizeof(std::filesystem::path::value_type),
                      kBatchActionQueueMaximumOutputMetadataBytes) ||
            !add_size(metadata_bytes, output.media_type.size(),
                      kBatchActionQueueMaximumOutputMetadataBytes)) {
            return "Output manifest text exceeds the queue's metadata limit.";
        }
        if (output.size_bytes > kBatchActionQueueMaximumDeclaredOutputBytes ||
            declared_bytes > kBatchActionQueueMaximumDeclaredOutputBytes - output.size_bytes) {
            return "Declared output sizes exceed the queue's bounded manifest limit.";
        }
        declared_bytes += output.size_bytes;
    }
    return std::nullopt;
}

[[nodiscard]] bool has_active_resource(const std::vector<std::string>& resources,
                                       const std::set<std::string, std::less<>>& active) {
    return std::any_of(resources.begin(), resources.end(), [&](const std::string& key) {
        return active.contains(key);
    });
}

void wait_before_retry(std::chrono::milliseconds backoff, std::stop_token cancellation) {
    const auto deadline = std::chrono::steady_clock::now() + backoff;
    while (!cancellation.stop_requested()) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
        std::this_thread::sleep_for(std::min(remaining, std::chrono::milliseconds(10)));
    }
}

[[nodiscard]] std::string bounded_phase(std::string_view phase) {
    if (phase.empty() || phase.size() > kMaximumProgressPhaseLength) return {};
    std::string value;
    value.reserve(phase.size());
    for (const unsigned char character : phase) {
        if (character < 0x20U || character == 0x7FU) return {};
        value.push_back(static_cast<char>(character));
    }
    return value;
}

} // namespace

namespace {

OperationResult<BatchActionQueueReport>
run_batch_action_queue_impl(const std::vector<BatchActionWorkItem>& work_items,
                            const BatchActionExecutor& executor,
                            const BatchActionQueueOptions& options,
                            BatchActionProgressCallback progress,
                            std::stop_token cancellation,
                            const BatchActionManifest* previous_manifest) {
    if (!validate_work_items(work_items, executor, options))
        return error(OperationErrorCode::invalid_input,
                     "The batch action request, executor concurrency, or limits are invalid.");
    if (previous_manifest != nullptr && !validate_resume_manifest(work_items, *previous_manifest))
        return error(OperationErrorCode::invalid_input,
                     "The selected result manifest is incompatible, unsupported, or exceeds resume limits.");

    BatchActionQueueReport report;
    report.manifest.schema_version = kBatchActionQueueResultManifestSchemaVersion;
    report.manifest.items.reserve(work_items.size());
    std::vector<std::size_t> prior_attempts(work_items.size(), 0U);
    std::vector<std::vector<std::string>> work_resources;
    work_resources.reserve(work_items.size());
    for (std::size_t item_index = 0U; item_index < work_items.size(); ++item_index) {
        const auto& item = work_items[item_index];
        BatchActionManifestItem manifest_item;
        if (previous_manifest != nullptr) {
            manifest_item = previous_manifest->items[item_index];
            prior_attempts[item_index] = manifest_item.attempts;
            const bool never_started = manifest_item.attempts == 0U &&
                (manifest_item.state == BatchActionItemState::queued ||
                 manifest_item.state == BatchActionItemState::cancelled);
            const bool replay_attested = manifest_item.retry_is_safe &&
                (manifest_item.state == BatchActionItemState::running ||
                 manifest_item.state == BatchActionItemState::failed);
            const bool below_lifetime_attempt_limit = manifest_item.attempts < options.maximum_attempts;
            if ((never_started || replay_attested) && below_lifetime_attempt_limit) {
                if (manifest_item.state == BatchActionItemState::failed ||
                    manifest_item.state == BatchActionItemState::cancelled) {
                    manifest_item.prior_outcomes.push_back({manifest_item.state, manifest_item.attempts,
                        manifest_item.error_code, manifest_item.failure_summary});
                }
                manifest_item.state = BatchActionItemState::queued;
                manifest_item.outputs.clear();
                manifest_item.error_code.reset();
                manifest_item.failure_summary.clear();
                manifest_item.retry_is_safe = false;
            } else if (manifest_item.state == BatchActionItemState::running ||
                       manifest_item.state == BatchActionItemState::queued) {
                manifest_item.state = BatchActionItemState::failed;
                manifest_item.error_code = OperationErrorCode::invalid_input;
                manifest_item.failure_summary = "Prior work was not resumed because replay was not attested safe or its attempt limit was reached.";
                manifest_item.retry_is_safe = false;
            }
        } else {
            manifest_item.work_id = item.work_id;
            manifest_item.operation_id = item.operation_id;
            manifest_item.input_references.reserve(item.inputs.size());
        }
        std::vector<std::string> resources;
        resources.reserve(item.inputs.size() + item.resource_keys.size());
        for (const auto& input : item.inputs) {
            if (previous_manifest == nullptr) manifest_item.input_references.push_back(input.reference);
            resources.push_back("input:" + lowercase_ascii(input.reference));
        }
        for (const auto& key : item.resource_keys) resources.push_back("resource:" + lowercase_ascii(key));
        std::sort(resources.begin(), resources.end());
        resources.erase(std::unique(resources.begin(), resources.end()), resources.end());
        report.manifest.items.push_back(std::move(manifest_item));
        work_resources.push_back(std::move(resources));
    }

    std::mutex state_mutex;
    std::condition_variable state_changed;
    std::set<std::string, std::less<>> active_resources;
    std::size_t running_items = 0U;
    std::size_t completed_items = 0U;
    std::size_t succeeded_items = 0U;
    std::size_t failed_items = 0U;
    std::size_t cancelled_items = 0U;
    std::size_t scan_cursor = 0U;
    std::size_t reserved_output_count = 0U;
    std::size_t reserved_output_metadata_bytes = 0U;
    std::uintmax_t reserved_output_bytes = 0U;
    if (previous_manifest != nullptr) {
        for (const auto& item : report.manifest.items) {
            if (item.state == BatchActionItemState::succeeded ||
                item.state == BatchActionItemState::failed ||
                item.state == BatchActionItemState::cancelled) {
                ++completed_items;
                if (item.state == BatchActionItemState::succeeded) ++succeeded_items;
                else if (item.state == BatchActionItemState::failed) ++failed_items;
                else ++cancelled_items;
                for (const auto& output : item.outputs) {
                    ++reserved_output_count;
                    reserved_output_bytes += output.size_bytes;
                    reserved_output_metadata_bytes += output.path.native().size() * sizeof(std::filesystem::path::value_type);
                    reserved_output_metadata_bytes += output.media_type.size();
                }
            }
        }
    }
    std::stop_source queue_cancellation;
    const auto cancellation_token = queue_cancellation.get_token();
    std::stop_callback external_cancellation(cancellation, [&] {
        queue_cancellation.request_stop();
        state_changed.notify_all();
    });
    std::stop_callback cancellation_wakeup(cancellation_token, [&] { state_changed.notify_all(); });

    const auto emit_progress_locked = [&](std::string work_id, BatchActionItemState state,
                                          std::size_t attempt, std::string message,
                                          std::string phase = std::string{}) {
        if (!progress) return;
        BatchActionQueueProgress event;
        event.total_items = work_items.size();
        event.completed_items = completed_items;
        event.running_items = running_items;
        event.succeeded_items = succeeded_items;
        event.failed_items = failed_items;
        event.cancelled_items = cancelled_items;
        event.fraction_complete = static_cast<double>(completed_items) /
                                  static_cast<double>(work_items.size());
        event.work_id = std::move(work_id);
        event.state = state;
        event.attempt = attempt;
        event.phase = std::move(phase);
        event.message = std::move(message);
        try {
            progress(event); // Serialized by state_mutex to keep completion fractions monotonic.
        } catch (...) {
            // Observers cannot interrupt file operations or the queue's state transitions.
        }
    };

    const auto cancel_queued_locked = [&] {
        bool changed = false;
        for (auto& item : report.manifest.items) {
            if (item.state != BatchActionItemState::queued) continue;
            item.state = BatchActionItemState::cancelled;
            item.error_code = OperationErrorCode::cancelled;
            item.failure_summary = "Cancelled before the action started.";
            ++completed_items;
            ++cancelled_items;
            changed = true;
        }
        if (changed) {
            emit_progress_locked({}, BatchActionItemState::cancelled, 0U,
                                 "Queued actions were cancelled.");
        }
    };

    const auto finish_item_locked = [&](std::size_t index, BatchActionItemState state,
                                        std::optional<OperationErrorCode> error_code,
                                        std::string summary, std::vector<OutputArtifact> outputs) {
        auto& item = report.manifest.items[index];
        if (item.state != BatchActionItemState::running) return;
        item.state = state;
        item.error_code = error_code;
        item.failure_summary = std::move(summary);
        item.outputs = std::move(outputs);
        item.retry_is_safe = false;
        if (state == BatchActionItemState::succeeded) ++succeeded_items;
        else if (state == BatchActionItemState::failed) ++failed_items;
        else if (state == BatchActionItemState::cancelled) ++cancelled_items;
        for (const auto& key : work_resources[index]) active_resources.erase(key);
        if (running_items > 0U) --running_items;
        ++completed_items;
        emit_progress_locked(item.work_id, state, item.attempts,
                             state == BatchActionItemState::succeeded ? "Action completed." :
                             state == BatchActionItemState::cancelled ? "Action cancelled." :
                             "Action failed.");
        if (running_items == 0U) state_changed.notify_all();
        else state_changed.notify_one();
    };

    const auto recover_from_worker_failure = [&] {
        queue_cancellation.request_stop();
        std::lock_guard lock(state_mutex);
        for (auto& item : report.manifest.items) {
            if (item.state == BatchActionItemState::queued) {
                item.state = BatchActionItemState::cancelled;
                item.error_code = OperationErrorCode::cancelled;
                item.failure_summary = "Cancelled after an internal worker failure.";
                ++completed_items;
                ++cancelled_items;
            } else if (item.state == BatchActionItemState::running) {
                item.state = BatchActionItemState::failed;
                item.error_code = OperationErrorCode::internal_error;
                item.failure_summary = "An internal worker error interrupted this action.";
                ++completed_items;
                ++failed_items;
            }
        }
        running_items = 0U;
        active_resources.clear();
        emit_progress_locked({}, BatchActionItemState::failed, 0U,
                             "The queue stopped after an internal worker error.");
        state_changed.notify_all();
    };

    const auto execute_item = [&](std::size_t index) {
        const auto& work = work_items[index];
        std::optional<BatchActionExecutionFailure> terminal_failure;
        std::vector<OutputArtifact> successful_outputs;
        bool succeeded = false;

        for (std::size_t attempt = prior_attempts[index] + 1U;
             attempt <= options.maximum_attempts; ++attempt) {
            if (cancellation_token.stop_requested()) {
                terminal_failure = BatchActionExecutionFailure{
                    OperationError{OperationErrorCode::cancelled, "Cancelled before retry."}, false};
                break;
            }
            {
                std::lock_guard lock(state_mutex);
                if (cancellation_token.stop_requested()) {
                    terminal_failure = BatchActionExecutionFailure{
                        OperationError{OperationErrorCode::cancelled,
                                       "Cancelled before the action attempt started."}, false};
                    break;
                }
                report.manifest.items[index].attempts = attempt;
                emit_progress_locked(work.work_id, BatchActionItemState::running, attempt,
                                     attempt == 1U ? "Running action attempt." :
                                                     "Retrying a retry-safe action.");
            }

            BatchActionExecutorResult execution = BatchActionExecutionFailure{
                OperationError{OperationErrorCode::internal_error, "Action execution failed."}, false};
            try {
                BatchActionInvocation invocation;
                invocation.work_id = work.work_id;
                invocation.operation_id = work.operation_id;
                invocation.options = work.options;
                invocation.attempt = attempt;
                invocation.cancellation = cancellation_token;
                invocation.report_phase = [&](std::string_view phase_text) {
                    const auto phase = bounded_phase(phase_text);
                    if (phase.empty()) return;
                    std::lock_guard phase_lock(state_mutex);
                    const auto& current = report.manifest.items[index];
                    if (current.state != BatchActionItemState::running) return;
                    emit_progress_locked(current.work_id, BatchActionItemState::running,
                                         current.attempts, "Diagnostic phase update.", phase);
                };
                invocation.input_paths.reserve(work.inputs.size());
                for (const auto& input : work.inputs) invocation.input_paths.push_back(input.path);
                execution = executor.execute(invocation);
            } catch (...) {
                execution = BatchActionExecutionFailure{
                    OperationError{OperationErrorCode::internal_error,
                                   "The action executor raised an exception."}, false};
            }

            if (const auto* success = std::get_if<BatchActionExecutionSuccess>(&execution)) {
                std::uintmax_t declared_bytes = 0U;
                std::size_t metadata_bytes = 0U;
                if (const auto invalid_outputs = validate_outputs(success->outputs, declared_bytes, metadata_bytes);
                    invalid_outputs.has_value()) {
                    terminal_failure = BatchActionExecutionFailure{
                        OperationError{OperationErrorCode::internal_error, *invalid_outputs}, false};
                    break;
                }
                {
                    std::lock_guard lock(state_mutex);
                    if (success->outputs.size() > kBatchActionQueueMaximumTotalOutputs - reserved_output_count ||
                        declared_bytes > kBatchActionQueueMaximumDeclaredOutputBytes - reserved_output_bytes ||
                        metadata_bytes > kBatchActionQueueMaximumOutputMetadataBytes -
                                             reserved_output_metadata_bytes) {
                        terminal_failure = BatchActionExecutionFailure{
                            OperationError{OperationErrorCode::invalid_input,
                                           "The queue output manifest limit was reached."}, false};
                    } else {
                        successful_outputs = success->outputs;
                        reserved_output_count += successful_outputs.size();
                        reserved_output_metadata_bytes += metadata_bytes;
                        reserved_output_bytes += declared_bytes;
                        succeeded = true;
                    }
                }
                break;
            }

            auto failure = std::get<BatchActionExecutionFailure>(std::move(execution));
            if (failure.error.message.size() > kMaximumFailureSummaryLength)
                failure.error.message.resize(kMaximumFailureSummaryLength);
            if (failure.error.code != OperationErrorCode::cancelled && failure.retry_is_safe &&
                attempt < options.maximum_attempts && !cancellation_token.stop_requested()) {
                wait_before_retry(options.retry_backoff, cancellation_token);
                if (!cancellation_token.stop_requested()) continue;
                failure.error = OperationError{OperationErrorCode::cancelled,
                                               "Cancelled while waiting to retry."};
                failure.retry_is_safe = false;
            }
            terminal_failure = std::move(failure);
            break;
        }

        std::lock_guard lock(state_mutex);
        if (succeeded) {
            finish_item_locked(index, BatchActionItemState::succeeded, std::nullopt, {},
                               std::move(successful_outputs));
        } else {
            if (!terminal_failure.has_value()) {
                terminal_failure = BatchActionExecutionFailure{
                    OperationError{OperationErrorCode::internal_error,
                                   "The action ended without a result."}, false};
            }
            const auto state = terminal_failure->error.code == OperationErrorCode::cancelled
                ? BatchActionItemState::cancelled
                : BatchActionItemState::failed;
            const bool retry_is_safe = terminal_failure->retry_is_safe &&
                terminal_failure->error.code != OperationErrorCode::cancelled;
            finish_item_locked(index, state, terminal_failure->error.code,
                               bounded_summary(terminal_failure->error.message,
                                               terminal_failure->error.code), {});
            report.manifest.items[index].retry_is_safe = retry_is_safe;
        }
    };

    const auto worker_loop = [&] {
        for (;;) {
            std::optional<std::size_t> selected;
            {
                std::unique_lock lock(state_mutex);
                for (;;) {
                    if (cancellation_token.stop_requested()) cancel_queued_locked();
                    for (std::size_t offset = 0U; offset < report.manifest.items.size(); ++offset) {
                        const std::size_t index = (scan_cursor + offset) % report.manifest.items.size();
                        if (report.manifest.items[index].state == BatchActionItemState::queued &&
                            !has_active_resource(work_resources[index], active_resources)) {
                            selected = index;
                            scan_cursor = (index + 1U) % report.manifest.items.size();
                            break;
                        }
                    }
                    if (selected.has_value()) {
                        auto& item = report.manifest.items[*selected];
                        item.state = BatchActionItemState::running;
                        ++running_items;
                        for (const auto& key : work_resources[*selected]) active_resources.insert(key);
                        emit_progress_locked(item.work_id, BatchActionItemState::running, 0U,
                                             "Action started.");
                        break;
                    }
                    if (running_items == 0U) return;
                    state_changed.wait(lock);
                }
            }
            execute_item(*selected);
        }
    };

    auto guarded_worker = [&] {
        try {
            worker_loop();
        } catch (...) {
            recover_from_worker_failure();
            state_changed.notify_all();
        }
    };

    std::vector<std::thread> workers;
    try {
        workers.reserve(options.maximum_concurrency > 0U ? options.maximum_concurrency - 1U : 0U);
    } catch (...) {
        // The calling thread still executes the queue with a smaller safe worker count.
    }
    for (std::size_t index = 1U; index < options.maximum_concurrency; ++index) {
        try {
            workers.emplace_back(guarded_worker);
        } catch (...) {
            // Thread creation can be constrained by the host; existing workers plus this caller
            // continue with the lower actual concurrency.
            break;
        }
    }
    guarded_worker();
    for (auto& worker : workers) {
        if (worker.joinable()) worker.join();
    }

    {
        std::lock_guard lock(state_mutex);
        // Recover a bounded manifest if an allocation or unexpected internal exception escaped a
        // worker after it claimed an item. The action's callback itself is caught above.
        for (auto& item : report.manifest.items) {
            if (item.state == BatchActionItemState::queued) {
                item.state = BatchActionItemState::cancelled;
                item.error_code = OperationErrorCode::cancelled;
                item.failure_summary = "Cancelled after an internal worker failure.";
                ++completed_items;
                ++cancelled_items;
            } else if (item.state == BatchActionItemState::running) {
                item.state = BatchActionItemState::failed;
                item.error_code = OperationErrorCode::internal_error;
                item.failure_summary = "An internal worker error interrupted this action.";
                ++completed_items;
                ++failed_items;
            }
        }
    }

    report.cancellation_requested = cancellation.stop_requested();
    for (const auto& item : report.manifest.items) {
        switch (item.state) {
        case BatchActionItemState::succeeded:
            ++report.succeeded_count;
            report.output_count += item.outputs.size();
            for (const auto& output : item.outputs) report.declared_output_bytes += output.size_bytes;
            break;
        case BatchActionItemState::failed: ++report.failed_count; break;
        case BatchActionItemState::cancelled: ++report.cancelled_count; break;
        case BatchActionItemState::queued:
        case BatchActionItemState::running:
            return error(OperationErrorCode::internal_error,
                         "The batch queue could not finalize every manifest entry.");
        }
    }
    return report;
}

} // namespace

OperationResult<BatchActionQueueReport>
run_batch_action_queue(const std::vector<BatchActionWorkItem>& work_items,
                       const BatchActionExecutor& executor,
                       const BatchActionQueueOptions& options,
                       BatchActionProgressCallback progress,
                       std::stop_token cancellation) {
    return run_batch_action_queue_impl(work_items, executor, options, std::move(progress),
                                       cancellation, nullptr);
}

OperationResult<BatchActionQueueReport>
resume_batch_action_queue(const std::vector<BatchActionWorkItem>& work_items,
                          const BatchActionManifest& previous_manifest,
                          const BatchActionExecutor& executor,
                          const BatchActionQueueOptions& options,
                          BatchActionProgressCallback progress,
                          std::stop_token cancellation) {
    return run_batch_action_queue_impl(work_items, executor, options, std::move(progress),
                                       cancellation, &previous_manifest);
}

std::string_view to_string(BatchActionItemState state) noexcept {
    switch (state) {
    case BatchActionItemState::queued: return "queued";
    case BatchActionItemState::running: return "running";
    case BatchActionItemState::succeeded: return "succeeded";
    case BatchActionItemState::failed: return "failed";
    case BatchActionItemState::cancelled: return "cancelled";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
