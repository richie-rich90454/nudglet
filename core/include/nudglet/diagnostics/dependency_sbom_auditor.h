// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kDependencySbomMaximumDocumentBytes = 1U << 20U;
inline constexpr std::size_t kDependencySbomMaximumTotalInputBytes = 16U << 20U;
inline constexpr std::size_t kDependencySbomMaximumDocuments = 1'000U;
inline constexpr std::size_t kDependencySbomMaximumNodes = 200'000U;
inline constexpr std::size_t kDependencySbomMaximumDepth = 128U;
inline constexpr std::size_t kDependencySbomMaximumComponents = 100'000U;
inline constexpr std::size_t kDependencySbomMaximumRelationships = 200'000U;
inline constexpr std::size_t kDependencySbomMaximumFindings = 20'000U;
inline constexpr std::size_t kDependencySbomMaximumResultBytes = 8U << 20U;

enum class DependencySbomFormat {
    npm_package_json,
    npm_package_lock,
    cargo_manifest,
    cargo_lock,
    vcpkg_manifest
};

enum class DependencySbomLicenseStatus { declared_spdx_expression, unresolved };
enum class DependencySbomResolution { lockfile_resolved, manifest_only, unresolved };
enum class DependencySbomScope { direct, transitive, unknown };
enum class DependencySbomUsage { required, optional, development, peer, unknown };
enum class DependencySbomFindingKind {
    malformed_document,
    duplicate_key,
    unresolved_dependency,
    unresolved_license,
    potential_license_compatibility_conflict,
    unsupported_lockfile_feature
};
enum class DependencySbomFindingSeverity { information, warning, error };

struct DependencySbomDocument {
    // Project-relative paths using forward slashes. Absolute paths and traversal segments are rejected.
    std::string_view relative_path;
    DependencySbomFormat format{DependencySbomFormat::npm_package_json};
    std::string_view contents;
};

struct DependencySbomOptions {
    // Lower per-operation limits can be used by callers; hard limits cannot be raised.
    std::size_t maximum_components{kDependencySbomMaximumComponents};
    std::size_t maximum_relationships{kDependencySbomMaximumRelationships};
    std::size_t maximum_findings{kDependencySbomMaximumFindings};
    std::size_t maximum_result_bytes{kDependencySbomMaximumResultBytes};
};

struct DependencySbomLicenseInventoryEntry {
    std::string expression;
    std::size_t component_count{};
};

struct DependencySbomComponent {
    // Stable within one report and suitable for SPDX/CycloneDX relationship references.
    std::string id;
    std::string ecosystem;
    std::string name;
    std::optional<std::string> version;
    std::optional<std::string> version_constraint;
    std::optional<std::string> purl;
    DependencySbomResolution resolution{DependencySbomResolution::unresolved};
    DependencySbomScope scope{DependencySbomScope::unknown};
    DependencySbomUsage usage{DependencySbomUsage::unknown};
    DependencySbomLicenseStatus license_status{DependencySbomLicenseStatus::unresolved};
    std::optional<std::string> license_expression;
    std::string source_file;
    // JSON Pointer for JSON sources and a JSON Pointer-style key path for TOML sources.
    std::string source_locator;
    std::optional<std::string> license_source_file;
    std::optional<std::string> license_source_locator;
};

struct DependencySbomRelationship {
    // "root" identifies the synthetic project package; otherwise IDs refer to components.
    std::string from_id;
    std::string to_id;
    bool resolved{};
    std::string source_file;
    std::string source_locator;
};

struct DependencySbomFinding {
    DependencySbomFindingKind kind{DependencySbomFindingKind::malformed_document};
    DependencySbomFindingSeverity severity{DependencySbomFindingSeverity::warning};
    std::string source_file;
    std::string source_locator;
    std::string component_id;
    std::string related_component_id;
    // Messages never include raw dependency specifications, source lines, URLs, or license text.
    std::string message;
};

struct DependencySbomReport {
    std::size_t documents_inspected{};
    std::size_t input_bytes{};
    std::string project_name{"project"};
    std::optional<std::string> project_version;
    DependencySbomLicenseStatus project_license_status{DependencySbomLicenseStatus::unresolved};
    std::optional<std::string> project_license_expression;
    std::optional<std::string> project_license_source_file;
    std::optional<std::string> project_license_source_locator;
    std::vector<DependencySbomComponent> components;
    std::vector<DependencySbomRelationship> relationships;
    std::vector<DependencySbomLicenseInventoryEntry> license_inventory;
    std::vector<DependencySbomFinding> findings;
    std::size_t unresolved_license_count{};
    std::size_t potential_compatibility_conflict_count{};
    bool components_truncated{};
    bool relationships_truncated{};
    bool findings_truncated{};
    bool result_truncated{};
    std::size_t result_bytes{};
    std::size_t output_limit_bytes{kDependencySbomMaximumResultBytes};
};

// Reads already supplied dependency manifests and lockfiles. Supported profiles are npm package.json/
// package-lock.json (lock versions 1-3), Cargo.toml/Cargo.lock, and vcpkg.json. The implementation is
// deterministic and read-only: it performs no file, process, registry, or network access. Lockfiles
// provide concrete versions and graph edges; manifests provide direct declarations and constraints.
// Relationships are marked unresolved when the source data cannot establish a unique target. License
// expressions are included only when their SPDX expression syntax and identifiers are recognized;
// missing or unsupported declarations remain unresolved and are never guessed. Compatibility findings
// use a deliberately small, disclosed heuristic rule set and are prompts for human review, not legal advice.
// Malformed documents become sanitized findings so other supplied documents can still be inspected.
[[nodiscard]] OperationResult<DependencySbomReport>
audit_dependency_sbom(std::span<const DependencySbomDocument> documents,
                      const DependencySbomOptions& options = {}, std::stop_token cancellation = {});

// SPDX output requires the caller's real UTC creation timestamp (for example, 2026-12-06T12:34:56Z).
// This keeps the generated document standards-compliant without inventing a timestamp or silently
// making reproducibility claims. CycloneDX omits an optional timestamp and remains deterministic.
[[nodiscard]] OperationResult<std::string>
generate_spdx_json(const DependencySbomReport& report, std::string_view created_utc);
[[nodiscard]] OperationResult<std::string> generate_cyclonedx_json(const DependencySbomReport& report);

[[nodiscard]] std::string_view to_string(DependencySbomFormat value) noexcept;
[[nodiscard]] std::string_view to_string(DependencySbomLicenseStatus value) noexcept;
[[nodiscard]] std::string_view to_string(DependencySbomResolution value) noexcept;
[[nodiscard]] std::string_view to_string(DependencySbomScope value) noexcept;
[[nodiscard]] std::string_view to_string(DependencySbomUsage value) noexcept;
[[nodiscard]] std::string_view to_string(DependencySbomFindingKind value) noexcept;
[[nodiscard]] std::string_view to_string(DependencySbomFindingSeverity value) noexcept;

} // namespace nudglet::diagnostics
