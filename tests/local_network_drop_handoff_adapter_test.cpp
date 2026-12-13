// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/local_network_drop_handoff_adapter.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace std::chrono_literals;
using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using namespace nudglet::diagnostics;

template <typename T> T take_value(OperationResult<T>&& result) {
    if (std::holds_alternative<OperationError>(result))
        throw std::runtime_error(std::get<OperationError>(result).message);
    return std::get<T>(std::move(result));
}

[[nodiscard]] std::int64_t unix_ms(std::chrono::system_clock::time_point time) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count();
}

struct PairedSessions {
    std::unique_ptr<SecureLocalDropSession> sender;
    std::unique_ptr<SecureLocalDropSession> receiver;
};

PairedSessions pair_sessions(std::chrono::system_clock::time_point now) {
    auto host = take_value(LocalDropHostPairing::create("Desktop", "192.168.1.30", 49030, 2min, now));
    auto join = take_value(LocalDropJoinPairing::begin(host->qr_payload(), "Laptop", now + 1s));
    const std::string code(join->confirmation_code());
    const std::vector<std::uint8_t> request(join->request_record().begin(), join->request_record().end());
    const auto host_peer = host->receive_request(request, now + 2s);
    if (!std::holds_alternative<LocalDropPeerConfirmation>(host_peer))
        throw std::runtime_error("The test host rejected the authenticated pairing request.");
    const auto approval = take_value(host->confirm_peer(code, true, now + 3s));
    const auto join_peer = join->receive_approval(approval, now + 3s);
    if (!std::holds_alternative<LocalDropPeerConfirmation>(join_peer))
        throw std::runtime_error("The test joiner rejected the authenticated pairing approval.");
    const auto commit = take_value(join->confirm_peer(code, true, now + 4s));
    if (!take_value(join->mark_commit_sent(now + 4s)))
        throw std::runtime_error("The test pairing commit was not recorded as delivered.");
    const auto acknowledgement = take_value(host->receive_commit(commit, now + 5s));
    auto sender = take_value(host->acknowledgement_sent(now + 5s));
    auto receiver = take_value(join->receive_acknowledgement(acknowledgement, now + 5s));
    return {std::move(sender), std::move(receiver)};
}

struct LoopbackState {
    SecureLocalDropSession* receiver_session{};
    std::deque<LocalDropBytes> receiver_to_sender;
    std::unique_ptr<LocalDropHandoffOfferReceiver> offer_receiver;
    std::unique_ptr<LocalDropStagingSink> sink;
    std::unique_ptr<LocalDropTransferReceiver> transfer_receiver;
    std::vector<std::uint8_t> committed_bytes;
    std::vector<std::string> approved_ids;
    std::size_t transfer_record_count{};
    bool reject_offer{};
    bool closed{};
};

class RecordingSink final : public LocalDropStagingSink {
  public:
    explicit RecordingSink(std::shared_ptr<LoopbackState> state) : state_(std::move(state)) {}

    OperationResult<bool> begin(const LocalDropManifest&) override {
        staged_.clear();
        return true;
    }

    OperationResult<bool> append(std::span<const std::uint8_t> bytes) override {
        staged_.insert(staged_.end(), bytes.begin(), bytes.end());
        return true;
    }

    OperationResult<bool> commit() override {
        state_->committed_bytes = staged_;
        return true;
    }

    void discard() noexcept override { staged_.clear(); }

  private:
    std::shared_ptr<LoopbackState> state_;
    std::vector<std::uint8_t> staged_;
};

class LoopbackRecordTransport final : public NativeLocalDropRecordTransport {
  public:
    explicit LoopbackRecordTransport(std::shared_ptr<LoopbackState> state) : state_(std::move(state)) {}

