// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/worker_protocol.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace nudglet::workers {
namespace {

using Json = nlohmann::json;
inline constexpr std::size_t kFrameHeaderBytes = 4U;
inline constexpr std::size_t kMaximumPendingBytes = kWorkerProtocolMaximumFeedBytes;
inline constexpr std::size_t kMaximumJsonNestingDepth = 64U;

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] bool valid_request_id(std::string_view value) noexcept {
    if (value.empty() || value.size() > kWorkerProtocolMaximumRequestIdBytes) return false;
    for (const auto character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x20U || byte == 0x7FU) return false;
    }
    return true;
}

[[nodiscard]] bool has_bounded_json_nesting(std::string_view input) noexcept {
    std::size_t depth = 0U;
    bool in_string = false;
    bool escaped = false;
    for (const auto character : input) {
        if (in_string) {
            if (escaped) escaped = false;
            else if (character == '\\') escaped = true;
            else if (character == '"') in_string = false;
            continue;
        }
        if (character == '"') in_string = true;
        else if (character == '{' || character == '[') {
            if (++depth > kMaximumJsonNestingDepth) return false;
        } else if ((character == '}' || character == ']') && depth > 0U) {
            --depth;
        }
    }
    return true;
}

[[nodiscard]] OperationResult<Json> parse_json_document(std::string_view input) {
    bool duplicate_member = false;
    // One member set per open object. The parser reports object_start and its keys at
    // different depths, so a depth-indexed map cannot associate them reliably.
    std::vector<std::unordered_set<std::string>> object_members;
    const Json::parser_callback_t callback = [&duplicate_member, &object_members](int, Json::parse_event_t event,
                                                                                  Json& parsed) {
        if (event == Json::parse_event_t::object_start) {
            object_members.emplace_back();
        } else if (event == Json::parse_event_t::key) {
            if (!object_members.empty() &&
                !object_members.back().insert(parsed.get<std::string>()).second) {
                duplicate_member = true;
            }
        } else if (event == Json::parse_event_t::object_end) {
            if (!object_members.empty()) object_members.pop_back();
        }
        return true;
    };
    try {
        auto parsed = Json::parse(input.begin(), input.end(), callback, true, false);
        if (duplicate_member) return invalid("Worker JSON contains a duplicate object member.");
        return parsed;
    } catch (const Json::exception&) {
        return invalid("Worker data is not valid UTF-8 JSON.");
    }
}

[[nodiscard]] OperationResult<Json> parse_payload(std::string_view payload) {
    if (payload.empty() || payload.size() > kWorkerProtocolMaximumJsonBytes) {
        return invalid("Worker payload is empty or exceeds the 1 MiB JSON limit.");
    }
    if (!has_bounded_json_nesting(payload)) {
        return invalid("Worker payload exceeds the 64-level JSON nesting limit.");
    }
    auto parsed = parse_json_document(payload);
    if (std::holds_alternative<OperationError>(parsed)) return std::get<OperationError>(std::move(parsed));
    if (!std::get<Json>(parsed).is_object()) return invalid("Worker payload must be a JSON object.");
    return std::get<Json>(std::move(parsed));
}

[[nodiscard]] OperationResult<WorkerMessage> decode_body(std::span<const std::uint8_t> body) {
    if (body.empty() || body.size() > kWorkerProtocolMaximumJsonBytes) {
        return invalid("Worker frame body is empty or exceeds the 1 MiB limit.");
    }
    if (!has_bounded_json_nesting(std::string_view(reinterpret_cast<const char*>(body.data()), body.size()))) {
        return invalid("Worker frame exceeds the 64-level JSON nesting limit.");
    }
    try {
        const auto body_view = std::string_view(reinterpret_cast<const char*>(body.data()), body.size());
        auto parsed = parse_json_document(body_view);
        if (std::holds_alternative<OperationError>(parsed)) return std::get<OperationError>(std::move(parsed));
        const auto& value = std::get<Json>(parsed);
        if (!value.is_object() || value.size() != 4U || !value.contains("version") ||
            !value.contains("type") || !value.contains("request_id") || !value.contains("payload")) {
            return invalid("Worker frame has an unsupported envelope shape.");
        }
        const auto& version = value.at("version");
        const auto& type = value.at("type");
        const auto& request_id = value.at("request_id");
        const auto& payload = value.at("payload");
        if (!version.is_number_unsigned() || version.get<std::uint64_t>() != kWorkerProtocolVersion) {
            return invalid("Worker frame protocol version is unsupported.");
        }
        if (!type.is_string() || !request_id.is_string() || !payload.is_object()) {
            return invalid("Worker frame fields have invalid types.");
        }
        const auto parsed_type = worker_message_type_from_string(type.get_ref<const std::string&>());
        if (std::holds_alternative<OperationError>(parsed_type)) {
            return std::get<OperationError>(parsed_type);
        }
        auto id = request_id.get<std::string>();
        if (!valid_request_id(id)) return invalid("Worker frame request identifier is invalid.");
        auto canonical_payload = payload.dump(-1, ' ', false, Json::error_handler_t::strict);
        if (canonical_payload.size() > kWorkerProtocolMaximumJsonBytes) {
            return invalid("Worker frame payload exceeds the 1 MiB limit.");
        }
        return WorkerMessage{kWorkerProtocolVersion, std::get<WorkerMessageType>(parsed_type),
                             std::move(id), std::move(canonical_payload)};
    } catch (const Json::exception&) { return invalid("Worker frame is not valid UTF-8 JSON."); }
}

