// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/local_network_drop_handoff_adapter.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] bool digest_from_hex(std::string_view value, std::array<std::uint8_t, 32>& output) noexcept {
    if (value.size() != output.size() * 2U) return false;
    const auto digit = [](char ch) -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        return -1;
    };
    for (std::size_t index = 0U; index < output.size(); ++index) {
        const auto high = digit(value[index * 2U]);
        const auto low = digit(value[index * 2U + 1U]);
        if (high < 0 || low < 0) return false;
        output[index] = static_cast<std::uint8_t>((high << 4) | low);
    }
    return true;
}

[[nodiscard]] std::string digest_to_hex(std::span<const std::uint8_t> digest) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result(digest.size() * 2U, '0');
    for (std::size_t index = 0U; index < digest.size(); ++index) {
        result[index * 2U] = digits[(digest[index] >> 4U) & 0x0FU];
        result[index * 2U + 1U] = digits[digest[index] & 0x0FU];
    }
    return result;
}

[[nodiscard]] bool digest_bytes(std::span<const std::uint8_t> bytes,
                                std::array<std::uint8_t, 32>& digest) noexcept {
    unsigned int written = 0U;
    return EVP_Digest(bytes.data(), bytes.size(), digest.data(), &written, EVP_sha256(), nullptr) == 1 &&
           written == digest.size();
}

[[nodiscard]] bool unix_ms_to_time(std::int64_t milliseconds,
                                   std::chrono::system_clock::time_point& output) noexcept {
    if (milliseconds < 0) return false;
    const auto duration = std::chrono::milliseconds{milliseconds};
    if (duration > std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::time_point::max().time_since_epoch()))
        return false;
    output = std::chrono::system_clock::time_point(std::chrono::duration_cast<std::chrono::system_clock::duration>(duration));
    return true;
}

[[nodiscard]] std::int64_t time_to_unix_ms(std::chrono::system_clock::time_point value) noexcept {
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(value.time_since_epoch()).count();
    return milliseconds < 0 ? 0 : milliseconds;
}

[[nodiscard]] OperationResult<LocalDropManifest::PayloadKind>
to_local_kind(CrossDeviceHandoffKind kind) {
    switch (kind) {
    case CrossDeviceHandoffKind::file: return LocalDropManifest::PayloadKind::file;
    case CrossDeviceHandoffKind::text: return LocalDropManifest::PayloadKind::text;
    case CrossDeviceHandoffKind::link: return LocalDropManifest::PayloadKind::link;
    case CrossDeviceHandoffKind::image: return LocalDropManifest::PayloadKind::image;
    case CrossDeviceHandoffKind::operation_result: return LocalDropManifest::PayloadKind::operation_result;
    }
    return failure(OperationErrorCode::invalid_input, "The selected handoff content type is invalid.");
}

[[nodiscard]] OperationResult<LocalDropHandoffPrivacy> to_local_privacy(CrossDeviceHandoffPrivacy privacy) {
    switch (privacy) {
    case CrossDeviceHandoffPrivacy::public_content: return LocalDropHandoffPrivacy::public_content;
    case CrossDeviceHandoffPrivacy::personal_data: return LocalDropHandoffPrivacy::personal_data;
    case CrossDeviceHandoffPrivacy::sensitive_data: return LocalDropHandoffPrivacy::sensitive_data;
    case CrossDeviceHandoffPrivacy::restricted:
        return failure(OperationErrorCode::permission_denied,
                       "Restricted content cannot be offered through a handoff session.");
    }
    return failure(OperationErrorCode::invalid_input, "The selected handoff privacy type is invalid.");
}

[[nodiscard]] const CrossDeviceHandoffPayloadDescriptor* find_descriptor(
    const CrossDeviceHandoffManifest& manifest, std::string_view id) noexcept {
    const auto found = std::find_if(manifest.payloads.begin(), manifest.payloads.end(), [id](const auto& item) {
        return item.id == id;
    });
    return found == manifest.payloads.end() ? nullptr : &*found;
}

