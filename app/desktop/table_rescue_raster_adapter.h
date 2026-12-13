// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/screen_to_table_extractor.h"
#include "nudglet/diagnostics/table_rescue.h"

#include <cstddef>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::desktop {

struct TableRescueRasterAdapterResult {
    std::vector<diagnostics::TableRescueCandidateEvidence> candidates;
    // Fixed, source-independent statements and counts. These contain no source path or OCR text.
    std::vector<std::string> coverage_notes;
};

// Segments the selected crop with Screen-to-Table and invokes only the supplied local OCR callback.
// At most one candidate is produced. The callback has no confidence return channel, so no OCR or
// extraction confidence is fabricated for cells or the candidate.
[[nodiscard]] OperationResult<TableRescueRasterAdapterResult> adapt_table_rescue_raster(
    const diagnostics::TableRescueSourceView& source,
    diagnostics::ScreenTableRect selected_region,
    const diagnostics::ScreenTableOcrCallback& ocr,
    std::size_t maximum_candidates,
    std::size_t maximum_total_cells,
    diagnostics::ScreenTableExtractionOptions segmentation_options = {},
    std::stop_token cancellation = {});

} // namespace nudglet::desktop
