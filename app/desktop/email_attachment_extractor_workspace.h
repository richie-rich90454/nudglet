// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class EmailAttachmentExtractorWorkspace final {
public:
    // Adds bounded local EML/MBOX extraction and manifest verification tabs.
    // Keep the workspace alive while the dashboard is shown; destroy it before parent_tabs.
    explicit EmailAttachmentExtractorWorkspace(Fl_Tabs& parent_tabs);
    ~EmailAttachmentExtractorWorkspace();

    EmailAttachmentExtractorWorkspace(const EmailAttachmentExtractorWorkspace&) = delete;
    EmailAttachmentExtractorWorkspace& operator=(const EmailAttachmentExtractorWorkspace&) = delete;
    EmailAttachmentExtractorWorkspace(EmailAttachmentExtractorWorkspace&&) = delete;
    EmailAttachmentExtractorWorkspace& operator=(EmailAttachmentExtractorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
