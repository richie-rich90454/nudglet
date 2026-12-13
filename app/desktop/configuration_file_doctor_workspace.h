// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class ConfigurationFileDoctorWorkspace final {
public:
    // Appends the Configuration File Doctor page to the existing dashboard tabs.
    // Keep this object alive while the dashboard is shown and destroy it before
    // the parent Fl_Tabs.
    explicit ConfigurationFileDoctorWorkspace(Fl_Tabs& parent_tabs);
    ~ConfigurationFileDoctorWorkspace();

    ConfigurationFileDoctorWorkspace(const ConfigurationFileDoctorWorkspace&) = delete;
    ConfigurationFileDoctorWorkspace& operator=(const ConfigurationFileDoctorWorkspace&) = delete;
    ConfigurationFileDoctorWorkspace(ConfigurationFileDoctorWorkspace&&) = delete;
    ConfigurationFileDoctorWorkspace& operator=(ConfigurationFileDoctorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
