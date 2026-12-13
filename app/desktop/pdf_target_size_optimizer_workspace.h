// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds local qpdf-backed PDF inspection/lossless compact-copy and measured-facts planning workflows.
class PdfTargetSizeOptimizerWorkspace final {
public:
    // Keep this object alive while the dashboard is open; destroy it before parent_tabs.
    explicit PdfTargetSizeOptimizerWorkspace(Fl_Tabs& parent_tabs);
    ~PdfTargetSizeOptimizerWorkspace();

    PdfTargetSizeOptimizerWorkspace(const PdfTargetSizeOptimizerWorkspace&) = delete;
    PdfTargetSizeOptimizerWorkspace& operator=(const PdfTargetSizeOptimizerWorkspace&) = delete;
    PdfTargetSizeOptimizerWorkspace(PdfTargetSizeOptimizerWorkspace&&) = delete;
    PdfTargetSizeOptimizerWorkspace& operator=(PdfTargetSizeOptimizerWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
