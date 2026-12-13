// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class JsonSchemaWorkbenchWorkspace final {
public:
    // Appends the JSON Schema Workbench page to the dashboard tabs.
    // Keep this object alive while the dashboard is shown and destroy it before the parent tabs.
    explicit JsonSchemaWorkbenchWorkspace(Fl_Tabs& parent_tabs);
    ~JsonSchemaWorkbenchWorkspace();

    JsonSchemaWorkbenchWorkspace(const JsonSchemaWorkbenchWorkspace&) = delete;
    JsonSchemaWorkbenchWorkspace& operator=(const JsonSchemaWorkbenchWorkspace&) = delete;
    JsonSchemaWorkbenchWorkspace(JsonSchemaWorkbenchWorkspace&&) = delete;
    JsonSchemaWorkbenchWorkspace& operator=(JsonSchemaWorkbenchWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
