// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kTruePdfRedactionMaximumInputBytes = 256U << 20U;
inline constexpr std::size_t kTruePdfRedactionMaximumOutputBytes = 256U << 20U;
inline constexpr std::size_t kTruePdfRedactionMaximumSelections = 1'000U;
inline constexpr std::size_t kTruePdfRedactionMaximumSelectionIdBytes = 64U;
inline constexpr std::size_t kTruePdfRedactionMaximumSelectorBytes = 4'096U;
inline constexpr std::size_t kTruePdfRedactionMaximumPages = 100'000U;
inline constexpr std::size_t kTruePdfRedactionMaximumSurfaces = 7U;

enum class TruePdfRedactionSurface {
    rendered_page_appearance,
    extracted_text,
    hidden_text,
    annotations,
    metadata,
    embedded_attachments,
    content_streams
};

enum class TruePdfRedactionSurfacePresence { present, absent, unknown };
enum class TruePdfRedactionSelectionKind {
    text,
    image_region,
    annotation,
    metadata_field,
    embedded_attachment,
    hidden_content
};

struct TruePdfNormalizedRegion {
    // Normalized to the displayed page bounds: x/y are in [0,1], width/height are positive,
    // and x + width and y + height must not exceed 1.
    double x{};
    double y{};
    double width{};
    double height{};
};

struct TruePdfRedactionSelection {
    // IDs are non-sensitive labels. selector_evidence_id must identify a caller-selected item
    // in source-side parser/selection evidence. selector_value is passed only to local callbacks
    // and is never copied to reports or errors.
    std::string id;
    std::string selector_evidence_id;
    TruePdfRedactionSelectionKind kind{TruePdfRedactionSelectionKind::text};
    std::string selector_value;
    std::optional<std::uint32_t> page_number;
    std::optional<TruePdfNormalizedRegion> region;
};

struct TruePdfRedactionSurfaceInventory {
    TruePdfRedactionSurface surface{TruePdfRedactionSurface::rendered_page_appearance};
    TruePdfRedactionSurfacePresence presence{TruePdfRedactionSurfacePresence::unknown};
    // Source parser's count of objects/units on this surface. For the three page-based surfaces
    // the count must equal page_count when present, because every page must be inventoried.
    std::size_t source_units{};
};

struct TruePdfRedactionSourceFacts {
    // These facts must come from a local PDF parser and are rechecked by the independent verifier
    // against the exact source bytes after writing. This core implements no PDF parser.
    bool structurally_valid{};
    std::string source_sha256_hex;
    std::size_t page_count{};
    bool encrypted{};
    bool decryption_authorized{};
    bool modification_permission_known{};
    bool modification_allowed{};
    std::size_t digital_signature_count{};
    std::vector<TruePdfRedactionSurfaceInventory> surfaces;
};

struct TruePdfRedactionRequest {
    std::span<const std::byte> source_pdf_bytes;
    TruePdfRedactionSourceFacts source_facts;
    std::vector<TruePdfRedactionSelection> selections;
    // Every supported evidence surface is mandatory. Missing, partial, failed, or unsupported
    // coverage fails closed. The caller cannot weaken this list to suppress a surface check.
};

struct TruePdfRedactionOptions {
    std::size_t maximum_output_bytes{kTruePdfRedactionMaximumOutputBytes};
    // Modifying a signed PDF invalidates its existing signatures. This explicit acknowledgement
    // is required when source_facts.digital_signature_count is nonzero. Re-signing is unsupported.
    bool acknowledge_signature_invalidation{};
};

struct TruePdfRedactionWriterCapabilities {
    std::string writer_id;
    bool configured_for_local_only{};
    bool performs_secure_content_removal{};
    bool removes_selected_objects_from_reachability{};
    bool rebuilds_affected_content_streams{};
    std::vector<TruePdfRedactionSelectionKind> supported_selection_kinds;
    std::vector<TruePdfRedactionSurface> supported_surfaces;
};

using TruePdfRedactionWriterCallback = std::function<OperationResult<std::vector<std::byte>>(
    std::span<const std::byte> source_pdf_bytes,
    std::span<const TruePdfRedactionSelection> selections,
    const TruePdfRedactionOptions& options, std::stop_token cancellation)>;

struct TruePdfRedactionWriter {
    TruePdfRedactionWriterCapabilities capabilities;
    TruePdfRedactionWriterCallback write;
};

