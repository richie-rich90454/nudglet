// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/near_duplicate_document_finder.h"
#include "nudglet/workers/pdfium_worker_client.h"

#include <filesystem>

namespace nudglet::desktop {

// Returns an empty callback when no separate PDFium worker has been selected. Otherwise the
// callback stages each already-bounded input in a private workspace and extracts embedded text
// page by page through the isolated worker. It never performs OCR.
[[nodiscard]] diagnostics::NearDuplicateLocalTextEngine make_near_duplicate_pdfium_text_extractor(
    workers::PdfiumWorkerClientOptions worker_options,
    std::filesystem::path private_data_root = {});

} // namespace nudglet::desktop
