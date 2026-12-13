// SPDX-License-Identifier: GPL-3.0-only
#include "cross_device_handoff_inbound_provider.h"

#include "nudglet/diagnostics/cross_device_handoff.h"
#include "nudglet/diagnostics/local_network_drop.h"

#include <chrono>
#include <condition_variable>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <variant>

namespace nudglet::desktop {
namespace {

using namespace std::chrono_literals;
using diagnostics::LocalDropBytes;
using diagnostics::LocalDropHostPairing;
using diagnostics::LocalDropPeerConfirmation;
using diagnostics::NativeLocalDropListener;
using diagnostics::NativeLocalDropRecordTransport;
using diagnostics::SecureLocalDropSession;

constexpr auto kInvitationLifetime = 2min;
constexpr std::string_view kDeviceName = "Nudglet Desktop";

[[nodiscard]] OperationError provider_error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

class DeadlineCancellation final {
public:
    DeadlineCancellation(std::stop_token parent, std::chrono::system_clock::time_point deadline)
        : parent_callback_(parent, std::function<void()>([this] { source_.request_stop(); })),
          timer_([this, deadline](std::stop_token timer_token) {
              std::mutex mutex;
              std::condition_variable_any condition;
              std::unique_lock lock(mutex);
              condition.wait_until(lock, timer_token, deadline, [] { return false; });
              if (!timer_token.stop_requested()) source_.request_stop();
          }) {}

    ~DeadlineCancellation() { timer_.request_stop(); }
    DeadlineCancellation(const DeadlineCancellation&) = delete;
    DeadlineCancellation& operator=(const DeadlineCancellation&) = delete;

    [[nodiscard]] std::stop_token token() const noexcept { return source_.get_token(); }

private:
    std::stop_source source_;
    std::stop_callback<std::function<void()>> parent_callback_;
    std::jthread timer_;
};

class ListenerGuard final {
public:
    explicit ListenerGuard(std::unique_ptr<NativeLocalDropListener> listener) noexcept
        : listener_(std::move(listener)) {}
    ~ListenerGuard() { if (listener_) listener_->close(); }
    ListenerGuard(const ListenerGuard&) = delete;
    ListenerGuard& operator=(const ListenerGuard&) = delete;
    [[nodiscard]] NativeLocalDropListener* get() const noexcept { return listener_.get(); }
    void close() noexcept { if (listener_) listener_->close(); }

private:
    std::unique_ptr<NativeLocalDropListener> listener_;
};

class TransportGuard final {
public:
    explicit TransportGuard(std::unique_ptr<NativeLocalDropRecordTransport> transport) noexcept
        : transport_(std::move(transport)) {}
    ~TransportGuard() { if (transport_) transport_->close(); }
    TransportGuard(const TransportGuard&) = delete;
    TransportGuard& operator=(const TransportGuard&) = delete;
    [[nodiscard]] NativeLocalDropRecordTransport* get() const noexcept { return transport_.get(); }
    [[nodiscard]] std::unique_ptr<NativeLocalDropRecordTransport> release() noexcept {
        return std::move(transport_);
    }

private:
    std::unique_ptr<NativeLocalDropRecordTransport> transport_;
};

class PairedInboundChannel final : public CrossDeviceHandoffInboundChannel {
public:
    PairedInboundChannel(std::unique_ptr<SecureLocalDropSession> session,
                         std::unique_ptr<NativeLocalDropRecordTransport> transport) noexcept
        : session_(std::move(session)), transport_(std::move(transport)) {}

    ~PairedInboundChannel() override {
        if (session_) session_->cancel();
        if (transport_) transport_->close();
    }

