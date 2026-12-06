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

inline constexpr std::size_t kCitationAuditMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kCitationAuditMaximumFindings = 10'000;
inline constexpr std::size_t kCitationAuditMaximumLines = 100'000;
inline constexpr std::size_t kCitationAuditMaximumReferences = 20'000;
inline constexpr std::size_t kCitationNetworkMaximumTargets = 20;
inline constexpr std::size_t kCitationNetworkMaximumTargetBytes = 8U * 1'024U;
inline constexpr std::size_t kCitationNetworkMaximumTotalTargetBytes = 64U * 1'024U;

enum class CitationStyle { unknown, numeric, author_year, mixed };

enum class CitationFindingKind {
    missing_reference,
    uncited_reference,
    duplicate_reference,
    invalid_doi,
    missing_field,
    inconsistent_formatting
};

struct CitationFinding {
    CitationFindingKind kind{CitationFindingKind::missing_reference};
    std::size_t byte_offset{};
    std::size_t byte_length{};
    std::string found_text;
    std::string explanation;
};

struct CitationAuditReport {
    std::size_t input_bytes{};
    std::size_t citation_count{};
    std::size_t reference_count{};
    std::size_t doi_count{};
    CitationStyle citation_style{CitationStyle::unknown};
    bool findings_truncated{};
    std::vector<CitationFinding> findings;
    std::vector<std::string> doi_identifiers;
    std::vector<std::string> urls;
};

enum class CitationNetworkTargetKind { doi, url };

enum class CitationNetworkStatus {
    accessible,
    http_error,
    invalid_target,
    blocked_address,
    redirect_limit,
    network_error,
    cancelled
};

struct CitationNetworkCheck {
    CitationNetworkTargetKind target_kind{CitationNetworkTargetKind::url};
    CitationNetworkStatus status{CitationNetworkStatus::network_error};
    std::string target;
    std::string final_url;
    int http_status{};
    std::size_t redirect_count{};
    std::string explanation;
};

struct CitationNetworkOptions {
    bool resolve_dois{};
    bool check_urls{};
    // The caller must set this only after disclosing the destinations and obtaining explicit user consent.
    bool user_confirmed_network_access{};
};

[[nodiscard]] OperationResult<CitationAuditReport> audit_citations(std::string_view text,
                                                                   std::stop_token cancellation = {});
[[nodiscard]] OperationResult<std::vector<CitationNetworkCheck>>
check_citation_network_targets(std::span<const std::string> dois, std::span<const std::string> urls,
                               const CitationNetworkOptions& options, std::stop_token cancellation = {});
[[nodiscard]] bool is_valid_doi(std::string_view doi) noexcept;
[[nodiscard]] std::string_view to_string(CitationStyle style) noexcept;
[[nodiscard]] std::string_view to_string(CitationFindingKind kind) noexcept;
[[nodiscard]] std::string_view to_string(CitationNetworkTargetKind kind) noexcept;
[[nodiscard]] std::string_view to_string(CitationNetworkStatus status) noexcept;

} // namespace nudglet::diagnostics
