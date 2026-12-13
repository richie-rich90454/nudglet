// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kEmailAuthenticationMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kEmailAuthenticationMaximumHeaders = 10'000U;
inline constexpr std::size_t kEmailAuthenticationMaximumFindings = 10'000U;
inline constexpr std::size_t kEmailAuthenticationMaximumResults = 20'000U;
inline constexpr std::size_t kEmailAuthenticationMaximumFromDomains = 256U;

enum class EmailAuthenticationSeverity { info, warning, error };
enum class EmailDomainAlignment { exact, subdomain_candidate, nonmatching, unknown };

struct EmailAuthenticationOptions {
    std::size_t maximum_input_bytes{256U << 10U};
    std::size_t maximum_headers{2'000U};
    std::size_t maximum_findings{2'000U};
    std::size_t maximum_header_line_bytes{64U << 10U};
    std::size_t maximum_results{2'000U};
};

struct EmailAuthenticationResult {
    std::string mechanism;
    std::string result;
    std::string authserv_id;
    std::string identity_domain;
    EmailDomainAlignment from_alignment{EmailDomainAlignment::unknown};
    std::size_t line{};
};

struct EmailReceivedHop {
    std::string from_host;
    std::string by_host;
    std::size_t line{};
};

struct EmailAuthenticationFinding {
    std::string code;
    std::string message;
    EmailAuthenticationSeverity severity{EmailAuthenticationSeverity::warning};
    std::size_t line{};
};

struct EmailAuthenticationReport {
    std::vector<std::string> from_domains;
    std::vector<EmailAuthenticationResult> reported_results;
    std::vector<EmailReceivedHop> received_hops;
    std::vector<EmailAuthenticationFinding> findings;
    std::size_t header_count{};
    std::size_t findings_truncated{};
    std::size_t results_truncated{};
    std::size_t from_domains_truncated{};
    bool received_chain_has_inconsistencies{};
    // Explicitly disclaims trust in caller-supplied Authentication-Results fields.
    std::string evidence_scope;
};

// Parses supplied RFC 5322 headers offline. Authentication results are treated as claims contained
// in the message; no DNS, SPF, DKIM, or DMARC verification is attempted. Raw header values and
// email local-parts are never returned.
[[nodiscard]] OperationResult<EmailAuthenticationReport>
analyze_email_authentication_headers(std::string_view input, const EmailAuthenticationOptions& options = {},
                                     std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(EmailAuthenticationSeverity severity) noexcept;
[[nodiscard]] std::string_view to_string(EmailDomainAlignment alignment) noexcept;

} // namespace nudglet::diagnostics
