// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/build_log_root_cause.h"
#include "nudglet/operation/operation_result.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

class Fl_Tabs;

namespace nudglet::desktop {

using BuildLogRootCauseFileReader = std::function<
    std::variant<std::string, nudglet::OperationError>(const std::filesystem::path&, std::size_t,
                                                       std::stop_token)>;

struct BuildLogRootCauseWorkspaceAnalysis final {
    std::optional<nudglet::diagnostics::BuildLogReport> report;
    std::optional<nudglet::OperationError> error;
    std::vector<std::string> source_labels;
};

// Runs the same read-only request assembly and core analysis as the desktop page. File access is
// injected so tests can cover limits, failures and cancellation without touching user files.
[[nodiscard]] BuildLogRootCauseWorkspaceAnalysis analyze_build_log_root_cause_workspace(
    std::span<const std::filesystem::path> local_paths, std::string_view pasted_text,
    const BuildLogRootCauseFileReader& read_file, std::stop_token cancellation = {});

// Owns only the currently reviewable, complete report. Any input change invalidates this state.
class BuildLogRootCauseWorkspaceReview final {
public:
    void clear() noexcept;
    void set(nudglet::diagnostics::BuildLogReport report, std::vector<std::string> source_labels);
    [[nodiscard]] const std::optional<nudglet::diagnostics::BuildLogReport>& report() const noexcept;
    [[nodiscard]] const std::vector<std::string>& source_labels() const noexcept;

private:
    std::optional<nudglet::diagnostics::BuildLogReport> report_;
    std::vector<std::string> source_labels_;
};

[[nodiscard]] std::string build_log_root_cause_workspace_coverage_summary(
    const nudglet::diagnostics::BuildLogReport& report);

// Adds the local compiler/build log analysis page to the dashboard. Keep this instance alive
// while the dashboard is shown and destroy it before parent_tabs.
class BuildLogRootCauseWorkspace final {
public:
    explicit BuildLogRootCauseWorkspace(Fl_Tabs& parent_tabs);
    ~BuildLogRootCauseWorkspace();

    BuildLogRootCauseWorkspace(const BuildLogRootCauseWorkspace&) = delete;
    BuildLogRootCauseWorkspace& operator=(const BuildLogRootCauseWorkspace&) = delete;
    BuildLogRootCauseWorkspace(BuildLogRootCauseWorkspace&&) = delete;
    BuildLogRootCauseWorkspace& operator=(BuildLogRootCauseWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
