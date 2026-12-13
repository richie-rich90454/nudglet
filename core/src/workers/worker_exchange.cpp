// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/worker_exchange.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::workers {
namespace {

constexpr std::string_view kHelloPayload{"{}"};
// Keep each feed below the codec's frame-count ceiling even when a worker emits many tiny
// progress frames in one write.
constexpr std::size_t kDecoderChunkBytes = 4U << 10U;

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError protocol_failure(std::string message) {
    return {OperationErrorCode::io_error, std::move(message)};
}

} // namespace

OperationResult<std::vector<std::uint8_t>> encode_worker_request(std::string_view request_id,
                                                                 std::string_view payload_json) {
    const WorkerMessage hello{kWorkerProtocolVersion, WorkerMessageType::hello, std::string(request_id),
                              std::string(kHelloPayload)};
    const auto hello_frame = encode_worker_frame(hello);
    if (const auto* error = std::get_if<OperationError>(&hello_frame)) return *error;

    const WorkerMessage request{kWorkerProtocolVersion, WorkerMessageType::request, std::string(request_id),
                                std::string(payload_json)};
    const auto request_frame = encode_worker_frame(request);
    if (const auto* error = std::get_if<OperationError>(&request_frame)) return *error;

    const auto& hello_bytes = std::get<std::vector<std::uint8_t>>(hello_frame);
    const auto& request_bytes = std::get<std::vector<std::uint8_t>>(request_frame);
    if (request_bytes.size() > kWorkerProtocolMaximumFeedBytes - hello_bytes.size()) {
        return invalid("Worker request frames exceed the bounded process input size.");
    }
    std::vector<std::uint8_t> result;
    result.reserve(hello_bytes.size() + request_bytes.size());
    result.insert(result.end(), hello_bytes.begin(), hello_bytes.end());
    result.insert(result.end(), request_bytes.begin(), request_bytes.end());
    return result;
}

OperationResult<WorkerExchangeResponse> decode_worker_response(std::span<const std::uint8_t> bytes,
                                                               std::string_view request_id) {
    if (bytes.size() > kWorkerExchangeMaximumResponseBytes) {
        return invalid("Worker response exceeds the configured 8 MiB conversation limit.");
    }
    if (request_id.empty() || request_id.size() > kWorkerProtocolMaximumRequestIdBytes) {
        return invalid("Worker response request identifier is invalid.");
    }

    WorkerFrameDecoder decoder;
    WorkerExchangeResponse response;
    response.progress_payloads_json.reserve(16U);
    bool received_hello = false;
    bool received_terminal = false;
    for (std::size_t offset = 0U; offset < bytes.size();) {
        const auto amount = std::min(kDecoderChunkBytes, bytes.size() - offset);
        const auto decoded = decoder.feed(bytes.subspan(offset, amount));
        if (const auto* error = std::get_if<OperationError>(&decoded)) {
            return protocol_failure(error->message);
        }
        offset += amount;
        for (const auto& message : std::get<std::vector<WorkerMessage>>(decoded)) {
            if (message.request_id != request_id) {
                return protocol_failure("Worker response request identifier does not match the active request.");
            }
            if (received_terminal) {
                return protocol_failure("Worker emitted a message after its terminal response.");
            }
            if (!received_hello) {
                if (message.type != WorkerMessageType::hello) {
                    return protocol_failure("Worker response did not begin with a protocol hello.");
                }
                received_hello = true;
                continue;
            }

            switch (message.type) {
            case WorkerMessageType::progress:
                if (response.progress_payloads_json.size() >= kWorkerExchangeMaximumProgressMessages) {
                    return invalid("Worker emitted too many progress messages.");
                }
                response.progress_payloads_json.push_back(message.payload_json);
                break;
            case WorkerMessageType::result:
            case WorkerMessageType::error:
            case WorkerMessageType::cancel:
                response.terminal_type = message.type;
                response.terminal_payload_json = message.payload_json;
                received_terminal = true;
                break;
            case WorkerMessageType::hello:
            case WorkerMessageType::request:
                return protocol_failure("Worker emitted an invalid response message type.");
            }
        }
    }

    if (decoder.buffered_bytes() != 0U) {
        return protocol_failure("Worker stdout ended with an incomplete protocol frame.");
    }
    if (!received_hello) {
        return protocol_failure("Worker exited without a protocol hello.");
    }
    if (!received_terminal) {
        return protocol_failure("Worker exited without a terminal response.");
    }
    return response;
}

} // namespace nudglet::workers
