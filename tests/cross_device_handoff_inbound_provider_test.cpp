// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/cross_device_handoff_inbound_provider.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace std::chrono_literals;
using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::LocalDropBytes;
using nudglet::diagnostics::LocalDropHandoffOffer;
using nudglet::diagnostics::LocalDropHandoffOfferReceiver;
using nudglet::diagnostics::LocalDropHandoffOfferSender;
using nudglet::diagnostics::LocalDropHostPairing;
using nudglet::diagnostics::LocalDropJoinPairing;
using nudglet::diagnostics::LocalDropManifest;
using nudglet::diagnostics::LocalDropPeerConfirmation;
using nudglet::diagnostics::LocalDropHandoffPayloadDescriptor;
using nudglet::diagnostics::LocalDropHandoffPrivacy;
using nudglet::diagnostics::NativeLocalDropListener;
using nudglet::diagnostics::NativeLocalDropRecordTransport;
using nudglet::diagnostics::NativeLocalDropTransportFactory;
using nudglet::diagnostics::SecureLocalDropSession;
using nudglet::desktop::CrossDeviceHandoffInboundChannel;
using nudglet::desktop::NativeCrossDeviceHandoffInboundProvider;

[[nodiscard]] OperationError fake_error(std::string message) {
    return {OperationErrorCode::io_error, std::move(message)};
}

struct PairingState {
    std::unique_ptr<LocalDropJoinPairing> join_pairing;
    std::unique_ptr<SecureLocalDropSession> join_session;
    std::vector<std::uint8_t> commit_record;
    std::vector<LocalDropBytes> application_records;
    std::string listened_address;
    std::string join_setup_error;
    std::string transport_error;
    std::size_t listen_calls{};
    std::size_t accept_calls{};
    std::size_t receive_calls{};
    std::size_t send_calls{};
    bool listener_closed{};
    bool transport_closed{};
    bool decline_record_authenticated{};
    bool host_peer_code_matched{};
    bool joiner_session_active{};
};

class PairingTransport final : public NativeLocalDropRecordTransport {
public:
    explicit PairingTransport(std::shared_ptr<PairingState> state) : state_(std::move(state)) {}

    OperationResult<std::size_t> send_record(std::span<const std::uint8_t> record,
                                             std::stop_token cancellation) override {
        if (closed_ || cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "The in-memory peer was cancelled."};
        ++state_->send_calls;

        if (state_->send_calls == 1U) {
            if (!state_->join_pairing)
                return fake_error("The in-memory joiner was not initialized from the displayed invitation.");
            const auto approval = state_->join_pairing->receive_approval(record);
            if (std::holds_alternative<OperationError>(approval)) {
                const auto& error = std::get<OperationError>(approval);
                state_->decline_record_authenticated =
                    error.message.find("declined pairing") != std::string::npos;
                if (state_->decline_record_authenticated) return record.size();
                state_->transport_error = error.message;
                return error;
            }

            const auto& host = std::get<LocalDropPeerConfirmation>(approval);
            if (host.device_name != "Nudglet Desktop" ||
                host.confirmation_code != state_->join_pairing->confirmation_code()) {
                state_->transport_error = "The joiner authenticated an unexpected host identity or safety code.";
                return fake_error(state_->transport_error);
            }
            const auto commit = state_->join_pairing->confirm_peer(host.confirmation_code, true);
            if (const auto* error = std::get_if<OperationError>(&commit)) {
                state_->transport_error = error->message;
                return *error;
            }
            if (!std::get<bool>(state_->join_pairing->mark_commit_sent())) {
                state_->transport_error = "The in-memory joiner could not mark its commit as sent.";
                return fake_error(state_->transport_error);
            }
            state_->commit_record = std::get<LocalDropBytes>(std::move(commit));
            return record.size();
        }

        if (state_->send_calls == 2U) {
            if (!state_->join_pairing)
                return fake_error("The joiner pairing state disappeared before acknowledgement.");
            auto joined = state_->join_pairing->receive_acknowledgement(record);
            if (const auto* error = std::get_if<OperationError>(&joined)) {
                state_->transport_error = error->message;
                return *error;
            }
            state_->join_session = std::get<std::unique_ptr<SecureLocalDropSession>>(std::move(joined));
            state_->joiner_session_active = state_->join_session && state_->join_session->active() &&
                !state_->join_session->is_host() && state_->join_session->paired_peer_verified() &&
                state_->join_session->peer_explicitly_confirmed() && state_->join_session->encrypted_transport();
            return record.size();
        }

        state_->application_records.emplace_back(record.begin(), record.end());
        return record.size();
    }

