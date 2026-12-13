// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a caller-facts geometry planner and writer-evidence review page.
class PdfGeometryNormalizerWorkspace final {
public:
    explicit PdfGeometryNormalizerWorkspace(Fl_Tabs& parent_tabs);
    ~PdfGeometryNormalizerWorkspace();

    PdfGeometryNormalizerWorkspace(const PdfGeometryNormalizerWorkspace&) = delete;
    PdfGeometryNormalizerWorkspace& operator=(const PdfGeometryNormalizerWorkspace&) = delete;
    PdfGeometryNormalizerWorkspace(PdfGeometryNormalizerWorkspace&&) = delete;
    PdfGeometryNormalizerWorkspace& operator=(PdfGeometryNormalizerWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
