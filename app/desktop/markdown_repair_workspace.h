// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a local Markdown lint, conservative preview, and new-file export page.
class MarkdownRepairWorkspace final {
public:
    explicit MarkdownRepairWorkspace(Fl_Tabs& parent_tabs);
    ~MarkdownRepairWorkspace();

    MarkdownRepairWorkspace(const MarkdownRepairWorkspace&) = delete;
    MarkdownRepairWorkspace& operator=(const MarkdownRepairWorkspace&) = delete;
    MarkdownRepairWorkspace(MarkdownRepairWorkspace&&) = delete;
    MarkdownRepairWorkspace& operator=(MarkdownRepairWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
