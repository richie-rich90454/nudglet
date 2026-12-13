// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds an editable, local-only PDF submission preflight workspace to the dashboard.
class PdfSubmissionPreflightWorkspace final {
public:
    explicit PdfSubmissionPreflightWorkspace(Fl_Tabs& parent_tabs);
    ~PdfSubmissionPreflightWorkspace();

    PdfSubmissionPreflightWorkspace(const PdfSubmissionPreflightWorkspace&) = delete;
    PdfSubmissionPreflightWorkspace& operator=(const PdfSubmissionPreflightWorkspace&) = delete;
    PdfSubmissionPreflightWorkspace(PdfSubmissionPreflightWorkspace&&) = delete;
    PdfSubmissionPreflightWorkspace& operator=(PdfSubmissionPreflightWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
