// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/local_network_drop.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

namespace {

using namespace std::chrono_literals;
using nudglet::OperationError;
using nudglet::OperationResult;
using nudglet::diagnostics::LocalDropHostPairing;
using nudglet::diagnostics::LocalDropJoinPairing;
using nudglet::diagnostics::LocalDropManifest;
using nudglet::diagnostics::LocalDropStagingSink;
using nudglet::diagnostics::LocalDropTransferProgress;
using nudglet::diagnostics::LocalDropTransferReceiver;
using nudglet::diagnostics::LocalDropTransferSender;
using nudglet::diagnostics::LocalDropTransferState;

template <typename T> T take_value(OperationResult<T>&& result) {
    if (std::holds_alternative<OperationError>(result))
        throw std::runtime_error(std::get<OperationError>(result).message);
    return std::get<T>(std::move(result));
}

struct PairedDevices {
    std::unique_ptr<LocalDropHostPairing> host_pairing;
    std::unique_ptr<LocalDropJoinPairing> join_pairing;
    std::unique_ptr<nudglet::diagnostics::SecureLocalDropSession> host_session;
    std::unique_ptr<nudglet::diagnostics::SecureLocalDropSession> join_session;
};

PairedDevices pair_devices(std::chrono::system_clock::time_point now = std::chrono::system_clock::now()) {
    auto host = take_value(LocalDropHostPairing::create("Desk", "192.168.1.20", 49210, 2min, now));
    auto join = take_value(LocalDropJoinPairing::begin(host->qr_payload(), "Laptop", now + 1s));
    const std::string code(join->confirmation_code());

    const auto request = std::vector<std::uint8_t>(join->request_record().begin(), join->request_record().end());
    const auto host_peer = host->receive_request(request, now + 2s);
    if (!std::holds_alternative<nudglet::diagnostics::LocalDropPeerConfirmation>(host_peer))
        throw std::runtime_error("Host did not authenticate the test pairing request.");
    if (std::get<nudglet::diagnostics::LocalDropPeerConfirmation>(host_peer).confirmation_code != code)
        throw std::runtime_error("Pairing sides derived different confirmation codes.");

    const auto approval = take_value(host->confirm_peer(code, true, now + 3s));
    const auto join_peer = join->receive_approval(approval, now + 3s);
    if (!std::holds_alternative<nudglet::diagnostics::LocalDropPeerConfirmation>(join_peer))
        throw std::runtime_error("Joiner did not authenticate host approval.");
    if (std::get<nudglet::diagnostics::LocalDropPeerConfirmation>(join_peer).device_name != "Desk")
        throw std::runtime_error("Pairing host identity differs from the invitation.");

    const auto commit = take_value(join->confirm_peer(code, true, now + 4s));
    if (!take_value(join->mark_commit_sent(now + 4s)))
        throw std::runtime_error("Pairing commit was not marked as sent.");
    const auto acknowledgement = host->receive_commit(commit, now + 5s);
    if (!std::holds_alternative<std::vector<std::uint8_t>>(acknowledgement))
        throw std::runtime_error("Host did not authenticate the test commit.");

    auto host_session = take_value(host->acknowledgement_sent(now + 5s));
    auto join_session = take_value(join->receive_acknowledgement(
        std::get<std::vector<std::uint8_t>>(acknowledgement), now + 5s));
    return {std::move(host), std::move(join), std::move(host_session), std::move(join_session)};
}

class MemoryStagingSink final : public LocalDropStagingSink {
  public:
    OperationResult<bool> begin(const LocalDropManifest& value) override {
        manifest = value;
        data.clear();
        began = true;
        return true;
    }

    OperationResult<bool> append(std::span<const std::uint8_t> bytes) override {
        data.insert(data.end(), bytes.begin(), bytes.end());
        return true;
    }

    OperationResult<bool> commit() override {
        committed = true;
        return true;
    }

    void discard() noexcept override {
        ++discard_count;
        data.clear();
    }

