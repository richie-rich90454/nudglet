// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {
class ScrollCaptureFrameProvider;
}

class Fl_Tabs;

namespace nudglet::desktop {

// Empty callbacks retain the native file dialogs and platform capture provider. Tests can
// provide deterministic local selections and a scripted capture provider without OS dialogs.
struct ScrollCaptureStitcherWorkspaceCallbacks final {
    std::function<std::optional<std::vector<std::filesystem::path>>(
        std::size_t maximum_remaining, std::string& error)> choose_capture_files;
    std::function<std::optional<std::filesystem::path>(
        std::string_view expected_extension, std::string& error)> choose_output_path;
    std::function<std::unique_ptr<nudglet::diagnostics::ScrollCaptureFrameProvider>()>
        make_capture_provider;
};

// Adds the guided local screenshot stitcher, including reviewed seam-row correction, to the dashboard.
// Keep this object alive while the dashboard is shown and destroy it before parent_tabs.
class ScrollCaptureStitcherWorkspace final {
public:
    explicit ScrollCaptureStitcherWorkspace(
        Fl_Tabs& parent_tabs,
        ScrollCaptureStitcherWorkspaceCallbacks callbacks = {});
    ~ScrollCaptureStitcherWorkspace();

    ScrollCaptureStitcherWorkspace(const ScrollCaptureStitcherWorkspace&) = delete;
    ScrollCaptureStitcherWorkspace& operator=(const ScrollCaptureStitcherWorkspace&) = delete;
    ScrollCaptureStitcherWorkspace(ScrollCaptureStitcherWorkspace&&) = delete;
    ScrollCaptureStitcherWorkspace& operator=(ScrollCaptureStitcherWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
