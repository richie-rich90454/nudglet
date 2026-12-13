// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>

class Fl_Tabs;

namespace nudglet::desktop {

// Injectable desktop boundaries keep chooser dialogs and file reads deterministic in
// workspace coverage. Empty callbacks retain the native chooser and bounded local reader.
struct BinaryHexInspectorWorkspaceServices {
    using ReadFile = std::function<std::optional<std::string>(const std::filesystem::path& path,
                                                               std::size_t maximum_bytes,
                                                               std::stop_token cancellation,
                                                               std::string& error_text)>;

    std::function<std::optional<std::filesystem::path>(bool choose_primary)> choose_input;
    std::function<std::optional<std::filesystem::path>()> choose_destination;
    ReadFile read_file;
};

class BinaryHexInspectorWorkspace final {
public:
    // Adds a bounded, read-only binary inspection and comparison page to the dashboard.
    // Keep this instance alive while the dashboard is shown and destroy it before parent_tabs.
    explicit BinaryHexInspectorWorkspace(
        Fl_Tabs& parent_tabs, BinaryHexInspectorWorkspaceServices services = {});
    ~BinaryHexInspectorWorkspace();

    BinaryHexInspectorWorkspace(const BinaryHexInspectorWorkspace&) = delete;
    BinaryHexInspectorWorkspace& operator=(const BinaryHexInspectorWorkspace&) = delete;
    BinaryHexInspectorWorkspace(BinaryHexInspectorWorkspace&&) = delete;
    BinaryHexInspectorWorkspace& operator=(BinaryHexInspectorWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
