// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/redirect_chain_auditor.h"
#include "nudglet/operation/operation_result.h"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kBrokenLinkCheckerMaximumSelectedPaths = 256U;
inline constexpr std::size_t kBrokenLinkCheckerMaximumFiles = 2'000U;
inline constexpr std::size_t kBrokenLinkCheckerMaximumDirectoryEntries = 20'000U;
inline constexpr std::size_t kBrokenLinkCheckerMaximumDepth = 32U;
inline constexpr std::size_t kBrokenLinkCheckerMaximumFileBytes = 1U << 20U;
inline constexpr std::size_t kBrokenLinkCheckerMaximumTotalFileBytes = 32U << 20U;
inline constexpr std::size_t kBrokenLinkCheckerMaximumLinks = 10'000U;
inline constexpr std::size_t kBrokenLinkCheckerMaximumRemoteUrls = 1'000U;
inline constexpr std::size_t kBrokenLinkCheckerMaximumSuppliedUrlBytes = 1U << 20U;
inline constexpr std::size_t kBrokenLinkCheckerMaximumFindings = 10'000U;
inline constexpr std::chrono::milliseconds kBrokenLinkCheckerMaximumDuration{120'000};

struct BrokenLinkCheckerInput {
    // A selected Markdown/HTML document or a local project directory. Directories are traversed
    // without following symlinks. Duplicate paths are scanned once.
    std::vector<std::filesystem::path> selected_paths;
    // Complete HTTP(S) URLs supplied directly by the user; these are checked just like extracted
    // remote links and are never contacted without explicit consent.
    std::vector<std::string> supplied_urls;
};

struct BrokenLinkCheckerOptions {
    // Required before any public HTTP request. Local file checks remain offline without consent.
    bool user_confirmed_network_access{};
    std::size_t maximum_selected_paths{kBrokenLinkCheckerMaximumSelectedPaths};
    std::size_t maximum_files{kBrokenLinkCheckerMaximumFiles};
    std::size_t maximum_directory_entries{kBrokenLinkCheckerMaximumDirectoryEntries};
    std::size_t maximum_depth{kBrokenLinkCheckerMaximumDepth};
    std::size_t maximum_file_bytes{kBrokenLinkCheckerMaximumFileBytes};
    std::size_t maximum_total_file_bytes{kBrokenLinkCheckerMaximumTotalFileBytes};
    std::size_t maximum_links{kBrokenLinkCheckerMaximumLinks};
    std::size_t maximum_remote_urls{kBrokenLinkCheckerMaximumRemoteUrls};
    std::size_t maximum_findings{kBrokenLinkCheckerMaximumFindings};
    std::size_t maximum_redirects{kRedirectChainAuditorDefaultMaximumRedirects};
    std::chrono::milliseconds maximum_duration{kBrokenLinkCheckerMaximumDuration};
};

enum class BrokenLinkSourceKind { markdown, html, supplied_url };

enum class BrokenLinkStatus {
    valid,
    redirected,
    dead,
    timeout,
    authentication_required,
    dns_failure,
    temporary_error,
    blocked_address,
    network_failure,
    network_not_authorized,
    not_checked_limit,
    missing_local_target,
    local_target,
    local_check_failed,
    unsupported_scheme,
    malformed_url
};

struct BrokenLinkFinding {
    BrokenLinkSourceKind source_kind{BrokenLinkSourceKind::markdown};
    // Empty for a URL supplied directly by the user. File paths are normalized absolute paths.
    std::string source_path;
    std::size_t line{};
    std::string target;
    BrokenLinkStatus status{BrokenLinkStatus::valid};
    std::string final_url;
    int http_status{};
    std::size_t redirect_count{};
    std::string explanation;
};

struct BrokenLinkCheckerReport {
    std::size_t files_scanned{};
    std::size_t links_found{};
    std::size_t unique_remote_urls_checked{};
    std::vector<BrokenLinkFinding> findings;
    std::vector<std::string> limitations;
    bool files_truncated{};
    bool links_truncated{};
    bool findings_truncated{};
};

// Inspects selected Markdown/HTML documents, recursively selected local project directories, and
// supplied URLs. Relative links are checked against the local filesystem. Remote URLs use the
// production redirect auditor, which performs one bounded request per hop and enforces explicit
// consent, TLS verification, and public-address checks at socket connect time.
[[nodiscard]] OperationResult<BrokenLinkCheckerReport>
check_broken_links(const BrokenLinkCheckerInput& input, const BrokenLinkCheckerOptions& options = {},
                   std::stop_token cancellation = {});

// Deterministic seam for tests. It delegates redirect traversal, normalization, target limits,
// cancellation, and lexical private-host rejection to the existing redirect auditor. The supplied
// fetcher must remain test-only or independently enforce the same socket-level network protections
// as the production overload.
[[nodiscard]] OperationResult<BrokenLinkCheckerReport>
check_broken_links_with_fetcher(const BrokenLinkCheckerInput& input, const RedirectHopFetcher& fetcher,
                                const BrokenLinkCheckerOptions& options = {},
                                std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(BrokenLinkSourceKind kind) noexcept;
[[nodiscard]] std::string_view to_string(BrokenLinkStatus status) noexcept;

} // namespace nudglet::diagnostics
