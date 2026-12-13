// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class ImageMetadataPrivacyAuditorWorkspace final {
public:
    // Adds the local JPEG/PNG/classic-TIFF/WebP metadata audit and preview page to the dashboard.
    // Keep this object alive while the dashboard is shown and destroy it before parent_tabs.
    explicit ImageMetadataPrivacyAuditorWorkspace(Fl_Tabs& parent_tabs);
    ~ImageMetadataPrivacyAuditorWorkspace();

    ImageMetadataPrivacyAuditorWorkspace(const ImageMetadataPrivacyAuditorWorkspace&) = delete;
    ImageMetadataPrivacyAuditorWorkspace& operator=(const ImageMetadataPrivacyAuditorWorkspace&) = delete;
    ImageMetadataPrivacyAuditorWorkspace(ImageMetadataPrivacyAuditorWorkspace&&) = delete;
    ImageMetadataPrivacyAuditorWorkspace& operator=(ImageMetadataPrivacyAuditorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
