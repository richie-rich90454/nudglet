// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class DomainHomographInspectorWorkspace final {
public:
    explicit DomainHomographInspectorWorkspace(Fl_Tabs& parent_tabs);
    ~DomainHomographInspectorWorkspace();

    DomainHomographInspectorWorkspace(const DomainHomographInspectorWorkspace&) = delete;
    DomainHomographInspectorWorkspace& operator=(const DomainHomographInspectorWorkspace&) = delete;
    DomainHomographInspectorWorkspace(DomainHomographInspectorWorkspace&&) = delete;
    DomainHomographInspectorWorkspace& operator=(DomainHomographInspectorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
