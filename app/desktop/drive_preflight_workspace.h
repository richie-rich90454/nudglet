// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/drive_preflight.h"
#include "nudglet/operation/operation_result.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>

class Fl_Tabs;

namespace nudglet::desktop {

// Empty callbacks retain the native directory pickers and production scanner. These seams let
// desktop coverage exercise bounded options, filesystem evidence, cancellation, and failures
// without depending on host filesystem behavior.
struct DrivePreflightWorkspaceDependencies final {
    std::function<std::optional<std::filesystem::path>(std::string& error)> choose_source;
    std::function<std::optional<std::filesystem::path>(std::string& error)> choose_destination;
    std::function<OperationResult<diagnostics::DrivePreflightReport>(
        const std::filesystem::path& root, const diagnostics::DrivePreflightOptions& options,
        std::stop_token cancellation)> preflight;
};

class DrivePreflightWorkspace final {
public:
    // Adds a dedicated Cross-Platform Drive Preflight page to the dashboard's
    // tabs. Keep the workspace alive while the window runs and destroy it
    // before the parent tabs.
    explicit DrivePreflightWorkspace(
        Fl_Tabs& parent_tabs, DrivePreflightWorkspaceDependencies dependencies = {});
    ~DrivePreflightWorkspace();

    DrivePreflightWorkspace(const DrivePreflightWorkspace&) = delete;
    DrivePreflightWorkspace& operator=(const DrivePreflightWorkspace&) = delete;
    DrivePreflightWorkspace(DrivePreflightWorkspace&&) = delete;
    DrivePreflightWorkspace& operator=(DrivePreflightWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
