// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds local UTF-8 secret review and a separate, redacted-preview export to the dashboard.
class TextSecretScrubberWorkspace final {
public:
    explicit TextSecretScrubberWorkspace(Fl_Tabs& parent_tabs);
    ~TextSecretScrubberWorkspace();

    TextSecretScrubberWorkspace(const TextSecretScrubberWorkspace&) = delete;
    TextSecretScrubberWorkspace& operator=(const TextSecretScrubberWorkspace&) = delete;
    TextSecretScrubberWorkspace(TextSecretScrubberWorkspace&&) = delete;
    TextSecretScrubberWorkspace& operator=(TextSecretScrubberWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
