// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/scan_batch_deskewer.h"
#include "nudglet/diagnostics/raster_pdf_encoder.h"

#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr double kScanBatchDeskewerPdfDefaultDpi = 300.0;
inline constexpr double kScanBatchDeskewerPdfMinimumDpi = 36.0;
inline constexpr double kScanBatchDeskewerPdfMaximumDpi = 2'400.0;

struct ScanBatchPdfExportOptions {
    // Pixel dimensions are translated to physical page size using this resolution.
    double dpi{kScanBatchDeskewerPdfDefaultDpi};
    RasterPdfEncoderOptions encoder;
};

// Encodes the reviewed preview rasters from a deskew report into a lossless image-only PDF.
// Pages remain in original input order. Rotation, deskew, and any enabled boundary crop are
// already reflected in preview_rgba and output dimensions; suggested_page_order is never applied.
// At 300 DPI by default, output page dimensions are derived from the processed pixel dimensions.
// The result is raster-only: no OCR, searchable text, vector content, or source metadata is added.
[[nodiscard]] OperationResult<std::vector<std::uint8_t>>
encode_scan_batch_deskewer_pdf(const ScanBatchDeskewReport& report,
                               const ScanBatchPdfExportOptions& options = {},
                               std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
