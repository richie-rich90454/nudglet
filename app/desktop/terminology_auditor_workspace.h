// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a local terminology glossary review page to the dashboard tabs.
class TerminologyAuditorWorkspace final {
public:
    explicit TerminologyAuditorWorkspace(Fl_Tabs& parent_tabs);
    ~TerminologyAuditorWorkspace();

    TerminologyAuditorWorkspace(const TerminologyAuditorWorkspace&) = delete;
    TerminologyAuditorWorkspace& operator=(const TerminologyAuditorWorkspace&) = delete;
    TerminologyAuditorWorkspace(TerminologyAuditorWorkspace&&) = delete;
    TerminologyAuditorWorkspace& operator=(TerminologyAuditorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
