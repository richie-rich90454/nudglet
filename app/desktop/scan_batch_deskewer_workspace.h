// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a local-only, review-first scan batch deskew workflow to the dashboard.
class ScanBatchDeskewerWorkspace final {
public:
    explicit ScanBatchDeskewerWorkspace(Fl_Tabs& parent_tabs);
    ~ScanBatchDeskewerWorkspace();

    ScanBatchDeskewerWorkspace(const ScanBatchDeskewerWorkspace&) = delete;
    ScanBatchDeskewerWorkspace& operator=(const ScanBatchDeskewerWorkspace&) = delete;
    ScanBatchDeskewerWorkspace(ScanBatchDeskewerWorkspace&&) = delete;
    ScanBatchDeskewerWorkspace& operator=(ScanBatchDeskewerWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
