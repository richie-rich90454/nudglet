// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/local_network_drop.h"

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

enum class LocalNetworkDropHandoffReceiveStatus { completed, declined, cancelled, expired, failed };

struct LocalNetworkDropHandoffCommittedPayload {
    std::string reference_id;
    std::uint64_t byte_count{};
    std::array<std::uint8_t, 32> sha256{};
};

// This report contains payload identifiers and integrity metadata only. It never includes
// payload bytes, display names, paths, transport records, or cryptographic session material.
struct LocalNetworkDropHandoffReceiveReport {
    LocalNetworkDropHandoffReceiveStatus status{LocalNetworkDropHandoffReceiveStatus::failed};
    std::vector<LocalNetworkDropHandoffCommittedPayload> committed_payloads;
    std::optional<OperationErrorCode> failure_code;
};

// The callback runs only after the encrypted offer has been authenticated and validated. It
// must present the returned metadata as plain text and return true only after explicit receiver
// consent. False sends an authenticated rejection. The stop token is cancelled when the caller
// cancels or the earliest offer/session expiry is reached.
using LocalNetworkDropHandoffOfferDecision =
    std::function<OperationResult<bool>(const LocalDropHandoffOffer&, std::stop_token)>;

// Called once for each authenticated, receiver-approved descriptor, in offer order, and only
// after that descriptor's encrypted transfer manifest has been authenticated and matched. It
// must return a new exclusive staging sink for each call. A PrivateFileLocalDropStagingSink is
// the standard implementation for desktop file receipt.
using LocalNetworkDropHandoffSinkFactory =
    std::function<OperationResult<std::unique_ptr<LocalDropStagingSink>>(
        const LocalDropHandoffPayloadDescriptor&)>;

// Consume exactly one encrypted offer followed by its accepted payloads on an already paired
// Local Network Drop session. The receiver shows authenticated metadata before accepting any
// payload bytes, enforces descriptor order, streams each payload into a fresh sink, and sends its
// authenticated receipt only after the sink commits. This function closes the native transport
// and cancels the temporary session on every exit, including successful completion.
[[nodiscard]] LocalNetworkDropHandoffReceiveReport receive_local_network_drop_handoff(
    SecureLocalDropSession& session, NativeLocalDropRecordTransport& transport,
    LocalNetworkDropHandoffSinkFactory sink_factory,
    LocalNetworkDropHandoffOfferDecision decision,
    std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(LocalNetworkDropHandoffReceiveStatus status) noexcept;

} // namespace nudglet::diagnostics
