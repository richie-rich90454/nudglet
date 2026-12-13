// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/dependency_sbom_auditor.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>

class Fl_Tabs;

namespace nudglet::desktop {

// Shared operation and presentation seams for the native workspace. These functions keep the
// desktop flow testable without opening native file dialogs or starting the FLTK event loop.
namespace dependency_sbom_workspace_detail {

struct SelectedDocument {
    std::string absolute_path;
    std::string relative_path;
    diagnostics::DependencySbomFormat format{diagnostics::DependencySbomFormat::npm_package_json};
};

struct DocumentReadResult {
    std::optional<std::string> contents;
    std::optional<OperationError> error;
};

using DocumentReader = std::function<DocumentReadResult(
    const SelectedDocument&, std::string_view project_root, std::stop_token cancellation)>;

struct AuditResult {
    std::optional<diagnostics::DependencySbomReport> report;
    std::optional<OperationError> error;
};

enum class SbomFormat { spdx_json, cyclonedx_json };

struct FileWriteResult {
    bool success{};
    bool cancelled{};
    std::string message;
};

[[nodiscard]] AuditResult audit_selected_documents(
    std::string_view project_root, std::span<const SelectedDocument> documents,
    std::stop_token cancellation = {}, std::stop_token worker_cancellation = {},
    const DocumentReader& reader = {});

[[nodiscard]] OperationResult<std::string> serialize_selected_sbom(
    const diagnostics::DependencySbomReport& report, SbomFormat format,
    std::string_view spdx_created_utc = {});

[[nodiscard]] FileWriteResult create_new_verified_sbom(
    const std::filesystem::path& path, std::string_view contents,
    std::stop_token cancellation = {});

[[nodiscard]] bool can_start_sbom_export(bool busy, bool has_report, bool has_output_path) noexcept;
[[nodiscard]] std::string component_value_for_display(
    const diagnostics::DependencySbomComponent& component, bool reveal_values);
[[nodiscard]] std::string source_detail_for_display(
    std::string_view source_file, std::string_view source_locator, bool reveal_paths);

} // namespace dependency_sbom_workspace_detail

class DependencySbomAuditorWorkspace final {
public:
    // Adds a local, read-only dependency and license inventory page to the dashboard.
    explicit DependencySbomAuditorWorkspace(Fl_Tabs& parent_tabs);
    ~DependencySbomAuditorWorkspace();

    DependencySbomAuditorWorkspace(const DependencySbomAuditorWorkspace&) = delete;
    DependencySbomAuditorWorkspace& operator=(const DependencySbomAuditorWorkspace&) = delete;
    DependencySbomAuditorWorkspace(DependencySbomAuditorWorkspace&&) = delete;
    DependencySbomAuditorWorkspace& operator=(DependencySbomAuditorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
