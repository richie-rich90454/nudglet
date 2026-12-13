// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/near_duplicate_document_finder.h"
#include "nudglet/workers/pdfium_worker_client.h"
#include "nudglet/workers/tesseract_ocr_worker_client.h"

#include <filesystem>
#include <string>
#include <vector>

namespace nudglet::desktop {

// Returns an empty callback when no separate PDFium worker has been selected. Otherwise the
// callback stages each already-bounded input in a private workspace and extracts embedded text
// page by page through the isolated worker. It never performs OCR.
[[nodiscard]] diagnostics::NearDuplicateLocalTextEngine make_near_duplicate_pdfium_text_extractor(
    workers::PdfiumWorkerClientOptions worker_options,
    std::filesystem::path private_data_root = {});

// Returns an empty callback unless both local workers, the local tessdata directory, and at least
// one installed language are selected. It extracts embedded text page-by-page, OCRs only pages
// without searchable text, and reports whether OCR completed successfully for any page.
[[nodiscard]] diagnostics::NearDuplicateLocalDocumentEngine
make_near_duplicate_pdfium_tesseract_document_extractor(
    workers::PdfiumWorkerClientOptions pdfium_worker_options,
    workers::TesseractOcrWorkerClientOptions ocr_worker_options,
    std::filesystem::path tessdata_directory,
    std::vector<std::string> selected_languages,
    std::filesystem::path private_data_root = {});

// Returns an empty callback unless a separately installed local Tesseract worker, an explicit
// local tessdata directory, and at least one language identifier are configured. Raster images
// are decoded from the bounded in-memory input; PDFs require a configured PDFium worker and are
// rendered page-by-page into private temporary RGB24 artifacts before OCR.
[[nodiscard]] diagnostics::NearDuplicateLocalTextEngine make_near_duplicate_tesseract_ocr_extractor(
    workers::TesseractOcrWorkerClientOptions ocr_worker_options,
    std::filesystem::path tessdata_directory,
    std::vector<std::string> selected_languages,
    workers::PdfiumWorkerClientOptions pdfium_worker_options = {},
    std::filesystem::path private_data_root = {});

} // namespace nudglet::desktop
