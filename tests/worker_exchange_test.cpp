// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/worker_exchange.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::workers::WorkerExchangeResponse;
using nudglet::workers::WorkerMessage;
using nudglet::workers::WorkerMessageType;
using nudglet::workers::decode_worker_response;
using nudglet::workers::encode_worker_frame;
using nudglet::workers::encode_worker_request;

std::vector<std::uint8_t> append_frame(std::vector<std::uint8_t> output, WorkerMessageType type,
                                      std::string payload = "{}", std::string request_id = "request-1") {
    const auto encoded = encode_worker_frame(
        WorkerMessage{1U, type, std::move(request_id), std::move(payload)});
    const auto* frame = std::get_if<std::vector<std::uint8_t>>(&encoded);
    if (frame == nullptr) throw std::runtime_error("The worker exchange test fixture frame could not be encoded.");
    output.insert(output.end(), frame->begin(), frame->end());
    return output;
}

const OperationError& error_of(const OperationResult<WorkerExchangeResponse>& result) {
    return std::get<OperationError>(result);
}

} // namespace

TEST_CASE("Worker exchange encodes a hello and one bounded request with a shared ID") {
    const auto result = encode_worker_request("request-1", "{\"operation\":\"inspect\"}");
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(result));

    const auto& bytes = std::get<std::vector<std::uint8_t>>(result);
    nudglet::workers::WorkerFrameDecoder decoder;
    const auto messages = decoder.feed(bytes);
    REQUIRE(std::holds_alternative<std::vector<WorkerMessage>>(messages));
    const auto& decoded = std::get<std::vector<WorkerMessage>>(messages);
    REQUIRE(decoded.size() == 2U);
    CHECK(decoded[0].type == WorkerMessageType::hello);
    CHECK(decoded[1].type == WorkerMessageType::request);
    CHECK(decoded[0].request_id == "request-1");
    CHECK(decoded[1].request_id == "request-1");
    CHECK(decoded[1].payload_json == "{\"operation\":\"inspect\"}");
}

TEST_CASE("Worker exchange accepts bounded progress and one matching result") {
    std::vector<std::uint8_t> bytes;
    bytes = append_frame(std::move(bytes), WorkerMessageType::hello);
    bytes = append_frame(std::move(bytes), WorkerMessageType::progress, "{\"percent\":25}");
    bytes = append_frame(std::move(bytes), WorkerMessageType::result, "{\"count\":4}");

    const auto result = decode_worker_response(bytes, "request-1");
    REQUIRE(std::holds_alternative<WorkerExchangeResponse>(result));
    const auto& response = std::get<WorkerExchangeResponse>(result);
    CHECK(response.terminal_type == WorkerMessageType::result);
    CHECK(response.terminal_payload_json == "{\"count\":4}");
    REQUIRE(response.progress_payloads_json.size() == 1U);
    CHECK(response.progress_payloads_json.front() == "{\"percent\":25}");
}

TEST_CASE("Worker exchange rejects missing hello, wrong ID, missing terminal, and trailing frames") {
    std::vector<std::uint8_t> without_hello;
    without_hello = append_frame(std::move(without_hello), WorkerMessageType::result);
    const auto missing_hello = decode_worker_response(without_hello, "request-1");
    REQUIRE(std::holds_alternative<OperationError>(missing_hello));
    CHECK(error_of(missing_hello).code == OperationErrorCode::io_error);

    std::vector<std::uint8_t> wrong_id;
    wrong_id = append_frame(std::move(wrong_id), WorkerMessageType::hello);
    wrong_id = append_frame(std::move(wrong_id), WorkerMessageType::result, "{}", "other-request");
    const auto mismatched = decode_worker_response(wrong_id, "request-1");
    REQUIRE(std::holds_alternative<OperationError>(mismatched));
    CHECK(error_of(mismatched).code == OperationErrorCode::io_error);

    std::vector<std::uint8_t> no_terminal;
    no_terminal = append_frame(std::move(no_terminal), WorkerMessageType::hello);
    no_terminal = append_frame(std::move(no_terminal), WorkerMessageType::progress);
    const auto incomplete = decode_worker_response(no_terminal, "request-1");
    REQUIRE(std::holds_alternative<OperationError>(incomplete));
    CHECK(error_of(incomplete).code == OperationErrorCode::io_error);

    std::vector<std::uint8_t> trailing;
    trailing = append_frame(std::move(trailing), WorkerMessageType::hello);
    trailing = append_frame(std::move(trailing), WorkerMessageType::result);
    trailing = append_frame(std::move(trailing), WorkerMessageType::progress);
    const auto after_terminal = decode_worker_response(trailing, "request-1");
    REQUIRE(std::holds_alternative<OperationError>(after_terminal));
    CHECK(error_of(after_terminal).code == OperationErrorCode::io_error);
}

TEST_CASE("Worker exchange rejects truncated frames, excessive bytes, and unsupported response types") {
    std::vector<std::uint8_t> truncated;
    truncated = append_frame(std::move(truncated), WorkerMessageType::hello);
    truncated = append_frame(std::move(truncated), WorkerMessageType::result);
    truncated.pop_back();
    const auto incomplete = decode_worker_response(truncated, "request-1");
    REQUIRE(std::holds_alternative<OperationError>(incomplete));
    CHECK(error_of(incomplete).code == OperationErrorCode::io_error);

    const auto excessive = decode_worker_response(
        std::vector<std::uint8_t>(nudglet::workers::kWorkerExchangeMaximumResponseBytes + 1U), "request-1");
    REQUIRE(std::holds_alternative<OperationError>(excessive));
    CHECK(error_of(excessive).code == OperationErrorCode::invalid_input);

    std::vector<std::uint8_t> invalid_order;
    invalid_order = append_frame(std::move(invalid_order), WorkerMessageType::hello);
    invalid_order = append_frame(std::move(invalid_order), WorkerMessageType::request);
    const auto request_from_worker = decode_worker_response(invalid_order, "request-1");
    REQUIRE(std::holds_alternative<OperationError>(request_from_worker));
    CHECK(error_of(request_from_worker).code == OperationErrorCode::io_error);
}

