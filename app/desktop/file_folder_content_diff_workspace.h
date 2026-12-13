// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/file_folder_content_diff.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>

class Fl_Tabs;

namespace nudglet::desktop {

// Empty callbacks retain the native directory chooser and production tree comparator. The
// seams let desktop coverage drive the same local, read-only workflow deterministically.
struct FileFolderContentDiffWorkspaceDependencies final {
    std::function<std::optional<std::filesystem::path>(bool left_tree, std::string& error)>
        choose_directory;
    std::function<OperationResult<diagnostics::FileFolderDiffReport>(
        const std::filesystem::path& left_root, const std::filesystem::path& right_root,
        const diagnostics::FileFolderDiffOptions& options, std::stop_token cancellation)>
        analyze;
};

class FileFolderContentDiffWorkspace final {
public:
    // Adds the local, read-only directory comparison page to the dashboard.
    // Keep this object alive until before its parent Fl_Tabs is destroyed.
    explicit FileFolderContentDiffWorkspace(
        Fl_Tabs& parent_tabs, FileFolderContentDiffWorkspaceDependencies dependencies = {});
    ~FileFolderContentDiffWorkspace();

    FileFolderContentDiffWorkspace(const FileFolderContentDiffWorkspace&) = delete;
    FileFolderContentDiffWorkspace& operator=(const FileFolderContentDiffWorkspace&) = delete;
    FileFolderContentDiffWorkspace(FileFolderContentDiffWorkspace&&) = delete;
    FileFolderContentDiffWorkspace& operator=(FileFolderContentDiffWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
