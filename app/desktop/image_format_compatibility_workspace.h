// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/image_format_compatibility_doctor.h"

#include <memory>
#include <string>

class Fl_Tabs;

namespace nudglet::desktop {

// Returns the runtime engine facts and decode defaults consumed by this workspace.
[[nodiscard]] diagnostics::ImageFormatCompatibilityOptions
make_image_format_compatibility_workspace_options();

// Returns the bounded, redacted report text shown in the workspace summary field.
[[nodiscard]] std::string format_image_format_compatibility_workspace_summary(
    const diagnostics::ImageFormatCompatibilityReport& report);

// Adds a local-only, read-only image format compatibility page to the dashboard.
class ImageFormatCompatibilityWorkspace final {
public:
    explicit ImageFormatCompatibilityWorkspace(Fl_Tabs& parent_tabs);
    ~ImageFormatCompatibilityWorkspace();

    ImageFormatCompatibilityWorkspace(const ImageFormatCompatibilityWorkspace&) = delete;
    ImageFormatCompatibilityWorkspace& operator=(const ImageFormatCompatibilityWorkspace&) = delete;
    ImageFormatCompatibilityWorkspace(ImageFormatCompatibilityWorkspace&&) = delete;
    ImageFormatCompatibilityWorkspace& operator=(ImageFormatCompatibilityWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