    SecureLocalDropSession& secure_session() noexcept override { return *session_; }
    NativeLocalDropRecordTransport& record_transport() noexcept override { return *transport_; }

private:
    std::unique_ptr<SecureLocalDropSession> session_;
    std::unique_ptr<NativeLocalDropRecordTransport> transport_;
};

[[nodiscard]] bool send_pairing_record(NativeLocalDropRecordTransport& transport,
                                       std::span<const std::uint8_t> record,
                                       std::stop_token cancellation) {
    if (record.empty() || record.size() > diagnostics::kLocalDropMaximumPairingRecordBytes ||
        cancellation.stop_requested()) {
        return false;
    }
    auto sent = transport.send_record(record, cancellation);
    return std::holds_alternative<std::size_t>(sent) &&
           std::get<std::size_t>(sent) == record.size() && !cancellation.stop_requested();
}

[[nodiscard]] OperationError transport_failure(std::stop_token cancellation, std::string context) {
    return provider_error(cancellation.stop_requested() ? OperationErrorCode::cancelled : OperationErrorCode::io_error,
                          std::move(context));
}

} // namespace

NativeCrossDeviceHandoffInboundProvider::NativeCrossDeviceHandoffInboundProvider(
    diagnostics::NativeLocalDropTransportFactory& transport_factory) noexcept
    : transport_factory_(&transport_factory) {}

NativeCrossDeviceHandoffInboundProvider::NativeCrossDeviceHandoffInboundProvider(
    std::unique_ptr<diagnostics::NativeLocalDropTransportFactory> transport_factory) noexcept
    : owned_transport_factory_(std::move(transport_factory)), transport_factory_(owned_transport_factory_.get()) {}

OperationResult<std::unique_ptr<CrossDeviceHandoffInboundChannel>>
NativeCrossDeviceHandoffInboundProvider::open_channel(
    std::string_view numeric_interface_address, InvitationReady invitation_ready,
    ConfirmPeer confirm_peer, std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return provider_error(OperationErrorCode::cancelled, "The receive invitation was cancelled.");
    }
    if (numeric_interface_address.empty() ||
        numeric_interface_address.size() > diagnostics::kLocalDropMaximumEndpointBytes ||
        !invitation_ready || !confirm_peer || transport_factory_ == nullptr) {
        return provider_error(OperationErrorCode::invalid_input,
                              "The receive interface or pairing callbacks are unavailable.");
    }

    const auto created_at = std::chrono::system_clock::now();
    const auto invitation_deadline = created_at + kInvitationLifetime;
    DeadlineCancellation deadline(cancellation, invitation_deadline);
    const auto token = deadline.token();
    if (token.stop_requested()) {
        return provider_error(OperationErrorCode::cancelled, "The receive invitation was cancelled.");
    }

