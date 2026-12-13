// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/local_network_drop_handoff_receiver.h"

#include <catch2/catch_test_macros.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace std::chrono_literals;
using namespace nudglet;
using namespace nudglet::diagnostics;

template <typename T> T take_value(OperationResult<T>&& result) {
    if (std::holds_alternative<OperationError>(result))
        throw std::runtime_error(std::get<OperationError>(result).message);
    return std::get<T>(std::move(result));
}

[[nodiscard]] std::array<std::uint8_t, 32> sha256(std::string_view bytes) {
    std::array<std::uint8_t, 32> digest{};
    unsigned int digest_size = 0U;
    if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), &digest_size, EVP_sha256(), nullptr) != 1 ||
        digest_size != digest.size())
        throw std::runtime_error("Unable to calculate a test digest.");
    return digest;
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
    auto host_peer = host->receive_request(request, now + 2s);
    if (!std::holds_alternative<LocalDropPeerConfirmation>(host_peer))
        throw std::runtime_error("The test host rejected the authenticated pairing request.");
    auto approval = take_value(host->confirm_peer(code, true, now + 3s));
    auto join_peer = join->receive_approval(approval, now + 3s);
    if (!std::holds_alternative<LocalDropPeerConfirmation>(join_peer))
        throw std::runtime_error("The test joiner rejected the authenticated pairing approval.");
    auto commit = take_value(join->confirm_peer(code, true, now + 4s));
    if (!take_value(join->mark_commit_sent(now + 4s)))
        throw std::runtime_error("The test pairing commit was not recorded as delivered.");
    auto acknowledgement = take_value(host->receive_commit(commit, now + 5s));
    auto sender = take_value(host->acknowledgement_sent(now + 5s));
    auto receiver = take_value(join->receive_acknowledgement(acknowledgement, now + 5s));
    return {std::move(sender), std::move(receiver)};
}

struct WirePayload {
    std::string id;
    std::string name;
    std::string bytes;
};

struct SinkState {
    std::string reference_id;
    std::vector<std::uint8_t> staged;
    bool committed{};
    bool discarded{};
};

class RecordingSink final : public LocalDropStagingSink {
  public:
    RecordingSink(std::shared_ptr<SinkState> state, std::shared_ptr<std::size_t> commit_count)
        : state_(std::move(state)), commit_count_(std::move(commit_count)) {}

    OperationResult<bool> begin(const LocalDropManifest& manifest) override {
        if (manifest.reference_id != state_->reference_id)
            return OperationError{OperationErrorCode::permission_denied, "Wrong test descriptor."};
        state_->staged.clear();
        return true;
    }

    OperationResult<bool> append(std::span<const std::uint8_t> bytes) override {
        state_->staged.insert(state_->staged.end(), bytes.begin(), bytes.end());
        return true;
    }

    OperationResult<bool> commit() override {
        state_->committed = true;
        ++*commit_count_;
        return true;
    }

    void discard() noexcept override {
        if (!state_->committed) {
            state_->discarded = true;
            state_->staged.clear();
        }
    }

  private:
    std::shared_ptr<SinkState> state_;
    std::shared_ptr<std::size_t> commit_count_;
};

struct FakePeerState {
    SecureLocalDropSession* sender_session{};
    std::unique_ptr<LocalDropHandoffOfferStart> offer_start;
    std::vector<WirePayload> payloads;
    std::vector<std::string> send_order;
    std::deque<LocalDropBytes> incoming;
    std::vector<LocalDropBytes> outgoing;
    std::vector<std::unique_ptr<LocalDropTransferStart>> transfers;
    std::shared_ptr<std::size_t> commit_count{std::make_shared<std::size_t>(0U)};
    std::size_t receipt_count{};
    std::size_t next_to_send{};
    bool decision_processed{};
    bool declined{};
    bool omit_completion_record{};
    bool receipt_before_commit{};
    bool closed{};
};

