// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

class Fl_Tabs;

namespace nudglet::desktop {

// Empty selectors retain the native file choosers. Tests can provide deterministic local paths
// without opening native dialogs.
struct GitPatchInspectorWorkspaceDependencies final {
    std::function<std::optional<std::filesystem::path>(std::string& error)> choose_patch_file;
    std::function<std::optional<std::filesystem::path>(std::string& error)> choose_source_file;
};

class GitPatchInspectorWorkspace final {
public:
    explicit GitPatchInspectorWorkspace(
        Fl_Tabs& parent_tabs, GitPatchInspectorWorkspaceDependencies dependencies = {});
    ~GitPatchInspectorWorkspace();

    GitPatchInspectorWorkspace(const GitPatchInspectorWorkspace&) = delete;
    GitPatchInspectorWorkspace& operator=(const GitPatchInspectorWorkspace&) = delete;
    GitPatchInspectorWorkspace(GitPatchInspectorWorkspace&&) = delete;
    GitPatchInspectorWorkspace& operator=(GitPatchInspectorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
