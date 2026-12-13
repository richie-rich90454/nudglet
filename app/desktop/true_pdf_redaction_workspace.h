// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a staged, locally verified true-redaction workflow to the dashboard.
class TruePdfRedactionWorkspace final {
public:
    explicit TruePdfRedactionWorkspace(Fl_Tabs& parent_tabs);
    ~TruePdfRedactionWorkspace();

    TruePdfRedactionWorkspace(const TruePdfRedactionWorkspace&) = delete;
    TruePdfRedactionWorkspace& operator=(const TruePdfRedactionWorkspace&) = delete;
    TruePdfRedactionWorkspace(TruePdfRedactionWorkspace&&) = delete;
    TruePdfRedactionWorkspace& operator=(TruePdfRedactionWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
