// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class LoudnessClippingAuditorWorkspace final {
public:
    // Appends a local PCM/WAVE/FFmpeg-media loudness and clipping report page to the dashboard.
    // Keep this object alive while the parent tabs are visible.
    explicit LoudnessClippingAuditorWorkspace(Fl_Tabs& parent_tabs);
    ~LoudnessClippingAuditorWorkspace();

    LoudnessClippingAuditorWorkspace(const LoudnessClippingAuditorWorkspace&) = delete;
    LoudnessClippingAuditorWorkspace& operator=(const LoudnessClippingAuditorWorkspace&) = delete;
    LoudnessClippingAuditorWorkspace(LoudnessClippingAuditorWorkspace&&) = delete;
    LoudnessClippingAuditorWorkspace& operator=(LoudnessClippingAuditorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
