// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/cross_device_handoff.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using namespace nudglet::diagnostics;

template <typename T> T value_of(const OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<T>(result));
    return std::get<T>(result);
}

[[nodiscard]] std::int64_t current_unix_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

[[nodiscard]] std::vector<CrossDeviceHandoffPayload> sample_payloads() {
    return {
        {"file-1", CrossDeviceHandoffFile{"notes.txt", "text/plain", {'f', 'i', 'l', 'e'},
                                          CrossDeviceHandoffPrivacy::personal_data}},
        {"text-1", CrossDeviceHandoffText{"Quarterly notes", CrossDeviceHandoffPrivacy::public_content}},
        {"link-1", CrossDeviceHandoffLink{"https://example.test/item/1", CrossDeviceHandoffPrivacy::personal_data}},
        {"image-1", CrossDeviceHandoffImage{"diagram.png", "image/png", {0x89U, 0x50U, 0x4eU, 0x47U},
                                            CrossDeviceHandoffPrivacy::sensitive_data}},
        {"result-1", CrossDeviceHandoffOperationResult{"image.audit", "{\"findings\":2}",
                                                       CrossDeviceHandoffPrivacy::personal_data}},
    };
}

[[nodiscard]] CrossDeviceHandoffManifest sample_manifest(const std::vector<CrossDeviceHandoffPayload>& payloads,
                                                         std::int64_t now) {
    return value_of(create_cross_device_handoff_manifest("session-01", now, now + 5 * 60 * 1000, payloads));
}

[[nodiscard]] CrossDeviceHandoffSelection selection_of(std::initializer_list<std::string> ids) {
    return CrossDeviceHandoffSelection{std::vector<std::string>(ids), true, true};
}

[[nodiscard]] std::vector<CrossDeviceHandoffPayload>
selected_payloads_of(const std::vector<CrossDeviceHandoffPayload>& payloads,
                     const CrossDeviceHandoffSelection& selection) {
    std::vector<CrossDeviceHandoffPayload> selected;
    for (const auto& id : selection.payload_ids) {
        const auto found = std::find_if(payloads.begin(), payloads.end(),
                                        [&id](const auto& payload) { return payload.id == id; });
        if (found != payloads.end()) {
            selected.push_back(*found);
        }
    }
    return selected;
}

struct MockState {
    std::vector<std::string> sent_ids;
    std::vector<std::string> offered_ids;
    std::size_t send_attempts{};
    std::size_t cancel_calls{};
    bool corrupt_receipt{};
    std::optional<std::size_t> fail_on_attempt;
    std::optional<std::size_t> stop_after_successful_sends;
    std::stop_source* stop_source{};
};

class MockSession final : public CrossDeviceHandoffSession {
  public:
    MockSession(CrossDeviceHandoffPeerAcceptance acceptance, std::shared_ptr<MockState> state)
        : acceptance_(std::move(acceptance)), state_(std::move(state)) {}

    [[nodiscard]] const CrossDeviceHandoffPeerAcceptance& acceptance() const noexcept override {
        return acceptance_;
    }

    [[nodiscard]] OperationResult<CrossDeviceHandoffPayloadReceipt>
    send_payload(const CrossDeviceHandoffPayloadDescriptor& descriptor, std::span<const std::uint8_t> bytes,
                 std::stop_token cancellation) override {
        ++state_->send_attempts;
        if (cancellation.stop_requested() ||
            (state_->fail_on_attempt.has_value() && *state_->fail_on_attempt == state_->send_attempts)) {
            return OperationError{cancellation.stop_requested() ? OperationErrorCode::cancelled
                                                                : OperationErrorCode::io_error,
                                  "Mock transfer failure"};
        }
        state_->sent_ids.push_back(descriptor.id);
        CrossDeviceHandoffPayloadReceipt receipt{descriptor.id, static_cast<std::uint64_t>(bytes.size()),
                                                  descriptor.sha256, true};
        if (state_->corrupt_receipt) {
            receipt.sha256.assign(64U, '0');
        }
        if (state_->stop_source != nullptr && state_->stop_after_successful_sends.has_value() &&
            state_->sent_ids.size() == *state_->stop_after_successful_sends) {
            state_->stop_source->request_stop();
        }
        return receipt;
    }

