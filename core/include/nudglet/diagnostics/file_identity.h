// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <filesystem>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

enum class FileIdentityState { identified, probable_truncated_signature, unknown, empty };

struct FileIdentityReport {
    std::filesystem::path path;
    FileIdentityState state;
    std::string format_name;
    std::vector<std::string> expected_extensions;
    std::string actual_extension;
    bool extension_mismatch;
    std::string explanation;
};

[[nodiscard]] OperationResult<FileIdentityReport> inspect_file_identity(const std::filesystem::path& path);

[[nodiscard]] std::string to_string(FileIdentityState state);

} // namespace nudglet::diagnostics
