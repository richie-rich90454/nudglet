// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class MediaCompatibilityDoctorWorkspace final {
public:
    // Adds the local-only Media Compatibility Doctor page to the dashboard.
    // Keep this object alive while the dashboard is shown and destroy it before parent_tabs.
    explicit MediaCompatibilityDoctorWorkspace(Fl_Tabs& parent_tabs);
    ~MediaCompatibilityDoctorWorkspace();

    MediaCompatibilityDoctorWorkspace(const MediaCompatibilityDoctorWorkspace&) = delete;
    MediaCompatibilityDoctorWorkspace& operator=(const MediaCompatibilityDoctorWorkspace&) = delete;
    MediaCompatibilityDoctorWorkspace(MediaCompatibilityDoctorWorkspace&&) = delete;
    MediaCompatibilityDoctorWorkspace& operator=(MediaCompatibilityDoctorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
