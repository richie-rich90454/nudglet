// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class NearDuplicateDocumentFinderWorkspace final {
public:
    // Adds a local-only document similarity workspace to the existing dashboard tabs.
    // Keep this instance alive while the dashboard is shown; destroy it before parent_tabs.
    explicit NearDuplicateDocumentFinderWorkspace(Fl_Tabs& parent_tabs);
    ~NearDuplicateDocumentFinderWorkspace();

    NearDuplicateDocumentFinderWorkspace(const NearDuplicateDocumentFinderWorkspace&) = delete;
    NearDuplicateDocumentFinderWorkspace& operator=(const NearDuplicateDocumentFinderWorkspace&) = delete;
    NearDuplicateDocumentFinderWorkspace(NearDuplicateDocumentFinderWorkspace&&) = delete;
    NearDuplicateDocumentFinderWorkspace& operator=(NearDuplicateDocumentFinderWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
