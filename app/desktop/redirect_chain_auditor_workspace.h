// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/redirect_chain_auditor.h"

#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

class Fl_Tabs;

namespace nudglet::desktop {

// Injectable audit boundary for deterministic desktop coverage. The runner is invoked only
// after the workspace has shown the exact targets and obtained fresh, explicit user consent.
struct RedirectChainAuditorWorkspaceServices {
    using Audit = std::function<OperationResult<std::vector<diagnostics::RedirectChainReport>>(
        const std::vector<std::string>& urls, const diagnostics::RedirectChainOptions& options,
        std::stop_token cancellation)>;

    Audit audit;
};

class RedirectChainAuditorWorkspace final {
public:
    // Adds a review-first redirect audit workspace. Network access requires fresh consent per run.
    explicit RedirectChainAuditorWorkspace(
        Fl_Tabs& parent_tabs, RedirectChainAuditorWorkspaceServices services = {});
    ~RedirectChainAuditorWorkspace();

    RedirectChainAuditorWorkspace(const RedirectChainAuditorWorkspace&) = delete;
    RedirectChainAuditorWorkspace& operator=(const RedirectChainAuditorWorkspace&) = delete;
    RedirectChainAuditorWorkspace(RedirectChainAuditorWorkspace&&) = delete;
    RedirectChainAuditorWorkspace& operator=(RedirectChainAuditorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
