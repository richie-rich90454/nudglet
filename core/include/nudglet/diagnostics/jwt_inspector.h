// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kJwtInspectorMaximumTokenBytes = 1U << 20U;
inline constexpr std::size_t kJwtInspectorMaximumHeaderSegmentBytes = 16U << 10U;
inline constexpr std::size_t kJwtInspectorMaximumPayloadSegmentBytes = 768U << 10U;
inline constexpr std::size_t kJwtInspectorMaximumSignatureSegmentBytes = 256U << 10U;
inline constexpr std::size_t kJwtInspectorMaximumDecodedHeaderBytes = 12U << 10U;
inline constexpr std::size_t kJwtInspectorMaximumDecodedPayloadBytes = 512U << 10U;
inline constexpr std::size_t kJwtInspectorMaximumDecodedSignatureBytes = 192U << 10U;
inline constexpr std::size_t kJwtInspectorMaximumJsonDepth = 64U;
inline constexpr std::size_t kJwtInspectorMaximumJsonEvents = 20'000U;
inline constexpr std::size_t kJwtInspectorMaximumClaims = 1'024U;
inline constexpr std::size_t kJwtInspectorMaximumClaimNameBytes = 256U;
inline constexpr std::size_t kJwtInspectorMaximumClaimValuePreviewBytes = 1U << 10U;
inline constexpr std::size_t kJwtInspectorMaximumClaimsPreviewBytes = 256U << 10U;
inline constexpr std::size_t kJwtInspectorMaximumFormattedJsonBytes = 2U << 20U;

enum class JwtSegmentKind { token, protected_header, payload, signature };

enum class JwtInspectorFindingKind {
    invalid_compact_structure,
    segment_too_large,
    invalid_base64url,
    invalid_header_utf8,
    invalid_header_json,
    duplicate_json_key,
    invalid_header_semantics,
    unsupported_critical_header,
    unsupported_payload_encoding,
    invalid_signature_structure,
    invalid_payload_utf8,
    payload_not_json,
    json_resource_limit,
    formatted_output_limit
};

struct JwtSegmentPreview {
    bool present{};
    bool base64url_valid{};
    std::size_t token_byte_offset{};
    std::size_t encoded_bytes{};
    std::size_t decoded_bytes{};
};

struct JwtInspectorFinding {
    JwtInspectorFindingKind kind{JwtInspectorFindingKind::invalid_compact_structure};
    JwtSegmentKind segment{JwtSegmentKind::token};
    // Token-relative byte range. For decoded JSON errors, this points to the encoded segment.
    std::size_t token_byte_offset{};
    std::size_t token_byte_length{};
    // Finding messages never contain token, claim, or signature data.
    std::string message;
};

struct JwtClaimPreview {
    std::string name;
    bool name_truncated{};
    std::string type;
    std::string value_preview;
    bool value_truncated{};
};

struct JwtInspectorReport {
    std::size_t token_bytes{};
    bool compact_structure_valid{};
    JwtSegmentPreview protected_header_segment;
    JwtSegmentPreview payload_segment;
    JwtSegmentPreview signature_segment;

    bool header_valid{};
    std::optional<std::string> header_json;
    std::optional<std::string> algorithm;

    bool payload_decoded{};
    bool payload_utf8_valid{};
    bool payload_json_valid{};
    bool payload_is_claim_set{};
    std::optional<std::string> payload_text;
    std::optional<std::string> payload_json;

    std::size_t claim_count{};
    bool claims_truncated{};
    std::vector<JwtClaimPreview> claims;

    bool issuer_present{};
    bool issuer_claim_valid{true};
    std::optional<std::string> issuer;
    bool issuer_truncated{};
    bool audience_present{};
    bool audience_claim_valid{true};
    bool audience_truncated{};
    std::vector<std::string> audience;
    bool expiration_present{};
    bool expiration_claim_valid{true};
    std::optional<std::string> expiration_value;
    std::optional<double> expiration_unix_seconds;

    bool signature_present{};
    // Checks only base64url syntax and whether alg=none has an empty signature (or another alg a
    // non-empty one); this does not check algorithm-specific signature length or authenticity.
    bool signature_structure_valid{};
    bool signature_verification_attempted{};
    std::string verification_status{"not_attempted"};
    std::string verification_note{"The signature was not cryptographically verified. Decoding and parsing do "
                                  "not establish authenticity."};

    std::vector<JwtInspectorFinding> findings;
};

// Inspects a compact JWS/JWT without verifying its signature. The protected header and JSON
// payload are parsed strictly; duplicate object keys are rejected. Compact segments must be
// canonical, unpadded base64url. No token or claim data is included in errors or finding messages.
[[nodiscard]] OperationResult<JwtInspectorReport> inspect_jwt_jws(std::string_view token,
                                                                  std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(JwtSegmentKind kind) noexcept;
[[nodiscard]] std::string_view to_string(JwtInspectorFindingKind kind) noexcept;

} // namespace nudglet::diagnostics