[[nodiscard]] OperationResult<bool> enqueue_payload_transfer(FakePeerState& state, std::string_view id) {
    const auto source = std::find_if(state.payloads.begin(), state.payloads.end(), [id](const auto& item) {
        return item.id == id;
    });
    if (source == state.payloads.end())
        return OperationError{OperationErrorCode::invalid_input, "Unknown test payload order."};
    LocalDropManifest manifest;
    manifest.reference_id = source->id;
    manifest.payload_kind = LocalDropManifest::PayloadKind::file;
    manifest.display_name = source->name;
    manifest.media_type = "application/octet-stream";
    manifest.total_bytes = source->bytes.size();
    manifest.sha256 = sha256(source->bytes);
    auto started = LocalDropTransferSender::begin(*state.sender_session, std::move(manifest));
    if (std::holds_alternative<OperationError>(started))
        return std::get<OperationError>(std::move(started));
    auto transfer = std::get<std::unique_ptr<LocalDropTransferStart>>(std::move(started));
    state.incoming.push_back(transfer->encrypted_manifest_record);
    const auto* data = reinterpret_cast<const std::uint8_t*>(source->bytes.data());
    std::size_t offset = 0U;
    while (offset < source->bytes.size()) {
        const auto count = std::min<std::size_t>(kLocalDropMaximumChunkBytes, source->bytes.size() - offset);
        auto chunk = transfer->sender.push_chunk(std::span<const std::uint8_t>(data + offset, count));
        if (std::holds_alternative<OperationError>(chunk)) return std::get<OperationError>(std::move(chunk));
        state.incoming.push_back(std::get<LocalDropBytes>(std::move(chunk)));
        offset += count;
    }
    auto complete = transfer->sender.finish();
    if (std::holds_alternative<OperationError>(complete)) return std::get<OperationError>(std::move(complete));
    if (!state.omit_completion_record) state.incoming.push_back(std::get<LocalDropBytes>(std::move(complete)));
    state.transfers.push_back(std::move(transfer));
    return true;
}

class FakeRecordTransport final : public NativeLocalDropRecordTransport {
  public:
    explicit FakeRecordTransport(std::shared_ptr<FakePeerState> state) : state_(std::move(state)) {
        state_->incoming.push_back(state_->offer_start->encrypted_offer_record);
    }

    OperationResult<std::size_t> send_record(std::span<const std::uint8_t> record,
                                             std::stop_token cancellation) override {
        if (state_->closed || cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "The fake channel is closed."};
        state_->outgoing.emplace_back(record.begin(), record.end());
        if (!state_->decision_processed) {
            state_->decision_processed = true;
            auto acceptance = state_->offer_start->sender.receive_decision(record);
            if (std::holds_alternative<OperationError>(acceptance)) {
                state_->declined = true;
                return record.size();
            }
            auto accepted = std::get<LocalDropHandoffAcceptance>(std::move(acceptance));
            if (accepted.accepted_reference_ids.size() != state_->payloads.size())
                return OperationError{OperationErrorCode::permission_denied, "Unexpected test acceptance."};
            if (state_->send_order.empty())
                return OperationError{OperationErrorCode::invalid_input, "No test payload order is configured."};
            auto first = enqueue_payload_transfer(*state_, state_->send_order.front());
            if (std::holds_alternative<OperationError>(first)) return std::get<OperationError>(std::move(first));
            state_->next_to_send = 1U;
            return record.size();
        }

        if (state_->receipt_count >= state_->transfers.size() ||
            *state_->commit_count <= state_->receipt_count)
            state_->receipt_before_commit = true;
        if (state_->receipt_count < state_->transfers.size()) {
            auto verified = state_->transfers[state_->receipt_count]->sender.receive_completion_receipt(record);
            if (std::holds_alternative<OperationError>(verified))
                return std::get<OperationError>(std::move(verified));
            ++state_->receipt_count;
            if (state_->next_to_send < state_->send_order.size()) {
                auto next = enqueue_payload_transfer(*state_, state_->send_order[state_->next_to_send]);
                if (std::holds_alternative<OperationError>(next))
                    return std::get<OperationError>(std::move(next));
                ++state_->next_to_send;
            }
        }
        return record.size();
    }