    LocalDropManifest manifest;
    std::vector<std::uint8_t> data;
    std::size_t discard_count{};
    bool began{};
    bool committed{};
};

LocalDropManifest hello_manifest() {
    LocalDropManifest manifest;
    // A non-empty reference_id marks receiver-approved handoff content, so a plain transfer
    // leaves it empty; the handoff adapter test covers the reference_id consent path.
    manifest.payload_kind = LocalDropManifest::PayloadKind::operation_result;
    manifest.display_name = "hello.txt";
    manifest.media_type = "text/plain";
    manifest.total_bytes = 5U;
    manifest.chunk_bytes = 2U;
    manifest.sha256 = {0x2cU, 0xf2U, 0x4dU, 0xbaU, 0x5fU, 0xb0U, 0xa3U, 0x0eU,
                       0x26U, 0xe8U, 0x3bU, 0x2aU, 0xc5U, 0xb9U, 0xe2U, 0x9eU,
                       0x1bU, 0x16U, 0x1eU, 0x5cU, 0x1fU, 0xa7U, 0x42U, 0x5eU,
                       0x73U, 0x04U, 0x33U, 0x62U, 0x93U, 0x8bU, 0x98U, 0x24U};
    return manifest;
}

TEST_CASE("local drop pairing authenticates the QR, requires both confirmations, and derives opposite sessions") {
    const auto now = std::chrono::system_clock::now();
    auto host_result = LocalDropHostPairing::create("Desktop", "192.168.1.2", 45000, 2min, now);
    REQUIRE(std::holds_alternative<std::unique_ptr<LocalDropHostPairing>>(host_result));
    auto host = std::get<std::unique_ptr<LocalDropHostPairing>>(std::move(host_result));
    REQUIRE(host->qr_payload().starts_with("nudglet-drop://pair/"));

    auto join_result = LocalDropJoinPairing::begin(host->qr_payload(), "Tablet", now + 1s);
    REQUIRE(std::holds_alternative<std::unique_ptr<LocalDropJoinPairing>>(join_result));
    auto join = std::get<std::unique_ptr<LocalDropJoinPairing>>(std::move(join_result));
    CHECK(join->host_device_name() == "Desktop");
    CHECK(join->host_numeric_address() == "192.168.1.2");
    CHECK(join->host_port() == 45000U);
    CHECK(join->expires_at() == host->expires_at());
    CHECK(join->confirmation_code().size() == 6U);

    auto request = std::vector<std::uint8_t>(join->request_record().begin(), join->request_record().end());
    const auto candidate = host->receive_request(request, now + 2s);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::LocalDropPeerConfirmation>(candidate));
    CHECK(std::get<nudglet::diagnostics::LocalDropPeerConfirmation>(candidate).device_name == "Tablet");
    CHECK(std::get<nudglet::diagnostics::LocalDropPeerConfirmation>(candidate).confirmation_code ==
          join->confirmation_code());

