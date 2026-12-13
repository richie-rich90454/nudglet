// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kAiProvenanceInspectorMaximumInputBytes = 64U << 20U;
inline constexpr std::size_t kAiProvenanceInspectorMaximumBlocks = 8'192U;
inline constexpr std::size_t kAiProvenanceInspectorMaximumFindings = 4'096U;
inline constexpr std::size_t kAiProvenanceInspectorMaximumValueBytes = 512U;

enum class AiProvenanceContainer { unknown, jpeg, png, webp, tiff, svg };
enum class AiProvenanceStatus { verified, unverified, missing, unsupported };
enum class AiProvenanceFindingKind {
    c2pa_manifest,
    authenticity_signature,
    digital_source_type,
    generation_tool,
    editing_history,
    embedded_tool_identifier,
    provenance_reference,
    unsupported_metadata
};

struct C2paManifestBlock {
    AiProvenanceContainer container{AiProvenanceContainer::unknown};
    std::uint64_t byte_offset{};
    std::uint64_t byte_count{};
    // A fixed container label, never a value read from the file.
    std::string_view source;
};

struct C2paSignatureVerification {
    AiProvenanceStatus status{AiProvenanceStatus::unsupported};
    // These caller-provided strings are sanitized and bounded before entering the report.
    std::string verifier;
    std::string explanation;
};

// A configured verifier must validate the C2PA manifest structure, signature, signer trust, and
// binding to the image content before returning verified. `unverified` means cryptographic
// verification was attempted but the verifier could not establish all of those checks;
// `unsupported` means it could not evaluate the candidate or did not attempt cryptographic
// verification. `missing` is not a valid result for a supplied manifest and is downgraded by the
// caller. The verifier receives the full read-only image bytes (which may contain identifying
// metadata), bounded container spans, and the caller's cancellation token. JPEG spans remain
// separate APP11 segments for the verifier to reassemble. This core does not implement C2PA
// parsing, cryptography, or signer trust evaluation.
using C2paSignatureVerifier = std::function<C2paSignatureVerification(
    std::span<const std::byte>, std::span<const C2paManifestBlock>, std::stop_token)>;

struct AiProvenanceByteSpan {
    std::uint64_t byte_offset{};
    std::uint64_t byte_count{};
};

struct AiProvenanceInspectorOptions {
    // These limits can be lowered, but not raised above the constants above.
    std::size_t maximum_input_bytes{kAiProvenanceInspectorMaximumInputBytes};
    std::size_t maximum_blocks{kAiProvenanceInspectorMaximumBlocks};
    std::size_t maximum_findings{kAiProvenanceInspectorMaximumFindings};
    std::size_t maximum_value_bytes{kAiProvenanceInspectorMaximumValueBytes};
    C2paSignatureVerifier c2pa_signature_verifier;
};

struct AiProvenanceFinding {
    AiProvenanceFindingKind kind{AiProvenanceFindingKind::unsupported_metadata};
    AiProvenanceStatus status{AiProvenanceStatus::unverified};
    // Source and property are fixed labels or bounded XML property names.
    std::string source;
    std::string property;
    // Values are bounded, sanitized metadata text. They remain present in this core report, so
    // consumers must redact them before display or sharing unless the user opted in. No metadata
    // is changed or written.
    std::string value;
    std::uint64_t byte_offset{};
    std::uint64_t byte_count{};
    // Extended XMP properties can cross independently stored JPEG APP1 fragments. In that case
    // byte_spans lists the exact source ranges and the legacy byte_offset/count are zero.
    std::vector<AiProvenanceByteSpan> byte_spans;
};

struct AiProvenanceInspectorReport {
    AiProvenanceContainer container{AiProvenanceContainer::unknown};
    std::size_t input_bytes{};
    AiProvenanceStatus c2pa_credential_status{AiProvenanceStatus::unsupported};
    AiProvenanceStatus signature_status{AiProvenanceStatus::unsupported};
    AiProvenanceStatus generation_metadata_status{AiProvenanceStatus::unsupported};
    AiProvenanceStatus editing_information_status{AiProvenanceStatus::unsupported};
    AiProvenanceStatus embedded_tool_identifier_status{AiProvenanceStatus::unsupported};
    bool metadata_scan_complete{};
    // True when at least one finding stores a non-empty metadata value in this report.
    bool metadata_values_exposed{};
    bool cryptographic_verification_performed{};
    bool pixel_content_decoded{};
    std::string verifier;
    std::string verifier_explanation;
    std::vector<C2paManifestBlock> c2pa_manifest_blocks;
    std::vector<AiProvenanceFinding> findings;
    std::vector<std::string> limitations;
};

// Inspects JPEG APP metadata, PNG metadata chunks, WebP metadata chunks, TIFF XMP/software tags,
// and SVG XML metadata. It reports explicit metadata claims only: absent metadata does not show
// that an image was or was not AI-generated.
// Values are sanitized and bounded but are present in the returned report. XML entities are never
// expanded beyond predefined entities, and the operation never mutates input bytes or decodes
// image pixels. Missing metadata is not evidence of image origin; C2PA cryptography, signer trust,
// and image binding are unsupported unless a configured external verifier establishes them.
[[nodiscard]] OperationResult<AiProvenanceInspectorReport>
inspect_ai_image_provenance(std::span<const std::byte> input,
                            const AiProvenanceInspectorOptions& options = {},
                            std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(AiProvenanceContainer container) noexcept;
[[nodiscard]] std::string_view to_string(AiProvenanceStatus status) noexcept;
[[nodiscard]] std::string_view to_string(AiProvenanceFindingKind kind) noexcept;

} // namespace nudglet::diagnostics
