// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class SubtitleSyncWorkspace final {
public:
    // Appends a local SRT/WebVTT synchronization page to the dashboard tabs.
    // Keep this object alive for as long as the parent tabs are shown.
    explicit SubtitleSyncWorkspace(Fl_Tabs& parent_tabs);
    ~SubtitleSyncWorkspace();

    SubtitleSyncWorkspace(const SubtitleSyncWorkspace&) = delete;
    SubtitleSyncWorkspace& operator=(const SubtitleSyncWorkspace&) = delete;
    SubtitleSyncWorkspace(SubtitleSyncWorkspace&&) = delete;
    SubtitleSyncWorkspace& operator=(SubtitleSyncWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
