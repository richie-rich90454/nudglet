// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/archive_safety_preflight.h"
#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

class Fl_Tabs;

namespace nudglet::desktop {

// Empty callbacks retain the native picker, hardened bounded reader, and production preflight.
// Tests can supply deterministic local bytes and cancellation without creating real archives.
struct ArchiveSafetyPreflightWorkspaceDependencies final {
    std::function<std::optional<std::filesystem::path>(std::string& error)> choose_archive;
    std::function<OperationResult<std::vector<std::byte>>(
        const std::filesystem::path& path, std::size_t maximum_bytes,
        std::stop_token cancellation)> read_archive;
    std::function<OperationResult<diagnostics::ArchiveSafetyPreflightReport>(
        std::span<const std::byte> bytes, const diagnostics::ArchiveSafetyPreflightOptions& options,
        std::stop_token cancellation)> preflight;
};

class ArchiveSafetyPreflightWorkspace final {
public:
    explicit ArchiveSafetyPreflightWorkspace(
        Fl_Tabs& parent_tabs, ArchiveSafetyPreflightWorkspaceDependencies dependencies = {});
    ~ArchiveSafetyPreflightWorkspace();

    ArchiveSafetyPreflightWorkspace(const ArchiveSafetyPreflightWorkspace&) = delete;
    ArchiveSafetyPreflightWorkspace& operator=(const ArchiveSafetyPreflightWorkspace&) = delete;
    ArchiveSafetyPreflightWorkspace(ArchiveSafetyPreflightWorkspace&&) = delete;
    ArchiveSafetyPreflightWorkspace& operator=(ArchiveSafetyPreflightWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
