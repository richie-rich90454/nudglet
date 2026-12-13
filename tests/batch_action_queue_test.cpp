// SPDX-License-Identifier: GPL-3.0-only
#include "../app/cli/batch_action_queue_adapters.h"
#include "nudglet/diagnostics/batch_action_queue.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <condition_variable>
#include <filesystem>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OutputArtifact;
using nudglet::diagnostics::BatchActionExecutionFailure;
using nudglet::diagnostics::BatchActionExecutionSuccess;
using nudglet::diagnostics::BatchActionExecutor;
using nudglet::diagnostics::BatchActionExecutorResult;
using nudglet::diagnostics::BatchActionInput;
using nudglet::diagnostics::BatchActionItemState;
using nudglet::diagnostics::BatchActionQueueOptions;
using nudglet::diagnostics::BatchActionQueueProgress;
using nudglet::diagnostics::BatchActionQueueReport;
using nudglet::diagnostics::BatchActionWorkItem;
using nudglet::diagnostics::kBatchActionQueueResultManifestSchemaVersion;
using nudglet::diagnostics::kBatchActionQueueMaximumDeclaredOutputBytes;
using nudglet::diagnostics::run_batch_action_queue;
using nudglet::diagnostics::resume_batch_action_queue;

BatchActionWorkItem work(std::string work_id, std::string reference, std::string operation = "inspect") {
    BatchActionWorkItem item;
    item.work_id = std::move(work_id);
    item.operation_id = std::move(operation);
    item.inputs.push_back(BatchActionInput{std::move(reference), std::filesystem::path("input.txt")});
    return item;
}

const BatchActionQueueReport& report_of(
    const nudglet::OperationResult<BatchActionQueueReport>& result) {
    REQUIRE(std::holds_alternative<BatchActionQueueReport>(result));
    return std::get<BatchActionQueueReport>(result);
}

const OperationError& error_of(
    const nudglet::OperationResult<BatchActionQueueReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

OutputArtifact output(std::string path, std::uintmax_t bytes = 10U) {
    return OutputArtifact{std::filesystem::path(std::move(path)), "application/octet-stream", bytes, true};
}

void update_max(std::atomic<int>& maximum, int value) {
    int observed = maximum.load();
    while (observed < value && !maximum.compare_exchange_weak(observed, value)) {}
}

} // namespace

TEST_CASE("Batch Action Queue CLI and desktop share the eleven additional read-only adapters") {
    using nudglet::batch_action_queue::kRegisteredActions;
    using nudglet::batch_action_queue::registered_action_arguments;
    struct ExpectedAdapter {
        std::string_view operation_id;
        std::string_view label;
        std::vector<std::string> arguments;
        std::vector<std::string> rejected_options;
    };
    const std::vector<ExpectedAdapter> expected{
        {"nudglet.capability.021", "Image Metadata & Privacy Auditor",
         {"image", "metadata-audit", "selected file.dat"},
         {"output", "remove_all_supported", "set_png_time"}},
        {"nudglet.capability.024", "AI Provenance Inspector",
         {"image", "provenance", "selected file.dat", "--json"}},
        {"nudglet.capability.025", "Image Color Profile Doctor",
         {"image", "color-profile", "inspect", "selected file.dat", "--json"},
         {"expected_space", "output"}},
        {"nudglet.capability.027", "Image Format Compatibility Doctor",
         {"image", "compatibility", "selected file.dat", "--json"},
         {"output"}},
        {"nudglet.capability.028", "Animated Image Integrity Doctor",
         {"image", "animation-integrity", "selected file.dat", "--json"},
         {"max_frames", "output"}},
        {"nudglet.capability.031", "Unicode Detective",
         {"text", "unicode-detect", "--file", "selected file.dat", "--json"}},
        {"nudglet.capability.067", "HAR Timeline Explorer",
         {"project", "har-timeline", "--file", "selected file.dat", "--max-entries", "10000",
          "--max-result-bytes", "4194304", "--json"}},
        {"nudglet.capability.074", "Archive Safety Preflight",
         {"archive", "preflight", "--file", "selected file.dat", "--max-report-bytes", "4194304", "--json"}},
        {"nudglet.capability.084", "Audio Silence & Gap Inspector",
         {"media", "audio-gaps", "selected file.dat", "--json"}},
        {"nudglet.capability.089", "Corrupt Media Triage",
         {"media", "triage", "selected file.dat", "--json"}},
        {"nudglet.capability.096", "Email Authentication Header Analyzer",
         {"project", "email-auth", "--file", "selected file.dat", "--json"}},
    };

    CHECK(kRegisteredActions.size() == 18U);
    for (const auto& expected_adapter : expected) {
        const auto registered = std::find_if(kRegisteredActions.begin(), kRegisteredActions.end(),
            [&](const auto& action) { return action.operation_id == expected_adapter.operation_id; });
        REQUIRE(registered != kRegisteredActions.end());
        CHECK(registered->label == expected_adapter.label);

        nudglet::diagnostics::BatchActionInvocation invocation;
        invocation.operation_id = std::string(expected_adapter.operation_id);
        invocation.input_paths.emplace_back("selected file.dat");
        const auto arguments = registered_action_arguments(invocation);
        REQUIRE(arguments.has_value());
        CHECK(*arguments == expected_adapter.arguments);

        invocation.options.emplace("unregistered_option", "--shell-command");
        CHECK_FALSE(registered_action_arguments(invocation).has_value());
        invocation.options.clear();
        for (const auto& rejected_option : expected_adapter.rejected_options) {
            invocation.options.emplace(rejected_option, "must-not-be-forwarded");
            CHECK_FALSE(registered_action_arguments(invocation).has_value());
            invocation.options.clear();
        }
        invocation.input_paths.emplace_back("second file.dat");
        CHECK_FALSE(registered_action_arguments(invocation).has_value());
    }
}

