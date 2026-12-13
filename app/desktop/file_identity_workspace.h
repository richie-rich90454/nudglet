// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/file_identity.h"
#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string_view>

class Fl_Tabs;

namespace nudglet::desktop {

inline constexpr std::size_t kFileIdentityWorkspaceMaximumPathBytes = 16U * 1024U;
inline constexpr std::size_t kFileIdentityWorkspaceMaximumMimeBytes = 256U;
inline constexpr std::size_t kFileIdentityWorkspaceMaximumHeaderBytes = 512U;

// Injectable local-file boundaries keep picker, bounded inspection, cancellation, and
// error handling deterministic in desktop coverage. Empty callbacks use the native
// local-file picker and the core's bounded, read-only signature inspector.
struct FileIdentityWorkspaceServices {
    using Inspect = std::function<OperationResult<diagnostics::FileIdentityReport>(
        const std::filesystem::path& path, std::string_view declared_mime_type,
        std::size_t maximum_header_bytes, std::stop_token cancellation)>;

    std::function<std::optional<std::filesystem::path>()> choose_file;
    Inspect inspect;
};

class FileIdentityWorkspace final {
public:
    explicit FileIdentityWorkspace(Fl_Tabs& parent_tabs, FileIdentityWorkspaceServices services = {});
    ~FileIdentityWorkspace();

    FileIdentityWorkspace(const FileIdentityWorkspace&) = delete;
    FileIdentityWorkspace& operator=(const FileIdentityWorkspace&) = delete;
    FileIdentityWorkspace(FileIdentityWorkspace&&) = delete;
    FileIdentityWorkspace& operator=(FileIdentityWorkspace&&) = delete;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
