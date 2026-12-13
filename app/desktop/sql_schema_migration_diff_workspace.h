// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

class Fl_Tabs;

namespace nudglet::desktop {

// Empty callbacks keep the native file picker. Tests can inject local file selections to
// exercise the same bounded, read-only worker path without opening a platform dialog.
struct SqlSchemaMigrationDiffWorkspaceCallbacks final {
    std::function<std::optional<std::filesystem::path>(std::string_view title)> choose_input_file;
};

class SqlSchemaMigrationDiffWorkspace final {
public:
    // Adds a local, read-only SQL snapshot and migration review page to the dashboard.
    explicit SqlSchemaMigrationDiffWorkspace(
        Fl_Tabs& parent_tabs,
        SqlSchemaMigrationDiffWorkspaceCallbacks callbacks = {});
    ~SqlSchemaMigrationDiffWorkspace();

    SqlSchemaMigrationDiffWorkspace(const SqlSchemaMigrationDiffWorkspace&) = delete;
    SqlSchemaMigrationDiffWorkspace& operator=(const SqlSchemaMigrationDiffWorkspace&) = delete;
    SqlSchemaMigrationDiffWorkspace(SqlSchemaMigrationDiffWorkspace&&) = delete;
    SqlSchemaMigrationDiffWorkspace& operator=(SqlSchemaMigrationDiffWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
