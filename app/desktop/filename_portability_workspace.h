// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/filename_portability_resolver.h"
#include "nudglet/operation/operation_result.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>

class Fl_Tabs;

namespace nudglet::desktop {

// Empty callbacks keep the native directory picker and production bounded scanner. These seams
// allow the desktop workflow to be covered without opening dialogs or changing filesystem data.
struct FilenamePortabilityWorkspaceDependencies final {
    std::function<std::optional<std::filesystem::path>(std::string& error)> choose_directory;
    std::function<OperationResult<diagnostics::FilenamePortabilityReport>(
        const std::filesystem::path& root, const diagnostics::FilenamePortabilityOptions& options,
        std::stop_token cancellation)> scan;
};

class FilenamePortabilityWorkspace final {
public:
    // Appends the Filename Portability & Collision Resolver page to the
    // dashboard's existing tabs. Keep the object alive while the window runs
    // and destroy it before the parent Fl_Tabs.
    explicit FilenamePortabilityWorkspace(
        Fl_Tabs& parent_tabs, FilenamePortabilityWorkspaceDependencies dependencies = {});
    ~FilenamePortabilityWorkspace();

    FilenamePortabilityWorkspace(const FilenamePortabilityWorkspace&) = delete;
    FilenamePortabilityWorkspace& operator=(const FilenamePortabilityWorkspace&) = delete;
    FilenamePortabilityWorkspace(FilenamePortabilityWorkspace&&) = delete;
    FilenamePortabilityWorkspace& operator=(FilenamePortabilityWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