    void cancel() noexcept override { ++state_->cancel_calls; }

  private:
    CrossDeviceHandoffPeerAcceptance acceptance_;
    std::shared_ptr<MockState> state_;
};

class MockTransport final : public CrossDeviceHandoffTransportAdapter {
  public:
    std::shared_ptr<MockState> state = std::make_shared<MockState>();
    bool paired{true};
    bool receiver_confirmed{true};
    bool encrypted{true};
    bool corrupt_manifest_digest{};
    bool reject_open{};
    std::optional<std::vector<std::string>> accepted_ids;
    std::int64_t session_expiry_delta_ms{60'000};

    [[nodiscard]] OperationResult<std::unique_ptr<CrossDeviceHandoffSession>>
    open_session(const CrossDeviceHandoffManifest& manifest, const CrossDeviceHandoffSelection& selection,
                 std::stop_token cancellation) override {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Cancelled"};
        }
        if (reject_open) {
            return OperationError{OperationErrorCode::permission_denied, "Rejected"};
        }
        state->offered_ids.clear();
        for (const auto& descriptor : manifest.payloads) {
            state->offered_ids.push_back(descriptor.id);
        }
        CrossDeviceHandoffPeerAcceptance acceptance;
        acceptance.peer_device_id = "desktop-02";
        acceptance.manifest_sha256 = manifest.sha256;
        if (corrupt_manifest_digest) {
            acceptance.manifest_sha256.assign(64U, '0');
        }
        acceptance.accepted_payload_ids = accepted_ids.value_or(selection.payload_ids);
        acceptance.session_expires_at_unix_ms = manifest.expires_at_unix_ms;
        if (session_expiry_delta_ms < manifest.expires_at_unix_ms - manifest.created_at_unix_ms) {
            acceptance.session_expires_at_unix_ms = manifest.created_at_unix_ms + session_expiry_delta_ms;
        }
        acceptance.paired_peer_verified = paired;
        acceptance.peer_explicitly_confirmed = receiver_confirmed;
        acceptance.encrypted_transport = encrypted;
        return std::unique_ptr<CrossDeviceHandoffSession>(new MockSession(std::move(acceptance), state));
    }
};

TEST_CASE("Cross-device handoff manifests cover all typed payloads without embedding content") {
    const auto now = current_unix_ms();
    const auto payloads = sample_payloads();
    const auto manifest = sample_manifest(payloads, now);
    REQUIRE(manifest.payloads.size() == 5U);
    CHECK(manifest.payloads[0].kind == CrossDeviceHandoffKind::file);
    CHECK(manifest.payloads[1].kind == CrossDeviceHandoffKind::text);
    CHECK(manifest.payloads[2].kind == CrossDeviceHandoffKind::link);
    CHECK(manifest.payloads[3].kind == CrossDeviceHandoffKind::image);
    CHECK(manifest.payloads[4].kind == CrossDeviceHandoffKind::operation_result);
    CHECK(manifest.payloads[3].privacy == CrossDeviceHandoffPrivacy::sensitive_data);

    auto to_serialize = manifest;
    const auto serialized = value_of(serialize_cross_device_handoff_manifest(to_serialize));
    CHECK(serialized.find("Quarterly notes") == std::string::npos);
    CHECK(serialized.find("https://example.test/item/1") == std::string::npos);
    CHECK(serialized.find("findings") == std::string::npos);
    const auto parsed = value_of(parse_cross_device_handoff_manifest(serialized));
    CHECK(parsed.sha256 == manifest.sha256);
    CHECK(parsed.session_id == manifest.session_id);
    CHECK(parsed.payloads.size() == manifest.payloads.size());
    CHECK(value_of(verify_cross_device_handoff_payloads(parsed, selection_of({"file-1", "text-1", "link-1", "image-1",
                                                                            "result-1"}),
                                                         payloads)));
}

