// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kLocalDropMaximumQrPayloadBytes = 1'024U;
inline constexpr std::size_t kLocalDropMaximumDeviceNameBytes = 128U;
inline constexpr std::size_t kLocalDropMaximumEndpointBytes = 96U;
inline constexpr std::size_t kLocalDropMaximumPairingRecordBytes = 512U;
inline constexpr std::size_t kLocalDropMaximumEncryptedRecordBytes = (256U << 10U) + 256U;
inline constexpr std::size_t kLocalDropMaximumChunkBytes = 256U << 10U;
inline constexpr std::uint64_t kLocalDropMaximumTransferBytes = 8ULL << 30U;
inline constexpr std::uint32_t kLocalDropMaximumChunks = 1'000'000U;
inline constexpr std::size_t kLocalDropMaximumHandoffPayloads = 256U;
inline constexpr std::uint64_t kLocalDropMaximumHandoffPayloadBytes = 256ULL << 20U;
inline constexpr std::uint64_t kLocalDropMaximumHandoffTotalBytes = 512ULL << 20U;
inline constexpr std::chrono::seconds kLocalDropMinimumInviteLifetime{30};
inline constexpr std::chrono::seconds kLocalDropMaximumInviteLifetime{300};
inline constexpr std::chrono::minutes kLocalDropSessionLifetime{30};

using LocalDropBytes = std::vector<std::uint8_t>;

struct LocalDropPeerConfirmation {
    std::string device_name;
    // A six-digit code derived from the authenticated pairing transcript. Both users must
    // compare it and explicitly confirm it on their own device before transfer is enabled.
    std::string confirmation_code;
};

// Host-side first phase of pairing. The QR value is a one-use bearer invitation that contains
// a random secret. Treat it like a short-lived credential: display it locally, never log it, and
// stop advertising it when it expires or a peer request is received.
class LocalDropHostPairing {
  public:
    struct Impl;

    LocalDropHostPairing(LocalDropHostPairing&&) noexcept;
    LocalDropHostPairing& operator=(LocalDropHostPairing&&) noexcept;
    ~LocalDropHostPairing();
    LocalDropHostPairing(const LocalDropHostPairing&) = delete;
    LocalDropHostPairing& operator=(const LocalDropHostPairing&) = delete;

