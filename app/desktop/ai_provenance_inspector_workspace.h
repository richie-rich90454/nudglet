// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class AiProvenanceInspectorWorkspace final {
public:
    // Adds a caller-selected, read-only provenance inspection page to the desktop dashboard.
    // Keep this instance alive while the dashboard is shown and destroy it before parent_tabs.
    explicit AiProvenanceInspectorWorkspace(Fl_Tabs& parent_tabs);
    ~AiProvenanceInspectorWorkspace();

    AiProvenanceInspectorWorkspace(const AiProvenanceInspectorWorkspace&) = delete;
    AiProvenanceInspectorWorkspace& operator=(const AiProvenanceInspectorWorkspace&) = delete;
    AiProvenanceInspectorWorkspace(AiProvenanceInspectorWorkspace&&) = delete;
    AiProvenanceInspectorWorkspace& operator=(AiProvenanceInspectorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