TEST_CASE("Cross-device handoff rejects manifest tampering, unknown fields, and unsafe file names") {
    const auto now = current_unix_ms();
    const auto payloads = sample_payloads();
    auto manifest = sample_manifest(payloads, now);
    auto serialized = value_of(serialize_cross_device_handoff_manifest(manifest));
    const auto name_position = serialized.find("notes.txt");
    REQUIRE(name_position != std::string::npos);
    serialized.replace(name_position, std::string_view("notes.txt").size(), "../secret.txt");
    CHECK(std::holds_alternative<OperationError>(parse_cross_device_handoff_manifest(serialized)));

    auto unsafe = payloads;
    std::get<CrossDeviceHandoffFile>(unsafe[0].content).filename = "..\\secret.txt";
    CHECK(std::holds_alternative<OperationError>(
        create_cross_device_handoff_manifest("session-02", now, now + 60'000, unsafe)));

    const auto valid_json = value_of(serialize_cross_device_handoff_manifest(manifest));
    const auto insertion = valid_json.find("\"version\":1");
    REQUIRE(insertion != std::string::npos);
    auto unknown = valid_json;
    unknown.insert(insertion, "\"extra\":true,");
    CHECK(std::holds_alternative<OperationError>(parse_cross_device_handoff_manifest(unknown)));

    auto duplicate = valid_json;
    const auto version_end = duplicate.find("\"version\":1") + std::string_view("\"version\":1").size();
    duplicate.insert(version_end, ",\"version\":1");
    CHECK(std::holds_alternative<OperationError>(parse_cross_device_handoff_manifest(duplicate)));

    auto changed_but_safe = valid_json;
    const auto safe_name_position = changed_but_safe.find("notes.txt");
    REQUIRE(safe_name_position != std::string::npos);
    changed_but_safe.replace(safe_name_position, std::string_view("notes.txt").size(), "Notes.txt");
    CHECK(std::holds_alternative<OperationError>(parse_cross_device_handoff_manifest(changed_but_safe)));
}

TEST_CASE("Cross-device handoff requires explicit sender selection and privacy consent") {
    const auto now = current_unix_ms();
    const std::vector<CrossDeviceHandoffPayload> payloads{
        {"regular", CrossDeviceHandoffText{"ordinary", CrossDeviceHandoffPrivacy::personal_data}},
        {"sensitive", CrossDeviceHandoffText{"private", CrossDeviceHandoffPrivacy::sensitive_data}},
        {"restricted", CrossDeviceHandoffText{"blocked", CrossDeviceHandoffPrivacy::restricted}},
    };
    const auto manifest = sample_manifest(payloads, now);
    CHECK(std::holds_alternative<OperationError>(
        validate_cross_device_handoff_selection(manifest, CrossDeviceHandoffSelection{{"regular"}, false, false}, now)));
    CHECK(std::holds_alternative<OperationError>(
        validate_cross_device_handoff_selection(manifest, CrossDeviceHandoffSelection{{}, true, false}, now)));
    CHECK(std::holds_alternative<OperationError>(
        validate_cross_device_handoff_selection(manifest, CrossDeviceHandoffSelection{{"sensitive"}, true, false}, now)));
    CHECK(value_of(validate_cross_device_handoff_selection(
        manifest, CrossDeviceHandoffSelection{{"regular", "sensitive"}, true, true}, now)));
    CHECK(std::holds_alternative<OperationError>(validate_cross_device_handoff_selection(
        manifest, CrossDeviceHandoffSelection{{"restricted"}, true, true}, now)));
    CHECK(std::holds_alternative<OperationError>(validate_cross_device_handoff_selection(
        manifest, CrossDeviceHandoffSelection{{"regular"}, true, false}, manifest.expires_at_unix_ms)));
}

TEST_CASE("Cross-device handoff verifies payload type, size, and SHA-256 before opening transport") {
    const auto now = current_unix_ms();
    auto payloads = sample_payloads();
    const auto manifest = sample_manifest(payloads, now);
    const auto selection = selection_of({"text-1"});
    auto altered = payloads;
    std::get<CrossDeviceHandoffText>(altered[1].content).text = "modified text";
    const auto altered_selected = selected_payloads_of(altered, selection);
    CHECK(std::holds_alternative<OperationError>(verify_cross_device_handoff_payloads(
        manifest, selection, altered_selected)));
    altered = payloads;
    altered[1].id = "unknown";
    const auto missing_selected = selected_payloads_of(altered, selection);
    CHECK(std::holds_alternative<OperationError>(verify_cross_device_handoff_payloads(
        manifest, selection, missing_selected)));

    MockTransport transport;
    const auto report = transfer_cross_device_handoff(manifest, selection, altered_selected, now, transport);
    CHECK(report.status == CrossDeviceHandoffTransferStatus::failed);
    CHECK(transport.state->send_attempts == 0U);
}

TEST_CASE("Cross-device handoff requires the paired peer to confirm the exact encrypted session") {
    const auto now = current_unix_ms();
    const auto payloads = sample_payloads();
    const auto manifest = sample_manifest(payloads, now);
    const auto selection = selection_of({"text-1"});
    const auto selected_data = selected_payloads_of(payloads, selection);

    MockTransport unpaired;
    unpaired.paired = false;
    auto report = transfer_cross_device_handoff(manifest, selection, selected_data, now, unpaired);
    CHECK(report.status == CrossDeviceHandoffTransferStatus::failed);
    CHECK(unpaired.state->sent_ids.empty());
    CHECK(unpaired.state->cancel_calls == 1U);

    MockTransport unencrypted;
    unencrypted.encrypted = false;
    report = transfer_cross_device_handoff(manifest, selection, selected_data, now, unencrypted);
    CHECK(report.status == CrossDeviceHandoffTransferStatus::failed);
    CHECK(unencrypted.state->sent_ids.empty());

    MockTransport not_confirmed;
    not_confirmed.receiver_confirmed = false;
    report = transfer_cross_device_handoff(manifest, selection, selected_data, now, not_confirmed);
    CHECK(report.status == CrossDeviceHandoffTransferStatus::failed);

    MockTransport wrong_payloads;
    wrong_payloads.accepted_ids = std::vector<std::string>{"file-1"};
    report = transfer_cross_device_handoff(manifest, selection, selected_data, now, wrong_payloads);
    CHECK(report.status == CrossDeviceHandoffTransferStatus::failed);

    MockTransport declined;
    declined.reject_open = true;
    report = transfer_cross_device_handoff(manifest, selection, selected_data, now, declined);
    CHECK(report.status == CrossDeviceHandoffTransferStatus::failed);
    CHECK(declined.state->sent_ids.empty());

    MockTransport wrong_hash;
    wrong_hash.corrupt_manifest_digest = true;
    report = transfer_cross_device_handoff(manifest, selection, selected_data, now, wrong_hash);
    CHECK(report.status == CrossDeviceHandoffTransferStatus::failed);

    MockTransport expired_peer_session;
    expired_peer_session.session_expiry_delta_ms = -1;
    report = transfer_cross_device_handoff(manifest, selection, selected_data, now, expired_peer_session);
    CHECK(report.status == CrossDeviceHandoffTransferStatus::expired);
    CHECK(expired_peer_session.state->sent_ids.empty());
}

TEST_CASE("Cross-device handoff completes only after the receiver verifies every payload") {
    const auto now = current_unix_ms();
    const auto payloads = sample_payloads();
    const auto manifest = sample_manifest(payloads, now);
    const auto selection = selection_of({"text-1", "file-1"});
    const auto selected_data = selected_payloads_of(payloads, selection);

    MockTransport transport;
    auto report = transfer_cross_device_handoff(manifest, selection, selected_data, now, transport);
    CHECK(report.status == CrossDeviceHandoffTransferStatus::completed);
    CHECK(report.peer_device_id == "desktop-02");
    REQUIRE(report.payloads.size() == 2U);
    CHECK(report.payloads[0].status == CrossDeviceHandoffPayloadStatus::sent);
    CHECK(report.payloads[0].integrity_verified);
    CHECK(report.payloads[1].status == CrossDeviceHandoffPayloadStatus::sent);
    CHECK(transport.state->sent_ids == selection.payload_ids);
    CHECK(transport.state->offered_ids == selection.payload_ids);

    MockTransport bad_receipt;
    bad_receipt.state->corrupt_receipt = true;
    report = transfer_cross_device_handoff(manifest, selection, selected_data, now, bad_receipt);
    CHECK(report.status == CrossDeviceHandoffTransferStatus::failed);
    CHECK(report.payloads[0].status == CrossDeviceHandoffPayloadStatus::failed);
    CHECK(!report.payloads[0].integrity_verified);
    CHECK(bad_receipt.state->cancel_calls == 1U);
}

TEST_CASE("Cross-device handoff retains partial failures and cancellation in the report") {
    const auto now = current_unix_ms();
    const auto payloads = sample_payloads();
    const auto manifest = sample_manifest(payloads, now);
    const auto selection = selection_of({"text-1", "file-1", "link-1"});
    const auto selected_data = selected_payloads_of(payloads, selection);

    MockTransport partial;
    partial.state->fail_on_attempt = 2U;
    auto report = transfer_cross_device_handoff(manifest, selection, selected_data, now, partial);
    CHECK(report.status == CrossDeviceHandoffTransferStatus::partial_failure);
    CHECK(report.payloads[0].status == CrossDeviceHandoffPayloadStatus::sent);
    CHECK(report.payloads[1].status == CrossDeviceHandoffPayloadStatus::failed);
    CHECK(report.payloads[2].status == CrossDeviceHandoffPayloadStatus::not_sent);

    std::stop_source stop_source;
    MockTransport cancelled;
    cancelled.state->stop_source = &stop_source;
    cancelled.state->stop_after_successful_sends = 1U;
    report = transfer_cross_device_handoff(manifest, selection, selected_data, now, cancelled, stop_source.get_token());
    CHECK(report.status == CrossDeviceHandoffTransferStatus::cancelled);
    CHECK(report.payloads[0].status == CrossDeviceHandoffPayloadStatus::sent);
    CHECK(report.payloads[1].status == CrossDeviceHandoffPayloadStatus::cancelled);
    CHECK(report.payloads[2].status == CrossDeviceHandoffPayloadStatus::cancelled);
    CHECK(cancelled.state->cancel_calls == 1U);

    MockTransport expired;
    report = transfer_cross_device_handoff(manifest, selection, payloads, manifest.expires_at_unix_ms, expired);
    CHECK(report.status == CrossDeviceHandoffTransferStatus::expired);
    CHECK(expired.state->send_attempts == 0U);
}

TEST_CASE("Cross-device handoff accepts only bounded HTTP and HTTPS link payloads") {
    const auto now = current_unix_ms();
    for (const auto& uri : {"file:///etc/passwd", "https://user:secret@example.test/", "https://example.test/a b",
                            "javascript:alert(1)", "https:///missing-host"}) {
        const std::vector<CrossDeviceHandoffPayload> payloads{
            {"link", CrossDeviceHandoffLink{uri, CrossDeviceHandoffPrivacy::personal_data}}};
        CHECK(std::holds_alternative<OperationError>(
            create_cross_device_handoff_manifest("session-03", now, now + 60'000, payloads)));
    }
    const std::vector<CrossDeviceHandoffPayload> valid{
        {"link", CrossDeviceHandoffLink{"https://example.test/ok", CrossDeviceHandoffPrivacy::personal_data}}};
    CHECK(std::holds_alternative<CrossDeviceHandoffManifest>(
        create_cross_device_handoff_manifest("session-04", now, now + 60'000, valid)));
}

} // namespace
