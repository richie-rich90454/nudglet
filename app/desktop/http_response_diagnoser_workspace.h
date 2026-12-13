// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class HttpResponseDiagnoserWorkspace final {
public:
    // Adds an offline, redacted HTTP response diagnosis page to the dashboard.
    // Keep this instance alive while the dashboard is shown and destroy it before parent_tabs.
    explicit HttpResponseDiagnoserWorkspace(Fl_Tabs& parent_tabs);
    ~HttpResponseDiagnoserWorkspace();

    HttpResponseDiagnoserWorkspace(const HttpResponseDiagnoserWorkspace&) = delete;
    HttpResponseDiagnoserWorkspace& operator=(const HttpResponseDiagnoserWorkspace&) = delete;
    HttpResponseDiagnoserWorkspace(HttpResponseDiagnoserWorkspace&&) = delete;
    HttpResponseDiagnoserWorkspace& operator=(HttpResponseDiagnoserWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
