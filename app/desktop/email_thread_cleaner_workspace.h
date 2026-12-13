// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class EmailThreadCleanerWorkspace final {
public:
    // Adds a local-only email thread review workspace to the dashboard tabs.
    explicit EmailThreadCleanerWorkspace(Fl_Tabs& parent_tabs);
    ~EmailThreadCleanerWorkspace();

    EmailThreadCleanerWorkspace(const EmailThreadCleanerWorkspace&) = delete;
    EmailThreadCleanerWorkspace& operator=(const EmailThreadCleanerWorkspace&) = delete;
    EmailThreadCleanerWorkspace(EmailThreadCleanerWorkspace&&) = delete;
    EmailThreadCleanerWorkspace& operator=(EmailThreadCleanerWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
