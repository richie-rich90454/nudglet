// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds the local-only PDF structure inspection and reviewed rewrite workspace.
class PdfStructureDoctorWorkspace final {
public:
    explicit PdfStructureDoctorWorkspace(Fl_Tabs& parent_tabs);
    ~PdfStructureDoctorWorkspace();

    PdfStructureDoctorWorkspace(const PdfStructureDoctorWorkspace&) = delete;
    PdfStructureDoctorWorkspace& operator=(const PdfStructureDoctorWorkspace&) = delete;
    PdfStructureDoctorWorkspace(PdfStructureDoctorWorkspace&&) = delete;
    PdfStructureDoctorWorkspace& operator=(PdfStructureDoctorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
