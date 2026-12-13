// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::uint32_t kCrossDeviceHandoffManifestVersion = 1U;
inline constexpr std::size_t kCrossDeviceHandoffMaximumPayloads = 256U;
inline constexpr std::size_t kCrossDeviceHandoffMaximumManifestBytes = 1U << 20U;
inline constexpr std::uint64_t kCrossDeviceHandoffMaximumPayloadBytes = 256ULL << 20U;
inline constexpr std::uint64_t kCrossDeviceHandoffMaximumTotalBytes = 512ULL << 20U;
inline constexpr std::int64_t kCrossDeviceHandoffMaximumLifetimeMs = 30LL * 60LL * 1000LL;

enum class CrossDeviceHandoffKind { file, text, link, image, operation_result };
enum class CrossDeviceHandoffPrivacy { public_content, personal_data, sensitive_data, restricted };

struct CrossDeviceHandoffFile {
    std::string filename;
    std::string media_type{"application/octet-stream"};
    std::vector<std::uint8_t> bytes;
    CrossDeviceHandoffPrivacy privacy{CrossDeviceHandoffPrivacy::personal_data};
};

struct CrossDeviceHandoffText {
    std::string text;
    CrossDeviceHandoffPrivacy privacy{CrossDeviceHandoffPrivacy::personal_data};
};

struct CrossDeviceHandoffLink {
    std::string uri;
    CrossDeviceHandoffPrivacy privacy{CrossDeviceHandoffPrivacy::personal_data};
};

struct CrossDeviceHandoffImage {
    std::string filename;
    std::string media_type{"image/png"};
    std::vector<std::uint8_t> bytes;
    CrossDeviceHandoffPrivacy privacy{CrossDeviceHandoffPrivacy::personal_data};
};

struct CrossDeviceHandoffOperationResult {
    std::string operation_id;
    std::string json_result;
    CrossDeviceHandoffPrivacy privacy{CrossDeviceHandoffPrivacy::personal_data};
};

using CrossDeviceHandoffContent =
    std::variant<CrossDeviceHandoffFile, CrossDeviceHandoffText, CrossDeviceHandoffLink,
                 CrossDeviceHandoffImage, CrossDeviceHandoffOperationResult>;

struct CrossDeviceHandoffPayload {
    // Stable, nonempty ASCII identifier unique within this handoff.
    std::string id;
    CrossDeviceHandoffContent content;
};

struct CrossDeviceHandoffPayloadDescriptor {
    std::string id;
    CrossDeviceHandoffKind kind{CrossDeviceHandoffKind::file};
    // Safe display name only; never a source or destination path.
    std::string display_name;
    std::string media_type;
    CrossDeviceHandoffPrivacy privacy{CrossDeviceHandoffPrivacy::personal_data};
    std::uint64_t byte_count{};
    std::string sha256;
};

struct CrossDeviceHandoffManifest {
    std::uint32_t version{kCrossDeviceHandoffManifestVersion};
    std::string session_id;
    // UTC milliseconds since Unix epoch. The manifest contains no local device paths.
    std::int64_t created_at_unix_ms{};
    std::int64_t expires_at_unix_ms{};
    std::vector<CrossDeviceHandoffPayloadDescriptor> payloads;
    // SHA-256 of canonical compact JSON with this member omitted.
    std::string sha256;
};

struct CrossDeviceHandoffSelection {
    std::vector<std::string> payload_ids;
    // Set only after a user has reviewed the selected content and confirmed sending it.
    bool sender_confirmed{};
    // Required in addition to sender_confirmed when any selected payload is sensitive.
    bool sensitive_content_confirmed{};
};

struct CrossDeviceHandoffPeerAcceptance {
    std::string peer_device_id;
    std::string manifest_sha256;
    std::vector<std::string> accepted_payload_ids;
    std::int64_t session_expires_at_unix_ms{};
    // The adapter sets these only after validating the pairing and completing the peer's
    // explicit confirmation over its authenticated, encrypted transport session.
    bool paired_peer_verified{};
    bool peer_explicitly_confirmed{};
    bool encrypted_transport{};
};

struct CrossDeviceHandoffPayloadReceipt {
    std::string payload_id;
    std::uint64_t byte_count{};
    std::string sha256;
    bool receiver_integrity_verified{};
};

class CrossDeviceHandoffSession {
  public:
    virtual ~CrossDeviceHandoffSession() = default;
    [[nodiscard]] virtual const CrossDeviceHandoffPeerAcceptance& acceptance() const noexcept = 0;
    [[nodiscard]] virtual OperationResult<CrossDeviceHandoffPayloadReceipt>
    send_payload(const CrossDeviceHandoffPayloadDescriptor& descriptor, std::span<const std::uint8_t> bytes,
                 std::stop_token cancellation) = 0;
    virtual void cancel() noexcept = 0;
};

