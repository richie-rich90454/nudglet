// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/local_network_drop.h"
#include "nudglet/operation/operation_result.h"

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

class Fl_Tabs;

namespace nudglet::diagnostics {
class CrossDeviceHandoffTransportAdapter;
}

namespace nudglet::desktop {

// A desktop supplied provider owns the native listener, one-use QR invitation and pairing
// handshake. It must authenticate both peers, require the local user's confirmation of the
// displayed six-digit safety code, and return only a live encrypted session.
class CrossDeviceHandoffInboundChannel {
public:
    virtual ~CrossDeviceHandoffInboundChannel() = default;
    [[nodiscard]] virtual diagnostics::SecureLocalDropSession& secure_session() noexcept = 0;
    [[nodiscard]] virtual diagnostics::NativeLocalDropRecordTransport& record_transport() noexcept = 0;
};

class CrossDeviceHandoffInboundProvider {
public:
    using InvitationReady = std::function<bool(std::string_view, std::chrono::system_clock::time_point)>;
    using ConfirmPeer = std::function<bool(const diagnostics::LocalDropPeerConfirmation&,
                                           std::chrono::system_clock::time_point, std::stop_token)>;

    virtual ~CrossDeviceHandoffInboundProvider() = default;
    // `invitation_ready` publishes the short-lived QR payload for local display only. The
    // provider must call `confirm_peer` after authenticating the request and before completing
    // pairing. Neither callback may log or persist the invitation or session material.
    [[nodiscard]] virtual OperationResult<std::unique_ptr<CrossDeviceHandoffInboundChannel>>
    open_channel(std::string_view numeric_interface_address,
                 InvitationReady invitation_ready, ConfirmPeer confirm_peer,
                 std::stop_token cancellation) = 0;
};

class CrossDeviceHandoffWorkspace final {
public:
    // Called only after an explicit user action. Return the current local dashboard result as
    // UTF-8 text; the workspace wraps it in a bounded JSON draft and never sends it implicitly.
    using LatestDashboardResult = std::function<std::optional<std::string>()>;
    // Returns clipboard text only when the user presses an explicit clipboard source action.
    // The workspace never polls or watches the clipboard in the background.
    using ClipboardText = std::function<std::optional<std::string>()>;
    // Provisions one inbound provider for a single receive session. The returned provider is
    // destroyed when that session ends, so one-use receiver state is never reused.
    using InboundProviderFactory = std::function<std::unique_ptr<CrossDeviceHandoffInboundProvider>()>;

    // The optional outbound adapter and inbound provider are borrowed and must outlive this
    // workspace. With no outbound adapter, sending uses the built-in direct local-network joiner
    // and the user supplies the receiver's one-use QR invitation. Receiving uses the borrowed
    // provider when supplied, otherwise the factory provisions a fresh provider per session
    // because the platform API exposes only low-level listeners and pairing primitives.
    explicit CrossDeviceHandoffWorkspace(
        Fl_Tabs& parent_tabs,
        diagnostics::CrossDeviceHandoffTransportAdapter* outbound_transport = nullptr,
        CrossDeviceHandoffInboundProvider* inbound_provider = nullptr,
        LatestDashboardResult latest_dashboard_result = {},
        ClipboardText clipboard_text = {},
        InboundProviderFactory inbound_provider_factory = {});
    ~CrossDeviceHandoffWorkspace();

    CrossDeviceHandoffWorkspace(const CrossDeviceHandoffWorkspace&) = delete;
    CrossDeviceHandoffWorkspace& operator=(const CrossDeviceHandoffWorkspace&) = delete;
    CrossDeviceHandoffWorkspace(CrossDeviceHandoffWorkspace&&) = delete;
    CrossDeviceHandoffWorkspace& operator=(CrossDeviceHandoffWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