    CHECK(std::holds_alternative<OperationError>(host->confirm_peer("000000", true, now + 3s)));
    const auto approval = host->confirm_peer(join->confirmation_code(), true, now + 3s);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(approval));
    const auto host_info = join->receive_approval(std::get<std::vector<std::uint8_t>>(approval), now + 3s);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::LocalDropPeerConfirmation>(host_info));
    CHECK(std::holds_alternative<OperationError>(join->confirm_peer("000000", true, now + 4s)));
    const auto commit = join->confirm_peer(join->confirmation_code(), true, now + 4s);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(commit));
    const auto ack = host->receive_commit(std::get<std::vector<std::uint8_t>>(commit), now + 5s);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(ack));
    CHECK_FALSE(std::holds_alternative<std::unique_ptr<nudglet::diagnostics::SecureLocalDropSession>>(
        join->receive_acknowledgement(std::get<std::vector<std::uint8_t>>(ack), now + 5s)));
    REQUIRE(std::get<bool>(join->mark_commit_sent(now + 5s)));
    const auto host_session = host->acknowledgement_sent(now + 5s);
    const auto join_session = join->receive_acknowledgement(std::get<std::vector<std::uint8_t>>(ack), now + 5s);
    REQUIRE(std::holds_alternative<std::unique_ptr<nudglet::diagnostics::SecureLocalDropSession>>(host_session));
    REQUIRE(std::holds_alternative<std::unique_ptr<nudglet::diagnostics::SecureLocalDropSession>>(join_session));
    CHECK(std::get<std::unique_ptr<nudglet::diagnostics::SecureLocalDropSession>>(host_session)->is_host());
    CHECK_FALSE(std::get<std::unique_ptr<nudglet::diagnostics::SecureLocalDropSession>>(join_session)->is_host());
    const auto& host_secure = std::get<std::unique_ptr<nudglet::diagnostics::SecureLocalDropSession>>(host_session);
    const auto& join_secure = std::get<std::unique_ptr<nudglet::diagnostics::SecureLocalDropSession>>(join_session);
    CHECK(host_secure->peer_device_name() == "Tablet");
    CHECK(join_secure->peer_device_name() == "Desktop");
    CHECK(host_secure->peer_device_id().size() == 64U);
    // Each session reports the fingerprint of the ephemeral key of *its* peer, so the host sees
    // the joiner's key and the joiner sees the host's key: equal ids would mean a session exposed
    // its own key instead of the peer's.
    CHECK(join_secure->peer_device_id().size() == 64U);
    CHECK(host_secure->peer_device_id() != join_secure->peer_device_id());
    CHECK(host_secure->paired_peer_verified());
    CHECK(host_secure->peer_explicitly_confirmed());
    CHECK(host_secure->encrypted_transport());
    CHECK(join_secure->paired_peer_verified());
    CHECK(join_secure->peer_explicitly_confirmed());
    CHECK(join_secure->encrypted_transport());
    CHECK(std::holds_alternative<OperationError>(join->receive_acknowledgement(
        std::get<std::vector<std::uint8_t>>(ack), now + 6s)));
}

TEST_CASE("local drop rejects forged pairing requests, stale invitations, and replayed control records") {
    const auto now = std::chrono::system_clock::now();
    auto host_result = LocalDropHostPairing::create("Desktop", "10.0.0.4", 45001, 45s, now);
    REQUIRE(std::holds_alternative<std::unique_ptr<LocalDropHostPairing>>(host_result));
    auto host = std::get<std::unique_ptr<LocalDropHostPairing>>(std::move(host_result));
    auto join_result = LocalDropJoinPairing::begin(host->qr_payload(), "Laptop", now + 1s);
    REQUIRE(std::holds_alternative<std::unique_ptr<LocalDropJoinPairing>>(join_result));
    auto join = std::get<std::unique_ptr<LocalDropJoinPairing>>(std::move(join_result));
    auto forged = std::vector<std::uint8_t>(join->request_record().begin(), join->request_record().end());
    forged.back() ^= 0x80U;
    CHECK(std::holds_alternative<OperationError>(host->receive_request(forged, now + 2s)));
    const auto valid = std::vector<std::uint8_t>(join->request_record().begin(), join->request_record().end());
    REQUIRE(std::holds_alternative<nudglet::diagnostics::LocalDropPeerConfirmation>(host->receive_request(valid, now + 2s)));
    CHECK(std::holds_alternative<OperationError>(host->receive_request(valid, now + 2s)));

    auto expired_host_result = LocalDropHostPairing::create("Old", "127.0.0.1", 45002, 30s, now);
    REQUIRE(std::holds_alternative<std::unique_ptr<LocalDropHostPairing>>(expired_host_result));
    auto expired_host = std::get<std::unique_ptr<LocalDropHostPairing>>(std::move(expired_host_result));
    CHECK(std::holds_alternative<OperationError>(
        LocalDropJoinPairing::begin(expired_host->qr_payload(), "Late", now + 31s)));
}

