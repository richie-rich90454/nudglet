// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <functional>
#include <memory>

class Fl_Tabs;

namespace nudglet::desktop {

class BatchActionQueueWorkspace final {
public:
    // The activity callback reserves the dashboard's one-operation slot when active is true and
    // releases it when false. It is called only on the FLTK thread.
    using OperationActivity = std::function<bool(bool active)>;

    explicit BatchActionQueueWorkspace(Fl_Tabs& parent_tabs, OperationActivity operation_activity = {});
    ~BatchActionQueueWorkspace();

    BatchActionQueueWorkspace(const BatchActionQueueWorkspace&) = delete;
    BatchActionQueueWorkspace& operator=(const BatchActionQueueWorkspace&) = delete;
    BatchActionQueueWorkspace(BatchActionQueueWorkspace&&) = delete;
    BatchActionQueueWorkspace& operator=(BatchActionQueueWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
