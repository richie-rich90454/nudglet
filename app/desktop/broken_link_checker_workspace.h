// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/broken_link_checker.h"

#include <filesystem>
#include <memory>
#include <functional>
#include <stop_token>
#include <string>
#include <vector>

class Fl_Tabs;

namespace nudglet::desktop {

struct BrokenLinkCheckerConsentDisclosure final {
    // Destinations are ordered and deduplicated. Credentials, query values, and fragments are
    // hidden; query values may still be sent if the user authorizes the request.
    std::vector<std::string> public_targets;
    std::size_t unique_target_count{};
    bool complete{};
};

struct BrokenLinkCheckerWorkspaceReview final {
    diagnostics::BrokenLinkCheckerReport report;
    BrokenLinkCheckerConsentDisclosure disclosure;
    bool network_authorization_pending{};
    bool network_authorization_used{};
};

using BrokenLinkCheckerWorkspaceScanner =
    std::function<OperationResult<diagnostics::BrokenLinkCheckerReport>(
        const diagnostics::BrokenLinkCheckerInput&, const diagnostics::BrokenLinkCheckerOptions&,
        std::stop_token)>;

// A non-UI workflow seam used by the native workspace and its desktop coverage. Network checks
// are always preceded by a complete offline scan and a one-shot authorization of its disclosed
// destination set.
class BrokenLinkCheckerWorkspaceSession final {
public:
    explicit BrokenLinkCheckerWorkspaceSession(BrokenLinkCheckerWorkspaceScanner scanner = {});

    [[nodiscard]] OperationResult<BrokenLinkCheckerWorkspaceReview>
    inspect_offline(const diagnostics::BrokenLinkCheckerInput& input, std::stop_token cancellation = {});
    [[nodiscard]] OperationResult<BrokenLinkCheckerWorkspaceReview>
    authorize_disclosed_targets(std::stop_token cancellation = {});
    void invalidate() noexcept;
    [[nodiscard]] bool authorization_pending() const noexcept;

private:
    BrokenLinkCheckerWorkspaceScanner scanner_;
    std::vector<std::filesystem::path> pending_paths_;
    std::vector<std::string> pending_urls_;
    bool authorization_pending_{};
};

[[nodiscard]] std::string format_broken_link_finding_line(const diagnostics::BrokenLinkFinding& finding);
[[nodiscard]] std::string format_broken_link_finding_detail(const diagnostics::BrokenLinkFinding& finding);
[[nodiscard]] std::string format_broken_link_checker_workspace_summary(
    const BrokenLinkCheckerWorkspaceReview& review);
[[nodiscard]] std::string broken_link_checker_workspace_error(const OperationError& error);

class BrokenLinkCheckerWorkspace final {
public:
    explicit BrokenLinkCheckerWorkspace(Fl_Tabs& parent_tabs);
    ~BrokenLinkCheckerWorkspace();

    BrokenLinkCheckerWorkspace(const BrokenLinkCheckerWorkspace&) = delete;
    BrokenLinkCheckerWorkspace& operator=(const BrokenLinkCheckerWorkspace&) = delete;
    BrokenLinkCheckerWorkspace(BrokenLinkCheckerWorkspace&&) = delete;
    BrokenLinkCheckerWorkspace& operator=(BrokenLinkCheckerWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