    OperationResult<LocalDropBytes> receive_record(std::size_t maximum_record_bytes,
                                                    std::stop_token cancellation) override {
        if (closed_ || cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "The in-memory peer was cancelled."};
        ++state_->receive_calls;
        LocalDropBytes record;
        if (state_->receive_calls == 1U) {
            if (!state_->join_pairing) return fake_error("No authenticated join request is available.");
            const auto request = state_->join_pairing->request_record();
            record.assign(request.begin(), request.end());
        } else if (state_->receive_calls == 2U) {
            record = state_->commit_record;
        } else {
            return fake_error("No additional in-memory pairing record is available.");
        }
        if (record.empty() || record.size() > maximum_record_bytes)
            return fake_error("The in-memory pairing record violated the provider's requested bound.");
        return record;
    }

    void close() noexcept override {
        if (!closed_) state_->transport_closed = true;
        closed_ = true;
    }

private:
    std::shared_ptr<PairingState> state_;
    bool closed_{};
};

class PairingListener final : public NativeLocalDropListener {
public:
    explicit PairingListener(std::shared_ptr<PairingState> state) : state_(std::move(state)) {}

    std::uint16_t bound_port() const noexcept override { return 49123U; }

    OperationResult<std::unique_ptr<NativeLocalDropRecordTransport>> accept(
        std::stop_token cancellation) override {
        ++state_->accept_calls;
        if (closed_ || cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "The in-memory listener was cancelled."};
        return std::unique_ptr<NativeLocalDropRecordTransport>(new PairingTransport(state_));
    }

    void close() noexcept override {
        if (!closed_) state_->listener_closed = true;
        closed_ = true;
    }

private:
    std::shared_ptr<PairingState> state_;
    bool closed_{};
};

class PairingFactory final : public NativeLocalDropTransportFactory {
public:
    explicit PairingFactory(std::shared_ptr<PairingState> state) : state_(std::move(state)) {}

    OperationResult<std::unique_ptr<NativeLocalDropListener>> listen(
        std::string_view numeric_address, std::uint16_t requested_port,
        std::chrono::system_clock::time_point, std::stop_token cancellation) override {
        ++state_->listen_calls;
        state_->listened_address.assign(numeric_address);
        if (cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "The in-memory listener was cancelled."};
        if (requested_port != 0U) return fake_error("The provider did not request an ephemeral listener port.");
        return std::unique_ptr<NativeLocalDropListener>(new PairingListener(state_));
    }

    OperationResult<std::unique_ptr<NativeLocalDropRecordTransport>> connect(
        std::string_view, std::uint16_t, std::chrono::system_clock::time_point,
        std::stop_token) override {
        return OperationError{OperationErrorCode::unsupported, "The in-memory host does not connect outbound."};
    }

private:
    std::shared_ptr<PairingState> state_;
};

[[nodiscard]] std::shared_ptr<PairingState> make_state() {
    return std::make_shared<PairingState>();
}

[[nodiscard]] std::unique_ptr<LocalDropJoinPairing> join_from_invitation(
    std::string_view invitation, std::string& error_message) {
    auto result = LocalDropJoinPairing::begin(invitation, "Laptop");
    if (const auto* error = std::get_if<OperationError>(&result)) {
        error_message = error->message;
        return {};
    }
    return std::get<std::unique_ptr<LocalDropJoinPairing>>(std::move(result));
}

