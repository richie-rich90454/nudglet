// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

class Fl_Tabs;

namespace nudglet::desktop {

// Empty callbacks keep the native multi-file chooser and hardened local-file reader. Tests can
// inject deterministic paths and bounded reads without invoking native dialogs or touching files.
struct LogTimelineCorrelatorWorkspaceCallbacks final {
    std::function<std::optional<std::vector<std::filesystem::path>>(
        std::size_t maximum_remaining, std::string& error)> choose_files;
    std::function<nudglet::OperationResult<std::string>(
        const std::filesystem::path& path, std::size_t maximum_bytes, std::stop_token cancellation)> read_local_file;
};

class LogTimelineCorrelatorWorkspace final {
public:
    explicit LogTimelineCorrelatorWorkspace(
        Fl_Tabs& parent_tabs,
        LogTimelineCorrelatorWorkspaceCallbacks callbacks = {});
    ~LogTimelineCorrelatorWorkspace();

    LogTimelineCorrelatorWorkspace(const LogTimelineCorrelatorWorkspace&) = delete;
    LogTimelineCorrelatorWorkspace& operator=(const LogTimelineCorrelatorWorkspace&) = delete;
    LogTimelineCorrelatorWorkspace(LogTimelineCorrelatorWorkspace&&) = delete;
    LogTimelineCorrelatorWorkspace& operator=(LogTimelineCorrelatorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
