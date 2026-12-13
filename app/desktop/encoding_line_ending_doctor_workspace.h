// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds local encoding diagnosis and review-only conversion previews to the dashboard tabs.
// Keep this object alive while the dashboard is shown and destroy it before parent_tabs.
class EncodingLineEndingDoctorWorkspace final {
public:
    explicit EncodingLineEndingDoctorWorkspace(Fl_Tabs& parent_tabs);
    ~EncodingLineEndingDoctorWorkspace();

    EncodingLineEndingDoctorWorkspace(const EncodingLineEndingDoctorWorkspace&) = delete;
    EncodingLineEndingDoctorWorkspace& operator=(const EncodingLineEndingDoctorWorkspace&) = delete;
    EncodingLineEndingDoctorWorkspace(EncodingLineEndingDoctorWorkspace&&) = delete;
    EncodingLineEndingDoctorWorkspace& operator=(EncodingLineEndingDoctorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
