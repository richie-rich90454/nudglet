// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/table_rescue.h"
#include "nudglet/diagnostics/screen_to_table_extractor.h"
#include "nudglet/engines/engine_manager.h"

#include <memory>
#include <string>
#include <vector>

class Fl_Tabs;

namespace nudglet::desktop {

// Optional local-only providers supplied by the application shell. PDF evidence is never
// guessed from plain text by this workspace: a PDFium/table/OCR implementation must be injected.
// When no raster provider is supplied, the workspace uses the existing bounded Screen-to-Table
// segmentation path and the optional caller-configured local OCR callback.
struct TableRescueWorkspaceProviders {
    diagnostics::TableRescueEvidenceProvider pdf_evidence;
    diagnostics::TableRescueEvidenceProvider raster_evidence;
    diagnostics::ScreenTableOcrCallback raster_ocr;
    std::vector<std::string> pdf_coverage_notes;
    std::vector<std::string> raster_coverage_notes;
    // Optional session manager for explicitly activating installed local OCR language packs.
    engines::EngineManager* engine_manager{};
};

class TableRescueWorkspace final {
public:
    explicit TableRescueWorkspace(Fl_Tabs& parent_tabs,
                                  TableRescueWorkspaceProviders providers = {});
    ~TableRescueWorkspace();

    TableRescueWorkspace(const TableRescueWorkspace&) = delete;
    TableRescueWorkspace& operator=(const TableRescueWorkspace&) = delete;
    TableRescueWorkspace(TableRescueWorkspace&&) = delete;
    TableRescueWorkspace& operator=(TableRescueWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
