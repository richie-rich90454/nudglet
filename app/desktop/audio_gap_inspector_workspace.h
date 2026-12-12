// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class AudioGapInspectorWorkspace final {
public:
    // Adds a local-only audio analysis page with bounded RIFF-family and FFmpeg media inputs.
    // Keep this instance alive while the dashboard is shown and destroy it before parent_tabs.
    explicit AudioGapInspectorWorkspace(Fl_Tabs& parent_tabs);
    ~AudioGapInspectorWorkspace();

    AudioGapInspectorWorkspace(const AudioGapInspectorWorkspace&) = delete;
    AudioGapInspectorWorkspace& operator=(const AudioGapInspectorWorkspace&) = delete;
    AudioGapInspectorWorkspace(AudioGapInspectorWorkspace&&) = delete;
    AudioGapInspectorWorkspace& operator=(AudioGapInspectorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
