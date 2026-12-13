// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/exact_duplicate_finder.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>

class Fl_Tabs;

namespace nudglet::desktop {

// Empty callbacks retain the native pickers and production streaming scanner.
// The seams let desktop coverage exercise the same local, read-only review flow.
struct ExactDuplicateFinderWorkspaceDependencies final {
    std::function<std::optional<std::filesystem::path>(std::string& error)> choose_directory;
    std::function<std::optional<std::filesystem::path>(std::string& error)> choose_report_destination;
    std::function<OperationResult<diagnostics::ExactDuplicateFinderReport>(
        const std::filesystem::path& root, const diagnostics::ExactDuplicateFinderOptions& options,
        std::stop_token cancellation)> analyze;
};

class ExactDuplicateFinderWorkspace final {
public:
    // Appends the Exact Duplicate Finder page to an existing dashboard tab
    // group. Keep the object alive while the window is open, and destroy it
    // before parent_tabs.
    explicit ExactDuplicateFinderWorkspace(
        Fl_Tabs& parent_tabs, ExactDuplicateFinderWorkspaceDependencies dependencies = {});
    ~ExactDuplicateFinderWorkspace();

    ExactDuplicateFinderWorkspace(const ExactDuplicateFinderWorkspace&) = delete;
    ExactDuplicateFinderWorkspace& operator=(const ExactDuplicateFinderWorkspace&) = delete;
    ExactDuplicateFinderWorkspace(ExactDuplicateFinderWorkspace&&) = delete;
    ExactDuplicateFinderWorkspace& operator=(ExactDuplicateFinderWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
