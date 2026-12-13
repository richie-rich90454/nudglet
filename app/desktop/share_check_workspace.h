// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds the local-only Share Check extraction and disclosure-review workspace to the dashboard.
class ShareCheckWorkspace final {
  public:
    explicit ShareCheckWorkspace(Fl_Tabs& parent_tabs);
    ~ShareCheckWorkspace();

    ShareCheckWorkspace(const ShareCheckWorkspace&) = delete;
    ShareCheckWorkspace& operator=(const ShareCheckWorkspace&) = delete;
    ShareCheckWorkspace(ShareCheckWorkspace&&) = delete;
    ShareCheckWorkspace& operator=(ShareCheckWorkspace&&) = delete;

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
