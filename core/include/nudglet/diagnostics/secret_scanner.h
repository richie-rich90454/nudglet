// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kSecretScannerMaximumDepth = 32U;
inline constexpr std::size_t kSecretScannerMaximumFiles = 10'000U;
inline constexpr std::size_t kSecretScannerMaximumDirectoryEntries = 100'000U;
inline constexpr std::size_t kSecretScannerMaximumFileBytes = 2U << 20U;
inline constexpr std::size_t kSecretScannerMaximumTotalBytes = 100U << 20U;
inline constexpr std::size_t kSecretScannerMaximumFindings = 5'000U;
inline constexpr std::size_t kSecretScannerMaximumResultBytes = 4U << 20U;
inline constexpr std::size_t kSecretScannerMaximumSkippedPaths = 1'000U;
inline constexpr std::size_t kSecretScannerMaximumSnippetBytes = 240U;

enum class SecretScanKind { api_key, access_token, private_key, credential, high_entropy };
enum class SecretScanSeverity { medium, high, critical };
enum class SecretScanSkipReason {
    excluded_name,
    unsupported_file_type,
    symbolic_link,
    binary_file,
    invalid_utf8,
    file_too_large,
    permission_denied,
    unreadable,
    depth_limit
};

struct SecretScannerOptions {
    // Per-operation limits may be lowered but cannot exceed the hard limits above.
    std::size_t maximum_depth{24U};
    std::size_t maximum_files{5'000U};
    std::size_t maximum_directory_entries{50'000U};
    std::size_t maximum_file_bytes{1U << 20U};
    std::size_t maximum_total_bytes{32U << 20U};
    std::size_t maximum_findings{2'000U};
    std::size_t maximum_result_bytes{1U << 20U};

    bool detect_high_entropy{true};
    // High-entropy values are considered only when a nearby credential-like label exists by
    // default. Set false to scan token-shaped values without contextual labels.
    bool require_secret_context{true};
    std::size_t minimum_high_entropy_value_bytes{28U};
    double minimum_entropy_bits_per_character{4.2};

    // Exact, case-insensitive path-component/file-name exclusions supplement built-in exclusions
    // for VCS, dependency/build output, and common local credential-store directories.
    std::vector<std::string> excluded_directory_names;
    std::vector<std::string> excluded_file_names;
    // Exact candidate values to suppress, useful for known fixtures and non-secret test keys.
    std::vector<std::string> ignored_values;
};

struct SecretScanFinding {
    // Path is relative to the requested root and always uses forward slashes.
    std::string path;
    std::size_t line_number{};   // One-based physical line.
    std::size_t column_number{}; // One-based Unicode codepoint column.
    SecretScanKind kind{SecretScanKind::credential};
    SecretScanSeverity severity{SecretScanSeverity::high};
    // Source text is never returned unredacted. The detected value is replaced with [REDACTED].
    std::string redacted_snippet;
};

struct SecretScanSkippedPath {
    std::string path;
    SecretScanSkipReason reason{SecretScanSkipReason::unsupported_file_type};
};

struct SecretScanReport {
    std::vector<SecretScanFinding> findings;
    std::vector<SecretScanSkippedPath> skipped_paths;
    std::size_t directory_entries_seen{};
    std::size_t scanned_file_count{};
    std::size_t scanned_bytes{};
    std::size_t result_bytes{};
    std::size_t skipped_path_count{};
    bool traversal_truncated{};
    bool findings_truncated{};
    bool skipped_paths_truncated{};
    bool result_truncated{};
};

// Inspects supported UTF-8 text files without following symlinks or Windows reparse points. The
// scan is read-only and returns only relative paths, locations, classifications, and redacted
// snippets. Invalid roots and invalid options return `OperationError`; inaccessible descendants,
// binary files, and unsupported extensions are recorded as skipped paths. No raw matched value is
// stored in a finding or report.
[[nodiscard]] OperationResult<SecretScanReport> scan_secrets(const std::filesystem::path& root,
                                                             const SecretScannerOptions& options = {},
                                                             std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(SecretScanKind kind) noexcept;
[[nodiscard]] std::string_view to_string(SecretScanSeverity severity) noexcept;
[[nodiscard]] std::string_view to_string(SecretScanSkipReason reason) noexcept;

} // namespace nudglet::diagnostics
