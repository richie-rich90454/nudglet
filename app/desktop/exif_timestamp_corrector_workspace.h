// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <vector>

class Fl_Tabs;

namespace nudglet::desktop {

// Optional workflow overrides for deterministic desktop integration coverage. Empty chooser
// callbacks retain the native FLTK dialogs used by the production dashboard.
struct ExifTimestampCorrectorWorkspaceCallbacks final {
    std::function<std::optional<std::vector<std::filesystem::path>>()> choose_images;
    std::function<std::optional<std::filesystem::path>()> choose_output_directory;
    // Invoked on the preview worker before any selected image is opened. Usually empty; a
    // controlled implementation can coordinate cancellation tests without timing assumptions.
    std::function<void(std::stop_token)> before_preview_work;
};

// Adds the local-only EXIF timestamp correction workspace to the dashboard.
// Keep this object alive while the dashboard is shown and destroy it before parent_tabs.
class ExifTimestampCorrectorWorkspace final {
public:
    explicit ExifTimestampCorrectorWorkspace(
        Fl_Tabs& parent_tabs,
        ExifTimestampCorrectorWorkspaceCallbacks callbacks = {});
    ~ExifTimestampCorrectorWorkspace();

    ExifTimestampCorrectorWorkspace(const ExifTimestampCorrectorWorkspace&) = delete;
    ExifTimestampCorrectorWorkspace& operator=(const ExifTimestampCorrectorWorkspace&) = delete;
    ExifTimestampCorrectorWorkspace(ExifTimestampCorrectorWorkspace&&) = delete;
    ExifTimestampCorrectorWorkspace& operator=(ExifTimestampCorrectorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
