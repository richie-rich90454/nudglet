// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a local, review-first workspace for upload profiles, caller evidence, and bounded file inspection.
class UploadDoctorWorkspace final {
public:
    explicit UploadDoctorWorkspace(Fl_Tabs& parent_tabs);
    ~UploadDoctorWorkspace();

    UploadDoctorWorkspace(const UploadDoctorWorkspace&) = delete;
    UploadDoctorWorkspace& operator=(const UploadDoctorWorkspace&) = delete;
    UploadDoctorWorkspace(UploadDoctorWorkspace&&) = delete;
    UploadDoctorWorkspace& operator=(UploadDoctorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
