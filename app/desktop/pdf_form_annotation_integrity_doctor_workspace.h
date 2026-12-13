// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a bounded, read-only form and annotation integrity review page.
class PdfFormAnnotationIntegrityDoctorWorkspace final {
public:
    explicit PdfFormAnnotationIntegrityDoctorWorkspace(Fl_Tabs& parent_tabs);
    ~PdfFormAnnotationIntegrityDoctorWorkspace();

    PdfFormAnnotationIntegrityDoctorWorkspace(const PdfFormAnnotationIntegrityDoctorWorkspace&) = delete;
    PdfFormAnnotationIntegrityDoctorWorkspace& operator=(const PdfFormAnnotationIntegrityDoctorWorkspace&) = delete;
    PdfFormAnnotationIntegrityDoctorWorkspace(PdfFormAnnotationIntegrityDoctorWorkspace&&) = delete;
    PdfFormAnnotationIntegrityDoctorWorkspace& operator=(PdfFormAnnotationIntegrityDoctorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
