// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

enum class FileIdentityState { identified, probable_truncated_signature, unknown, empty };

// Structural checks only cover bounded, format-specific header fields. A
// consistent result does not imply that the entire file is intact.
enum class FileIdentityStructureState { not_checked, consistent, malformed, truncated, inconclusive };

enum class FileIdentityNameIndicator {
    extension_mismatch,
    active_suffix_in_double_extension,
    bidirectional_control,
    trailing_dot_or_space
};

struct FileIdentityReport {
    std::filesystem::path path;
    FileIdentityState state;
    std::string format_name;
    std::vector<std::string> expected_extensions;
    std::string actual_extension;
    bool extension_mismatch;
    std::string explanation;
    FileIdentityStructureState structure_state{FileIdentityStructureState::not_checked};
    std::string structure_explanation;
    std::optional<std::string> declared_mime_type;
    std::optional<std::string> detected_mime_type;
    bool mime_comparison_available{false};
    bool mime_mismatch{false};
    std::vector<FileIdentityNameIndicator> filename_indicators;
};

[[nodiscard]] OperationResult<FileIdentityReport> inspect_file_identity(const std::filesystem::path& path);

// Compares a caller-supplied MIME media type when the content signature maps
// unambiguously to a MIME type. Parameters and ASCII case are normalized.
// Unsupported or ambiguous detected formats leave mime_comparison_available
// false instead of asserting a mismatch.
[[nodiscard]] OperationResult<FileIdentityReport> inspect_file_identity(const std::filesystem::path& path,
                                                                        std::string_view declared_mime_type);

[[nodiscard]] std::string to_string(FileIdentityState state);
[[nodiscard]] std::string to_string(FileIdentityStructureState state);
[[nodiscard]] std::string to_string(FileIdentityNameIndicator indicator);

} // namespace nudglet::diagnostics