TEST_CASE("Batch Action Queue executes sequential actions and collects ordered output manifests") {
    std::vector<std::string> called;
    std::vector<BatchActionQueueProgress> progress_events;
    BatchActionExecutor executor;
    executor.execute = [&](const auto& invocation) -> BatchActionExecutorResult {
        called.push_back(invocation.work_id);
        CHECK(invocation.attempt == 1U);
        return BatchActionExecutionSuccess{{output("out/" + invocation.work_id + ".bin")}};
    };
    const std::vector<BatchActionWorkItem> items{
        work("one", "file-one"), work("two", "file-two", "convert"), work("three", "file-three")};

    const auto result = run_batch_action_queue(items, executor, {}, [&](const auto& event) {
        progress_events.push_back(event);
    });
    const auto& report = report_of(result);
    REQUIRE(called.size() == 3U);
    CHECK(called[0] == "one");
    CHECK(called[1] == "two");
    CHECK(called[2] == "three");
    CHECK(report.succeeded_count == 3U);
    CHECK(report.failed_count == 0U);
    CHECK(report.cancelled_count == 0U);
    CHECK(report.output_count == 3U);
    CHECK(report.declared_output_bytes == 30U);
    REQUIRE(report.manifest.items.size() == 3U);
    CHECK(report.manifest.items[1].operation_id == "convert");
    CHECK(report.manifest.items[1].input_references == std::vector<std::string>{"file-two"});
    CHECK(report.manifest.items[1].outputs.front().path == std::filesystem::path("out/two.bin"));
    CHECK(report.manifest.items[1].outputs.front().verified);
    REQUIRE_FALSE(progress_events.empty());
    double previous_fraction = 0.0;
    for (const auto& event : progress_events) {
        CHECK(event.fraction_complete >= previous_fraction);
        previous_fraction = event.fraction_complete;
        CHECK(event.succeeded_items + event.failed_items + event.cancelled_items == event.completed_items);
        CHECK(event.completed_items <= event.total_items);
    }
    CHECK(progress_events.back().fraction_complete == 1.0);
    CHECK(progress_events.back().succeeded_items == 3U);
    CHECK(progress_events.back().failed_items == 0U);
    CHECK(progress_events.back().cancelled_items == 0U);
}