TEST_CASE("local drop authenticates declines from either device and clears cancelled invitations") {
    const auto now = std::chrono::system_clock::now();
    auto host = take_value(LocalDropHostPairing::create("Desk", "192.168.1.20", 49211, 2min, now));
    auto join = take_value(LocalDropJoinPairing::begin(host->qr_payload(), "Laptop", now + 1s));
    const auto request = std::vector<std::uint8_t>(join->request_record().begin(), join->request_record().end());
    const auto candidate = host->receive_request(request, now + 2s);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::LocalDropPeerConfirmation>(candidate));
    const auto host_decline = take_value(host->confirm_peer(
        std::get<nudglet::diagnostics::LocalDropPeerConfirmation>(candidate).confirmation_code, false, now + 3s));
    CHECK(std::holds_alternative<OperationError>(join->receive_approval(host_decline, now + 4s)));
    join->cancel();
    host->cancel();
    CHECK(join->request_record().empty());
    CHECK(host->qr_payload().empty());

    auto second_host = take_value(LocalDropHostPairing::create("Desk", "192.168.1.21", 49212, 2min, now + 10s));
    auto second_join = take_value(LocalDropJoinPairing::begin(second_host->qr_payload(), "Laptop", now + 11s));
    const auto second_request = std::vector<std::uint8_t>(second_join->request_record().begin(), second_join->request_record().end());
    const auto second_candidate = second_host->receive_request(second_request, now + 12s);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::LocalDropPeerConfirmation>(second_candidate));
    const auto approval = take_value(second_host->confirm_peer(
        std::get<nudglet::diagnostics::LocalDropPeerConfirmation>(second_candidate).confirmation_code,
        true, now + 13s));
    const auto authenticated_host = second_join->receive_approval(approval, now + 14s);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::LocalDropPeerConfirmation>(authenticated_host));
    const auto join_decline = take_value(second_join->confirm_peer(
        std::get<nudglet::diagnostics::LocalDropPeerConfirmation>(authenticated_host).confirmation_code,
        false, now + 15s));
    CHECK(std::holds_alternative<OperationError>(second_host->receive_commit(join_decline, now + 16s)));
    second_join->cancel();
    second_host->cancel();
}

TEST_CASE("local drop streams encrypted chunks and commits only after matching size and SHA-256") {
    const auto now = std::chrono::system_clock::now();
    auto pair = pair_devices(now);
    REQUIRE(pair.host_session->active(now + 6s));
    REQUIRE(pair.join_session->active(now + 6s));
    auto sender_result = LocalDropTransferSender::begin(*pair.join_session, hello_manifest(), now + 6s);
    REQUIRE(std::holds_alternative<std::unique_ptr<nudglet::diagnostics::LocalDropTransferStart>>(sender_result));
    auto sender_start = std::get<std::unique_ptr<nudglet::diagnostics::LocalDropTransferStart>>(std::move(sender_result));
    MemoryStagingSink sink;
    LocalDropTransferReceiver receiver(*pair.host_session, sink);
    const auto offer = receiver.receive(sender_start->encrypted_manifest_record, now + 6s);
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(offer));
    CHECK(std::get<LocalDropTransferProgress>(offer).state == LocalDropTransferState::receiving);
    CHECK(sink.began);

    const std::array<std::uint8_t, 2> first{'h', 'e'};
    const std::array<std::uint8_t, 2> second{'l', 'l'};
    const std::array<std::uint8_t, 1> third{'o'};
    const auto first_record = sender_start->sender.push_chunk(first, now + 7s);
    const auto second_record = sender_start->sender.push_chunk(second, now + 8s);
    const auto third_record = sender_start->sender.push_chunk(third, now + 9s);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(first_record));
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(second_record));
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(third_record));
    CHECK(std::get<LocalDropTransferProgress>(receiver.receive(std::get<std::vector<std::uint8_t>>(first_record), now + 7s)).bytes_received == 2U);
    CHECK(std::get<LocalDropTransferProgress>(receiver.receive(std::get<std::vector<std::uint8_t>>(second_record), now + 8s)).bytes_received == 4U);
    CHECK(std::get<LocalDropTransferProgress>(receiver.receive(std::get<std::vector<std::uint8_t>>(third_record), now + 9s)).chunks_received == 3U);

    const auto finished = sender_start->sender.finish(now + 10s);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(finished));
    const auto complete = receiver.receive(std::get<std::vector<std::uint8_t>>(finished), now + 10s);
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(complete));
    CHECK(std::get<LocalDropTransferProgress>(complete).state == LocalDropTransferState::completed);
    CHECK(sink.committed);
    CHECK(sink.manifest.reference_id.empty());
    CHECK(sink.manifest.payload_kind == LocalDropManifest::PayloadKind::operation_result);
    CHECK((sink.data == std::vector<std::uint8_t>{'h', 'e', 'l', 'l', 'o'}));
    const auto receipt = receiver.completion_receipt(now + 11s);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(receipt));
    CHECK(std::get<bool>(sender_start->sender.receive_completion_receipt(
        std::get<std::vector<std::uint8_t>>(receipt), now + 11s)));
    CHECK(std::holds_alternative<OperationError>(sender_start->sender.receive_completion_receipt(
        std::get<std::vector<std::uint8_t>>(receipt), now + 12s)));

    LocalDropManifest empty_manifest;
    empty_manifest.display_name = "empty.txt";
    empty_manifest.media_type = "text/plain";
    empty_manifest.sha256 = {0xe3U, 0xb0U, 0xc4U, 0x42U, 0x98U, 0xfcU, 0x1cU, 0x14U,
                             0x9aU, 0xfbU, 0xf4U, 0xc8U, 0x99U, 0x6fU, 0xb9U, 0x24U,
                             0x27U, 0xaeU, 0x41U, 0xe4U, 0x64U, 0x9bU, 0x93U, 0x4cU,
                             0xa4U, 0x95U, 0x99U, 0x1bU, 0x78U, 0x52U, 0xb8U, 0x55U};
    auto empty_sender_result = LocalDropTransferSender::begin(*pair.join_session, empty_manifest, now + 13s);
    REQUIRE(std::holds_alternative<std::unique_ptr<nudglet::diagnostics::LocalDropTransferStart>>(empty_sender_result));
    auto empty_sender = std::get<std::unique_ptr<nudglet::diagnostics::LocalDropTransferStart>>(std::move(empty_sender_result));
    MemoryStagingSink empty_sink;
    LocalDropTransferReceiver empty_receiver(*pair.host_session, empty_sink);
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(
        empty_receiver.receive(empty_sender->encrypted_manifest_record, now + 13s)));
    const auto empty_completion = empty_sender->sender.finish(now + 14s);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(empty_completion));
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(
        empty_receiver.receive(std::get<std::vector<std::uint8_t>>(empty_completion), now + 14s)));
    CHECK(empty_sink.committed);
    CHECK(empty_sink.data.empty());
    const auto empty_receipt = empty_receiver.completion_receipt(now + 15s);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(empty_receipt));
    CHECK(std::get<bool>(empty_sender->sender.receive_completion_receipt(
        std::get<std::vector<std::uint8_t>>(empty_receipt), now + 15s)));
}

