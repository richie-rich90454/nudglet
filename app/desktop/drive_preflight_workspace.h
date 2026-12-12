// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class DrivePreflightWorkspace final {
public:
    // Adds a dedicated Cross-Platform Drive Preflight page to the dashboard's
    // tabs. Keep the workspace alive while the window runs and destroy it
    // before the parent tabs.
    explicit DrivePreflightWorkspace(Fl_Tabs& parent_tabs);
    ~DrivePreflightWorkspace();

    DrivePreflightWorkspace(const DrivePreflightWorkspace&) = delete;
    DrivePreflightWorkspace& operator=(const DrivePreflightWorkspace&) = delete;
    DrivePreflightWorkspace(DrivePreflightWorkspace&&) = delete;
    DrivePreflightWorkspace& operator=(DrivePreflightWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
