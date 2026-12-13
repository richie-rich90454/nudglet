// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class SecretScannerWorkspace final {
public:
    // Appends the local-only Secret Scanner review page to the dashboard tabs.
    // Keep this instance alive with the dashboard; destroy it before parent_tabs.
    explicit SecretScannerWorkspace(Fl_Tabs& parent_tabs);
    ~SecretScannerWorkspace();

    SecretScannerWorkspace(const SecretScannerWorkspace&) = delete;
    SecretScannerWorkspace& operator=(const SecretScannerWorkspace&) = delete;
    SecretScannerWorkspace(SecretScannerWorkspace&&) = delete;
    SecretScannerWorkspace& operator=(SecretScannerWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