TEST_CASE("Batch Action Queue retries only retry-safe failures and isolates ordinary failures") {
    std::map<std::string, std::size_t, std::less<>> attempts;
    BatchActionExecutor executor;
    executor.execute = [&](const auto& invocation) -> BatchActionExecutorResult {
        auto& count = attempts[invocation.work_id];
        ++count;
        if (invocation.work_id == "retry" && count == 1U) {
            return BatchActionExecutionFailure{
                OperationError{OperationErrorCode::io_error, "temporary I/O failure"}, true};
        }
        if (invocation.work_id == "fail") {
            return BatchActionExecutionFailure{
                OperationError{OperationErrorCode::permission_denied, "access denied"}, false};
        }
        return BatchActionExecutionSuccess{{output("out/" + invocation.work_id)}};
    };
    BatchActionQueueOptions options;
    options.maximum_attempts = 3U;
    options.retry_backoff = std::chrono::milliseconds::zero();
    const std::vector<BatchActionWorkItem> items{
        work("retry", "source-retry"), work("fail", "source-fail"), work("success", "source-success")};

    std::vector<BatchActionQueueProgress> progress_events;
    const auto report = report_of(run_batch_action_queue(items, executor, options,
        [&](const auto& event) { progress_events.push_back(event); }));
    REQUIRE(report.manifest.items.size() == 3U);
    CHECK(report.manifest.items[0].state == BatchActionItemState::succeeded);
    CHECK(report.manifest.items[0].attempts == 2U);
    CHECK(report.manifest.items[1].state == BatchActionItemState::failed);
    CHECK(report.manifest.items[1].attempts == 1U);
    CHECK(report.manifest.items[1].error_code == OperationErrorCode::permission_denied);
    CHECK(report.manifest.items[1].failure_summary == "access denied");
    CHECK(report.manifest.items[2].state == BatchActionItemState::succeeded);
    CHECK(report.succeeded_count == 2U);
    CHECK(report.failed_count == 1U);
    CHECK(attempts["retry"] == 2U);
    CHECK(attempts["fail"] == 1U);
    CHECK(attempts["success"] == 1U);
    REQUIRE_FALSE(progress_events.empty());
    CHECK(progress_events.back().completed_items == 3U);
    CHECK(progress_events.back().succeeded_items == 2U);
    CHECK(progress_events.back().failed_items == 1U);
    CHECK(progress_events.back().cancelled_items == 0U);
}

TEST_CASE("Batch Action Queue resume retains prior terminal outcomes and retries only attested work") {
    std::map<std::string, std::size_t, std::less<>> first_attempts;
    BatchActionExecutor first_executor;
    first_executor.execute = [&](const auto& invocation) -> BatchActionExecutorResult {
        ++first_attempts[invocation.work_id];
        if (invocation.work_id == "retry") {
            return BatchActionExecutionFailure{
                OperationError{OperationErrorCode::io_error, "temporary read failure"}, true};
        }
        if (invocation.work_id == "permanent") {
            return BatchActionExecutionFailure{
                OperationError{OperationErrorCode::permission_denied, "access denied"}, false};
        }
        return BatchActionExecutionSuccess{{output("out/success.json")}};
    };
    const std::vector<BatchActionWorkItem> items{
        work("success", "success-input"), work("permanent", "permanent-input"),
        work("retry", "retry-input")};
    BatchActionQueueOptions first_options;
    first_options.maximum_attempts = 1U;
    const auto first = report_of(run_batch_action_queue(items, first_executor, first_options));
    REQUIRE(first.manifest.schema_version == kBatchActionQueueResultManifestSchemaVersion);
    CHECK(first.manifest.items[0].state == BatchActionItemState::succeeded);
    CHECK(first.manifest.items[1].state == BatchActionItemState::failed);
    CHECK_FALSE(first.manifest.items[1].retry_is_safe);
    CHECK(first.manifest.items[2].state == BatchActionItemState::failed);
    CHECK(first.manifest.items[2].retry_is_safe);

    std::map<std::string, std::size_t, std::less<>> resumed_attempts;
    BatchActionExecutor resume_executor;
    resume_executor.execute = [&](const auto& invocation) -> BatchActionExecutorResult {
        ++resumed_attempts[invocation.work_id];
        CHECK(invocation.attempt == 2U);
        return BatchActionExecutionSuccess{{output("out/retry.json")}};
    };
    BatchActionQueueOptions resume_options;
    resume_options.maximum_attempts = 2U;
    const auto resumed = report_of(resume_batch_action_queue(
        items, first.manifest, resume_executor, resume_options));
    CHECK(resumed.succeeded_count == 2U);
    CHECK(resumed.failed_count == 1U);
    CHECK(resumed.manifest.items[0].attempts == 1U);
    CHECK(resumed.manifest.items[1].state == BatchActionItemState::failed);
    CHECK(resumed.manifest.items[1].attempts == 1U);
    CHECK(resumed.manifest.items[2].state == BatchActionItemState::succeeded);
    CHECK(resumed.manifest.items[2].attempts == 2U);
    REQUIRE(resumed.manifest.items[2].prior_outcomes.size() == 1U);
    CHECK(resumed.manifest.items[2].prior_outcomes.front().state == BatchActionItemState::failed);
    CHECK(resumed.manifest.items[2].prior_outcomes.front().error_code == OperationErrorCode::io_error);
    CHECK(resumed.manifest.items[2].prior_outcomes.front().failure_summary == "temporary read failure");
    CHECK(resumed_attempts["success"] == 0U);
    CHECK(resumed_attempts["permanent"] == 0U);
    CHECK(resumed_attempts["retry"] == 1U);
}

