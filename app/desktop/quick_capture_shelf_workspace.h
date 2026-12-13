// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <memory>
#include <functional>
#include <string>
#include <vector>

class Fl_Tabs;

namespace nudglet::desktop {

class QuickCaptureShelfWorkspace final {
public:
    using OperationResultProvider = std::function<std::string()>;

    // Adds a session-only capture shelf to the dashboard. The shelf stores
    // path references and user-entered text in memory and expires items by
    // their selected retention time.
    explicit QuickCaptureShelfWorkspace(Fl_Tabs& parent_tabs,
                                        OperationResultProvider latest_result = {});
    ~QuickCaptureShelfWorkspace();

    // Accepts already-classified transient palette input into the session-only shelf.
    // File references remain paths; text is copied into bounded in-memory shelf storage.
    [[nodiscard]] bool accept_palette_input(const std::vector<std::string>& items,
                                           bool contains_file_references);

    QuickCaptureShelfWorkspace(const QuickCaptureShelfWorkspace&) = delete;
    QuickCaptureShelfWorkspace& operator=(const QuickCaptureShelfWorkspace&) = delete;
    QuickCaptureShelfWorkspace(QuickCaptureShelfWorkspace&&) = delete;
    QuickCaptureShelfWorkspace& operator=(QuickCaptureShelfWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
