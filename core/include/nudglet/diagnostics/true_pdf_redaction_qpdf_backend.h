// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/true_pdf_redaction.h"
#include "nudglet/diagnostics/pdf_redaction_verifier.h"
#include "nudglet/workers/pdfium_worker_client.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kTruePdfRedactionQpdfMaximumInputBytes = 128U << 20U;
inline constexpr std::size_t kTruePdfRedactionQpdfMaximumObjects = 250'000U;
inline constexpr std::size_t kTruePdfRedactionQpdfMaximumDecodedStreamBytes = 512U << 20U;
inline constexpr std::size_t kTruePdfRedactionQpdfMaximumPages = 1'000U;

struct TruePdfRedactionQpdfBackendOptions {
    // The source PDF is processed locally. This password is never copied into results or errors.
    // qpdf permissions are checked before the core redaction orchestration is invoked.
    std::string decryption_password;
    std::size_t maximum_input_bytes{kTruePdfRedactionQpdfMaximumInputBytes};
    std::size_t maximum_output_bytes{kTruePdfRedactionMaximumOutputBytes};
    std::size_t maximum_objects{kTruePdfRedactionQpdfMaximumObjects};
    std::size_t maximum_decoded_stream_bytes{kTruePdfRedactionQpdfMaximumDecodedStreamBytes};
    workers::PdfiumWorkerClientOptions pdfium;
    // Must be an existing private Nudglet per-user data/cache directory. PDFium source, output,
    // decrypted analysis copies, and render artifacts are staged only below this directory.
    std::filesystem::path private_temporary_root;
};

struct TruePdfRedactionPdfInspection {
    TruePdfRedactionSourceFacts source_facts;
    std::size_t page_count{};
    std::size_t object_count{};
    std::size_t stream_count{};
    std::size_t annotation_count{};
    std::size_t metadata_object_count{};
    std::size_t embedded_file_count{};
    bool qpdf_warnings_free{};
    std::vector<std::string> limitations;
};

struct TruePdfRedactionSurfaceEvidence {
    std::vector<PdfRedactionEvidence> evidence;
    std::vector<PdfSurfaceCoverage> coverage;
    std::vector<std::string> limitations;
    std::size_t source_bytes{};
    std::size_t page_count{};
    bool qpdf_warnings_free{};
};

// Uses qpdf's non-recovering parser to bind page, signature, permission, metadata, annotation,
// attachment, and stream facts to these exact bytes. PDFium's isolated worker is required by the
// redaction operation for target text extraction and output rendering.
[[nodiscard]] OperationResult<TruePdfRedactionPdfInspection> inspect_true_pdf_redaction_pdf(
    std::span<const std::byte> source_pdf_bytes,
    const TruePdfRedactionQpdfBackendOptions& options = {},
    std::stop_token cancellation = {});

// Extracts bounded, searchable evidence from qpdf-visible metadata, annotations, embedded
// attachments, page content strings, and text drawn with PDF text rendering modes 3 or 7.
// Unsupported encodings and non-text attachment payloads keep their surface incomplete.
[[nodiscard]] OperationResult<TruePdfRedactionSurfaceEvidence> inspect_true_pdf_redaction_evidence(
    std::span<const std::byte> source_pdf_bytes,
    const TruePdfRedactionQpdfBackendOptions& options,
    std::size_t maximum_evidence_records,
    std::size_t maximum_evidence_bytes,
    std::stop_token cancellation = {});

// qpdf writes a new PDF with the source's unreferenced objects discarded. The independent
// verifier reparses the exact output, rechecks every requested selector, extracts page text with
// the isolated PDFium worker, and renders every output page. A page-based text/annotation
// selection causes full-page raster redaction when no per-character location is available; an
// explicit image region is blacked out in a fresh raster of that page. All selected pages lose
// their original text, resources, annotations, and source streams. No output bytes are returned
// if parsing, selector binding, rewriting, or verification is incomplete.
[[nodiscard]] OperationResult<TruePdfRedactionReport> redact_pdf_true_with_qpdf(
    const TruePdfRedactionRequest& request,
    const TruePdfRedactionQpdfBackendOptions& backend_options,
    const TruePdfRedactionOptions& redaction_options = {},
    std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
