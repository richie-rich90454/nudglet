// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a bounded, read-only PDF font-resource review page to the dashboard.
class PdfFontGlyphAuditorWorkspace final {
public:
    explicit PdfFontGlyphAuditorWorkspace(Fl_Tabs& parent_tabs);
    ~PdfFontGlyphAuditorWorkspace();

    PdfFontGlyphAuditorWorkspace(const PdfFontGlyphAuditorWorkspace&) = delete;
    PdfFontGlyphAuditorWorkspace& operator=(const PdfFontGlyphAuditorWorkspace&) = delete;
    PdfFontGlyphAuditorWorkspace(PdfFontGlyphAuditorWorkspace&&) = delete;
    PdfFontGlyphAuditorWorkspace& operator=(PdfFontGlyphAuditorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