[[nodiscard]] OperationResult<bool> send_record_fully(NativeLocalDropRecordTransport& transport,
                                                       std::span<const std::uint8_t> record,
                                                       std::stop_token cancellation) {
    if (cancellation.stop_requested())
        return failure(OperationErrorCode::cancelled, "The handoff was cancelled before a record was sent.");
    try {
        auto sent = transport.send_record(record, cancellation);
        if (std::holds_alternative<OperationError>(sent)) return std::get<OperationError>(std::move(sent));
        if (std::get<std::size_t>(sent) != record.size())
            return failure(OperationErrorCode::io_error, "The local record transport sent an incomplete record.");
        return true;
    } catch (const std::exception&) {
        return failure(OperationErrorCode::io_error, "The local record transport failed while sending a record.");
    } catch (...) {
        return failure(OperationErrorCode::io_error, "The local record transport failed while sending a record.");
    }
}

[[nodiscard]] OperationResult<LocalDropBytes> receive_record(NativeLocalDropRecordTransport& transport,
                                                              std::stop_token cancellation) {
    if (cancellation.stop_requested())
        return failure(OperationErrorCode::cancelled, "The handoff was cancelled before a record was received.");
    try {
        return transport.receive_record(kLocalDropMaximumEncryptedRecordBytes, cancellation);
    } catch (const std::exception&) {
        return failure(OperationErrorCode::io_error, "The local record transport failed while receiving a record.");
    } catch (...) {
        return failure(OperationErrorCode::io_error, "The local record transport failed while receiving a record.");
    }
}

[[nodiscard]] bool descriptor_matches(const CrossDeviceHandoffPayloadDescriptor& left,
                                      const CrossDeviceHandoffPayloadDescriptor& right) noexcept {
    return left.id == right.id && left.kind == right.kind && left.display_name == right.display_name &&
           left.media_type == right.media_type && left.privacy == right.privacy &&
           left.byte_count == right.byte_count && left.sha256 == right.sha256;
}

class LocalDropHandoffSession final : public CrossDeviceHandoffSession {
  public:
    LocalDropHandoffSession(std::unique_ptr<LocalDropHandoffChannel> channel,
                            CrossDeviceHandoffPeerAcceptance acceptance,
                            std::vector<CrossDeviceHandoffPayloadDescriptor> selected)
        : channel_(std::move(channel)), acceptance_(std::move(acceptance)), selected_(std::move(selected)) {}

    ~LocalDropHandoffSession() override { cancel(); }

    [[nodiscard]] const CrossDeviceHandoffPeerAcceptance& acceptance() const noexcept override {
        return acceptance_;
    }

