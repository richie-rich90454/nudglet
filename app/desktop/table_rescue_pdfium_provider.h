// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/table_rescue.h"
#include "nudglet/workers/pdfium_worker_client.h"

#include <filesystem>
#include <string>
#include <vector>

namespace nudglet::desktop {

struct TableRescuePdfiumProvider {
    diagnostics::TableRescueEvidenceProvider evidence;
    std::vector<std::string> coverage_notes;
};

// Builds a local, isolated PDF text-layout provider. An optional data root is useful for a
// caller-owned private test/application directory; an empty root uses Nudglet's private cache.
[[nodiscard]] TableRescuePdfiumProvider make_table_rescue_pdfium_provider(
    workers::PdfiumWorkerClientOptions worker_options = {},
    std::filesystem::path private_data_root = {});

} // namespace nudglet::desktop
