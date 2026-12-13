// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class OpenApiContractDiffWorkspace final {
  public:
    // Adds a local, read-only comparison workspace for two explicitly selected OpenAPI files.
    // Keep this instance alive while the dashboard is shown and destroy it before parent_tabs.
    explicit OpenApiContractDiffWorkspace(Fl_Tabs& parent_tabs);
    ~OpenApiContractDiffWorkspace();

    OpenApiContractDiffWorkspace(const OpenApiContractDiffWorkspace&) = delete;
    OpenApiContractDiffWorkspace& operator=(const OpenApiContractDiffWorkspace&) = delete;
    OpenApiContractDiffWorkspace(OpenApiContractDiffWorkspace&&) = delete;
    OpenApiContractDiffWorkspace& operator=(OpenApiContractDiffWorkspace&&) = delete;

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
