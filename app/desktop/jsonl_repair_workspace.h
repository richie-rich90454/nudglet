// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds an independent-record JSONL inspection and explicitly reviewed repair-preview page.
class JsonlRepairWorkspace final {
public:
    explicit JsonlRepairWorkspace(Fl_Tabs& parent_tabs);
    ~JsonlRepairWorkspace();

    JsonlRepairWorkspace(const JsonlRepairWorkspace&) = delete;
    JsonlRepairWorkspace& operator=(const JsonlRepairWorkspace&) = delete;
    JsonlRepairWorkspace(JsonlRepairWorkspace&&) = delete;
    JsonlRepairWorkspace& operator=(JsonlRepairWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