TEST_CASE("local drop rejects encrypted record tampering and replay without retaining staged bytes") {
    const auto now = std::chrono::system_clock::now();
    auto pair = pair_devices(now);
    auto sender_result = LocalDropTransferSender::begin(*pair.join_session, hello_manifest(), now + 6s);
    REQUIRE(std::holds_alternative<std::unique_ptr<nudglet::diagnostics::LocalDropTransferStart>>(sender_result));
    auto start = std::get<std::unique_ptr<nudglet::diagnostics::LocalDropTransferStart>>(std::move(sender_result));
    MemoryStagingSink sink;
    LocalDropTransferReceiver receiver(*pair.host_session, sink);
    const auto offer = start->encrypted_manifest_record;
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(receiver.receive(offer, now + 6s)));
    CHECK(std::holds_alternative<OperationError>(receiver.receive(offer, now + 7s)));
    CHECK(receiver.progress().state == LocalDropTransferState::failed);
    CHECK(sink.discard_count == 1U);

    auto other_pair = pair_devices(now + 20s);
    auto other_sender_result = LocalDropTransferSender::begin(*other_pair.join_session, hello_manifest(), now + 26s);
    REQUIRE(std::holds_alternative<std::unique_ptr<nudglet::diagnostics::LocalDropTransferStart>>(other_sender_result));
    auto other_start = std::get<std::unique_ptr<nudglet::diagnostics::LocalDropTransferStart>>(std::move(other_sender_result));
    MemoryStagingSink other_sink;
    LocalDropTransferReceiver other_receiver(*other_pair.host_session, other_sink);
    auto damaged = other_start->encrypted_manifest_record;
    damaged.back() ^= 0x01U;
    CHECK(std::holds_alternative<OperationError>(other_receiver.receive(damaged, now + 26s)));
    CHECK(other_sink.began == false);
    CHECK(other_receiver.progress().state == LocalDropTransferState::failed);

    auto receipt_pair = pair_devices(now + 40s);
    auto receipt_sender_result = LocalDropTransferSender::begin(*receipt_pair.join_session, hello_manifest(), now + 46s);
    REQUIRE(std::holds_alternative<std::unique_ptr<nudglet::diagnostics::LocalDropTransferStart>>(receipt_sender_result));
    auto receipt_sender = std::get<std::unique_ptr<nudglet::diagnostics::LocalDropTransferStart>>(std::move(receipt_sender_result));
    MemoryStagingSink receipt_sink;
    LocalDropTransferReceiver receipt_receiver(*receipt_pair.host_session, receipt_sink);
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(
        receipt_receiver.receive(receipt_sender->encrypted_manifest_record, now + 46s)));
    const std::array<std::uint8_t, 2> receipt_chunk1{'h', 'e'};
    const std::array<std::uint8_t, 2> receipt_chunk2{'l', 'l'};
    const std::array<std::uint8_t, 1> receipt_chunk3{'o'};
    const auto record1 = receipt_sender->sender.push_chunk(receipt_chunk1, now + 47s);
    const auto record2 = receipt_sender->sender.push_chunk(receipt_chunk2, now + 48s);
    const auto record3 = receipt_sender->sender.push_chunk(receipt_chunk3, now + 49s);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(record1));
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(record2));
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(record3));
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(
        receipt_receiver.receive(std::get<std::vector<std::uint8_t>>(record1), now + 47s)));
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(
        receipt_receiver.receive(std::get<std::vector<std::uint8_t>>(record2), now + 48s)));
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(
        receipt_receiver.receive(std::get<std::vector<std::uint8_t>>(record3), now + 49s)));
    const auto completion = receipt_sender->sender.finish(now + 50s);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(completion));
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(
        receipt_receiver.receive(std::get<std::vector<std::uint8_t>>(completion), now + 50s)));
    const auto encrypted_receipt = receipt_receiver.completion_receipt(now + 51s);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(encrypted_receipt));
    auto damaged_receipt = std::get<std::vector<std::uint8_t>>(encrypted_receipt);
    damaged_receipt.back() ^= 0x40U;
    CHECK(std::holds_alternative<OperationError>(receipt_sender->sender.receive_completion_receipt(
        damaged_receipt, now + 51s)));
}

