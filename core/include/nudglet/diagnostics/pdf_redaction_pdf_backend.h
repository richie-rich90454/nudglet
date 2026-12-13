// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/pdf_redaction_verifier.h"
#include "nudglet/diagnostics/true_pdf_redaction_qpdf_backend.h"
#include "nudglet/workers/pdfium_worker_client.h"
#include "nudglet/workers/tesseract_ocr_worker_client.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kPdfRedactionPdfBackendMaximumPageTextBytes = 160U << 10U;
inline constexpr std::size_t kPdfRedactionPdfBackendMaximumPages = 1'000U;

struct PdfRedactionPdfBackendOcrOptions {
    workers::TesseractOcrWorkerClientOptions worker;
    std::filesystem::path tessdata_directory;
    // The private root must be an existing per-user Nudglet data/cache directory.
    std::filesystem::path private_temporary_root;
    // Exact, locally installed Tesseract language IDs; no default language is inferred.
    std::vector<std::string> selected_languages;
    std::uint32_t dpi{200U};
};

struct PdfRedactionPdfBackendOptions {
    workers::PdfiumWorkerClientOptions pdfium;
    // qpdf runs in read-only memory mode; its own parser, object, and decoded-stream limits apply.
    TruePdfRedactionQpdfBackendOptions qpdf;
    std::optional<PdfRedactionPdfBackendOcrOptions> ocr;
    std::size_t maximum_pages{kPdfRedactionPdfBackendMaximumPages};
    std::size_t maximum_page_text_bytes{kPdfRedactionPdfBackendMaximumPageTextBytes};
    std::size_t maximum_evidence_bytes{kPdfRedactionVerifierMaximumEvidenceBytes};
    std::size_t maximum_evidence_records{kPdfRedactionVerifierMaximumEvidenceRecords};
};

struct PdfRedactionPdfBackendProvider {
    std::function<OperationResult<workers::PdfiumDocumentInfo>(
        const std::filesystem::path&, std::string, std::stop_token)> inspect;
    std::function<OperationResult<workers::PdfiumPageText>(
        const std::filesystem::path&, std::uint32_t, std::string, std::stop_token)> extract_page_text;
    std::function<OperationResult<workers::PdfiumRenderedPage>(
        const std::filesystem::path&, std::uint32_t, std::uint32_t,
        const std::filesystem::path&, std::string, std::stop_token)> render_page_rgb24;
};

struct PdfRedactionPdfBackendReport {
    PdfRedactionVerificationReport verification;
    std::size_t source_bytes{};
    std::size_t page_count{};
    bool page_count_cross_checked{};
    bool input_size_cross_checked{};
    std::vector<std::string> limitations;
};

// Extracts embedded text through the isolated PDFium worker and bounded metadata, annotation,
// attachment, and page-content evidence through qpdf; optionally cross-checks rendered pages with
// explicit local Tesseract OCR. Unsupported encodings and surfaces remain incomplete. A no-match
// result is scoped to collected evidence and never proves that redaction succeeded.
[[nodiscard]] OperationResult<PdfRedactionPdfBackendReport> verify_pdf_file_redaction_evidence(
    const std::filesystem::path& input_pdf, std::string document_id,
    const std::vector<PdfRedactionTarget>& targets,
    const PdfRedactionPdfBackendOptions& options = {},
    const PdfRedactionPdfBackendProvider* provider = nullptr,
    std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
