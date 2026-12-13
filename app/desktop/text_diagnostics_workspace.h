// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class TextDiagnosticsWorkspace final {
public:
    // Appends Unicode Detective, Text Cleanup, and Natural Rewrite pages to the
    // dashboard's existing FLTK tab group. Keep this object alive for as long
    // as the dashboard is shown; destroy it before the parent Fl_Tabs.
    explicit TextDiagnosticsWorkspace(Fl_Tabs& parent_tabs);
    ~TextDiagnosticsWorkspace();

    TextDiagnosticsWorkspace(const TextDiagnosticsWorkspace&) = delete;
    TextDiagnosticsWorkspace& operator=(const TextDiagnosticsWorkspace&) = delete;
    TextDiagnosticsWorkspace(TextDiagnosticsWorkspace&&) = delete;
    TextDiagnosticsWorkspace& operator=(TextDiagnosticsWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
