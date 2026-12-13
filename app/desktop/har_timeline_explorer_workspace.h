// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/har_timeline_explorer.h"
#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

class Fl_Tabs;

namespace nudglet::desktop {

// Empty callbacks keep the native local-file picker, bounded local reader, and production
// analyzer. These seams let desktop coverage exercise the same workflow deterministically.
struct HarTimelineExplorerWorkspaceDependencies final {
    std::function<std::optional<std::filesystem::path>(std::string& error)> choose_file;
    std::function<OperationResult<std::string>(const std::filesystem::path& path,
        std::size_t maximum_bytes, std::stop_token cancellation)> read_file;
    std::function<OperationResult<diagnostics::HarTimelineReport>(std::string_view input,
        const diagnostics::HarTimelineOptions& options, std::stop_token cancellation)> analyze;
};

// Adds the local-only HAR Timeline Explorer page to the dashboard.
// Keep this object alive while the dashboard is shown and destroy it before parent_tabs.
class HarTimelineExplorerWorkspace final {
public:
    explicit HarTimelineExplorerWorkspace(
        Fl_Tabs& parent_tabs, HarTimelineExplorerWorkspaceDependencies dependencies = {});
    ~HarTimelineExplorerWorkspace();

    HarTimelineExplorerWorkspace(const HarTimelineExplorerWorkspace&) = delete;
    HarTimelineExplorerWorkspace& operator=(const HarTimelineExplorerWorkspace&) = delete;
    HarTimelineExplorerWorkspace(HarTimelineExplorerWorkspace&&) = delete;
    HarTimelineExplorerWorkspace& operator=(HarTimelineExplorerWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
