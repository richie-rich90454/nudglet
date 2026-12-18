// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"
#include "nudglet/platform/process.h"
#include "nudglet/workers/worker_exchange.h"

#include <span>
#include <stop_token>
#include <string>
#include <string_view>

namespace nudglet::platform {

// Runs a one-shot worker using direct argv and bounded binary protocol pipes. Cancellation
// terminates and reaps the worker process tree. The request and response JSON are private to the
// caller; this API never logs payloads or process output.
// This adapter creates no temporary files or directories. Workers that read or write file
// artifacts receive explicit absolute paths, which callers allocate from
// platform::PrivateTemporaryWorkspace so the owning directory is randomized and owner-private.
[[nodiscard]] OperationResult<workers::WorkerExchangeResponse>
run_worker_request(const std::filesystem::path& executable, std::span<const std::string> arguments,
                   std::string_view request_id, std::string_view payload_json,
                   const ProcessRunOptions& options = {}, std::stop_token cancellation = {});

} // namespace nudglet::platform
