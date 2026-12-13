// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "cross_device_handoff_workspace.h"
#include "nudglet/platform/local_drop_transport.h"

#include <memory>

namespace nudglet::desktop {

// Implements the inbound one-use QR invitation and authenticated, two-sided pairing handshake
// over the native direct local-network transport. The provider never persists or logs invitation
// or pairing records.
class NativeCrossDeviceHandoffInboundProvider final : public CrossDeviceHandoffInboundProvider {
public:
    explicit NativeCrossDeviceHandoffInboundProvider(
        diagnostics::NativeLocalDropTransportFactory& transport_factory) noexcept;
    explicit NativeCrossDeviceHandoffInboundProvider(
        std::unique_ptr<diagnostics::NativeLocalDropTransportFactory> transport_factory) noexcept;

    [[nodiscard]] OperationResult<std::unique_ptr<CrossDeviceHandoffInboundChannel>>
    open_channel(std::string_view numeric_interface_address,
                 InvitationReady invitation_ready, ConfirmPeer confirm_peer,
                 std::stop_token cancellation) override;

private:
    std::unique_ptr<diagnostics::NativeLocalDropTransportFactory> owned_transport_factory_;
    diagnostics::NativeLocalDropTransportFactory* transport_factory_{};
};

// Returns an app-owned provider backed by the platform's native direct local-network transport,
// or null when the current build has no such transport.
[[nodiscard]] std::unique_ptr<CrossDeviceHandoffInboundProvider>
make_native_cross_device_handoff_inbound_provider();

} // namespace nudglet::desktop