    OperationResult<LocalDropBytes> receive_record(std::size_t maximum_record_bytes,
                                                   std::stop_token cancellation) override {
        if (state_->closed || cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "The fake channel is closed."};
        if (state_->incoming.empty())
            return OperationError{OperationErrorCode::io_error, "No fake peer record is available."};
        auto record = std::move(state_->incoming.front());
        state_->incoming.pop_front();
        if (record.size() > maximum_record_bytes)
            return OperationError{OperationErrorCode::io_error, "The fake record exceeds its bound."};
        return record;
    }

    void close() noexcept override { state_->closed = true; }

  private:
    std::shared_ptr<FakePeerState> state_;
};

[[nodiscard]] LocalDropHandoffOffer make_offer(const std::vector<WirePayload>& payloads,
                                               std::chrono::system_clock::time_point expires) {
    LocalDropHandoffOffer offer;
    offer.manifest_sha256.fill(0xA5U);
    offer.expires_at = expires;
    for (const auto& payload : payloads) {
        offer.payloads.push_back({payload.id, LocalDropManifest::PayloadKind::file, payload.name,
                                  "application/octet-stream", LocalDropHandoffPrivacy::personal_data,
                                  payload.bytes.size(), sha256(payload.bytes)});
    }
    return offer;
}

[[nodiscard]] std::shared_ptr<FakePeerState> make_peer_state(
    SecureLocalDropSession& sender, std::vector<WirePayload> payloads,
    std::vector<std::string> send_order, std::chrono::milliseconds offer_lifetime = 5min) {
    auto state = std::make_shared<FakePeerState>();
    state->sender_session = &sender;
    state->payloads = std::move(payloads);
    state->send_order = std::move(send_order);
    const auto offer_now = std::chrono::system_clock::now();
    auto offer = make_offer(state->payloads, offer_now + offer_lifetime);
    state->offer_start = take_value(LocalDropHandoffOfferSender::begin(sender, std::move(offer), offer_now));
    return state;
}

TEST_CASE("handoff receiver authenticates metadata before consent and commits in offer order") {
    const auto now = std::chrono::system_clock::now();
    auto peers = pair_sessions(now);
    const std::vector<WirePayload> payloads{{"first", "one.bin", "first body"},
                                            {"second", "two.bin", "second body"}};
    auto state = make_peer_state(*peers.sender, payloads, {"first", "second"});
    FakeRecordTransport transport(state);
    std::vector<std::shared_ptr<SinkState>> sinks;
    const auto factory = [&sinks, state](const LocalDropHandoffPayloadDescriptor& descriptor)
        -> OperationResult<std::unique_ptr<LocalDropStagingSink>> {
        auto sink_state = std::make_shared<SinkState>();
        sink_state->reference_id = descriptor.reference_id;
        sinks.push_back(sink_state);
        return std::unique_ptr<LocalDropStagingSink>(new RecordingSink(sink_state, state->commit_count));
    };
    bool metadata_was_present = false;
    const auto decision = [&metadata_was_present](const LocalDropHandoffOffer& offer, std::stop_token)
        -> OperationResult<bool> {
        metadata_was_present = offer.payloads.size() == 2U && offer.payloads[0].reference_id == "first" &&
                              offer.payloads[1].reference_id == "second";
        return true;
    };

    const auto report = receive_local_network_drop_handoff(*peers.receiver, transport, factory, decision);
    CHECK(metadata_was_present);
    CHECK(report.status == LocalNetworkDropHandoffReceiveStatus::completed);
    REQUIRE(report.committed_payloads.size() == 2U);
    CHECK(report.committed_payloads[0].reference_id == "first");
    CHECK(report.committed_payloads[1].reference_id == "second");
    REQUIRE(sinks.size() == 2U);
    CHECK(sinks[0]->committed);
    CHECK(sinks[1]->committed);
    CHECK(std::string(sinks[0]->staged.begin(), sinks[0]->staged.end()) == "first body");
    CHECK(std::string(sinks[1]->staged.begin(), sinks[1]->staged.end()) == "second body");
    CHECK_FALSE(state->receipt_before_commit);
    CHECK(state->receipt_count == 2U);
    CHECK(state->closed);
}

