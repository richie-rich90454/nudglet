// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class FolderSnapshotWorkspace final {
public:
    // Adds bounded, local folder inventory and manifest comparison to the dashboard.
    explicit FolderSnapshotWorkspace(Fl_Tabs& parent_tabs);
    ~FolderSnapshotWorkspace();

    FolderSnapshotWorkspace(const FolderSnapshotWorkspace&) = delete;
    FolderSnapshotWorkspace& operator=(const FolderSnapshotWorkspace&) = delete;
    FolderSnapshotWorkspace(FolderSnapshotWorkspace&&) = delete;
    FolderSnapshotWorkspace& operator=(FolderSnapshotWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
