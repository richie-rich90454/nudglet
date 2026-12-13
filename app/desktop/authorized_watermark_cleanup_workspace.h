// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds an opt-in, local-only, manually masked visible watermark reconstruction page.
class AuthorizedWatermarkCleanupWorkspace final {
public:
    explicit AuthorizedWatermarkCleanupWorkspace(Fl_Tabs& parent_tabs);
    ~AuthorizedWatermarkCleanupWorkspace();

    AuthorizedWatermarkCleanupWorkspace(const AuthorizedWatermarkCleanupWorkspace&) = delete;
    AuthorizedWatermarkCleanupWorkspace& operator=(const AuthorizedWatermarkCleanupWorkspace&) = delete;
    AuthorizedWatermarkCleanupWorkspace(AuthorizedWatermarkCleanupWorkspace&&) = delete;
    AuthorizedWatermarkCleanupWorkspace& operator=(AuthorizedWatermarkCleanupWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
