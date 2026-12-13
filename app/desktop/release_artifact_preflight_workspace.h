// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/release_artifact_preflight.h"
#include "nudglet/operation/operation_result.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

class Fl_Tabs;

namespace nudglet::desktop {

// Injectable, synchronous operation seam used by the native worker and desktop coverage. The
// default runner performs the same bounded, read-only inspection as the core API.
namespace release_artifact_preflight_workspace_detail {

using PreflightRunner = std::function<OperationResult<diagnostics::ReleaseArtifactPreflightReport>(
    const std::filesystem::path&, const diagnostics::ReleaseArtifactPreflightOptions&, std::stop_token)>;

struct ReviewResult final {
    std::optional<diagnostics::ReleaseArtifactPreflightReport> report;
    std::optional<OperationError> error;
};

[[nodiscard]] ReviewResult review_local_package(
    const std::filesystem::path& package_root,
    const diagnostics::ReleaseArtifactPreflightOptions& options,
    std::stop_token cancellation = {}, std::stop_token worker_cancellation = {},
    const PreflightRunner& runner = {});

[[nodiscard]] std::string package_selection_label(bool selected);
[[nodiscard]] std::string package_relative_path_for_display(std::string_view path);
[[nodiscard]] std::string public_review_error_message(OperationErrorCode code);

} // namespace release_artifact_preflight_workspace_detail

// Adds a local release-artifact review page to the dashboard.
class ReleaseArtifactPreflightWorkspace final {
public:
    explicit ReleaseArtifactPreflightWorkspace(Fl_Tabs& parent_tabs);
    ~ReleaseArtifactPreflightWorkspace();

    ReleaseArtifactPreflightWorkspace(const ReleaseArtifactPreflightWorkspace&) = delete;
    ReleaseArtifactPreflightWorkspace& operator=(const ReleaseArtifactPreflightWorkspace&) = delete;
    ReleaseArtifactPreflightWorkspace(ReleaseArtifactPreflightWorkspace&&) = delete;
    ReleaseArtifactPreflightWorkspace& operator=(ReleaseArtifactPreflightWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
