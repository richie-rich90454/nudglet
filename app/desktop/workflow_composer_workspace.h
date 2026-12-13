// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class WorkflowComposerWorkspace final {
public:
    // Adds the native workflow editor to the dashboard. The workspace builds and
    // previews definitions locally; execution uses only adapters registered by
    // the sibling Nudglet CLI.
    explicit WorkflowComposerWorkspace(Fl_Tabs& parent_tabs);
    ~WorkflowComposerWorkspace();

    WorkflowComposerWorkspace(const WorkflowComposerWorkspace&) = delete;
    WorkflowComposerWorkspace& operator=(const WorkflowComposerWorkspace&) = delete;
    WorkflowComposerWorkspace(WorkflowComposerWorkspace&&) = delete;
    WorkflowComposerWorkspace& operator=(WorkflowComposerWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
