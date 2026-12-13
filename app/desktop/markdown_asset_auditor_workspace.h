// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a read-only, local Markdown asset and link audit page.
class MarkdownAssetAuditorWorkspace final {
public:
    explicit MarkdownAssetAuditorWorkspace(Fl_Tabs& parent_tabs);
    ~MarkdownAssetAuditorWorkspace();

    MarkdownAssetAuditorWorkspace(const MarkdownAssetAuditorWorkspace&) = delete;
    MarkdownAssetAuditorWorkspace& operator=(const MarkdownAssetAuditorWorkspace&) = delete;
    MarkdownAssetAuditorWorkspace(MarkdownAssetAuditorWorkspace&&) = delete;
    MarkdownAssetAuditorWorkspace& operator=(MarkdownAssetAuditorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
