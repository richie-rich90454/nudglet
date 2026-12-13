// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds the local stack-trace organization page to the dashboard.
class StackTraceOrganizerWorkspace final {
public:
    explicit StackTraceOrganizerWorkspace(Fl_Tabs& parent_tabs);
    ~StackTraceOrganizerWorkspace();

    StackTraceOrganizerWorkspace(const StackTraceOrganizerWorkspace&) = delete;
    StackTraceOrganizerWorkspace& operator=(const StackTraceOrganizerWorkspace&) = delete;
    StackTraceOrganizerWorkspace(StackTraceOrganizerWorkspace&&) = delete;
    StackTraceOrganizerWorkspace& operator=(StackTraceOrganizerWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
