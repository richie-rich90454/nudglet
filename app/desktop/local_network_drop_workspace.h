// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class LocalNetworkDropWorkspace final {
public:
    // Adds the local-only, consent-gated network transfer page to the dashboard.
    // Keep this object alive until before its parent Fl_Tabs is destroyed.
    explicit LocalNetworkDropWorkspace(Fl_Tabs& parent_tabs);
    ~LocalNetworkDropWorkspace();

    LocalNetworkDropWorkspace(const LocalNetworkDropWorkspace&) = delete;
    LocalNetworkDropWorkspace& operator=(const LocalNetworkDropWorkspace&) = delete;
    LocalNetworkDropWorkspace(LocalNetworkDropWorkspace&&) = delete;
    LocalNetworkDropWorkspace& operator=(LocalNetworkDropWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