    OperationResult<std::size_t> send_record(std::span<const std::uint8_t> record,
                                             std::stop_token cancellation) override {
        if (state_->closed || cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "Loopback channel is closed."};
        if (!state_->offer_receiver) {
            state_->offer_receiver = std::make_unique<LocalDropHandoffOfferReceiver>(*state_->receiver_session);
            auto offer = state_->offer_receiver->receive_offer(record);
            if (std::holds_alternative<OperationError>(offer))
                return std::get<OperationError>(std::move(offer));
            for (const auto& descriptor : std::get<LocalDropHandoffOffer>(offer).payloads)
                state_->approved_ids.push_back(descriptor.reference_id);
            auto decision = state_->offer_receiver->decide(!state_->reject_offer);
            if (std::holds_alternative<OperationError>(decision))
                return std::get<OperationError>(std::move(decision));
            state_->receiver_to_sender.push_back(std::get<LocalDropBytes>(std::move(decision)));
            return record.size();
        }

        ++state_->transfer_record_count;
        if (!state_->transfer_receiver) {
            state_->sink = std::make_unique<RecordingSink>(state_);
            state_->transfer_receiver = std::make_unique<LocalDropTransferReceiver>(
                *state_->receiver_session, *state_->sink);
        }
        auto progress = state_->transfer_receiver->receive(record);
        if (std::holds_alternative<OperationError>(progress))
            return std::get<OperationError>(std::move(progress));
        if (std::get<LocalDropTransferProgress>(progress).state == LocalDropTransferState::completed) {
            auto receipt = state_->transfer_receiver->completion_receipt();
            if (std::holds_alternative<OperationError>(receipt))
                return std::get<OperationError>(std::move(receipt));
            state_->receiver_to_sender.push_back(std::get<LocalDropBytes>(std::move(receipt)));
            state_->transfer_receiver.reset();
            state_->sink.reset();
        }
        return record.size();
    }

    OperationResult<LocalDropBytes> receive_record(std::size_t maximum_record_bytes,
                                                   std::stop_token cancellation) override {
        if (state_->closed || cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "Loopback channel is closed."};
        if (state_->receiver_to_sender.empty())
            return OperationError{OperationErrorCode::io_error, "No loopback peer record is available."};
        auto record = std::move(state_->receiver_to_sender.front());
        state_->receiver_to_sender.pop_front();
        if (record.size() > maximum_record_bytes)
            return OperationError{OperationErrorCode::io_error, "Loopback record exceeds the requested bound."};
        return record;
    }

    void close() noexcept override { state_->closed = true; }

  private:
    std::shared_ptr<LoopbackState> state_;
};

class TestChannel final : public LocalDropHandoffChannel {
  public:
    TestChannel(std::unique_ptr<SecureLocalDropSession> session, std::shared_ptr<LoopbackState> state)
        : session_(std::move(session)), transport_(std::move(state)) {}

    SecureLocalDropSession& secure_session() noexcept override { return *session_; }
    NativeLocalDropRecordTransport& record_transport() noexcept override { return transport_; }

  private:
    std::unique_ptr<SecureLocalDropSession> session_;
    LoopbackRecordTransport transport_;
};

class TestChannelProvider final : public LocalDropHandoffChannelProvider {
  public:
    TestChannelProvider(std::unique_ptr<SecureLocalDropSession> sender_session,
                        std::shared_ptr<LoopbackState> state)
        : sender_session_(std::move(sender_session)), state_(std::move(state)) {}

    OperationResult<std::unique_ptr<LocalDropHandoffChannel>> open_paired_channel(
        const CrossDeviceHandoffManifest&, const CrossDeviceHandoffSelection&,
        std::stop_token cancellation) override {
        if (cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "Cancelled."};
        return std::unique_ptr<LocalDropHandoffChannel>(new TestChannel(std::move(sender_session_), state_));
    }

  private:
    std::unique_ptr<SecureLocalDropSession> sender_session_;
    std::shared_ptr<LoopbackState> state_;
};

[[nodiscard]] std::vector<CrossDeviceHandoffPayload> transfer_payloads() {
    std::vector<std::uint8_t> bytes((256U << 10U) + 37U, 0x5AU);
    return {{"doc-1", CrossDeviceHandoffFile{"bundle.bin", "application/octet-stream", std::move(bytes),
                                               CrossDeviceHandoffPrivacy::personal_data}}};
}

[[nodiscard]] CrossDeviceHandoffManifest make_manifest(
    const std::vector<CrossDeviceHandoffPayload>& payloads, std::int64_t now) {
    return take_value(create_cross_device_handoff_manifest("handoff-test", now, now + 5 * 60 * 1000, payloads));
}

TEST_CASE("local network drop adapter sends only receiver-approved selected content and verifies receipt") {
    const auto now = std::chrono::system_clock::now();
    auto peers = pair_sessions(now);
    auto remote = std::make_shared<LoopbackState>();
    remote->receiver_session = peers.receiver.get();
    TestChannelProvider provider(std::move(peers.sender), remote);
    LocalNetworkDropHandoffAdapter adapter(provider);
    const auto payloads = transfer_payloads();
    const auto manifest = make_manifest(payloads, unix_ms(now));
    CrossDeviceHandoffSelection selection{{"doc-1"}, true, false};

    const auto report = transfer_cross_device_handoff(manifest, selection, payloads, unix_ms(now), adapter);
    REQUIRE(report.status == CrossDeviceHandoffTransferStatus::completed);
    REQUIRE(report.payloads.size() == 1U);
    CHECK(report.payloads[0].status == CrossDeviceHandoffPayloadStatus::sent);
    CHECK(report.payloads[0].integrity_verified);
    CHECK(report.peer_device_id.size() == 64U);
    CHECK(remote->approved_ids == selection.payload_ids);
    CHECK(remote->committed_bytes == std::get<CrossDeviceHandoffFile>(payloads[0].content).bytes);
    CHECK(remote->transfer_record_count >= 4U);
    CHECK(remote->closed);
}

