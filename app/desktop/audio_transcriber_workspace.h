// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class AudioTranscriberWorkspace final {
public:
    // Adds a caller-selected local Whisper.cpp transcription page to the dashboard.
    // Keep this instance alive while the dashboard is shown and destroy it before parent_tabs.
    explicit AudioTranscriberWorkspace(Fl_Tabs& parent_tabs);
    ~AudioTranscriberWorkspace();

    AudioTranscriberWorkspace(const AudioTranscriberWorkspace&) = delete;
    AudioTranscriberWorkspace& operator=(const AudioTranscriberWorkspace&) = delete;
    AudioTranscriberWorkspace(AudioTranscriberWorkspace&&) = delete;
    AudioTranscriberWorkspace& operator=(AudioTranscriberWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