class CrossDeviceHandoffTransportAdapter {
  public:
    virtual ~CrossDeviceHandoffTransportAdapter() = default;
    // Implementations bind to a paired desktop session (for example, Local Network Drop #91),
    // show/collect receiver confirmation, require authenticated encryption, and enforce session expiry.
    // The core passes a manifest containing only the explicitly selected descriptors, so the peer
    // does not learn metadata about items the sender chose not to share.
    [[nodiscard]] virtual OperationResult<std::unique_ptr<CrossDeviceHandoffSession>>
    open_session(const CrossDeviceHandoffManifest& manifest, const CrossDeviceHandoffSelection& selection,
                 std::stop_token cancellation) = 0;
};

enum class CrossDeviceHandoffPayloadStatus { sent, failed, cancelled, not_sent };

struct CrossDeviceHandoffPayloadResult {
    std::string payload_id;
    CrossDeviceHandoffPayloadStatus status{CrossDeviceHandoffPayloadStatus::not_sent};
    bool integrity_verified{};
    std::string error;
};

enum class CrossDeviceHandoffTransferStatus { completed, failed, partial_failure, cancelled, expired };

struct CrossDeviceHandoffTransferReport {
    CrossDeviceHandoffTransferStatus status{CrossDeviceHandoffTransferStatus::failed};
    std::string peer_device_id;
    std::vector<CrossDeviceHandoffPayloadResult> payloads;
    std::string error;
};

[[nodiscard]] std::string_view to_string(CrossDeviceHandoffKind kind) noexcept;
[[nodiscard]] std::string_view to_string(CrossDeviceHandoffPrivacy privacy) noexcept;
[[nodiscard]] std::string_view to_string(CrossDeviceHandoffPayloadStatus status) noexcept;
[[nodiscard]] std::string_view to_string(CrossDeviceHandoffTransferStatus status) noexcept;

// Builds metadata and payload checksums without serializing payload contents. File and image
// bytes must already have been read by the caller through its trusted, no-follow file reader.
[[nodiscard]] OperationResult<CrossDeviceHandoffManifest>
create_cross_device_handoff_manifest(std::string session_id, std::int64_t created_at_unix_ms,
                                     std::int64_t expires_at_unix_ms,
                                     const std::vector<CrossDeviceHandoffPayload>& payloads);

// Serializes a bounded, versioned canonical manifest and updates its checksum.
[[nodiscard]] OperationResult<std::string>
serialize_cross_device_handoff_manifest(CrossDeviceHandoffManifest& manifest,
                                        std::size_t maximum_bytes = kCrossDeviceHandoffMaximumManifestBytes);

// Parses bounded JSON, rejects unknown fields and unsafe names, and verifies the canonical checksum.
[[nodiscard]] OperationResult<CrossDeviceHandoffManifest>
parse_cross_device_handoff_manifest(std::string_view json,
                                    std::size_t maximum_payloads = kCrossDeviceHandoffMaximumPayloads,
                                    std::size_t maximum_bytes = kCrossDeviceHandoffMaximumManifestBytes);

// Validates explicit selection and sender consent, refuses restricted content, and requires a
// separate confirmation for sensitive content. `now_unix_ms` is injectable for deterministic callers.
[[nodiscard]] OperationResult<bool>
validate_cross_device_handoff_selection(const CrossDeviceHandoffManifest& manifest,
                                        const CrossDeviceHandoffSelection& selection,
                                        std::int64_t now_unix_ms);

// Verifies that caller data contains exactly the explicitly selected payloads and that each one
// matches its manifest descriptor before any network activity begins.
[[nodiscard]] OperationResult<bool>
verify_cross_device_handoff_payloads(const CrossDeviceHandoffManifest& manifest,
                                     const CrossDeviceHandoffSelection& selection,
                                     const std::vector<CrossDeviceHandoffPayload>& payloads,
                                     std::stop_token cancellation = {});

// Opens one temporary transport session, enforces peer confirmation/encryption and exact receiver
// selection, streams only user-selected content, and verifies receiver byte counts and SHA-256
// receipts. Partial failures and cancellation are returned as reviewable reports.
[[nodiscard]] CrossDeviceHandoffTransferReport
transfer_cross_device_handoff(const CrossDeviceHandoffManifest& manifest,
                              const CrossDeviceHandoffSelection& selection,
                              const std::vector<CrossDeviceHandoffPayload>& payloads,
                              std::int64_t now_unix_ms,
                              CrossDeviceHandoffTransportAdapter& transport,
                              std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
