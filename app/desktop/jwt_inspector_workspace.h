// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds local compact JWT/JWS decoding and review to the dashboard tabs.
class JwtInspectorWorkspace final {
public:
    explicit JwtInspectorWorkspace(Fl_Tabs& parent_tabs);
    ~JwtInspectorWorkspace();

    JwtInspectorWorkspace(const JwtInspectorWorkspace&) = delete;
    JwtInspectorWorkspace& operator=(const JwtInspectorWorkspace&) = delete;
    JwtInspectorWorkspace(JwtInspectorWorkspace&&) = delete;
    JwtInspectorWorkspace& operator=(JwtInspectorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