TEST_CASE("cross-device inbound provider rejects invalid input before opening a listener") {
    auto state = make_state();
    PairingFactory factory(state);
    NativeCrossDeviceHandoffInboundProvider provider(factory);

    const auto result = provider.open_channel(
        "", [](std::string_view, std::chrono::system_clock::time_point) { return true; },
        [](const LocalDropPeerConfirmation&, std::chrono::system_clock::time_point, std::stop_token) {
            return true;
        }, {});

    const auto* error = std::get_if<OperationError>(&result);
    REQUIRE(error != nullptr);
    CHECK(error->code == OperationErrorCode::invalid_input);
    CHECK(state->listen_calls == 0U);
    CHECK(state->accept_calls == 0U);
}

TEST_CASE("cross-device inbound provider closes its listener when invitation display fails") {
    auto state = make_state();
    PairingFactory factory(state);
    NativeCrossDeviceHandoffInboundProvider provider(factory);

    const auto result = provider.open_channel(
        "192.168.1.30", [](std::string_view, std::chrono::system_clock::time_point) { return false; },
        [](const LocalDropPeerConfirmation&, std::chrono::system_clock::time_point, std::stop_token) {
            return true;
        }, {});

    const auto* error = std::get_if<OperationError>(&result);
    REQUIRE(error != nullptr);
    CHECK(error->code == OperationErrorCode::internal_error);
    CHECK(state->listen_calls == 1U);
    CHECK(state->accept_calls == 0U);
    CHECK(state->listener_closed);
}

TEST_CASE("cross-device inbound provider propagates cancellation after displaying the invitation") {
    auto state = make_state();
    PairingFactory factory(state);
    NativeCrossDeviceHandoffInboundProvider provider(factory);
    std::stop_source cancellation;
    bool displayed{};

    const auto result = provider.open_channel(
        "192.168.1.30",
        [&](std::string_view invitation, std::chrono::system_clock::time_point) {
            displayed = invitation.starts_with("nudglet-drop://pair/");
            cancellation.request_stop();
            return displayed;
        },
        [](const LocalDropPeerConfirmation&, std::chrono::system_clock::time_point, std::stop_token) {
            return true;
        }, cancellation.get_token());

    const auto* error = std::get_if<OperationError>(&result);
    REQUIRE(error != nullptr);
    CHECK(error->code == OperationErrorCode::cancelled);
    CHECK(displayed);
    CHECK(state->accept_calls == 1U);
    CHECK(state->listener_closed);
}

TEST_CASE("cross-device inbound provider authenticates a peer decline and closes temporary transport") {
    auto state = make_state();
    PairingFactory factory(state);
    NativeCrossDeviceHandoffInboundProvider provider(factory);
    bool confirmation_requested{};

    const auto result = provider.open_channel(
        "192.168.1.30",
        [state](std::string_view invitation, std::chrono::system_clock::time_point) {
            state->join_pairing = join_from_invitation(invitation, state->join_setup_error);
            return state->join_pairing != nullptr;
        },
        [&](const LocalDropPeerConfirmation& peer, std::chrono::system_clock::time_point,
            std::stop_token cancellation) {
            confirmation_requested = !cancellation.stop_requested() && peer.device_name == "Laptop" &&
                peer.confirmation_code == state->join_pairing->confirmation_code();
            return false;
        }, {});

    const auto* error = std::get_if<OperationError>(&result);
    REQUIRE(error != nullptr);
    CHECK(error->code == OperationErrorCode::cancelled);
    CHECK(state->join_setup_error.empty());
    CHECK(confirmation_requested);
    CHECK(state->decline_record_authenticated);
    CHECK(state->send_calls == 1U);
    CHECK(state->receive_calls == 1U);
    CHECK(state->listener_closed);
    CHECK(state->transport_closed);
}

