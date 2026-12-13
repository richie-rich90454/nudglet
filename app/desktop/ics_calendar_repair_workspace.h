// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class IcsCalendarRepairWorkspace final {
public:
    // Adds a local-only ICS inspection and review page to the dashboard tabs.
    // Keep this instance alive while the dashboard is shown and destroy it before parent_tabs.
    explicit IcsCalendarRepairWorkspace(Fl_Tabs& parent_tabs);
    ~IcsCalendarRepairWorkspace();

    IcsCalendarRepairWorkspace(const IcsCalendarRepairWorkspace&) = delete;
    IcsCalendarRepairWorkspace& operator=(const IcsCalendarRepairWorkspace&) = delete;
    IcsCalendarRepairWorkspace(IcsCalendarRepairWorkspace&&) = delete;
    IcsCalendarRepairWorkspace& operator=(IcsCalendarRepairWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
