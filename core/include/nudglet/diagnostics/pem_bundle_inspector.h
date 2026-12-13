// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kPemBundleInspectorMaximumInputBytes = 4U << 20U;
inline constexpr std::size_t kPemBundleInspectorMaximumLineBytes = 256U << 10U;
inline constexpr std::size_t kPemBundleInspectorMaximumBlocks = 512U;
inline constexpr std::size_t kPemBundleInspectorMaximumBlockBytes = 2U << 20U;
inline constexpr std::size_t kPemBundleInspectorMaximumCertificates = 128U;
inline constexpr std::size_t kPemBundleInspectorMaximumFindings = 2'000U;
inline constexpr std::size_t kPemBundleInspectorMaximumNameBytes = 4U << 10U;
inline constexpr std::size_t kPemBundleInspectorMaximumSubjectAltNames = 256U;

enum class PemBundleBlockKind { certificate, public_key, private_key, unknown };

enum class PemBundleFindingKind {
    non_pem_data,
    malformed_boundary,
    mismatched_boundary,
    unterminated_block,
    unsupported_label,
    invalid_base64,
    invalid_der,
    invalid_certificate,
    unsupported_certificate_field,
    unsupported_private_key,
    invalid_utf8,
    resource_limit
};

struct PemBundleFinding {
    PemBundleFindingKind kind{PemBundleFindingKind::malformed_boundary};
    // Byte range in the original input, with an exclusive end.
    std::size_t byte_offset{};
    std::size_t byte_length{};
    std::size_t line_number{};
    // Messages contain structural details only; they never include PEM contents.
    std::string message;
};

struct PemCertificateMetadata {
    std::string subject;
    std::string issuer;
    std::string serial_number_hex;
    std::string not_before;
    std::string not_after;
    std::optional<bool> expired;
    std::string public_key_algorithm;
    std::optional<std::size_t> public_key_bits;
    std::vector<std::string> subject_alt_names;
    std::size_t unsupported_subject_alt_name_count{};
    bool san_list_truncated{};
};

struct PemPublicKeyMetadata {
    std::string algorithm;
    std::optional<std::size_t> key_bits;
};

struct PemPrivateKeyMetadata {
    std::string algorithm;
    std::optional<std::size_t> key_bits;
    // Dotted-decimal named-curve OID when present in the supported EC encodings.
    std::optional<std::string> curve_identifier;
};

struct PemBundleBlockPreview {
    std::size_t block_index{};
    std::size_t line_number{};
    std::size_t byte_offset{};
    std::size_t byte_length{};
    std::string label;
    PemBundleBlockKind kind{PemBundleBlockKind::unknown};
    bool boundary_valid{};
    bool base64_valid{};
    bool encrypted_private_key{};
    // Private-key bytes are only decoded into a bounded temporary buffer for supported,
    // unencrypted ASN.1 formats. The buffer is wiped before returning and is never reported.
    std::size_t encoded_payload_bytes{};
    std::size_t decoded_payload_bytes{};
    std::optional<PemCertificateMetadata> certificate;
    std::optional<PemPublicKeyMetadata> public_key;
    std::optional<PemPrivateKeyMetadata> private_key;
};

struct PemCertificateLinkPreview {
    // A candidate issuer block for the subject certificate; this is a name match only.
    std::size_t issuer_certificate_index{};
    std::size_t subject_certificate_index{};
    bool issuer_subject_names_match{};
    // This is an ordering/name comparison only; it is not signature or trust validation.
    std::string note;
};

struct PemBundleInspectorReport {
    std::size_t input_bytes{};
    std::vector<PemBundleBlockPreview> blocks;
    std::vector<PemBundleFinding> findings;
    std::vector<PemCertificateLinkPreview> certificate_name_links;
    std::size_t certificate_count{};
    std::size_t public_key_count{};
    std::size_t private_key_count{};
    bool findings_truncated{};
    bool blocks_truncated{};
    // No cryptographic signature checks, hostname checks, revocation checks, or trust-store
    // evaluation are performed by this inspector.
    bool cryptographic_verification_performed{};
    bool trust_evaluation_performed{};
};

// Inspects PEM boundaries and bounded certificate, public-key, and supported unencrypted
// private-key metadata. Private-key payloads are decoded only into a bounded temporary buffer
// that is wiped before return; only key type, size, and a named-curve identifier may enter the
// report. Key material is never returned or included in diagnostics. Encrypted and OpenSSH keys
// are not decoded. The inspector does not contact the network, verify certificate signatures,
// or evaluate trust. Source input is not modified.
[[nodiscard]] OperationResult<PemBundleInspectorReport> inspect_pem_bundle(std::string_view input,
                                                                           std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(PemBundleBlockKind kind) noexcept;
[[nodiscard]] std::string_view to_string(PemBundleFindingKind kind) noexcept;

} // namespace nudglet::diagnostics
