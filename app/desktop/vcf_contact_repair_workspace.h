// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class VcfContactRepairWorkspace final {
public:
    // Adds a local vCard repair and review page to the dashboard tabs. Keep this
    // instance alive while the window is shown and destroy it before parent_tabs.
    explicit VcfContactRepairWorkspace(Fl_Tabs& parent_tabs);
    ~VcfContactRepairWorkspace();

    VcfContactRepairWorkspace(const VcfContactRepairWorkspace&) = delete;
    VcfContactRepairWorkspace& operator=(const VcfContactRepairWorkspace&) = delete;
    VcfContactRepairWorkspace(VcfContactRepairWorkspace&&) = delete;
    VcfContactRepairWorkspace& operator=(VcfContactRepairWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
