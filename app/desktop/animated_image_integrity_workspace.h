// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a bounded, read-only animated-image integrity review page to the dashboard.
class AnimatedImageIntegrityWorkspace final {
public:
    explicit AnimatedImageIntegrityWorkspace(Fl_Tabs& parent_tabs);
    ~AnimatedImageIntegrityWorkspace();

    AnimatedImageIntegrityWorkspace(const AnimatedImageIntegrityWorkspace&) = delete;
    AnimatedImageIntegrityWorkspace& operator=(const AnimatedImageIntegrityWorkspace&) = delete;
    AnimatedImageIntegrityWorkspace(AnimatedImageIntegrityWorkspace&&) = delete;
    AnimatedImageIntegrityWorkspace& operator=(AnimatedImageIntegrityWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