[[nodiscard]] std::uint32_t read_u32_be(const std::uint8_t* bytes) noexcept {
    return (static_cast<std::uint32_t>(bytes[0]) << 24U) | (static_cast<std::uint32_t>(bytes[1]) << 16U) |
           (static_cast<std::uint32_t>(bytes[2]) << 8U) | static_cast<std::uint32_t>(bytes[3]);
}

} // namespace

std::string_view to_string(WorkerMessageType type) noexcept {
    switch (type) {
    case WorkerMessageType::hello: return "hello";
    case WorkerMessageType::request: return "request";
    case WorkerMessageType::progress: return "progress";
    case WorkerMessageType::result: return "result";
    case WorkerMessageType::error: return "error";
    case WorkerMessageType::cancel: return "cancel";
    }
    return "unknown";
}

OperationResult<WorkerMessageType> worker_message_type_from_string(std::string_view value) {
    if (value == "hello") return WorkerMessageType::hello;
    if (value == "request") return WorkerMessageType::request;
    if (value == "progress") return WorkerMessageType::progress;
    if (value == "result") return WorkerMessageType::result;
    if (value == "error") return WorkerMessageType::error;
    if (value == "cancel") return WorkerMessageType::cancel;
    return invalid("Worker frame message type is unsupported.");
}

OperationResult<std::vector<std::uint8_t>> encode_worker_frame(const WorkerMessage& message) {
    if (message.protocol_version != kWorkerProtocolVersion) {
        return invalid("Worker protocol version is unsupported.");
    }
    if (!valid_request_id(message.request_id)) return invalid("Worker request identifier is invalid.");
    const auto payload = parse_payload(message.payload_json);
    if (std::holds_alternative<OperationError>(payload)) return std::get<OperationError>(payload);
    const auto type = to_string(message.type);
    if (type == "unknown") return invalid("Worker message type is unsupported.");

    std::string body;
    try {
        Json envelope{{"version", kWorkerProtocolVersion},
                      {"type", type},
                      {"request_id", message.request_id},
                      {"payload", std::get<Json>(payload)}};
        body = envelope.dump(-1, ' ', false, Json::error_handler_t::strict);
    } catch (const Json::exception&) {
        return invalid("Worker request identifier is not valid UTF-8.");
    }
    if (body.empty() || body.size() > kWorkerProtocolMaximumJsonBytes ||
        body.size() > std::numeric_limits<std::uint32_t>::max()) {
        return invalid("Worker message exceeds the 1 MiB frame limit.");
    }

    const auto body_size = static_cast<std::uint32_t>(body.size());
    std::vector<std::uint8_t> frame(kFrameHeaderBytes + body.size());
    frame[0] = static_cast<std::uint8_t>((body_size >> 24U) & 0xFFU);
    frame[1] = static_cast<std::uint8_t>((body_size >> 16U) & 0xFFU);
    frame[2] = static_cast<std::uint8_t>((body_size >> 8U) & 0xFFU);
    frame[3] = static_cast<std::uint8_t>(body_size & 0xFFU);
    std::copy(body.begin(), body.end(), frame.begin() + static_cast<std::ptrdiff_t>(kFrameHeaderBytes));
    return frame;
}

OperationResult<std::vector<WorkerMessage>> WorkerFrameDecoder::feed(std::span<const std::uint8_t> bytes) {
    if (failed_) return OperationError{OperationErrorCode::invalid_input, "Worker frame decoder is closed."};
    if (bytes.size() > kWorkerProtocolMaximumFeedBytes ||
        pending_.size() > kMaximumPendingBytes - bytes.size()) {
        failed_ = true;
        pending_.clear();
        return invalid("Worker input exceeded the decoder buffer limit.");
    }
    pending_.insert(pending_.end(), bytes.begin(), bytes.end());

    std::vector<WorkerMessage> messages;
    std::size_t consumed = 0U;
    while (pending_.size() - consumed >= kFrameHeaderBytes) {
        const auto frame_size = static_cast<std::size_t>(read_u32_be(pending_.data() + consumed));
        if (frame_size == 0U || frame_size > kWorkerProtocolMaximumJsonBytes) {
            failed_ = true;
            pending_.clear();
            return invalid("Worker frame length is invalid or exceeds the 1 MiB limit.");
        }
        if (pending_.size() - consumed - kFrameHeaderBytes < frame_size) break;
        if (messages.size() >= kWorkerProtocolMaximumFramesPerFeed) {
            failed_ = true;
            pending_.clear();
            return invalid("Worker input contains too many frames in one read.");
        }
        const auto body = std::span<const std::uint8_t>(pending_).subspan(consumed + kFrameHeaderBytes, frame_size);
        auto decoded = decode_body(body);
        if (std::holds_alternative<OperationError>(decoded)) {
            failed_ = true;
            pending_.clear();
            return std::get<OperationError>(std::move(decoded));
        }
        messages.push_back(std::get<WorkerMessage>(std::move(decoded)));
        consumed += kFrameHeaderBytes + frame_size;
    }
    if (consumed > 0U) {
        pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(consumed));
    }
    if (pending_.size() > kWorkerProtocolMaximumJsonBytes + kFrameHeaderBytes - 1U) {
        failed_ = true;
        pending_.clear();
        return invalid("Worker frame is incomplete beyond the maximum length.");
    }
    return messages;
}

void WorkerFrameDecoder::reset() noexcept {
    pending_.clear();
    failed_ = false;
}

} // namespace nudglet::workers
