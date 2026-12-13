// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/engines/local_archive_engine_store.h"
#include "nudglet/operation/operation_result.h"

#include <filesystem>
#include <memory>
#include <string>

class Fl_Tabs;

namespace nudglet::desktop {

// Managed OCR language packs use the explicit archive layout
// `<installed engine root>/tessdata/*.traineddata`. The resolver rejects linked or
// non-directory roots and never searches other package paths.
[[nodiscard]] OperationResult<std::filesystem::path>
resolve_screen_to_table_language_pack_directory(
    const engines::InstalledEngineDirectoryLease& lease);

struct ScreenToTableWorkspaceDependencies {
    // Optional so local tessdata selection continues to work when managed engines are not
    // configured. The desktop passes its session EngineManager when available.
    engines::EngineManager* engine_manager{};
};

class ScreenToTableWorkspace final {
public:
    // Adds a crop, extraction, edit, and export page to the dashboard tabs.
    // Keep this object alive while the dashboard is open and destroy it before parent_tabs.
    explicit ScreenToTableWorkspace(Fl_Tabs& parent_tabs,
                                    ScreenToTableWorkspaceDependencies dependencies = {});
    ~ScreenToTableWorkspace();

    ScreenToTableWorkspace(const ScreenToTableWorkspace&) = delete;
    ScreenToTableWorkspace& operator=(const ScreenToTableWorkspace&) = delete;
    ScreenToTableWorkspace(ScreenToTableWorkspace&&) = delete;
    ScreenToTableWorkspace& operator=(ScreenToTableWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
