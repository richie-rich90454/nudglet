// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds the local-only Video Frame Contact Sheet workspace to the dashboard.
// Keep this object alive while the dashboard is shown and destroy it before parent_tabs.
class VideoFrameContactSheetWorkspace final {
public:
    explicit VideoFrameContactSheetWorkspace(Fl_Tabs& parent_tabs);
    ~VideoFrameContactSheetWorkspace();

    VideoFrameContactSheetWorkspace(const VideoFrameContactSheetWorkspace&) = delete;
    VideoFrameContactSheetWorkspace& operator=(const VideoFrameContactSheetWorkspace&) = delete;
    VideoFrameContactSheetWorkspace(VideoFrameContactSheetWorkspace&&) = delete;
    VideoFrameContactSheetWorkspace& operator=(VideoFrameContactSheetWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
