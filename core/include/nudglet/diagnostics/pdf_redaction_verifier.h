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
    opaque_evidence_present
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

struct PdfRedactionVerifierInput {
    PdfRedactionDocumentInfo document;
    std::vector<PdfRedactionTarget> targets;
    std::vector<PdfRedactionEvidence> evidence;
    std::vector<PdfSurfaceCoverage> coverage;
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
    // Explicitly limits the claim made by a no-match result to caller-supplied, declared coverage.
    std::string scope_notice;
};

// Searches caller-supplied PDF extraction/OCR evidence for caller-selected sensitive literals.
// The verifier has no PDF parser, renderer, OCR engine, or attachment decoder; all seven evidence
// surfaces require explicit coverage declarations. A no-match outcome means only that the supplied
// evidence declared complete contained no target match. It never claims a redaction operation or
// the PDF's complete removal has been proven.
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
