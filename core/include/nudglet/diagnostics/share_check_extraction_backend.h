// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/share_check.h"
#include "nudglet/workers/pdfium_worker_client.h"
#include "nudglet/workers/tesseract_ocr_worker_client.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kShareCheckExtractionMaximumInputBytes = 64U << 20U;
inline constexpr std::size_t kShareCheckExtractionMaximumPagesPerPdf = 256U;
inline constexpr std::size_t kShareCheckExtractionMaximumTotalPdfPages = 1'024U;
inline constexpr std::size_t kShareCheckExtractionMaximumRenderedPages = kShareCheckMaximumImages;

struct ShareCheckExtractionOcrOptions {
    workers::TesseractOcrWorkerClientOptions worker;
    std::filesystem::path tessdata_directory;
    std::vector<std::string> selected_languages;
    std::uint32_t dpi{200U};
};

struct ShareCheckExtractionOptions {
    workers::PdfiumWorkerClientOptions pdfium;
    // Required for private PDF render artifacts and optional OCR staging. This must be an
    // existing, secured per-user application data directory; no system temp fallback is used.
    std::filesystem::path private_temporary_root;
    std::optional<ShareCheckExtractionOcrOptions> ocr;
    ShareCheckOptions inspection;
    std::size_t maximum_input_bytes{kShareCheckExtractionMaximumInputBytes};
    std::size_t maximum_pages_per_pdf{kShareCheckExtractionMaximumPagesPerPdf};
    std::size_t maximum_total_pdf_pages{kShareCheckExtractionMaximumTotalPdfPages};
    std::size_t maximum_rendered_pages{kShareCheckExtractionMaximumRenderedPages};
};

struct ShareCheckExtractedFileSummary {
    // Opaque review token. Original paths and filenames are never copied into this structure.
    std::string file_id;
    std::string kind;
    std::size_t inspected_units{};
    std::size_t expected_units{};
    bool metadata_complete{};
    bool structure_complete{};
    bool text_complete{};
    bool ocr_complete{};
    bool qr_analysis_complete{};
    bool face_analysis_complete{};
};

struct ShareCheckExtractionReport {
    ShareCheckReport disclosures;
    std::vector<ShareCheckExtractedFileSummary> files;
    // Fixed explanatory statements, without paths or source content.
    std::vector<std::string> coverage_gaps;
};

// Extracts and inspects only explicitly selected local PDF and raster-image files. Each PDF is
// staged once in the secured private workspace, inspected for bounded document-info values,
// catalog XMP values, annotation text, and embedded-file structure/content with qpdf, then read
// through the isolated PDFium worker. Supported UTF-8/UTF-16 text, CSV, and TSV attachments are
// scanned; other attachment types remain incomplete. Still raster files use the bounded FFmpeg
// decoder. Optional OCR uses only the caller-configured local Tesseract worker. QR payloads, OCR
// text, metadata values, attachment text, filenames, and file paths are never copied into the
// returned report. Invisible/clipped/occluded PDF text is not classified.
[[nodiscard]] OperationResult<ShareCheckExtractionReport>
inspect_selected_local_files(std::span<const std::filesystem::path> selected_files,
                             const ShareCheckExtractionOptions& options,
                             std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
