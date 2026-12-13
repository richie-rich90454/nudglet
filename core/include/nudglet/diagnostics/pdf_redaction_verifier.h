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

inline constexpr std::size_t kPdfRedactionVerifierMaximumTargets = 32U;
inline constexpr std::size_t kPdfRedactionVerifierMaximumTargetBytes = 4'096U;
inline constexpr std::size_t kPdfRedactionVerifierMaximumTotalTargetBytes = 64U << 10U;
inline constexpr std::size_t kPdfRedactionVerifierMaximumEvidenceRecords = 20'000U;
inline constexpr std::size_t kPdfRedactionVerifierMaximumEvidenceRecordBytes = 1U << 20U;
inline constexpr std::size_t kPdfRedactionVerifierMaximumEvidenceBytes = 16U << 20U;
inline constexpr std::size_t kPdfRedactionVerifierMaximumFindings = 4'096U;
inline constexpr std::size_t kPdfRedactionVerifierMaximumMatchWork = 512U << 20U;
inline constexpr std::size_t kPdfRedactionVerifierMaximumPages = 100'000U;
inline constexpr std::size_t kPdfRedactionVerifierMaximumAttachments = 4'096U;
inline constexpr std::size_t kPdfRedactionVerifierMaximumAttachmentNameTreeDepth = 64U;
inline constexpr std::size_t kPdfRedactionVerifierMaximumAttachmentNameBytes = 1'024U;
inline constexpr std::size_t kPdfRedactionVerifierMaximumAttachmentFilterNames = 16U;
inline constexpr std::size_t kPdfRedactionVerifierMaximumAttachmentFilterNameBytes = 128U;

enum class PdfRedactionSurface {
    extracted_text,
    hidden_text,
    rendered_page_ocr,
    metadata,
    annotations,
    embedded_attachments,
    content_streams
};

enum class PdfEvidenceRepresentation {
    extracted_text,
    ocr_text,
    decoded_pdf_string,
    opaque_binary
};

enum class PdfCoverageState { complete, partial, unsupported, failed };
enum class PdfSensitiveMatchMode { exact_bytes, ascii_case_insensitive, ascii_case_and_whitespace_insensitive };
enum class PdfEmbeddedAttachmentSource { name_tree, file_attachment_annotation };
enum class PdfAttachmentScanState { not_reported, complete, partial };

enum class PdfRedactionVerificationStatus {
    sensitive_content_found,
    incomplete_evidence,
    no_match_in_declared_complete_evidence
};

enum class PdfRedactionCoverageGapReason {
    coverage_not_reported,
    coverage_not_complete,
    examined_unit_count_mismatch,
    page_coverage_mismatch,
    opaque_evidence_present,
    attachment_payload_not_scanned,
    attachment_inventory_incomplete
};

struct PdfRedactionTarget {
    // A short non-sensitive identifier shown in findings. The target value is never echoed.
    std::string id;
    std::string value;
    PdfSensitiveMatchMode match_mode{PdfSensitiveMatchMode::exact_bytes};
};

struct PdfRedactionEvidence {
    PdfRedactionSurface surface{PdfRedactionSurface::extracted_text};
    PdfEvidenceRepresentation representation{PdfEvidenceRepresentation::extracted_text};
    // One-based page number when applicable. This is a hint, not a substitute for coverage counts.
    std::optional<std::uint32_t> page_number;
    // Caller-extracted text or an opaque-byte marker. Content is not copied into the report.
    std::string content;
};

struct PdfSurfaceCoverage {
    PdfRedactionSurface surface{PdfRedactionSurface::extracted_text};
    PdfCoverageState state{PdfCoverageState::unsupported};
    // Number of source units that the caller's provider says exist and were examined.
    // For the three page-based surfaces, these are PDF pages and must match page_count.
    std::size_t expected_units{};
    std::size_t examined_units{};
};

struct PdfRedactionDocumentInfo {
    // A short, non-sensitive caller label or document hash; no filesystem handle is opened here.
    std::string document_id;
    std::optional<std::size_t> page_count;
};

// One embedded file discovered by a caller's read-only PDF walk. Only descriptor fields are
// carried here; the attachment payload is never read or decoded.
struct PdfEmbeddedAttachment {
    // Name tree key or annotation file-spec name. It is never copied into a report.
    std::string name;
    PdfEmbeddedAttachmentSource source{PdfEmbeddedAttachmentSource::name_tree};
    // Declared /Params /Size, when the embedded file stream declares one.
    std::optional<std::uint64_t> declared_size;
    // True when the file specification resolves to an embedded file stream payload.
    bool stream_payload_present{};
    // Declared /Filter names of the embedded file stream, in stream order.
    std::vector<std::string> filter_names;
    // True when the attachment name exceeded the verifier's name bound and was not retained.
    bool name_over_limit{};
    // True when one or more filter names were omitted because they exceeded a verifier bound.
    bool filter_names_truncated{};
    // True when the file specification or its stream dictionary could not be fully parsed.
    bool malformed{};
};

