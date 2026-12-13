// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <filesystem>

namespace nudglet::platform {

enum class ApplicationDirectoryKind { data, configuration, cache };

// Returns the platform-standard, per-user Nudglet directory without creating it. Callers must
// create only the subdirectories they need and apply operation-specific private permissions.
[[nodiscard]] OperationResult<std::filesystem::path>
user_application_directory(ApplicationDirectoryKind kind);

// Creates a private per-user directory without traversing symlinks or Windows reparse points.
// On POSIX the resulting directory has owner-only permissions; on Windows its DACL grants access
// only to the owner and SYSTEM. Existing directories must already be owned by the current user.
[[nodiscard]] OperationResult<std::filesystem::path> ensure_private_directory(
    const std::filesystem::path& directory);

// Resolves and creates one standard Nudglet application directory with private access.
[[nodiscard]] OperationResult<std::filesystem::path>
ensure_user_application_directory(ApplicationDirectoryKind kind);

} // namespace nudglet::platform
