// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"
#include "nudglet/workers/worker_protocol.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::workers {

inline constexpr std::size_t kWorkerExchangeMaximumResponseBytes = 8U << 20U;
inline constexpr std::size_t kWorkerExchangeMaximumProgressMessages = 1'024U;

struct WorkerExchangeResponse {
    WorkerMessageType terminal_type{WorkerMessageType::result};
    std::string terminal_payload_json{"{}"};
    std::vector<std::string> progress_payloads_json;
};

// Sends a protocol hello followed by one request, both carrying the same request ID. Each frame
// is independently bounded by the codec, and the complete input must fit the process API bound.
[[nodiscard]] OperationResult<std::vector<std::uint8_t>>
encode_worker_request(std::string_view request_id, std::string_view payload_json);

// Validates the complete stdout conversation from a one-shot worker. The worker must reply with
// one hello, may emit bounded progress messages, and must finish with exactly one result, error,
// or cancel message. Every response must match the request ID. Payloads are retained for the
// caller and must never be written to diagnostics or logs without explicit privacy review.
[[nodiscard]] OperationResult<WorkerExchangeResponse>
decode_worker_response(std::span<const std::uint8_t> bytes, std::string_view request_id);

} // namespace nudglet::workers
