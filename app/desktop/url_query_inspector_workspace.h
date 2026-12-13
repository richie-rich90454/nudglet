// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class UrlQueryInspectorWorkspace final {
public:
    explicit UrlQueryInspectorWorkspace(Fl_Tabs& parent_tabs);
    ~UrlQueryInspectorWorkspace();

    UrlQueryInspectorWorkspace(const UrlQueryInspectorWorkspace&) = delete;
    UrlQueryInspectorWorkspace& operator=(const UrlQueryInspectorWorkspace&) = delete;
    UrlQueryInspectorWorkspace(UrlQueryInspectorWorkspace&&) = delete;
    UrlQueryInspectorWorkspace& operator=(UrlQueryInspectorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