TEST_CASE("cross-device inbound provider returns a confirmed encrypted host channel") {
    auto state = make_state();
    PairingFactory factory(state);
    NativeCrossDeviceHandoffInboundProvider provider(factory);
    bool confirmation_requested{};

    auto result = provider.open_channel(
        "192.168.1.30",
        [state](std::string_view invitation, std::chrono::system_clock::time_point) {
            state->join_pairing = join_from_invitation(invitation, state->join_setup_error);
            return state->join_pairing != nullptr;
        },
        [&](const LocalDropPeerConfirmation& peer, std::chrono::system_clock::time_point,
            std::stop_token cancellation) {
            confirmation_requested = !cancellation.stop_requested() && peer.device_name == "Laptop" &&
                peer.confirmation_code == state->join_pairing->confirmation_code();
            state->host_peer_code_matched = confirmation_requested;
            return confirmation_requested;
        }, {});

    REQUIRE(std::holds_alternative<std::unique_ptr<CrossDeviceHandoffInboundChannel>>(result));
    auto channel = std::get<std::unique_ptr<CrossDeviceHandoffInboundChannel>>(std::move(result));
    REQUIRE(channel != nullptr);
    auto& session = channel->secure_session();
    CHECK(session.active());
    CHECK(session.is_host());
    CHECK(session.paired_peer_verified());
    CHECK(session.peer_explicitly_confirmed());
    CHECK(session.encrypted_transport());
    CHECK(confirmation_requested);
    CHECK(state->host_peer_code_matched);
    CHECK(state->joiner_session_active);
    CHECK(state->join_setup_error.empty());
    CHECK(state->transport_error.empty());
    CHECK(state->listened_address == "192.168.1.30");
    CHECK(state->listener_closed);
    CHECK_FALSE(state->transport_closed);

    LocalDropHandoffOffer offer;
    offer.manifest_sha256.fill(0xA5U);
    offer.expires_at = std::chrono::system_clock::now() + 1min;
    offer.payloads.push_back(LocalDropHandoffPayloadDescriptor{
        "secure-item", LocalDropManifest::PayloadKind::text, "note.txt", "text/plain",
        LocalDropHandoffPrivacy::personal_data, 0U,
        {0xE3U, 0xB0U, 0xC4U, 0x42U, 0x98U, 0xFCU, 0x1CU, 0x14U,
         0x9AU, 0xFBU, 0xF4U, 0xC8U, 0x99U, 0x6FU, 0xB9U, 0x24U,
         0x27U, 0xAEU, 0x41U, 0xE4U, 0x64U, 0x9BU, 0x93U, 0x4CU,
         0xA4U, 0x95U, 0x99U, 0x1BU, 0x78U, 0x52U, 0xB8U, 0x55U}});
    auto started_result = LocalDropHandoffOfferSender::begin(session, std::move(offer));
    REQUIRE(std::holds_alternative<std::unique_ptr<nudglet::diagnostics::LocalDropHandoffOfferStart>>(
        started_result));
    auto started = std::get<std::unique_ptr<nudglet::diagnostics::LocalDropHandoffOfferStart>>(
        std::move(started_result));
    auto& transport = channel->record_transport();
    const auto sent = transport.send_record(started->encrypted_offer_record);
    REQUIRE(std::holds_alternative<std::size_t>(sent));
    CHECK(std::get<std::size_t>(sent) == started->encrypted_offer_record.size());
    REQUIRE(state->application_records.size() == 1U);

    LocalDropHandoffOfferReceiver receiver(*state->join_session);
    auto received = receiver.receive_offer(state->application_records.front());
    REQUIRE(std::holds_alternative<LocalDropHandoffOffer>(received));
    const auto& decrypted_offer = std::get<LocalDropHandoffOffer>(received);
    REQUIRE(decrypted_offer.payloads.size() == 1U);
    CHECK(decrypted_offer.payloads.front().reference_id == "secure-item");

    channel.reset();
    CHECK(state->transport_closed);
}

} // namespace
