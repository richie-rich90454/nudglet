// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class EmailAuthenticationWorkspace final {
public:
    // Adds the local-only Email Authentication Analyzer page to the dashboard.
    // Keep the workspace alive with the dashboard; destroy it before parent_tabs.
    explicit EmailAuthenticationWorkspace(Fl_Tabs& parent_tabs);
    ~EmailAuthenticationWorkspace();

    EmailAuthenticationWorkspace(const EmailAuthenticationWorkspace&) = delete;
    EmailAuthenticationWorkspace& operator=(const EmailAuthenticationWorkspace&) = delete;
    EmailAuthenticationWorkspace(EmailAuthenticationWorkspace&&) = delete;
    EmailAuthenticationWorkspace& operator=(EmailAuthenticationWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