    [[nodiscard]] static OperationResult<std::unique_ptr<LocalDropHostPairing>> create(
        std::string device_name, std::string numeric_address, std::uint16_t port,
        std::chrono::seconds invite_lifetime = std::chrono::minutes{2},
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

    // Contains the one-use pairing secret encoded for a QR reader. Do not persist it or include
    // it in diagnostics. It is valid only until expires_at() and is consumed by the first valid
    // pairing request.
    [[nodiscard]] std::string_view qr_payload() const noexcept;
    [[nodiscard]] std::chrono::system_clock::time_point expires_at() const noexcept;

    // Accepts one bounded, authenticated request record. A successful result is safe to show in
    // a confirmation dialog. The returned device name is untrusted display text and must be
    // rendered as text, never markup or a path.
    [[nodiscard]] OperationResult<LocalDropPeerConfirmation> receive_request(
        std::span<const std::uint8_t> record,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

    // Refusal returns an authenticated decline record. Approval returns an authenticated record
    // and still waits for the remote device's explicit confirmation.
    [[nodiscard]] OperationResult<LocalDropBytes> confirm_peer(
        std::string_view confirmation_code, bool accept,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

    // Completes the final handshake leg and returns an acknowledgement record. Call
    // acknowledgement_sent only after the transport has delivered the full record.
    [[nodiscard]] OperationResult<LocalDropBytes> receive_commit(
        std::span<const std::uint8_t> record,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());
    [[nodiscard]] OperationResult<std::unique_ptr<class SecureLocalDropSession>> acknowledgement_sent(
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

    void cancel() noexcept;

  private:
    explicit LocalDropHostPairing(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

// Joiner-side pairing state. The request record and QR-derived secret stay in this object; do
// not serialize the object or include its contents in logs.
class LocalDropJoinPairing {
  public:
    struct Impl;

    LocalDropJoinPairing(LocalDropJoinPairing&&) noexcept;
    LocalDropJoinPairing& operator=(LocalDropJoinPairing&&) noexcept;
    ~LocalDropJoinPairing();
    LocalDropJoinPairing(const LocalDropJoinPairing&) = delete;
    LocalDropJoinPairing& operator=(const LocalDropJoinPairing&) = delete;

    [[nodiscard]] static OperationResult<std::unique_ptr<LocalDropJoinPairing>> begin(
        std::string_view qr_payload, std::string device_name,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

    [[nodiscard]] std::span<const std::uint8_t> request_record() const noexcept;
    [[nodiscard]] std::string_view confirmation_code() const noexcept;
    [[nodiscard]] std::string_view host_device_name() const noexcept;
    [[nodiscard]] std::string_view host_numeric_address() const noexcept;
    [[nodiscard]] std::uint16_t host_port() const noexcept;
    [[nodiscard]] std::chrono::system_clock::time_point expires_at() const noexcept;

    // Verifies the host's authenticated approval/decline record. A successful confirmation
    // result must be shown and explicitly accepted by the user on this device too.
    [[nodiscard]] OperationResult<LocalDropPeerConfirmation> receive_approval(
        std::span<const std::uint8_t> record,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());
    [[nodiscard]] OperationResult<LocalDropBytes> confirm_peer(
        std::string_view confirmation_code, bool accept,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());
    // Must be called only after the complete commit record has been written to the transport.
    [[nodiscard]] OperationResult<bool> mark_commit_sent(
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());
    [[nodiscard]] OperationResult<std::unique_ptr<class SecureLocalDropSession>> receive_acknowledgement(
        std::span<const std::uint8_t> record,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

    void cancel() noexcept;

  private:
    explicit LocalDropJoinPairing(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

class SecureLocalDropSession {
  public:
    struct Impl;

    SecureLocalDropSession(SecureLocalDropSession&&) noexcept;
    SecureLocalDropSession& operator=(SecureLocalDropSession&&) noexcept;
    ~SecureLocalDropSession();
    SecureLocalDropSession(const SecureLocalDropSession&) = delete;
    SecureLocalDropSession& operator=(const SecureLocalDropSession&) = delete;

    [[nodiscard]] bool active(
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now()) const noexcept;
    [[nodiscard]] std::chrono::system_clock::time_point expires_at() const noexcept;
    [[nodiscard]] bool is_host() const noexcept;
    [[nodiscard]] std::string_view peer_device_name() const noexcept;
    // SHA-256 fingerprint of this pairing's ephemeral peer key; it is session-scoped and does
    // not expose a public key, pairing secret, or persistent device identity.
    [[nodiscard]] std::string_view peer_device_id() const noexcept;
    [[nodiscard]] bool paired_peer_verified() const noexcept;
    [[nodiscard]] bool peer_explicitly_confirmed() const noexcept;
    [[nodiscard]] bool encrypted_transport() const noexcept;
    void cancel() noexcept;

  private:
    explicit SecureLocalDropSession(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;

    friend class LocalDropHostPairing;
    friend class LocalDropJoinPairing;
    friend class LocalDropTransferSender;
    friend class LocalDropTransferReceiver;
    friend class LocalDropHandoffOfferSender;
    friend class LocalDropHandoffOfferReceiver;
};

struct LocalDropManifest {
    // Optional application identifier carried only inside the authenticated ciphertext. #92
    // supplies its selected payload ID here; Local Network Drop callers may leave it empty.
    std::string reference_id;
    enum class PayloadKind { file, text, link, image, operation_result } payload_kind{PayloadKind::file};
    std::string display_name;
    std::string media_type;
    std::uint64_t total_bytes{};
    std::uint32_t chunk_bytes{static_cast<std::uint32_t>(kLocalDropMaximumChunkBytes)};
    std::array<std::uint8_t, 32> sha256{};
};

enum class LocalDropHandoffPrivacy { public_content, personal_data, sensitive_data };

struct LocalDropHandoffPayloadDescriptor {
    std::string reference_id;
    LocalDropManifest::PayloadKind payload_kind{LocalDropManifest::PayloadKind::file};
    // Untrusted, validated display metadata; platform prompts must render it as plain text.
    std::string display_name;
    std::string media_type;
    LocalDropHandoffPrivacy privacy{LocalDropHandoffPrivacy::personal_data};
    std::uint64_t total_bytes{};
    std::array<std::uint8_t, 32> sha256{};
};

// Bounded, encrypted offer shown to the receiver before any selected content is staged. The
// sender creates this from the already-selected #92 manifest; the receiver must explicitly
// accept or reject the whole selection. Restricted content has no wire representation.
struct LocalDropHandoffOffer {
    std::array<std::uint8_t, 32> manifest_sha256{};
    std::chrono::system_clock::time_point expires_at{};
    std::vector<LocalDropHandoffPayloadDescriptor> payloads;
};

struct LocalDropHandoffAcceptance {
    std::array<std::uint8_t, 32> manifest_sha256{};
    std::chrono::system_clock::time_point expires_at{};
    std::vector<std::string> accepted_reference_ids;
};

class LocalDropHandoffOfferSender {
  public:
    struct Impl;

    LocalDropHandoffOfferSender(LocalDropHandoffOfferSender&&) noexcept;
    LocalDropHandoffOfferSender& operator=(LocalDropHandoffOfferSender&&) noexcept;
    ~LocalDropHandoffOfferSender();
    LocalDropHandoffOfferSender(const LocalDropHandoffOfferSender&) = delete;
    LocalDropHandoffOfferSender& operator=(const LocalDropHandoffOfferSender&) = delete;

    [[nodiscard]] static OperationResult<std::unique_ptr<struct LocalDropHandoffOfferStart>> begin(
        SecureLocalDropSession& session, LocalDropHandoffOffer offer,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());
    [[nodiscard]] OperationResult<LocalDropHandoffAcceptance> receive_decision(
        std::span<const std::uint8_t> encrypted_record,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

  private:
    explicit LocalDropHandoffOfferSender(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

struct LocalDropHandoffOfferStart {
    LocalDropHandoffOfferSender sender;
    LocalDropBytes encrypted_offer_record;
};

class LocalDropHandoffOfferReceiver {
  public:
    struct Impl;

    explicit LocalDropHandoffOfferReceiver(SecureLocalDropSession& session);
    LocalDropHandoffOfferReceiver(LocalDropHandoffOfferReceiver&&) noexcept;
    LocalDropHandoffOfferReceiver& operator=(LocalDropHandoffOfferReceiver&&) noexcept;
    ~LocalDropHandoffOfferReceiver();
    LocalDropHandoffOfferReceiver(const LocalDropHandoffOfferReceiver&) = delete;
    LocalDropHandoffOfferReceiver& operator=(const LocalDropHandoffOfferReceiver&) = delete;

    // First authenticate and return metadata for the host UI to display. No payload bytes are
    // accepted until the application calls decide(true) after explicit receiver consent.
    [[nodiscard]] OperationResult<LocalDropHandoffOffer> receive_offer(
        std::span<const std::uint8_t> encrypted_record,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());
    [[nodiscard]] OperationResult<LocalDropBytes> decide(
        bool accept, std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

  private:
    std::unique_ptr<Impl> impl_;
};

enum class LocalDropTransferState { idle, receiving, completed, cancelled, expired, failed };

// Progress contains only counts and a coarse state. It deliberately omits file names, content,
// hashes, device secrets, and network addresses so it can be used for privacy-safe status UI.
struct LocalDropTransferProgress {
    LocalDropTransferState state{LocalDropTransferState::idle};
    std::uint64_t bytes_received{};
    std::uint64_t total_bytes{};
    std::uint32_t chunks_received{};
    std::uint32_t total_chunks{};
};

// The host supplies a private, exclusive staging implementation (normally a newly-created temp
// file in a user-private directory). Treat display_name as untrusted display text, never as a
// destination path; use an exclusive random staging name. begin() is called only after an
// authenticated manifest; append() must synchronously consume ordered authenticated chunks;
// commit() is called only after complete-size and SHA-256 verification. discard() must remove
// the staging artifact on every failure/cancel.
class LocalDropStagingSink {
  public:
    virtual ~LocalDropStagingSink() = default;
    [[nodiscard]] virtual OperationResult<bool> begin(const LocalDropManifest& manifest) = 0;
    [[nodiscard]] virtual OperationResult<bool> append(std::span<const std::uint8_t> bytes) = 0;
    [[nodiscard]] virtual OperationResult<bool> commit() = 0;
    virtual void discard() noexcept = 0;
};

class LocalDropTransferSender {
  public:
    struct Impl;

    LocalDropTransferSender(LocalDropTransferSender&&) noexcept;
    LocalDropTransferSender& operator=(LocalDropTransferSender&&) noexcept;
    ~LocalDropTransferSender();
    LocalDropTransferSender(const LocalDropTransferSender&) = delete;
    LocalDropTransferSender& operator=(const LocalDropTransferSender&) = delete;

    // The session must outlive this sender. Serialize sender/receiver operations per session;
    // the same session may then carry further payloads or transfers in the reverse direction.
    [[nodiscard]] static OperationResult<std::unique_ptr<struct LocalDropTransferStart>> begin(
        SecureLocalDropSession& session, LocalDropManifest manifest,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());
    [[nodiscard]] OperationResult<LocalDropBytes> push_chunk(
        std::span<const std::uint8_t> bytes,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());
    [[nodiscard]] OperationResult<LocalDropBytes> finish(
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());
    // Validates the receiver's authenticated receipt after it has committed the verified
    // staging artifact. A sender must serialize one transfer at a time per session.
    [[nodiscard]] OperationResult<bool> receive_completion_receipt(
        std::span<const std::uint8_t> encrypted_record,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());
    [[nodiscard]] OperationResult<LocalDropBytes> cancel(
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

  private:
    explicit LocalDropTransferSender(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

struct LocalDropTransferStart {
    LocalDropTransferSender sender;
    LocalDropBytes encrypted_manifest_record;
};

class LocalDropTransferReceiver {
  public:
    struct Impl;

    // The session and sink must outlive the receiver. A successful completion must be followed
    // by sending completion_receipt() before another transfer begins on this channel.
    LocalDropTransferReceiver(SecureLocalDropSession& session, LocalDropStagingSink& sink);
    LocalDropTransferReceiver(LocalDropTransferReceiver&&) noexcept;
    LocalDropTransferReceiver& operator=(LocalDropTransferReceiver&&) noexcept;
    ~LocalDropTransferReceiver();
    LocalDropTransferReceiver(const LocalDropTransferReceiver&) = delete;
    LocalDropTransferReceiver& operator=(const LocalDropTransferReceiver&) = delete;

    [[nodiscard]] OperationResult<LocalDropTransferProgress> receive(
        std::span<const std::uint8_t> encrypted_record,
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());
    // Call only after progress reports `completed`; the returned authenticated receipt may be
    // sent back to the peer so it can report verified delivery.
    [[nodiscard]] OperationResult<LocalDropBytes> completion_receipt(
        std::chrono::system_clock::time_point now = std::chrono::system_clock::now());
    [[nodiscard]] LocalDropTransferProgress progress() const noexcept;
    // Discards uncommitted staging data and ends this receiver. The caller must also close the
    // native connection when cancellation originated locally.
    void cancel() noexcept;

  private:
    std::unique_ptr<Impl> impl_;
};

// Byte-record seam for the platform host. Implementations must use native TCP sockets, frame
// each call as a 4-byte big-endian length followed by exactly one record, reject lengths above
// kLocalDropMaximumEncryptedRecordBytes/kLocalDropMaximumPairingRecordBytes, loop over partial
// OS I/O and return the entire record size or an error, close on malformed framing, honor stop
// tokens promptly, and never log record bytes. The listener must bind only the selected local
// interface and accept one peer; connect() must use
// the literal local address embedded in the QR without DNS or proxy resolution.
class NativeLocalDropRecordTransport {
  public:
    virtual ~NativeLocalDropRecordTransport() = default;
    [[nodiscard]] virtual OperationResult<std::size_t> send_record(
        std::span<const std::uint8_t> record, std::stop_token cancellation = {}) = 0;
    [[nodiscard]] virtual OperationResult<LocalDropBytes> receive_record(
        std::size_t maximum_record_bytes, std::stop_token cancellation = {}) = 0;
    virtual void close() noexcept = 0;
};

class NativeLocalDropListener {
  public:
    virtual ~NativeLocalDropListener() = default;
    // Returns the actual bound port. A factory may accept requested port zero to obtain an
    // OS-assigned ephemeral port; the host places this returned value in its QR invitation.
    [[nodiscard]] virtual std::uint16_t bound_port() const noexcept = 0;
    [[nodiscard]] virtual OperationResult<std::unique_ptr<NativeLocalDropRecordTransport>> accept(
        std::stop_token cancellation = {}) = 0;
    virtual void close() noexcept = 0;
};

class NativeLocalDropTransportFactory {
  public:
    virtual ~NativeLocalDropTransportFactory() = default;
    // Implementations must reject non-local/unicast route targets, bind to the exact selected
    // local interface, disable proxy/environment routing, use no browser or cloud relay, and
    // close the listener/connection when the invite or session expires. `port == 0` requests an
    // OS-assigned port, which is available from NativeLocalDropListener::bound_port().
    [[nodiscard]] virtual OperationResult<std::unique_ptr<NativeLocalDropListener>> listen(
        std::string_view numeric_address, std::uint16_t port,
        std::chrono::system_clock::time_point deadline, std::stop_token cancellation = {}) = 0;
    [[nodiscard]] virtual OperationResult<std::unique_ptr<NativeLocalDropRecordTransport>> connect(
        std::string_view numeric_address, std::uint16_t port,
        std::chrono::system_clock::time_point deadline, std::stop_token cancellation = {}) = 0;
};

[[nodiscard]] std::string_view to_string(LocalDropTransferState state) noexcept;

} // namespace nudglet::diagnostics
