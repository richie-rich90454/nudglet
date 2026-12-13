// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class MediaMetadataPrivacyCleanerWorkspace final {
public:
    // Adds the local JPEG/PNG privacy cleaner page to the dashboard tabs. Keep this instance
    // alive while the dashboard is shown and destroy it before parent_tabs.
    explicit MediaMetadataPrivacyCleanerWorkspace(Fl_Tabs& parent_tabs);
    ~MediaMetadataPrivacyCleanerWorkspace();

    MediaMetadataPrivacyCleanerWorkspace(const MediaMetadataPrivacyCleanerWorkspace&) = delete;
    MediaMetadataPrivacyCleanerWorkspace& operator=(const MediaMetadataPrivacyCleanerWorkspace&) = delete;
    MediaMetadataPrivacyCleanerWorkspace(MediaMetadataPrivacyCleanerWorkspace&&) = delete;
    MediaMetadataPrivacyCleanerWorkspace& operator=(MediaMetadataPrivacyCleanerWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