    [[nodiscard]] OperationResult<CrossDeviceHandoffPayloadReceipt>
    send_payload(const CrossDeviceHandoffPayloadDescriptor& descriptor, std::span<const std::uint8_t> bytes,
                 std::stop_token cancellation) override {
        if (cancelled_ || !channel_)
            return failure(OperationErrorCode::cancelled, "The handoff session is no longer active.");
        if (cancellation.stop_requested()) {
            cancel();
            return failure(OperationErrorCode::cancelled, "The handoff was cancelled before payload transfer.");
        }
        auto& secure = channel_->secure_session();
        auto& transport = channel_->record_transport();
        const auto session_active = [&]() noexcept {
            return time_to_unix_ms(std::chrono::system_clock::now()) < acceptance_.session_expires_at_unix_ms &&
                   secure.active();
        };
        if (!session_active() || !secure.paired_peer_verified() || !secure.peer_explicitly_confirmed() ||
            !secure.encrypted_transport()) {
            cancel();
            return failure(OperationErrorCode::permission_denied, "The paired encrypted handoff session expired.");
        }
        const auto expected = std::find_if(selected_.begin(), selected_.end(), [&descriptor](const auto& item) {
            return item.id == descriptor.id;
        });
        if (expected == selected_.end() || !descriptor_matches(*expected, descriptor) ||
            std::find(sent_ids_.begin(), sent_ids_.end(), descriptor.id) != sent_ids_.end() ||
            bytes.size() != descriptor.byte_count || bytes.size() > kLocalDropMaximumHandoffPayloadBytes) {
            cancel();
            return failure(OperationErrorCode::invalid_input,
                           "Payload data does not match the exact receiver-approved handoff descriptor.");
        }
        std::array<std::uint8_t, 32> digest{};
        if (!digest_bytes(bytes, digest) || digest_to_hex(digest) != descriptor.sha256) {
            OPENSSL_cleanse(digest.data(), digest.size());
            cancel();
            return failure(OperationErrorCode::invalid_input,
                           "Payload bytes do not match the receiver-approved SHA-256 digest.");
        }
        OPENSSL_cleanse(digest.data(), digest.size());

        auto kind = to_local_kind(descriptor.kind);
        std::array<std::uint8_t, 32> manifest_digest{};
        if (std::holds_alternative<OperationError>(kind) || !digest_from_hex(descriptor.sha256, manifest_digest)) {
            cancel();
            if (std::holds_alternative<OperationError>(kind)) return std::get<OperationError>(std::move(kind));
            return failure(OperationErrorCode::invalid_input, "The payload digest is not valid SHA-256 hex.");
        }
        LocalDropManifest local_manifest;
        local_manifest.reference_id = descriptor.id;
        local_manifest.payload_kind = std::get<LocalDropManifest::PayloadKind>(kind);
        local_manifest.display_name = descriptor.display_name;
        local_manifest.media_type = descriptor.media_type;
        local_manifest.total_bytes = descriptor.byte_count;
        local_manifest.chunk_bytes = static_cast<std::uint32_t>(kLocalDropMaximumChunkBytes);
        local_manifest.sha256 = manifest_digest;
        OPENSSL_cleanse(manifest_digest.data(), manifest_digest.size());

        auto started = LocalDropTransferSender::begin(secure, std::move(local_manifest));
        if (std::holds_alternative<OperationError>(started)) {
            auto error = std::get<OperationError>(std::move(started));
            cancel();
            return error;
        }
        auto transfer = std::get<std::unique_ptr<LocalDropTransferStart>>(std::move(started));
        if (!transfer) {
            cancel();
            return failure(OperationErrorCode::internal_error, "The local transfer could not be started.");
        }
        auto sent = send_record_fully(transport, transfer->encrypted_manifest_record, cancellation);
        if (std::holds_alternative<OperationError>(sent)) {
            const auto error = std::get<OperationError>(std::move(sent));
            cancel();
            return error;
        }

        std::size_t offset = 0U;
        while (offset < bytes.size()) {
            if (cancellation.stop_requested() || !session_active()) {
                auto cancel_record = transfer->sender.cancel();
                if (std::holds_alternative<LocalDropBytes>(cancel_record))
                    (void)send_record_fully(transport, std::get<LocalDropBytes>(cancel_record), {});
                cancel();
                return failure(cancellation.stop_requested() ? OperationErrorCode::cancelled
                                                              : OperationErrorCode::cancelled,
                               "The handoff was cancelled or expired during payload transfer.");
            }
            const auto count = std::min<std::size_t>(kLocalDropMaximumChunkBytes, bytes.size() - offset);
            auto record = transfer->sender.push_chunk(bytes.subspan(offset, count));
            if (std::holds_alternative<OperationError>(record)) {
                const auto error = std::get<OperationError>(std::move(record));
                cancel();
                return error;
            }
            auto chunk_sent = send_record_fully(transport, std::get<LocalDropBytes>(record), cancellation);
            if (std::holds_alternative<OperationError>(chunk_sent)) {
                const auto error = std::get<OperationError>(std::move(chunk_sent));
                cancel();
                return error;
            }
            offset += count;
        }
        if (cancellation.stop_requested() || !session_active()) {
            cancel();
            return failure(OperationErrorCode::cancelled,
                           "The handoff was cancelled or expired before completion.");
        }
        auto final_record = transfer->sender.finish();
        if (std::holds_alternative<OperationError>(final_record)) {
            const auto error = std::get<OperationError>(std::move(final_record));
            cancel();
            return error;
        }
        auto finish_sent = send_record_fully(transport, std::get<LocalDropBytes>(final_record), cancellation);
        if (std::holds_alternative<OperationError>(finish_sent)) {
            const auto error = std::get<OperationError>(std::move(finish_sent));
            cancel();
            return error;
        }
        if (!session_active()) {
            cancel();
            return failure(OperationErrorCode::cancelled,
                           "The handoff expired before the receiver verification receipt arrived.");
        }
        auto receipt_record = receive_record(transport, cancellation);
        if (std::holds_alternative<OperationError>(receipt_record)) {
            const auto error = std::get<OperationError>(std::move(receipt_record));
            cancel();
            return error;
        }
        if (!session_active()) {
            cancel();
            return failure(OperationErrorCode::cancelled,
                           "The handoff expired before the receiver verification receipt arrived.");
        }
        auto verified = transfer->sender.receive_completion_receipt(std::get<LocalDropBytes>(receipt_record));
        if (std::holds_alternative<OperationError>(verified) || !std::get<bool>(verified)) {
            if (std::holds_alternative<OperationError>(verified)) {
                const auto error = std::get<OperationError>(std::move(verified));
                cancel();
                return error;
            }
            cancel();
            return failure(OperationErrorCode::io_error,
                           "The receiver did not commit and verify the selected payload.");
        }
        sent_ids_.push_back(descriptor.id);
        return CrossDeviceHandoffPayloadReceipt{descriptor.id, descriptor.byte_count, descriptor.sha256, true};
    }

