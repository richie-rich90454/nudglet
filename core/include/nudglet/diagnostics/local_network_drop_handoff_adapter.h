// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/cross_device_handoff.h"
#include "nudglet/diagnostics/local_network_drop.h"

#include <memory>

namespace nudglet::diagnostics {

// A channel provider owns the platform pairing/listener lifecycle and returns one already
// authenticated #91 session plus its native record transport. The peer receive loop routes the
// first encrypted handoff_offer to LocalDropHandoffOfferReceiver, displays the returned metadata,
// and sends decide(true/false); after acceptance, it routes transfer records through
// LocalDropTransferReceiver and sends completion_receipt() only after the private sink commits.
// Configure transport deadlines to the earlier of the #92 offer expiry and #91 session expiry.
class LocalDropHandoffChannel {
  public:
    virtual ~LocalDropHandoffChannel() = default;
    [[nodiscard]] virtual SecureLocalDropSession& secure_session() noexcept = 0;
    [[nodiscard]] virtual NativeLocalDropRecordTransport& record_transport() noexcept = 0;
};

class LocalDropHandoffChannelProvider {
  public:
    virtual ~LocalDropHandoffChannelProvider() = default;
    // Establish pairing with QR plus two-sided SAS confirmation and return a live, unexpired
    // channel. This call must not send payload metadata; the adapter sends only the selected offer.
    // The host peer loop must remain active to collect the explicit content decision and transfer.
    [[nodiscard]] virtual OperationResult<std::unique_ptr<LocalDropHandoffChannel>>
    open_paired_channel(const CrossDeviceHandoffManifest& selected_manifest,
                        const CrossDeviceHandoffSelection& selection,
                        std::stop_token cancellation) = 0;
};

// Maps #92 selected descriptors onto the encrypted #91 offer, manifest, chunks, and committed
// receiver receipt protocol. Selection consent is authenticated over the paired session before
// any payload record is emitted.
class LocalNetworkDropHandoffAdapter final : public CrossDeviceHandoffTransportAdapter {
  public:
    explicit LocalNetworkDropHandoffAdapter(LocalDropHandoffChannelProvider& provider) noexcept;

    [[nodiscard]] OperationResult<std::unique_ptr<CrossDeviceHandoffSession>>
    open_session(const CrossDeviceHandoffManifest& manifest, const CrossDeviceHandoffSelection& selection,
                 std::stop_token cancellation) override;

  private:
    LocalDropHandoffChannelProvider* provider_{};
};

} // namespace nudglet::diagnostics
