// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/har_privacy_sanitizer.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

#include "nudglet/operation/operation_result.h"

class Fl_Tabs;

namespace nudglet::desktop {

// Empty callbacks retain the native local-file pickers and production sanitizer. These seams
// let desktop coverage drive the same user workflow without native dialogs or nondeterministic
// input timing. Output publication always uses the workspace's verified no-overwrite writer.
struct HarPrivacySanitizerWorkspaceDependencies final {
    std::function<std::optional<std::filesystem::path>(std::string& error)> choose_input;
    std::function<std::optional<std::filesystem::path>(
        const std::filesystem::path& source_path, std::string& error)> choose_output;
    std::function<OperationResult<std::string>(const std::filesystem::path& path,
        std::size_t maximum_bytes, std::stop_token cancellation)> read_input;
    std::function<OperationResult<diagnostics::HarPrivacySanitizerReport>(
        std::string_view input, const diagnostics::HarPrivacySanitizerOptions& options,
        std::stop_token cancellation)> sanitize;
};

// Adds the local HAR privacy sanitizer page to the dashboard. Keep this instance alive
// while the dashboard is shown and destroy it before parent_tabs.
class HarPrivacySanitizerWorkspace final {
public:
    explicit HarPrivacySanitizerWorkspace(
        Fl_Tabs& parent_tabs, HarPrivacySanitizerWorkspaceDependencies dependencies = {});
    ~HarPrivacySanitizerWorkspace();

    HarPrivacySanitizerWorkspace(const HarPrivacySanitizerWorkspace&) = delete;
    HarPrivacySanitizerWorkspace& operator=(const HarPrivacySanitizerWorkspace&) = delete;
    HarPrivacySanitizerWorkspace(HarPrivacySanitizerWorkspace&&) = delete;
    HarPrivacySanitizerWorkspace& operator=(HarPrivacySanitizerWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
