// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a local, bounded RE2 Regex Workbench page to the dashboard tabs.
// Keep the workspace alive while the dashboard is shown and destroy it before parent_tabs.
class RegexWorkbenchWorkspace final {
public:
    explicit RegexWorkbenchWorkspace(Fl_Tabs& parent_tabs);
    ~RegexWorkbenchWorkspace();

    RegexWorkbenchWorkspace(const RegexWorkbenchWorkspace&) = delete;
    RegexWorkbenchWorkspace& operator=(const RegexWorkbenchWorkspace&) = delete;
    RegexWorkbenchWorkspace(RegexWorkbenchWorkspace&&) = delete;
    RegexWorkbenchWorkspace& operator=(RegexWorkbenchWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
