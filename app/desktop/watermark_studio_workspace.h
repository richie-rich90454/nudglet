// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds the local image watermark preview and export workflow to the dashboard.
// Keep this object alive while the dashboard is shown and destroy it before parent_tabs.
class WatermarkStudioWorkspace final {
public:
    explicit WatermarkStudioWorkspace(Fl_Tabs& parent_tabs);
    ~WatermarkStudioWorkspace();

    WatermarkStudioWorkspace(const WatermarkStudioWorkspace&) = delete;
    WatermarkStudioWorkspace& operator=(const WatermarkStudioWorkspace&) = delete;
    WatermarkStudioWorkspace(WatermarkStudioWorkspace&&) = delete;
    WatermarkStudioWorkspace& operator=(WatermarkStudioWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