TEST_CASE("local drop discards uncommitted staging data on cancellation, expiration, or digest mismatch") {
    const auto now = std::chrono::system_clock::now();
    auto pair = pair_devices(now);
    auto manifest = hello_manifest();
    manifest.sha256[0] ^= 0x01U;
    auto sender_result = LocalDropTransferSender::begin(*pair.join_session, manifest, now + 6s);
    REQUIRE(std::holds_alternative<std::unique_ptr<nudglet::diagnostics::LocalDropTransferStart>>(sender_result));
    auto start = std::get<std::unique_ptr<nudglet::diagnostics::LocalDropTransferStart>>(std::move(sender_result));
    MemoryStagingSink sink;
    LocalDropTransferReceiver receiver(*pair.host_session, sink);
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(receiver.receive(start->encrypted_manifest_record, now + 6s)));
    const std::array<std::uint8_t, 2> first{'h', 'e'};
    const auto chunk = start->sender.push_chunk(first, now + 7s);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(chunk));
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(receiver.receive(std::get<std::vector<std::uint8_t>>(chunk), now + 7s)));
    const auto cancel_record = start->sender.cancel(now + 8s);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(cancel_record));
    const auto cancelled = receiver.receive(std::get<std::vector<std::uint8_t>>(cancel_record), now + 8s);
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(cancelled));
    CHECK(std::get<LocalDropTransferProgress>(cancelled).state == LocalDropTransferState::cancelled);
    CHECK(sink.discard_count == 1U);
    CHECK(sink.data.empty());

    auto mismatch_pair = pair_devices(now + 20s);
    auto mismatch_manifest = hello_manifest();
    mismatch_manifest.sha256[1] ^= 0x80U;
    auto mismatch_sender_result = LocalDropTransferSender::begin(*mismatch_pair.join_session, mismatch_manifest, now + 26s);
    REQUIRE(std::holds_alternative<std::unique_ptr<nudglet::diagnostics::LocalDropTransferStart>>(mismatch_sender_result));
    auto mismatch_sender = std::get<std::unique_ptr<nudglet::diagnostics::LocalDropTransferStart>>(std::move(mismatch_sender_result));
    MemoryStagingSink mismatch_sink;
    LocalDropTransferReceiver mismatch_receiver(*mismatch_pair.host_session, mismatch_sink);
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(
        mismatch_receiver.receive(mismatch_sender->encrypted_manifest_record, now + 26s)));
    const std::array<std::uint8_t, 2> part1{'h', 'e'};
    const std::array<std::uint8_t, 2> part2{'l', 'l'};
    const std::array<std::uint8_t, 1> part3{'o'};
    const auto mismatch_chunk1 = mismatch_sender->sender.push_chunk(part1, now + 27s);
    const auto mismatch_chunk2 = mismatch_sender->sender.push_chunk(part2, now + 28s);
    const auto mismatch_chunk3 = mismatch_sender->sender.push_chunk(part3, now + 29s);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(mismatch_chunk1));
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(mismatch_chunk2));
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(mismatch_chunk3));
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(
        mismatch_receiver.receive(std::get<std::vector<std::uint8_t>>(mismatch_chunk1), now + 27s)));
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(
        mismatch_receiver.receive(std::get<std::vector<std::uint8_t>>(mismatch_chunk2), now + 28s)));
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(
        mismatch_receiver.receive(std::get<std::vector<std::uint8_t>>(mismatch_chunk3), now + 29s)));
    CHECK(std::holds_alternative<OperationError>(mismatch_sender->sender.finish(now + 30s)));
    const auto mismatch_cancel = mismatch_sender->sender.cancel(now + 31s);
    REQUIRE(std::holds_alternative<std::vector<std::uint8_t>>(mismatch_cancel));
    const auto mismatch_cancelled = mismatch_receiver.receive(std::get<std::vector<std::uint8_t>>(mismatch_cancel), now + 31s);
    REQUIRE(std::holds_alternative<LocalDropTransferProgress>(mismatch_cancelled));
    CHECK(std::get<LocalDropTransferProgress>(mismatch_cancelled).state == LocalDropTransferState::cancelled);
    CHECK(mismatch_sink.discard_count == 1U);
    CHECK(mismatch_sink.data.empty());
}