enum class TruePdfRedactionCoverageState { complete, partial, unsupported, failed };

struct TruePdfRedactionOutputCoverage {
    TruePdfRedactionSurface surface{TruePdfRedactionSurface::rendered_page_appearance};
    TruePdfRedactionCoverageState state{TruePdfRedactionCoverageState::unsupported};
    std::size_t output_units{};
    std::size_t examined_units{};
};

struct TruePdfRedactionSelectionCheck {
    std::string selection_id;
    bool exact_source_selection_confirmed{};
    bool absent_from_output{};
    bool source_objects_unreachable_from_output{};
    bool affected_content_streams_rebuilt{};
    // Required for image regions and any other selection with an explicit region.
    bool rendered_region_check_performed{};
    bool rendered_region_sanitized{};
};

struct TruePdfRedactionResidualFinding {
    TruePdfRedactionSurface surface{TruePdfRedactionSurface::extracted_text};
    // Optional non-sensitive selection ID. Any finding, including one without an ID, fails.
    std::optional<std::string> selection_id;
};

struct TruePdfRedactionVerificationEvidence {
    std::string verifier_id;
    bool independent_of_writer{};
    // The verifier computes these digests from the exact byte spans supplied to its callback.
    std::string source_sha256_hex;
    std::string output_sha256_hex;
    bool source_pdf_structurally_valid{};
    bool output_pdf_structurally_valid{};
    std::size_t source_page_count{};
    std::size_t output_page_count{};
    bool source_encrypted{};
    bool source_decryption_authorized{};
    bool source_modification_permission_known{};
    bool source_modification_allowed{};
    std::size_t source_digital_signature_count{};
    std::size_t output_digital_signature_count{};
    std::vector<TruePdfRedactionOutputCoverage> output_coverage;
    std::vector<TruePdfRedactionSelectionCheck> selection_checks;
    std::vector<TruePdfRedactionResidualFinding> residual_findings;
};

using TruePdfRedactionVerifierCallback = std::function<OperationResult<TruePdfRedactionVerificationEvidence>(
    std::span<const std::byte> source_pdf_bytes, std::span<const std::byte> output_pdf_bytes,
    const TruePdfRedactionSourceFacts& source_facts,
    std::span<const TruePdfRedactionSelection> selections, std::stop_token cancellation)>;

struct TruePdfRedactionOutputVerifier {
    std::string verifier_id;
    TruePdfRedactionVerifierCallback verify;
};

struct TruePdfRedactionReport {
    // These bytes are present only after the independent verifier has confirmed complete
    // surface coverage, no residual findings, every selection's removal, and structural validity.
    std::vector<std::byte> redacted_pdf_bytes;
    std::string source_sha256_hex;
    std::string output_sha256_hex;
    std::string writer_id;
    std::string verifier_id;
    std::size_t source_bytes{};
    std::size_t output_bytes{};
    std::size_t page_count{};
    std::size_t selection_count{};
    std::size_t verified_surface_count{};
    std::size_t invalidated_source_signature_count{};
    std::size_t output_signature_count{};
    bool all_declared_surfaces_complete{};
    bool zero_residual_findings{};
    bool all_selected_content_removed{};
    bool source_data_mutated{};
    // Digital signatures are not preserved. Existing signatures must be explicitly acknowledged;
    // this implementation does not re-sign, enforce PDF permissions, decrypt, parse, or write PDFs.
    std::string limitations;
};

// Orchestrates locally configured writer and independent verifier callbacks. It does not parse,
// decrypt, or serialize PDF data. The verifier must independently bind all evidence to the exact
// source/output spans and cover every declared surface. No output bytes are returned on any gap.
[[nodiscard]] OperationResult<TruePdfRedactionReport>
redact_pdf_true(const TruePdfRedactionRequest& request, const TruePdfRedactionWriter& writer,
                const TruePdfRedactionOutputVerifier& verifier,
                const TruePdfRedactionOptions& options = {}, std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(TruePdfRedactionSurface surface) noexcept;
[[nodiscard]] std::string_view to_string(TruePdfRedactionSelectionKind kind) noexcept;
[[nodiscard]] std::string_view to_string(TruePdfRedactionSurfacePresence presence) noexcept;

} // namespace nudglet::diagnostics
