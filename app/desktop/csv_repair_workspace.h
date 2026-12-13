// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

// Adds a local CSV diagnosis and row-candidate review workspace.
class CsvRepairWorkspace final {
public:
    explicit CsvRepairWorkspace(Fl_Tabs& parent_tabs);
    ~CsvRepairWorkspace();

    CsvRepairWorkspace(const CsvRepairWorkspace&) = delete;
    CsvRepairWorkspace& operator=(const CsvRepairWorkspace&) = delete;
    CsvRepairWorkspace(CsvRepairWorkspace&&) = delete;
    CsvRepairWorkspace& operator=(CsvRepairWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