struct PdfEmbeddedAttachmentInventory {
    // False when the caller did not walk attachment sources for this document.
    bool reported{};
    // True only when the entire /Names /EmbeddedFiles tree and every file attachment annotation
    // were walked without truncation, duplicate keys, cycles, or unparsable nodes.
    bool enumeration_complete{};
    std::size_t name_tree_depth{};
    bool duplicate_name_keys{};
    bool malformed_tree{};
    std::vector<PdfEmbeddedAttachment> attachments;
};

struct PdfRedactionVerifierInput {
    PdfRedactionDocumentInfo document;
    std::vector<PdfRedactionTarget> targets;
    std::vector<PdfRedactionEvidence> evidence;
    std::vector<PdfSurfaceCoverage> coverage;
    PdfEmbeddedAttachmentInventory attachments;
};

struct PdfRedactionVerifierOptions {
    // Per-call limits can be lowered but cannot exceed the public hard limits.
    std::size_t maximum_evidence_records{kPdfRedactionVerifierMaximumEvidenceRecords};
    std::size_t maximum_evidence_bytes{kPdfRedactionVerifierMaximumEvidenceBytes};
    std::size_t maximum_findings{kPdfRedactionVerifierMaximumFindings};
    std::size_t maximum_match_work{kPdfRedactionVerifierMaximumMatchWork};
};

struct PdfRedactionFinding {
    std::string target_id;
    PdfRedactionSurface surface{PdfRedactionSurface::extracted_text};
    std::optional<std::uint32_t> page_number;
    std::size_t evidence_record_index{};
    std::size_t occurrence_count{};
};

struct PdfRedactionCoverageGap {
    PdfRedactionSurface surface{PdfRedactionSurface::extracted_text};
    PdfRedactionCoverageGapReason reason{PdfRedactionCoverageGapReason::coverage_not_reported};
    PdfCoverageState reported_state{PdfCoverageState::unsupported};
    std::size_t expected_units{};
    std::size_t examined_units{};
};

// A privacy-safe view of one embedded attachment. The attachment name and payload are absent;
// only opaque target identifiers can indicate a name match.
struct PdfAttachmentInventoryEntry {
    PdfEmbeddedAttachmentSource source{PdfEmbeddedAttachmentSource::name_tree};
    std::optional<std::uint64_t> declared_size;
    bool stream_payload_present{};
    std::vector<std::string> filter_names;
    std::vector<std::string> matched_target_ids;
    bool malformed{};
    bool filter_names_truncated{};
    bool name_over_limit{};
};

struct PdfAttachmentInventoryReport {
    PdfAttachmentScanState scan_state{PdfAttachmentScanState::not_reported};
    std::size_t attachment_count{};
    std::size_t entry_count{};
    std::size_t name_matched_pairs{};
    std::size_t name_match_occurrences{};
    bool entries_truncated{};
    bool duplicate_name_keys{};
    bool name_tree_depth_exceeded{};
    bool malformed_tree{};
    bool malformed_entries{};
    std::vector<PdfAttachmentInventoryEntry> entries;
};

struct PdfRedactionVerificationReport {
    PdfRedactionVerificationStatus status{PdfRedactionVerificationStatus::incomplete_evidence};
    bool coverage_complete{};
    std::string document_id;
    std::size_t evidence_record_count{};
    std::size_t searchable_record_count{};
    std::size_t evidence_bytes{};
    std::size_t matched_target_record_pairs{};
    std::size_t total_occurrences{};
    bool findings_truncated{};
    std::vector<PdfRedactionFinding> findings;
    std::vector<PdfRedactionCoverageGap> coverage_gaps;
    PdfAttachmentInventoryReport attachments;
    // Explicitly limits the claim made by a no-match result to caller-supplied, declared coverage.
    std::string scope_notice;
};

// Searches caller-supplied PDF extraction/OCR evidence for caller-selected sensitive literals and
// inventories caller-reported embedded attachments. The verifier has no PDF parser, renderer, OCR
// engine, or attachment decoder; all seven evidence surfaces require explicit coverage declarations,
// and attachment descriptors are supplied by a read-only caller walk of the /Names /EmbeddedFiles
// name tree and file attachment annotations. Attachment payload contents are never read, so any
// attachment keeps that surface incomplete. A no-match outcome means only that the supplied evidence
// declared complete contained no target match. It never claims a redaction operation or the PDF's
// complete removal has been proven.
[[nodiscard]] OperationResult<PdfRedactionVerificationReport>
verify_pdf_redaction_evidence(const PdfRedactionVerifierInput& input,
                              const PdfRedactionVerifierOptions& options = {},
                              std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(PdfRedactionSurface surface) noexcept;
[[nodiscard]] std::string_view to_string(PdfEvidenceRepresentation representation) noexcept;
[[nodiscard]] std::string_view to_string(PdfCoverageState state) noexcept;
[[nodiscard]] std::string_view to_string(PdfSensitiveMatchMode mode) noexcept;
[[nodiscard]] std::string_view to_string(PdfRedactionVerificationStatus status) noexcept;
[[nodiscard]] std::string_view to_string(PdfRedactionCoverageGapReason reason) noexcept;

} // namespace nudglet::diagnostics
