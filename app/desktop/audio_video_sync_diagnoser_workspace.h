// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class AudioVideoSyncDiagnoserWorkspace final {
public:
    // Adds the read-only synchronization diagnoser with manual evidence and local media matching.
    // Keep this instance alive while the dashboard is shown and destroy it before parent_tabs.
    explicit AudioVideoSyncDiagnoserWorkspace(Fl_Tabs& parent_tabs);
    ~AudioVideoSyncDiagnoserWorkspace();

    AudioVideoSyncDiagnoserWorkspace(const AudioVideoSyncDiagnoserWorkspace&) = delete;
    AudioVideoSyncDiagnoserWorkspace& operator=(const AudioVideoSyncDiagnoserWorkspace&) = delete;
    AudioVideoSyncDiagnoserWorkspace(AudioVideoSyncDiagnoserWorkspace&&) = delete;
    AudioVideoSyncDiagnoserWorkspace& operator=(AudioVideoSyncDiagnoserWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
