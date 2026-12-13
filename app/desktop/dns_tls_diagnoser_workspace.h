// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/dns_tls_diagnoser.h"

#include <functional>
#include <memory>
#include <stop_token>
#include <string_view>

#include "nudglet/operation/operation_result.h"

class Fl_Tabs;

namespace nudglet::desktop {

// Empty callbacks keep the production network diagnoser. Tests can inject a deterministic
// bounded result without contacting the system resolver or a TLS endpoint.
struct DnsTlsDiagnoserWorkspaceDependencies final {
    std::function<OperationResult<diagnostics::DnsTlsDiagnoserReport>(
        std::string_view hostname, const diagnostics::DnsTlsDiagnoserOptions& options,
        std::stop_token cancellation)> diagnose;
};

class DnsTlsDiagnoserWorkspace final {
public:
    // Adds a per-run-consent DNS and TLS diagnostic page to the dashboard.
    // Keep this instance alive while the dashboard is shown and destroy it before parent_tabs.
    explicit DnsTlsDiagnoserWorkspace(
        Fl_Tabs& parent_tabs, DnsTlsDiagnoserWorkspaceDependencies dependencies = {});
    ~DnsTlsDiagnoserWorkspace();

    DnsTlsDiagnoserWorkspace(const DnsTlsDiagnoserWorkspace&) = delete;
    DnsTlsDiagnoserWorkspace& operator=(const DnsTlsDiagnoserWorkspace&) = delete;
    DnsTlsDiagnoserWorkspace(DnsTlsDiagnoserWorkspace&&) = delete;
    DnsTlsDiagnoserWorkspace& operator=(DnsTlsDiagnoserWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