TEST_CASE("handoff receiver sends an authenticated decline and stages no content") {
    const auto now = std::chrono::system_clock::now();
    auto peers = pair_sessions(now);
    const std::vector<WirePayload> payloads{{"private", "private.txt", "secret body"}};
    auto state = make_peer_state(*peers.sender, payloads, {"private"});
    FakeRecordTransport transport(state);
    std::size_t factory_calls = 0U;
    const auto factory = [&factory_calls](const LocalDropHandoffPayloadDescriptor&)
        -> OperationResult<std::unique_ptr<LocalDropStagingSink>> {
        ++factory_calls;
        return OperationError{OperationErrorCode::internal_error, "The factory should not be called."};
    };
    const auto decision = [](const LocalDropHandoffOffer& offer, std::stop_token) -> OperationResult<bool> {
        REQUIRE(offer.payloads.size() == 1U);
        return false;
    };

    const auto report = receive_local_network_drop_handoff(*peers.receiver, transport, factory, decision);
    CHECK(report.status == LocalNetworkDropHandoffReceiveStatus::declined);
    CHECK(report.committed_payloads.empty());
    CHECK(factory_calls == 0U);
    CHECK(state->declined);
    CHECK(state->transfers.empty());
    CHECK(state->closed);
}

TEST_CASE("handoff receiver rejects an authenticated payload that violates offer ordering") {
    const auto now = std::chrono::system_clock::now();
    auto peers = pair_sessions(now);
    const std::vector<WirePayload> payloads{{"first", "one.bin", "first body"},
                                            {"second", "two.bin", "second body"}};
    auto state = make_peer_state(*peers.sender, payloads, {"second", "first"});
    FakeRecordTransport transport(state);
    std::vector<std::shared_ptr<SinkState>> sinks;
    const auto factory = [&sinks, state](const LocalDropHandoffPayloadDescriptor& descriptor)
        -> OperationResult<std::unique_ptr<LocalDropStagingSink>> {
        auto sink_state = std::make_shared<SinkState>();
        sink_state->reference_id = descriptor.reference_id;
        sinks.push_back(sink_state);
        return std::unique_ptr<LocalDropStagingSink>(new RecordingSink(sink_state, state->commit_count));
    };
    const auto decision = [](const LocalDropHandoffOffer&, std::stop_token) -> OperationResult<bool> { return true; };

    const auto report = receive_local_network_drop_handoff(*peers.receiver, transport, factory, decision);
    CHECK(report.status == LocalNetworkDropHandoffReceiveStatus::failed);
    CHECK(report.committed_payloads.empty());
    CHECK(sinks.empty());
    CHECK(state->receipt_count == 0U);
    CHECK(state->closed);
}

TEST_CASE("handoff receiver rejects an unknown first record before showing an offer") {
    const auto now = std::chrono::system_clock::now();
    auto peers = pair_sessions(now);
    const std::vector<WirePayload> payloads{{"unknown", "unknown.bin", "payload"}};
    auto state = make_peer_state(*peers.sender, payloads, {"unknown"});
    FakeRecordTransport transport(state);
    state->incoming.clear();
    state->incoming.push_back(LocalDropBytes{0xFFU, 0x00U, 0x7FU});
    bool decision_called = false;
    const auto factory = [](const LocalDropHandoffPayloadDescriptor&)
        -> OperationResult<std::unique_ptr<LocalDropStagingSink>> {
        return OperationError{OperationErrorCode::internal_error, "The factory should not be called."};
    };
    const auto decision = [&decision_called](const LocalDropHandoffOffer&, std::stop_token)
        -> OperationResult<bool> {
        decision_called = true;
        return true;
    };

    const auto report = receive_local_network_drop_handoff(*peers.receiver, transport, factory, decision);
    CHECK(report.status == LocalNetworkDropHandoffReceiveStatus::failed);
    CHECK_FALSE(decision_called);
    CHECK(state->outgoing.empty());
    CHECK(state->closed);
}

