// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class LinkRescueWorkspace final {
public:
    explicit LinkRescueWorkspace(Fl_Tabs& parent_tabs);
    ~LinkRescueWorkspace();

    LinkRescueWorkspace(const LinkRescueWorkspace&) = delete;
    LinkRescueWorkspace& operator=(const LinkRescueWorkspace&) = delete;
    LinkRescueWorkspace(LinkRescueWorkspace&&) = delete;
    LinkRescueWorkspace& operator=(LinkRescueWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
