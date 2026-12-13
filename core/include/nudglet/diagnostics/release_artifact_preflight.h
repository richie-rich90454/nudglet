// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kReleaseArtifactMaximumEntries = 100'000U;
inline constexpr std::size_t kReleaseArtifactMaximumDepth = 256U;
inline constexpr std::size_t kReleaseArtifactMaximumFindings = 20'000U;
inline constexpr std::size_t kReleaseArtifactMaximumPathBytes = 4'096U;
inline constexpr std::size_t kReleaseArtifactMaximumMetadataBytes = 1U << 20U;
inline constexpr std::size_t kReleaseArtifactMaximumDuplicateHashBytes = 512U << 20U;
inline constexpr std::size_t kReleaseArtifactMaximumDuplicateFileBytes = 64U << 20U;
inline constexpr std::size_t kReleaseArtifactMaximumDuplicateComparisons = 10'000U;
inline constexpr std::size_t kReleaseArtifactMaximumDuplicateComparisonBytes = 1U << 30U;
inline constexpr std::size_t kReleaseArtifactMaximumArchitectureBytes = 64U << 20U;

enum class ReleaseArtifactPlatform { windows, macos, linux };
enum class ReleaseArtifactArchitecture { x86, x86_64, arm64, universal };
enum class ReleaseArtifactVersionFormat { plain_text, json, plist_xml };
enum class ReleaseArtifactFindingKind {
    missing_runtime_library,
    missing_resource,
    incorrect_architecture,
    unexpected_debug_binary,
    missing_license,
    missing_version_metadata,
    incorrect_version_metadata,
    duplicate_file_contents,
    excessive_package_size,
    invalid_platform_name,
    platform_name_collision,
    symbolic_link,
    unreadable_entry
};
enum class ReleaseArtifactFindingSeverity { warning, error };

struct ReleaseArtifactVersionMetadata {
    // Project-relative path, written with forward slashes, and interpreted using the selected format.
    std::string relative_path;
    ReleaseArtifactVersionFormat format{ReleaseArtifactVersionFormat::plain_text};
};

struct ReleaseArtifactPreflightOptions {
    ReleaseArtifactPlatform platform{ReleaseArtifactPlatform::linux};
    ReleaseArtifactArchitecture architecture{ReleaseArtifactArchitecture::x86_64};
    std::string expected_version;
    // Runtime library basenames expected anywhere in the package. No host linker search is performed.
    std::vector<std::string> required_runtime_libraries;
    // Exact project-relative paths expected in the package.
    std::vector<std::string> required_resources;
    // Exact project-relative license paths in addition to the default root-level license-file check.
    std::vector<std::string> required_license_paths;
    // Version files are explicit so nested dependency metadata cannot be mistaken for the app version.
    std::vector<ReleaseArtifactVersionMetadata> version_metadata;

    std::uintmax_t maximum_package_size_bytes{2ULL << 30U};
    std::size_t maximum_entries{kReleaseArtifactMaximumEntries};
    std::size_t maximum_depth{kReleaseArtifactMaximumDepth};
    std::size_t maximum_findings{kReleaseArtifactMaximumFindings};
    std::size_t maximum_path_bytes{kReleaseArtifactMaximumPathBytes};
    std::size_t maximum_metadata_bytes{kReleaseArtifactMaximumMetadataBytes};
    std::size_t maximum_duplicate_hash_bytes{256U << 20U};
    std::size_t maximum_duplicate_file_bytes{16U << 20U};
    std::size_t maximum_duplicate_comparisons{kReleaseArtifactMaximumDuplicateComparisons};
    std::size_t maximum_duplicate_comparison_bytes{512U << 20U};
    std::size_t maximum_architecture_bytes{kReleaseArtifactMaximumArchitectureBytes};
};

struct ReleaseArtifactFinding {
    ReleaseArtifactFindingKind kind{ReleaseArtifactFindingKind::unreadable_entry};
    ReleaseArtifactFindingSeverity severity{ReleaseArtifactFindingSeverity::warning};
    std::string relative_path;
    std::string related_path;
    // Findings describe package properties only; file contents and parser/system error text are omitted.
    std::string message;
};

struct ReleaseArtifactPreflightReport {
    ReleaseArtifactPlatform platform{ReleaseArtifactPlatform::linux};
    ReleaseArtifactArchitecture architecture{ReleaseArtifactArchitecture::x86_64};
    std::string expected_version;
    std::size_t entries_scanned{};
    std::size_t files_scanned{};
    std::size_t directories_scanned{};
    std::uintmax_t package_size_bytes{};
    std::vector<ReleaseArtifactFinding> findings;
    std::vector<std::string> limitations;
    bool findings_truncated{};
    bool scan_truncated{};
    bool duplicate_checks_truncated{};
    bool architecture_checks_truncated{};
};

// Inspects a caller-selected local package directory. The operation is read-only, does not follow
// symbolic links, launch programs, or access the network. Required runtime libraries/resources and
// version metadata are caller-supplied; architecture checks recognize PE, ELF, and Mach-O headers.
// Duplicate-content comparisons and retained report data are bounded, and findings never include
// file contents or operating-system diagnostic strings.
[[nodiscard]] OperationResult<ReleaseArtifactPreflightReport>
preflight_release_artifact(const std::filesystem::path& package_root,
                           const ReleaseArtifactPreflightOptions& options,
                           std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(ReleaseArtifactPlatform value) noexcept;
[[nodiscard]] std::string_view to_string(ReleaseArtifactArchitecture value) noexcept;
[[nodiscard]] std::string_view to_string(ReleaseArtifactVersionFormat value) noexcept;
[[nodiscard]] std::string_view to_string(ReleaseArtifactFindingKind value) noexcept;
[[nodiscard]] std::string_view to_string(ReleaseArtifactFindingSeverity value) noexcept;

} // namespace nudglet::diagnostics
