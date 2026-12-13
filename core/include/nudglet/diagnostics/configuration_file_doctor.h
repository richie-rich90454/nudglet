// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kConfigurationDoctorMaximumDocumentBytes = 1U << 20U;
inline constexpr std::size_t kConfigurationDoctorMaximumTotalInputBytes = 8U << 20U;
inline constexpr std::size_t kConfigurationDoctorMaximumDocuments = 1'000U;
inline constexpr std::size_t kConfigurationDoctorMaximumNodes = 100'000U;
inline constexpr std::size_t kConfigurationDoctorMaximumDepth = 128U;
inline constexpr std::size_t kConfigurationDoctorMaximumRetainedBytes = 24U << 20U;
inline constexpr std::size_t kConfigurationDoctorMaximumFindings = 10'000U;
inline constexpr std::size_t kConfigurationDoctorMaximumResultBytes = 2U << 20U;

enum class ConfigurationFileFormat { env, ini, toml, yaml, json };

enum class ConfigurationFindingKind {
    malformed_value,
    duplicate_key,
    missing_reference,
    incorrect_type,
    invalid_path,
    inconsistent_environment_setting
};

enum class ConfigurationFindingSeverity { information, warning, error };

struct ConfigurationFileDocument {
    // Relative to the project root; use forward slashes for stable reports on every platform.
    std::string_view relative_path;
    ConfigurationFileFormat format{ConfigurationFileFormat::json};
    std::string_view contents;
};

struct ConfigurationFileDoctorOptions {
    // Optional names declared by the caller's environment. Only names are accepted; secret values
    // are never needed or retained.
    std::vector<std::string> known_environment_variable_names;

    // Optional forward-slash project-relative paths. Missing path targets are reported only when
    // the caller states that this inventory is complete.
    std::vector<std::string> project_relative_paths;
    bool project_file_inventory_complete{};

    // Per-operation limits may be lowered, but never raised above the hard limits.
    std::size_t maximum_findings{2'000U};
    std::size_t maximum_result_bytes{1U << 20U};
};

struct ConfigurationFileFinding {
    ConfigurationFindingKind kind{ConfigurationFindingKind::malformed_value};
    ConfigurationFindingSeverity severity{ConfigurationFindingSeverity::warning};
    std::string relative_path;
    std::size_t line{1U};
    std::size_t column{1U};
    // JSON Pointer-style path within the document. The message never includes a configured value.
    std::string key_path;
    std::string message;
};

struct ConfigurationFileDoctorReport {
    std::size_t files_inspected{};
    std::size_t input_bytes{};
    std::size_t result_bytes{};
    std::vector<ConfigurationFileFinding> findings;
    bool findings_truncated{};
    bool result_truncated{};
};

// Inspects a bounded set of already-read project configuration documents. This function is
// read-only and performs no filesystem or process-environment access. The supported formats are
// exactly .env, INI, TOML, YAML, and JSON; XML, HCL, and application-specific formats are not
// parsed. JSON, YAML, and TOML use the project's structured parsers. INI accepts `=` and `:`
// assignments. .env uses a conservative KEY=value profile with full-line comments, optional
// `export`, and simple single/double quotes. Duplicate keys are checked in each format, including
// a separate JSON object-key pass because nlohmann JSON parsing normally accepts repeated object
// names and keeps the last value. YAML duplicate checks cover typed scalar keys; complex keys use
// content-free locations and are not compared.
//
// Missing `$NAME` and `${NAME}` references are checked against names defined by supplied .env
// documents and optional `known_environment_variable_names`. The common `-`, `:-`, `?`, `:?`, `+`,
// and `:+` operators are recognized; default/alternate forms are optional, required forms are
// checked, and escaped `\$` or `$$` markers are ignored. Other interpolation dialects are not
// interpreted. Project-relative path targets are checked only when a complete
// `project_relative_paths` inventory is supplied. Type and environment consistency checks are
// conservative heuristics for common PORT/TIMEOUT/boolean/URL settings and environment names in
// filenames; `local` and `development` are treated as equivalent. The API does not resolve
// arbitrary application schemas, path existence without an inventory, or format-specific
// semantics that these parsers do not expose. Malformed documents are reported as findings;
// invalid API inputs, resource-limit violations (including a 24 MiB retained-value budget), and
// cancellation are operation errors.
[[nodiscard]] OperationResult<ConfigurationFileDoctorReport>
inspect_configuration_files(std::span<const ConfigurationFileDocument> documents,
                            const ConfigurationFileDoctorOptions& options = {},
                            std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(ConfigurationFileFormat format) noexcept;
[[nodiscard]] std::string_view to_string(ConfigurationFindingKind kind) noexcept;
[[nodiscard]] std::string_view to_string(ConfigurationFindingSeverity severity) noexcept;

} // namespace nudglet::diagnostics
