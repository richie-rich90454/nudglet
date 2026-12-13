// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class PemBundleInspectorWorkspace final {
  public:
    // Adds a read-only inspector for explicitly selected local PEM files.
    // Keep this instance alive while the dashboard is shown and destroy it before parent_tabs.
    explicit PemBundleInspectorWorkspace(Fl_Tabs& parent_tabs);
    ~PemBundleInspectorWorkspace();

    PemBundleInspectorWorkspace(const PemBundleInspectorWorkspace&) = delete;
    PemBundleInspectorWorkspace& operator=(const PemBundleInspectorWorkspace&) = delete;
    PemBundleInspectorWorkspace(PemBundleInspectorWorkspace&&) = delete;
    PemBundleInspectorWorkspace& operator=(PemBundleInspectorWorkspace&&) = delete;

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