    void cancel() noexcept override {
        if (cancelled_) return;
        cancelled_ = true;
        if (channel_) {
            channel_->secure_session().cancel();
            channel_->record_transport().close();
        }
    }

  private:
    std::unique_ptr<LocalDropHandoffChannel> channel_;
    CrossDeviceHandoffPeerAcceptance acceptance_;
    std::vector<CrossDeviceHandoffPayloadDescriptor> selected_;
    std::vector<std::string> sent_ids_;
    bool cancelled_{};
};

} // namespace

LocalNetworkDropHandoffAdapter::LocalNetworkDropHandoffAdapter(LocalDropHandoffChannelProvider& provider) noexcept
    : provider_(&provider) {}

OperationResult<std::unique_ptr<CrossDeviceHandoffSession>> LocalNetworkDropHandoffAdapter::open_session(
    const CrossDeviceHandoffManifest& manifest, const CrossDeviceHandoffSelection& selection,
    std::stop_token cancellation) {
    if (provider_ == nullptr || cancellation.stop_requested())
        return failure(cancellation.stop_requested() ? OperationErrorCode::cancelled
                                                    : OperationErrorCode::internal_error,
                       "The paired handoff session could not be opened.");
    if (selection.payload_ids.empty() || selection.payload_ids.size() > kCrossDeviceHandoffMaximumPayloads ||
        selection.payload_ids.size() != manifest.payloads.size() || !selection.sender_confirmed)
        return failure(OperationErrorCode::invalid_input,
                       "The handoff offer must contain exactly the explicitly selected content.");
    std::array<std::uint8_t, 32> manifest_digest{};
    if (!digest_from_hex(manifest.sha256, manifest_digest))
        return failure(OperationErrorCode::invalid_input, "The selected handoff manifest checksum is invalid.");

    std::vector<std::string> manifest_ids;
    manifest_ids.reserve(manifest.payloads.size());
    for (const auto& descriptor : manifest.payloads) manifest_ids.push_back(descriptor.id);
    auto selected_manifest_ids = selection.payload_ids;
    std::sort(manifest_ids.begin(), manifest_ids.end());
    std::sort(selected_manifest_ids.begin(), selected_manifest_ids.end());
    if (std::adjacent_find(manifest_ids.begin(), manifest_ids.end()) != manifest_ids.end() ||
        manifest_ids != selected_manifest_ids)
        return failure(OperationErrorCode::invalid_input,
                       "The handoff offer must contain each selected descriptor exactly once.");
    bool sensitive = false;
    for (const auto& id : selection.payload_ids) {
        const auto* descriptor = find_descriptor(manifest, id);
        if (descriptor == nullptr) {
            OPENSSL_cleanse(manifest_digest.data(), manifest_digest.size());
            return failure(OperationErrorCode::invalid_input, "The selected handoff descriptor is missing.");
        }
        sensitive = sensitive || descriptor->privacy == CrossDeviceHandoffPrivacy::sensitive_data;
    }
    if (sensitive && !selection.sensitive_content_confirmed) {
        OPENSSL_cleanse(manifest_digest.data(), manifest_digest.size());
        return failure(OperationErrorCode::permission_denied,
                       "Sensitive handoff content requires its separate explicit sender confirmation.");
    }

    OperationResult<std::unique_ptr<LocalDropHandoffChannel>> opened =
        failure(OperationErrorCode::internal_error, "The paired local handoff channel failed.");
    try {
        opened = provider_->open_paired_channel(manifest, selection, cancellation);
    } catch (const std::exception&) {
        OPENSSL_cleanse(manifest_digest.data(), manifest_digest.size());
        return failure(OperationErrorCode::io_error, "The paired local handoff channel failed.");
    } catch (...) {
        OPENSSL_cleanse(manifest_digest.data(), manifest_digest.size());
        return failure(OperationErrorCode::io_error, "The paired local handoff channel failed.");
    }
    if (std::holds_alternative<OperationError>(opened)) {
        OPENSSL_cleanse(manifest_digest.data(), manifest_digest.size());
        return std::get<OperationError>(std::move(opened));
    }
    auto channel = std::get<std::unique_ptr<LocalDropHandoffChannel>>(std::move(opened));
    if (!channel) {
        OPENSSL_cleanse(manifest_digest.data(), manifest_digest.size());
        return failure(OperationErrorCode::internal_error, "The paired local handoff channel is empty.");
    }
    auto& session = channel->secure_session();
    auto& transport = channel->record_transport();
    const auto close_on_error = [&channel]() noexcept {
        if (channel) {
            channel->secure_session().cancel();
            channel->record_transport().close();
        }
    };
    if (cancellation.stop_requested() || !session.active() || !session.paired_peer_verified() ||
        !session.peer_explicitly_confirmed() || !session.encrypted_transport() || session.peer_device_id().empty()) {
        close_on_error();
        OPENSSL_cleanse(manifest_digest.data(), manifest_digest.size());
        return failure(cancellation.stop_requested() ? OperationErrorCode::cancelled
                                                     : OperationErrorCode::permission_denied,
                       "A live, explicitly confirmed encrypted pair is required for handoff.");
    }

    std::chrono::system_clock::time_point manifest_expires;
    if (!unix_ms_to_time(manifest.expires_at_unix_ms, manifest_expires)) {
        close_on_error();
        OPENSSL_cleanse(manifest_digest.data(), manifest_digest.size());
        return failure(OperationErrorCode::invalid_input, "The selected handoff expiration is invalid.");
    }
    auto expires = std::min(manifest_expires, session.expires_at());
    expires = std::chrono::system_clock::time_point(std::chrono::duration_cast<
        std::chrono::system_clock::duration>(std::chrono::milliseconds{time_to_unix_ms(expires)}));
    const auto now = std::chrono::system_clock::now();
    if (expires <= now) {
        close_on_error();
        OPENSSL_cleanse(manifest_digest.data(), manifest_digest.size());
        return failure(OperationErrorCode::cancelled, "The selected handoff session has expired.");
    }

    LocalDropHandoffOffer offer;
    offer.manifest_sha256 = manifest_digest;
    offer.expires_at = expires;
    offer.payloads.reserve(selection.payload_ids.size());
    std::vector<CrossDeviceHandoffPayloadDescriptor> selected;
    selected.reserve(selection.payload_ids.size());
    for (const auto& id : selection.payload_ids) {
        const auto* descriptor = find_descriptor(manifest, id);
        auto kind = to_local_kind(descriptor->kind);
        auto privacy = to_local_privacy(descriptor->privacy);
        std::array<std::uint8_t, 32> payload_digest{};
        if (std::holds_alternative<OperationError>(kind) || std::holds_alternative<OperationError>(privacy) ||
            !digest_from_hex(descriptor->sha256, payload_digest) ||
            descriptor->byte_count > kLocalDropMaximumHandoffPayloadBytes) {
            close_on_error();
            OPENSSL_cleanse(manifest_digest.data(), manifest_digest.size());
            if (std::holds_alternative<OperationError>(kind)) return std::get<OperationError>(std::move(kind));
            if (std::holds_alternative<OperationError>(privacy))
                return std::get<OperationError>(std::move(privacy));
            return failure(OperationErrorCode::invalid_input,
                           "A selected payload exceeds the local encrypted handoff limits.");
        }
        offer.payloads.push_back({descriptor->id, std::get<LocalDropManifest::PayloadKind>(kind),
                                  descriptor->display_name, descriptor->media_type,
                                  std::get<LocalDropHandoffPrivacy>(privacy), descriptor->byte_count,
                                  payload_digest});
        OPENSSL_cleanse(payload_digest.data(), payload_digest.size());
        selected.push_back(*descriptor);
    }
    OPENSSL_cleanse(manifest_digest.data(), manifest_digest.size());

    auto started = LocalDropHandoffOfferSender::begin(session, std::move(offer), now);
    if (std::holds_alternative<OperationError>(started)) {
        const auto error = std::get<OperationError>(std::move(started));
        close_on_error();
        return error;
    }
    auto offer_start = std::get<std::unique_ptr<LocalDropHandoffOfferStart>>(std::move(started));
    if (!offer_start) {
        close_on_error();
        return failure(OperationErrorCode::internal_error, "The encrypted selected-content offer is empty.");
    }
    auto sent = send_record_fully(transport, offer_start->encrypted_offer_record, cancellation);
    if (std::holds_alternative<OperationError>(sent)) {
        const auto error = std::get<OperationError>(std::move(sent));
        close_on_error();
        return error;
    }
    auto decision_record = receive_record(transport, cancellation);
    if (std::holds_alternative<OperationError>(decision_record)) {
        const auto error = std::get<OperationError>(std::move(decision_record));
        close_on_error();
        return error;
    }
    auto decision = offer_start->sender.receive_decision(std::get<LocalDropBytes>(decision_record));
    if (std::holds_alternative<OperationError>(decision)) {
        const auto error = std::get<OperationError>(std::move(decision));
        close_on_error();
        return error;
    }
    const auto& accepted = std::get<LocalDropHandoffAcceptance>(decision);
    std::vector<std::string> selected_ids;
    selected_ids.reserve(selected.size());
    for (const auto& item : selected) selected_ids.push_back(item.id);
    if (digest_to_hex(accepted.manifest_sha256) != manifest.sha256 || accepted.expires_at != expires ||
        accepted.accepted_reference_ids != selected_ids || cancellation.stop_requested()) {
        close_on_error();
        return failure(cancellation.stop_requested() ? OperationErrorCode::cancelled
                                                     : OperationErrorCode::permission_denied,
                       "The receiver did not approve the exact selected handoff content.");
    }

    CrossDeviceHandoffPeerAcceptance peer_acceptance;
    peer_acceptance.peer_device_id = std::string(session.peer_device_id());
    peer_acceptance.manifest_sha256 = manifest.sha256;
    peer_acceptance.accepted_payload_ids = accepted.accepted_reference_ids;
    peer_acceptance.session_expires_at_unix_ms = time_to_unix_ms(accepted.expires_at);
    peer_acceptance.paired_peer_verified = session.paired_peer_verified();
    peer_acceptance.peer_explicitly_confirmed = true;
    peer_acceptance.encrypted_transport = session.encrypted_transport();
    auto result = std::unique_ptr<CrossDeviceHandoffSession>(
        new LocalDropHandoffSession(std::move(channel), std::move(peer_acceptance), std::move(selected)));
    return result;
}

} // namespace nudglet::diagnostics
