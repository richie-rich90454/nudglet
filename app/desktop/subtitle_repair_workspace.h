// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class SubtitleRepairWorkspace final {
public:
    // Appends a local SRT/WebVTT/ASS repair page to the dashboard tabs.
    // Keep this object alive for as long as the parent tabs are shown.
    explicit SubtitleRepairWorkspace(Fl_Tabs& parent_tabs);
    ~SubtitleRepairWorkspace();

    SubtitleRepairWorkspace(const SubtitleRepairWorkspace&) = delete;
    SubtitleRepairWorkspace& operator=(const SubtitleRepairWorkspace&) = delete;
    SubtitleRepairWorkspace(SubtitleRepairWorkspace&&) = delete;
    SubtitleRepairWorkspace& operator=(SubtitleRepairWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
