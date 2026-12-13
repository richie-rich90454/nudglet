// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class VerifiedFileSplitterWorkspace final {
public:
    // Adds local split and verified join workflows to the dashboard.
    explicit VerifiedFileSplitterWorkspace(Fl_Tabs& parent_tabs);
    ~VerifiedFileSplitterWorkspace();

    VerifiedFileSplitterWorkspace(const VerifiedFileSplitterWorkspace&) = delete;
    VerifiedFileSplitterWorkspace& operator=(const VerifiedFileSplitterWorkspace&) = delete;
    VerifiedFileSplitterWorkspace(VerifiedFileSplitterWorkspace&&) = delete;
    VerifiedFileSplitterWorkspace& operator=(VerifiedFileSplitterWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
