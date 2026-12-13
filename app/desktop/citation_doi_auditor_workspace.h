// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class CitationDoiAuditorWorkspace final {
public:
    // Adds a local citation review workspace to the dashboard tabs.
    // Keep this object alive with the dashboard and destroy it before parent_tabs.
    explicit CitationDoiAuditorWorkspace(Fl_Tabs& parent_tabs);
    ~CitationDoiAuditorWorkspace();

    CitationDoiAuditorWorkspace(const CitationDoiAuditorWorkspace&) = delete;
    CitationDoiAuditorWorkspace& operator=(const CitationDoiAuditorWorkspace&) = delete;
    CitationDoiAuditorWorkspace(CitationDoiAuditorWorkspace&&) = delete;
    CitationDoiAuditorWorkspace& operator=(CitationDoiAuditorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
