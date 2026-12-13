// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a local-only PDF redaction evidence review workspace to the dashboard.
class PdfRedactionVerifierWorkspace final {
public:
    explicit PdfRedactionVerifierWorkspace(Fl_Tabs& parent_tabs);
    ~PdfRedactionVerifierWorkspace();

    PdfRedactionVerifierWorkspace(const PdfRedactionVerifierWorkspace&) = delete;
    PdfRedactionVerifierWorkspace& operator=(const PdfRedactionVerifierWorkspace&) = delete;
    PdfRedactionVerifierWorkspace(PdfRedactionVerifierWorkspace&&) = delete;
    PdfRedactionVerifierWorkspace& operator=(PdfRedactionVerifierWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
