// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a local, review-first image and selected PDF-page comparison workspace to the dashboard.
class VisualDifferenceAlignmentWorkspace final {
public:
    explicit VisualDifferenceAlignmentWorkspace(Fl_Tabs& parent_tabs);
    ~VisualDifferenceAlignmentWorkspace();

    VisualDifferenceAlignmentWorkspace(const VisualDifferenceAlignmentWorkspace&) = delete;
    VisualDifferenceAlignmentWorkspace& operator=(const VisualDifferenceAlignmentWorkspace&) = delete;
    VisualDifferenceAlignmentWorkspace(VisualDifferenceAlignmentWorkspace&&) = delete;
    VisualDifferenceAlignmentWorkspace& operator=(VisualDifferenceAlignmentWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