TEST_CASE("Batch Action Queue resume accepts never-started work and rejects changed stable identity") {
    const std::vector<BatchActionWorkItem> items{
        work("finished", "finished-input"), work("queued", "queued-input"),
        work("cancelled-start", "cancelled-input")};
    nudglet::diagnostics::BatchActionManifest previous;
    previous.items = {
        {"finished", "inspect", {"finished-input"}, BatchActionItemState::succeeded,
         1U, {output("out/finished.json")}, std::nullopt, "", false},
        {"queued", "inspect", {"queued-input"}, BatchActionItemState::queued,
         0U, {}, std::nullopt, "", false},
        {"cancelled-start", "inspect", {"cancelled-input"}, BatchActionItemState::cancelled,
         0U, {}, OperationErrorCode::cancelled, "Cancelled before the action started.", false}};
    std::size_t calls = 0U;
    BatchActionExecutor executor;
    executor.execute = [&](const auto& invocation) -> BatchActionExecutorResult {
        ++calls;
        CHECK(invocation.work_id != "finished");
        invocation.report_phase("Reading diagnostic input");
        return BatchActionExecutionSuccess{};
    };
    std::vector<BatchActionQueueProgress> events;
    const auto resumed = report_of(resume_batch_action_queue(items, previous, executor, {},
        [&](const auto& event) { events.push_back(event); }));
    CHECK(calls == 2U);
    CHECK(resumed.succeeded_count == 3U);
    CHECK(resumed.manifest.items[0].attempts == 1U);
    CHECK(resumed.manifest.items[1].attempts == 1U);
    CHECK(resumed.manifest.items[2].attempts == 1U);
    REQUIRE(resumed.manifest.items[2].prior_outcomes.size() == 1U);
    CHECK(resumed.manifest.items[2].prior_outcomes.front().state == BatchActionItemState::cancelled);
    CHECK(std::any_of(events.begin(), events.end(), [](const auto& event) {
        return (event.work_id == "queued" || event.work_id == "cancelled-start") &&
               event.phase == "Reading diagnostic input";
    }));

    auto changed_items = items;
    changed_items[0].inputs[0].reference = "changed-reference";
    const auto rejected = resume_batch_action_queue(changed_items, previous, executor);
    REQUIRE(std::holds_alternative<OperationError>(rejected));
    CHECK(error_of(rejected).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Batch Action Queue runs independent resources concurrently and serializes shared inputs") {
    std::atomic<int> active{0};
    std::atomic<int> maximum_active{0};
    std::atomic<int> maximum_same_input_active{0};
    std::mutex input_mutex;
    std::condition_variable rendezvous;
    int concurrent_arrivals = 0;
    std::map<std::string, int, std::less<>> active_by_input;
    BatchActionExecutor executor;
    executor.maximum_safe_concurrency = 2U;
    executor.execute = [&](const auto& invocation) -> BatchActionExecutorResult {
        const int now_active = active.fetch_add(1) + 1;
        update_max(maximum_active, now_active);
        const std::string reference = invocation.work_id == "same-1" || invocation.work_id == "same-2"
            ? "shared-input" : "other-input";
        {
            std::lock_guard lock(input_mutex);
            const int per_input = ++active_by_input[reference];
            if (reference == "shared-input") {
                update_max(maximum_same_input_active, per_input);
            }
        }
        if (invocation.work_id == "same-1" || invocation.work_id == "other") {
            std::unique_lock lock(input_mutex);
            ++concurrent_arrivals;
            rendezvous.notify_all();
            (void)rendezvous.wait_for(lock, std::chrono::milliseconds(500), [&] {
                return concurrent_arrivals == 2;
            });
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        {
            std::lock_guard lock(input_mutex);
            --active_by_input[reference];
        }
        active.fetch_sub(1);
        return BatchActionExecutionSuccess{};
    };
    BatchActionQueueOptions options;
    options.maximum_concurrency = 2U;
    const std::vector<BatchActionWorkItem> items{
        work("same-1", "shared-input"), work("same-2", "shared-input"), work("other", "other-input")};

    const auto report = report_of(run_batch_action_queue(items, executor, options));
    CHECK(report.succeeded_count == 3U);
    CHECK(maximum_active.load() >= 2);
    CHECK(maximum_same_input_active.load() == 1);
}

TEST_CASE("Batch Action Queue cancels pending work and passes cancellation to running actions") {
    std::promise<void> started;
    auto started_signal = started.get_future();
    BatchActionExecutor executor;
    executor.execute = [&](const auto& invocation) -> BatchActionExecutorResult {
        started.set_value();
        while (!invocation.cancellation.stop_requested())
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return BatchActionExecutionFailure{
            OperationError{OperationErrorCode::cancelled, "cancelled by caller"}, false};
    };
    std::stop_source cancellation;
    const std::vector<BatchActionWorkItem> items{
        work("running", "input-running"), work("pending", "input-pending")};
    std::vector<BatchActionQueueProgress> events;
    std::optional<nudglet::OperationResult<BatchActionQueueReport>> result;
    std::thread runner([&] {
        result.emplace(run_batch_action_queue(items, executor, {}, [&](const auto& event) {
            events.push_back(event);
        }, cancellation.get_token()));
    });
    const auto ready = started_signal.wait_for(std::chrono::seconds(2));
    if (ready != std::future_status::ready) {
        cancellation.request_stop();
        runner.join();
        FAIL("The running action did not start in time.");
    }
    cancellation.request_stop();
    runner.join();
    REQUIRE(result.has_value());
    const auto& report = report_of(*result);
    CHECK(report.cancellation_requested);
    CHECK(report.cancelled_count == 2U);
    CHECK(report.manifest.items[0].state == BatchActionItemState::cancelled);
    CHECK(report.manifest.items[0].attempts == 1U);
    CHECK(report.manifest.items[1].state == BatchActionItemState::cancelled);
    CHECK(report.manifest.items[1].attempts == 0U);
    REQUIRE_FALSE(events.empty());
    CHECK(events.back().completed_items == 2U);
    CHECK(events.back().succeeded_items == 0U);
    CHECK(events.back().failed_items == 0U);
    CHECK(events.back().cancelled_items == 2U);
}

TEST_CASE("Batch Action Queue rejects unsafe concurrency, malformed identifiers, and invalid outputs") {
    BatchActionExecutor executor;
    executor.execute = [](const auto&) -> BatchActionExecutorResult {
        return BatchActionExecutionSuccess{};
    };
    BatchActionQueueOptions options;
    options.maximum_concurrency = 2U;
    auto result = run_batch_action_queue({work("valid", "input")}, executor, options);
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(error_of(result).code == OperationErrorCode::invalid_input);

    options.maximum_concurrency = 1U;
    auto malformed = work("../outside", "input");
    result = run_batch_action_queue({malformed}, executor, options);
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(error_of(result).code == OperationErrorCode::invalid_input);

    executor.execute = [](const auto&) -> BatchActionExecutorResult {
        return BatchActionExecutionSuccess{{OutputArtifact{std::filesystem::path{}, "", 0U, false}}};
    };
    const auto invalid_output_result = run_batch_action_queue({work("bad-output", "input")}, executor, options);
    const auto& invalid_output_report = report_of(invalid_output_result);
    CHECK(invalid_output_report.failed_count == 1U);
    CHECK(invalid_output_report.manifest.items.front().state == BatchActionItemState::failed);
    CHECK(invalid_output_report.manifest.items.front().error_code == OperationErrorCode::internal_error);
    CHECK(invalid_output_report.output_count == 0U);

    executor.execute = [](const auto&) -> BatchActionExecutorResult {
        return BatchActionExecutionSuccess{{output("out/too-large.bin",
                                                   kBatchActionQueueMaximumDeclaredOutputBytes + 1U)}};
    };
    const auto oversized_result = run_batch_action_queue({work("oversized", "input")}, executor, options);
    const auto& oversized_report = report_of(oversized_result);
    CHECK(oversized_report.manifest.items.front().state == BatchActionItemState::failed);
    CHECK(oversized_report.manifest.items.front().error_code == OperationErrorCode::internal_error);
    CHECK(oversized_report.output_count == 0U);
}