TEST_CASE("handoff receiver discards an incomplete private staging sink") {
    const auto now = std::chrono::system_clock::now();
    auto peers = pair_sessions(now);
    const std::vector<WirePayload> payloads{{"incomplete", "incomplete.bin", "some bytes"}};
    auto state = make_peer_state(*peers.sender, payloads, {"incomplete"});
    state->omit_completion_record = true;
    FakeRecordTransport transport(state);
    std::vector<std::shared_ptr<SinkState>> sinks;
    const auto factory = [&sinks, state](const LocalDropHandoffPayloadDescriptor& descriptor)
        -> OperationResult<std::unique_ptr<LocalDropStagingSink>> {
        auto sink_state = std::make_shared<SinkState>();
        sink_state->reference_id = descriptor.reference_id;
        sinks.push_back(sink_state);
        return std::unique_ptr<LocalDropStagingSink>(new RecordingSink(sink_state, state->commit_count));
    };
    const auto decision = [](const LocalDropHandoffOffer&, std::stop_token) -> OperationResult<bool> { return true; };

    const auto report = receive_local_network_drop_handoff(*peers.receiver, transport, factory, decision);
    CHECK(report.status == LocalNetworkDropHandoffReceiveStatus::failed);
    CHECK(report.committed_payloads.empty());
    REQUIRE(sinks.size() == 1U);
    CHECK_FALSE(sinks[0]->committed);
    CHECK(sinks[0]->discarded);
    CHECK(sinks[0]->staged.empty());
    CHECK(state->receipt_count == 0U);
    CHECK(state->closed);
}

TEST_CASE("handoff receiver closes the session and transport on caller cancellation") {
    const auto now = std::chrono::system_clock::now();
    auto peers = pair_sessions(now);
    const std::vector<WirePayload> payloads{{"cancel", "cancel.bin", "not received"}};
    auto state = make_peer_state(*peers.sender, payloads, {"cancel"});
    FakeRecordTransport transport(state);
    std::stop_source cancellation;
    cancellation.request_stop();
    const auto factory = [](const LocalDropHandoffPayloadDescriptor&)
        -> OperationResult<std::unique_ptr<LocalDropStagingSink>> {
        return OperationError{OperationErrorCode::internal_error, "The factory should not be called."};
    };
    const auto decision = [](const LocalDropHandoffOffer&, std::stop_token) -> OperationResult<bool> { return true; };

    const auto report = receive_local_network_drop_handoff(*peers.receiver, transport, factory, decision,
                                                            cancellation.get_token());
    CHECK(report.status == LocalNetworkDropHandoffReceiveStatus::cancelled);
    CHECK(state->closed);
    CHECK(state->outgoing.empty());
}

TEST_CASE("handoff receiver stops the consent prompt at offer expiry") {
    const auto now = std::chrono::system_clock::now();
    auto peers = pair_sessions(now);
    const std::vector<WirePayload> payloads{{"expires", "expires.bin", "not received"}};
    auto state = make_peer_state(*peers.sender, payloads, {"expires"}, 1s);
    FakeRecordTransport transport(state);
    const auto factory = [](const LocalDropHandoffPayloadDescriptor&)
        -> OperationResult<std::unique_ptr<LocalDropStagingSink>> {
        return OperationError{OperationErrorCode::internal_error, "The factory should not be called."};
    };
    const auto decision = [](const LocalDropHandoffOffer&, std::stop_token cancellation)
        -> OperationResult<bool> {
        while (!cancellation.stop_requested()) std::this_thread::sleep_for(1ms);
        return true;
    };

    const auto report = receive_local_network_drop_handoff(*peers.receiver, transport, factory, decision);
    CHECK(report.status == LocalNetworkDropHandoffReceiveStatus::expired);
    CHECK(report.committed_payloads.empty());
    CHECK(state->outgoing.empty());
    CHECK(state->closed);
}

} // namespace