TEST_CASE("local network drop adapter stops before payload records when the receiver declines") {
    const auto now = std::chrono::system_clock::now();
    auto peers = pair_sessions(now);
    auto remote = std::make_shared<LoopbackState>();
    remote->receiver_session = peers.receiver.get();
    remote->reject_offer = true;
    TestChannelProvider provider(std::move(peers.sender), remote);
    LocalNetworkDropHandoffAdapter adapter(provider);
    const auto payloads = transfer_payloads();
    const auto manifest = make_manifest(payloads, unix_ms(now));
    const CrossDeviceHandoffSelection selection{{"doc-1"}, true, false};

    const auto report = transfer_cross_device_handoff(manifest, selection, payloads, unix_ms(now), adapter);
    CHECK(report.status == CrossDeviceHandoffTransferStatus::failed);
    CHECK(remote->approved_ids == selection.payload_ids);
    CHECK(remote->transfer_record_count == 0U);
    CHECK(remote->committed_bytes.empty());
    CHECK(remote->closed);
}

TEST_CASE("encrypted selected-content offers require receiver approval before a #92 manifest is emitted") {
    const auto now = std::chrono::system_clock::now();
    auto peers = pair_sessions(now);
    const auto expires = now + 2min;
    LocalDropManifest local_manifest;
    local_manifest.reference_id = "selected-1";
    local_manifest.payload_kind = LocalDropManifest::PayloadKind::text;
    local_manifest.display_name = "draft.txt";
    local_manifest.media_type = "text/plain";
    local_manifest.total_bytes = 0U;
    local_manifest.sha256 = {0xe3U, 0xb0U, 0xc4U, 0x42U, 0x98U, 0xfcU, 0x1cU, 0x14U,
                             0x9aU, 0xfbU, 0xf4U, 0xc8U, 0x99U, 0x6fU, 0xb9U, 0x24U,
                             0x27U, 0xaeU, 0x41U, 0xe4U, 0x64U, 0x9bU, 0x93U, 0x4cU,
                             0xa4U, 0x95U, 0x99U, 0x1bU, 0x78U, 0x52U, 0xb8U, 0x55U};
    CHECK(std::holds_alternative<OperationError>(LocalDropTransferSender::begin(*peers.sender, local_manifest, now)));

    LocalDropHandoffOffer offer;
    offer.manifest_sha256.fill(0xABU);
    offer.expires_at = expires;
    offer.payloads.push_back({"selected-1", LocalDropManifest::PayloadKind::text, "draft.txt", "text/plain",
                              LocalDropHandoffPrivacy::personal_data, 0U, local_manifest.sha256});
    auto started = take_value(LocalDropHandoffOfferSender::begin(*peers.sender, std::move(offer), now));
    const std::string protected_name = "draft.txt";
    CHECK(std::search(started->encrypted_offer_record.begin(), started->encrypted_offer_record.end(),
                      protected_name.begin(), protected_name.end()) == started->encrypted_offer_record.end());

    LocalDropHandoffOfferReceiver receiver(*peers.receiver);
    const auto received_offer = take_value(receiver.receive_offer(started->encrypted_offer_record, now));
    REQUIRE(received_offer.payloads.size() == 1U);
    CHECK(received_offer.payloads[0].reference_id == "selected-1");
    CHECK(received_offer.payloads[0].privacy == LocalDropHandoffPrivacy::personal_data);
    const auto decision_record = take_value(receiver.decide(true, now));
    const auto acceptance = take_value(started->sender.receive_decision(decision_record, now));
    CHECK(acceptance.manifest_sha256[0] == 0xABU);
    CHECK(acceptance.accepted_reference_ids == std::vector<std::string>{"selected-1"});
    CHECK(std::holds_alternative<OperationError>(started->sender.receive_decision(decision_record, now)));
    CHECK(std::holds_alternative<std::unique_ptr<LocalDropTransferStart>>(
        LocalDropTransferSender::begin(*peers.sender, std::move(local_manifest), now)));
}

} // namespace