    try {
        auto listening = transport_factory_->listen(numeric_interface_address, 0U, invitation_deadline, token);
        if (const auto* failure = std::get_if<OperationError>(&listening)) return *failure;
        ListenerGuard listener(std::get<std::unique_ptr<NativeLocalDropListener>>(std::move(listening)));
        if (listener.get() == nullptr || listener.get()->bound_port() == 0U) {
            return provider_error(OperationErrorCode::io_error,
                                  "The selected local interface could not open a receive invitation.");
        }

        auto pairing_result = LocalDropHostPairing::create(
            std::string(kDeviceName), std::string(numeric_interface_address), listener.get()->bound_port(),
            kInvitationLifetime, created_at);
        if (const auto* failure = std::get_if<OperationError>(&pairing_result)) return *failure;
        auto pairing = std::get<std::unique_ptr<LocalDropHostPairing>>(std::move(pairing_result));
        bool invitation_displayed = false;
        try {
            invitation_displayed = invitation_ready(pairing->qr_payload(), pairing->expires_at());
        } catch (...) {
            invitation_displayed = false;
        }
        if (!invitation_displayed) {
            pairing->cancel();
            return provider_error(OperationErrorCode::internal_error,
                                  "The receive invitation could not be displayed safely.");
        }

        auto accepted = listener.get()->accept(token);
        listener.close();
        if (const auto* failure = std::get_if<OperationError>(&accepted)) {
            pairing->cancel();
            return *failure;
        }
        TransportGuard transport(std::get<std::unique_ptr<NativeLocalDropRecordTransport>>(std::move(accepted)));
        if (transport.get() == nullptr) {
            pairing->cancel();
            return provider_error(OperationErrorCode::io_error,
                                  "The inbound local connection could not be established.");
        }

        auto request = transport.get()->receive_record(diagnostics::kLocalDropMaximumPairingRecordBytes, token);
        if (const auto* failure = std::get_if<OperationError>(&request)) {
            pairing->cancel();
            return *failure;
        }
        auto peer_result = pairing->receive_request(std::get<LocalDropBytes>(request));
        if (const auto* failure = std::get_if<OperationError>(&peer_result)) {
            pairing->cancel();
            return *failure;
        }
        const auto peer = std::get<LocalDropPeerConfirmation>(std::move(peer_result));

        bool accepted_peer = false;
        try {
            accepted_peer = confirm_peer(peer, pairing->expires_at(), token);
        } catch (...) {
            accepted_peer = false;
        }
        if (token.stop_requested()) {
            pairing->cancel();
            return provider_error(OperationErrorCode::cancelled,
                                  "Pairing was cancelled or the invitation expired.");
        }
        auto approval = pairing->confirm_peer(peer.confirmation_code, accepted_peer);
        if (const auto* failure = std::get_if<OperationError>(&approval)) {
            pairing->cancel();
            return *failure;
        }
        if (!send_pairing_record(*transport.get(), std::get<LocalDropBytes>(approval), token)) {
            pairing->cancel();
            return transport_failure(token, "The authenticated pairing decision could not be delivered.");
        }
        if (!accepted_peer) {
            pairing->cancel();
            return provider_error(OperationErrorCode::cancelled,
                                  "The authenticated peer was declined. No content was accepted.");
        }

        auto commit = transport.get()->receive_record(diagnostics::kLocalDropMaximumPairingRecordBytes, token);
        if (const auto* failure = std::get_if<OperationError>(&commit)) {
            pairing->cancel();
            return *failure;
        }
        auto acknowledgement = pairing->receive_commit(std::get<LocalDropBytes>(commit));
        if (const auto* failure = std::get_if<OperationError>(&acknowledgement)) {
            pairing->cancel();
            return *failure;
        }
        if (!send_pairing_record(*transport.get(), std::get<LocalDropBytes>(acknowledgement), token)) {
            pairing->cancel();
            return transport_failure(token, "The pairing acknowledgement could not be delivered.");
        }
        auto session_result = pairing->acknowledgement_sent();
        if (const auto* failure = std::get_if<OperationError>(&session_result)) return *failure;
        auto session = std::get<std::unique_ptr<SecureLocalDropSession>>(std::move(session_result));
        if (!session || !session->active() || !session->is_host() ||
            !session->paired_peer_verified() || !session->peer_explicitly_confirmed() ||
            !session->encrypted_transport() || token.stop_requested()) {
            if (session) session->cancel();
            return provider_error(token.stop_requested() ? OperationErrorCode::cancelled :
                                                          OperationErrorCode::permission_denied,
                                  "The pairing did not establish a confirmed encrypted receive session.");
        }

        return std::unique_ptr<CrossDeviceHandoffInboundChannel>(
            new PairedInboundChannel(std::move(session), transport.release()));
    } catch (const std::exception&) {
        return provider_error(OperationErrorCode::internal_error,
                              "The inbound pairing could not complete safely.");
    } catch (...) {
        return provider_error(OperationErrorCode::internal_error,
                              "The inbound pairing could not complete safely.");
    }
}

std::unique_ptr<CrossDeviceHandoffInboundProvider>
make_native_cross_device_handoff_inbound_provider() {
    auto factory = nudglet::platform::make_native_local_drop_transport_factory();
    if (!factory) return {};
    return std::make_unique<NativeCrossDeviceHandoffInboundProvider>(std::move(factory));
}

} // namespace nudglet::desktop