TEST_CASE("local drop refuses unsafe names, malformed endpoints, oversized manifests, and expired sessions") {
    const auto now = std::chrono::system_clock::now();
    CHECK(std::holds_alternative<OperationError>(LocalDropHostPairing::create("Desktop", "example.com", 42000, 2min, now)));
    CHECK(std::holds_alternative<OperationError>(LocalDropHostPairing::create("Desktop", "192.168.1.300", 42000, 2min, now)));
    CHECK(std::holds_alternative<OperationError>(LocalDropHostPairing::create("Desktop", ":1:2:3:4:5:6:7:8", 42000, 2min, now)));
    CHECK(std::holds_alternative<OperationError>(LocalDropHostPairing::create("Desktop", "1:2:3:4:5:6:7:8:", 42000, 2min, now)));
    auto pair = pair_devices(now);

    auto unsafe = hello_manifest();
    unsafe.display_name = "../secret.txt";
    CHECK(std::holds_alternative<OperationError>(LocalDropTransferSender::begin(*pair.join_session, unsafe, now + 6s)));
    auto oversized = hello_manifest();
    oversized.total_bytes = nudglet::diagnostics::kLocalDropMaximumTransferBytes + 1U;
    CHECK(std::holds_alternative<OperationError>(LocalDropTransferSender::begin(*pair.join_session, oversized, now + 6s)));
    CHECK_FALSE(pair.host_session->active(pair.host_session->expires_at()));
    MemoryStagingSink sink;
    LocalDropTransferReceiver receiver(*pair.host_session, sink);
    CHECK(std::holds_alternative<OperationError>(receiver.receive({}, pair.host_session->expires_at())));
    CHECK(receiver.progress().state == LocalDropTransferState::expired);
}

} // namespace
