// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a bounded, local visual-similarity review page to the dashboard.
class VisualDuplicateClustererWorkspace final {
public:
    // Keep this object alive while the dashboard is open; destroy it before parent_tabs.
    explicit VisualDuplicateClustererWorkspace(Fl_Tabs& parent_tabs);
    ~VisualDuplicateClustererWorkspace();

    VisualDuplicateClustererWorkspace(const VisualDuplicateClustererWorkspace&) = delete;
    VisualDuplicateClustererWorkspace& operator=(const VisualDuplicateClustererWorkspace&) = delete;
    VisualDuplicateClustererWorkspace(VisualDuplicateClustererWorkspace&&) = delete;
    VisualDuplicateClustererWorkspace& operator=(VisualDuplicateClustererWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
