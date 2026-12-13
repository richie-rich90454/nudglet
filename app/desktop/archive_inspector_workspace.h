// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/archive_inspector.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

#include "nudglet/operation/operation_result.h"

class Fl_Tabs;

namespace nudglet::desktop {

// Empty callbacks retain the native pickers and production archive services. The seams let
// desktop coverage provide a local fixture and script bounded worker outcomes deterministically.
struct ArchiveInspectorWorkspaceDependencies final {
    std::function<std::optional<std::filesystem::path>(std::string& error)> choose_archive;
    std::function<std::optional<std::filesystem::path>(std::string& error)> choose_destination;
    std::function<OperationResult<std::vector<std::byte>>(
        const std::filesystem::path& path, std::size_t maximum_bytes,
        std::stop_token cancellation)> read_archive;
    std::function<OperationResult<diagnostics::ArchiveInspectorReport>(
        std::span<const std::byte> bytes, const diagnostics::ArchiveInspectorOptions& options,
        std::stop_token cancellation)> inspect_archive;
    std::function<OperationResult<diagnostics::ArchiveExtractionReport>(
        std::span<const std::byte> bytes, std::span<const std::size_t> entry_indexes,
        const std::filesystem::path& destination,
        const diagnostics::ArchiveExtractionOptions& options,
        std::stop_token cancellation)> extract_archive_entries;
};

class ArchiveInspectorWorkspace final {
public:
    explicit ArchiveInspectorWorkspace(
        Fl_Tabs& parent_tabs, ArchiveInspectorWorkspaceDependencies dependencies = {});
    ~ArchiveInspectorWorkspace();

    ArchiveInspectorWorkspace(const ArchiveInspectorWorkspace&) = delete;
    ArchiveInspectorWorkspace& operator=(const ArchiveInspectorWorkspace&) = delete;
    ArchiveInspectorWorkspace(ArchiveInspectorWorkspace&&) = delete;
    ArchiveInspectorWorkspace& operator=(ArchiveInspectorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
