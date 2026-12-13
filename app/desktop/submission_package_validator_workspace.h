// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class SubmissionPackageValidatorWorkspace final {
public:
    // Appends a local, read-only submission package review page to the dashboard.
    // Keep the workspace alive while its parent tabs are visible.
    explicit SubmissionPackageValidatorWorkspace(Fl_Tabs& parent_tabs);
    ~SubmissionPackageValidatorWorkspace();

    SubmissionPackageValidatorWorkspace(const SubmissionPackageValidatorWorkspace&) = delete;
    SubmissionPackageValidatorWorkspace& operator=(const SubmissionPackageValidatorWorkspace&) = delete;
    SubmissionPackageValidatorWorkspace(SubmissionPackageValidatorWorkspace&&) = delete;
    SubmissionPackageValidatorWorkspace& operator=(SubmissionPackageValidatorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
