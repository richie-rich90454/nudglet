// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/worker_protocol.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::workers::WorkerFrameDecoder;
using nudglet::workers::WorkerMessage;
using nudglet::workers::WorkerMessageType;

std::vector<std::uint8_t> raw_frame(std::string_view body) {
    const auto size = static_cast<std::uint32_t>(body.size());
    std::vector<std::uint8_t> bytes{
        static_cast<std::uint8_t>((size >> 24U) & 0xFFU),
        static_cast<std::uint8_t>((size >> 16U) & 0xFFU),
        static_cast<std::uint8_t>((size >> 8U) & 0xFFU),
        static_cast<std::uint8_t>(size & 0xFFU)};
    bytes.insert(bytes.end(), body.begin(), body.end());
    return bytes;
}

template <typename T>
void require_invalid(const nudglet::OperationResult<T>& result) {
    const auto* error = std::get_if<OperationError>(&result);
    REQUIRE(error != nullptr);
    CHECK(error->code == OperationErrorCode::invalid_input);
}

} // namespace

TEST_CASE("worker protocol encodes versioned length-prefixed structured messages") {
    const WorkerMessage expected{1U, WorkerMessageType::progress, "job-42", "{\"completed\":2,\"total\":5}"};
    auto encoded = nudglet::workers::encode_worker_frame(expected);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(encoded));
    const auto& frame = std::get<std::vector<std::uint8_t>>(encoded);
    REQUIRE(frame.size() > 4U);
    const auto body_length = (static_cast<std::size_t>(frame[0]) << 24U) |
                             (static_cast<std::size_t>(frame[1]) << 16U) |
                             (static_cast<std::size_t>(frame[2]) << 8U) |
                             static_cast<std::size_t>(frame[3]);
    CHECK(body_length == frame.size() - 4U);

    WorkerFrameDecoder decoder;
    auto decoded = decoder.feed(frame);
    REQUIRE(std::holds_alternative<std::vector<WorkerMessage>>(decoded));
    const auto& messages = std::get<std::vector<WorkerMessage>>(decoded);
    REQUIRE(messages.size() == 1U);
    CHECK(messages[0].protocol_version == 1U);
    CHECK(messages[0].type == WorkerMessageType::progress);
    CHECK(messages[0].request_id == "job-42");
    CHECK(messages[0].payload_json == expected.payload_json);
    CHECK(decoder.buffered_bytes() == 0U);
}

TEST_CASE("worker protocol incrementally receives fragmented and concatenated frames") {
    const auto first = nudglet::workers::encode_worker_frame(
        WorkerMessage{1U, WorkerMessageType::hello, "session", "{\"worker\":\"image\"}"});
    const auto second = nudglet::workers::encode_worker_frame(
        WorkerMessage{1U, WorkerMessageType::result, "session", "{\"ok\":true}"});
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(first));
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(second));

    auto combined = std::get<std::vector<std::uint8_t>>(first);
    const auto& second_frame = std::get<std::vector<std::uint8_t>>(second);
    combined.insert(combined.end(), second_frame.begin(), second_frame.end());
    WorkerFrameDecoder decoder;
    std::vector<WorkerMessage> received;
    for (const auto byte : combined) {
        const std::array<std::uint8_t, 1U> fragment{byte};
        auto decoded = decoder.feed(fragment);
        REQUIRE(std::holds_alternative<std::vector<WorkerMessage>>(decoded));
        const auto& chunk = std::get<std::vector<WorkerMessage>>(decoded);
        received.insert(received.end(), chunk.begin(), chunk.end());
    }
    REQUIRE(received.size() == 2U);
    CHECK(received[0].type == WorkerMessageType::hello);
    CHECK(received[0].payload_json == "{\"worker\":\"image\"}");
    CHECK(received[1].type == WorkerMessageType::result);
    CHECK(received[1].payload_json == "{\"ok\":true}");
}

TEST_CASE("worker protocol rejects invalid envelopes and closes a corrupt stream") {
    WorkerMessage wrong_version{2U, WorkerMessageType::request, "job", "{}"};
    require_invalid(nudglet::workers::encode_worker_frame(wrong_version));
    WorkerMessage invalid_id{1U, WorkerMessageType::request, "bad\nid", "{}"};
    require_invalid(nudglet::workers::encode_worker_frame(invalid_id));
    WorkerMessage invalid_utf8_id{1U, WorkerMessageType::request, std::string{"\xC3\x28", 2U}, "{}"};
    require_invalid(nudglet::workers::encode_worker_frame(invalid_utf8_id));
    WorkerMessage invalid_payload{1U, WorkerMessageType::request, "job", "[]"};
    require_invalid(nudglet::workers::encode_worker_frame(invalid_payload));
    WorkerMessage duplicate_payload{1U, WorkerMessageType::request, "job", "{\"x\":1,\"x\":2}"};
    require_invalid(nudglet::workers::encode_worker_frame(duplicate_payload));

    WorkerFrameDecoder decoder;
    auto bad_version = raw_frame("{\"version\":2,\"type\":\"request\",\"request_id\":\"job\",\"payload\":{}}");
    require_invalid(decoder.feed(bad_version));
    CHECK(decoder.failed());
    require_invalid(decoder.feed({}));

    WorkerFrameDecoder duplicate_decoder;
    auto duplicate_envelope = raw_frame(
        "{\"version\":1,\"type\":\"request\",\"request_id\":\"job\",\"payload\":{},\"payload\":{}}");
    require_invalid(duplicate_decoder.feed(duplicate_envelope));
    CHECK(duplicate_decoder.failed());
}

TEST_CASE("worker protocol bounds frame sizes, JSON nesting, and buffered data") {
    WorkerFrameDecoder decoder;
    const auto oversized_length = static_cast<std::uint32_t>(nudglet::workers::kWorkerProtocolMaximumJsonBytes + 1U);
    const std::array<std::uint8_t, 4U> oversized_header{
        static_cast<std::uint8_t>((oversized_length >> 24U) & 0xFFU),
        static_cast<std::uint8_t>((oversized_length >> 16U) & 0xFFU),
        static_cast<std::uint8_t>((oversized_length >> 8U) & 0xFFU),
        static_cast<std::uint8_t>(oversized_length & 0xFFU)};
    require_invalid(decoder.feed(oversized_header));
    CHECK(decoder.failed());

    std::string nested(65U, '[');
    nested.append(65U, ']');
    WorkerMessage too_deep{1U, WorkerMessageType::request, "job", "{\"value\":" + nested + "}"};
    require_invalid(nudglet::workers::encode_worker_frame(too_deep));

    WorkerFrameDecoder buffer_limited;
    std::vector<std::uint8_t> excessive(nudglet::workers::kWorkerProtocolMaximumFeedBytes + 1U, 0U);
    require_invalid(buffer_limited.feed(excessive));
    CHECK(buffer_limited.failed());
}

