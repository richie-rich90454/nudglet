// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

class Fl_Tabs;

namespace nudglet::desktop {

using TextCompareOutputPathChooser =
    std::function<std::optional<std::filesystem::path>(std::string& error)>;

class TextCompareWorkspace final {
public:
    // Appends Text Compare & Merge to the dashboard tabs. Keep this object
    // alive while the parent dashboard tabs are visible.
    // An empty chooser uses the native local save picker. Injected choosers run
    // on the UI thread and let hosts control the reviewed output destination.
    explicit TextCompareWorkspace(Fl_Tabs& parent_tabs,
                                  TextCompareOutputPathChooser output_path_chooser = {});
    ~TextCompareWorkspace();

    TextCompareWorkspace(const TextCompareWorkspace&) = delete;
    TextCompareWorkspace& operator=(const TextCompareWorkspace&) = delete;
    TextCompareWorkspace(TextCompareWorkspace&&) = delete;
    TextCompareWorkspace& operator=(TextCompareWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
