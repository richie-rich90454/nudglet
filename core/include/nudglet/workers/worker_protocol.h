// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::workers {

inline constexpr std::uint16_t kWorkerProtocolVersion = 1U;
inline constexpr std::size_t kWorkerProtocolMaximumJsonBytes = 1U << 20U;
inline constexpr std::size_t kWorkerProtocolMaximumFeedBytes = 2U << 20U;
inline constexpr std::size_t kWorkerProtocolMaximumRequestIdBytes = 128U;
inline constexpr std::size_t kWorkerProtocolMaximumFramesPerFeed = 256U;

enum class WorkerMessageType { hello, request, progress, result, error, cancel };

struct WorkerMessage {
    std::uint16_t protocol_version{kWorkerProtocolVersion};
    WorkerMessageType type{WorkerMessageType::request};
    std::string request_id;
    // A UTF-8 JSON object. The codec validates and canonicalizes this value before transmission.
    std::string payload_json{"{}"};

    friend bool operator==(const WorkerMessage&, const WorkerMessage&) = default;
};

[[nodiscard]] std::string_view to_string(WorkerMessageType type) noexcept;
[[nodiscard]] OperationResult<WorkerMessageType> worker_message_type_from_string(std::string_view value);

// Encodes one JSON envelope behind a 4-byte unsigned big-endian body length. Payloads are JSON
// objects and are limited to 1 MiB before framing.
[[nodiscard]] OperationResult<std::vector<std::uint8_t>> encode_worker_frame(const WorkerMessage& message);

// Incrementally decodes a stream containing partial or concatenated frames. A malformed frame
// permanently closes this decoder instance; callers must discard it and the associated worker.
class WorkerFrameDecoder {
  public:
    [[nodiscard]] OperationResult<std::vector<WorkerMessage>> feed(std::span<const std::uint8_t> bytes);
    [[nodiscard]] bool failed() const noexcept { return failed_; }
    [[nodiscard]] std::size_t buffered_bytes() const noexcept { return pending_.size(); }
    void reset() noexcept;

  private:
    std::vector<std::uint8_t> pending_;
    bool failed_{};
};

} // namespace nudglet::workers
