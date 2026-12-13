// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a local, review-first alpha-edge repair page to the dashboard.
class AlphaEdgeHaloRepairWorkspace final {
public:
    explicit AlphaEdgeHaloRepairWorkspace(Fl_Tabs& parent_tabs);
    ~AlphaEdgeHaloRepairWorkspace();

    AlphaEdgeHaloRepairWorkspace(const AlphaEdgeHaloRepairWorkspace&) = delete;
    AlphaEdgeHaloRepairWorkspace& operator=(const AlphaEdgeHaloRepairWorkspace&) = delete;
    AlphaEdgeHaloRepairWorkspace(AlphaEdgeHaloRepairWorkspace&&) = delete;
    AlphaEdgeHaloRepairWorkspace& operator=(AlphaEdgeHaloRepairWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
