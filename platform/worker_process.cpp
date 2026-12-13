// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/worker_process.h"

#include <cstdint>
#include <algorithm>
#include <chrono>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::platform {

OperationResult<workers::WorkerExchangeResponse>
run_worker_request(const std::filesystem::path& executable, std::span<const std::string> arguments,
                   std::string_view request_id, std::string_view payload_json,
                   const ProcessRunOptions& options, std::stop_token cancellation) {
    const auto request = workers::encode_worker_request(request_id, payload_json);
    if (const auto* error = std::get_if<OperationError>(&request)) return *error;

    const auto& request_bytes = std::get<std::vector<std::uint8_t>>(request);
    ProcessRunOptions worker_options = options;
    if (!worker_options.resource_limits.has_value()) {
        const auto timeout_milliseconds = std::max<std::int64_t>(1, worker_options.timeout.count());
        const auto cpu_seconds = std::clamp<std::int64_t>((timeout_milliseconds + 999) / 1000, 1,
                                                          kWorkerCpuTimeHardMaximum.count());
        worker_options.resource_limits = ProcessResourceLimits{
            2ULL << 30U,
            std::chrono::seconds{cpu_seconds},
            1ULL << 30U,
            256U,
        };
    }
    const auto process = run_process_with_input(executable, arguments, request_bytes, worker_options, cancellation);
    if (const auto* error = std::get_if<OperationError>(&process)) return *error;

    const auto& process_result = std::get<ProcessRunResult>(process);
    const auto* stdout_bytes = reinterpret_cast<const std::uint8_t*>(process_result.standard_output.data());
    const auto stdout_view = std::span<const std::uint8_t>(stdout_bytes, process_result.standard_output.size());
    const auto response = workers::decode_worker_response(stdout_view, request_id);
    if (const auto* error = std::get_if<OperationError>(&response)) return *error;

    const auto& decoded_response = std::get<workers::WorkerExchangeResponse>(response);
    if (process_result.exit_code != 0 && decoded_response.terminal_type == workers::WorkerMessageType::result) {
        return OperationError{OperationErrorCode::io_error,
                              "Worker exited with a failure code after reporting a result."};
    }
    if (decoded_response.terminal_type == workers::WorkerMessageType::cancel) {
        return OperationError{OperationErrorCode::cancelled, "Worker reported that the operation was cancelled."};
    }
    return decoded_response;
}

} // namespace nudglet::platform
