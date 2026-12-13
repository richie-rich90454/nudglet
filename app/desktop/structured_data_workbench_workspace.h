// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a local, bounded structured-data inspection and canonical-preview page.
class StructuredDataWorkbenchWorkspace final {
public:
    explicit StructuredDataWorkbenchWorkspace(Fl_Tabs& parent_tabs);
    ~StructuredDataWorkbenchWorkspace();

    StructuredDataWorkbenchWorkspace(const StructuredDataWorkbenchWorkspace&) = delete;
    StructuredDataWorkbenchWorkspace& operator=(const StructuredDataWorkbenchWorkspace&) = delete;
    StructuredDataWorkbenchWorkspace(StructuredDataWorkbenchWorkspace&&) = delete;
    StructuredDataWorkbenchWorkspace& operator=(StructuredDataWorkbenchWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
