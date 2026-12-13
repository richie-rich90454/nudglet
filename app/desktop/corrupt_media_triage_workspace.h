// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class CorruptMediaTriageWorkspace final {
public:
    // Adds a read-only local media triage page to the dashboard tabs. Keep this instance alive
    // while the dashboard is shown and destroy it before parent_tabs.
    explicit CorruptMediaTriageWorkspace(Fl_Tabs& parent_tabs);
    ~CorruptMediaTriageWorkspace();

    CorruptMediaTriageWorkspace(const CorruptMediaTriageWorkspace&) = delete;
    CorruptMediaTriageWorkspace& operator=(const CorruptMediaTriageWorkspace&) = delete;
    CorruptMediaTriageWorkspace(CorruptMediaTriageWorkspace&&) = delete;
    CorruptMediaTriageWorkspace& operator=(CorruptMediaTriageWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
