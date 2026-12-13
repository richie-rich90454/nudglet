// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kRedirectChainAuditorMaximumTargets = 20U;
inline constexpr std::size_t kRedirectChainAuditorMaximumUrlBytes = 8U * 1'024U;
inline constexpr std::size_t kRedirectChainAuditorMaximumTotalTargetBytes = 64U * 1'024U;
inline constexpr std::size_t kRedirectChainAuditorMaximumRedirects = 10U;
inline constexpr std::size_t kRedirectChainAuditorDefaultMaximumRedirects = 5U;
inline constexpr std::size_t kRedirectChainAuditorMaximumHeaderBytes = 16U * 1'024U;
inline constexpr std::size_t kRedirectChainAuditorMaximumBodyBytes = 64U * 1'024U;
inline constexpr std::chrono::milliseconds kRedirectChainAuditorMaximumDuration{30'000};

enum class RedirectChainStopReason {
    completed,
    redirect_loop,
    redirect_limit,
    blocked_address,
    invalid_redirect,
    network_error
};

enum class RedirectChainNetworkFailure {
    none,
    dns_resolution,
    timeout,
    tls,
    connection,
    response_limit,
    transport
};

struct RedirectChainOptions {
    // Must be set only after the user has been shown the URLs and explicitly agreed to network access.
    bool user_confirmed_network_access{};
    std::size_t maximum_targets{kRedirectChainAuditorMaximumTargets};
    std::size_t maximum_redirects{kRedirectChainAuditorDefaultMaximumRedirects};
    std::chrono::milliseconds maximum_duration{kRedirectChainAuditorMaximumDuration};
};

struct RedirectChainHop {
    // URL requested for this hop. Fragments are removed because they are not sent in HTTP requests.
    std::string url;
    int status_code{};
    // Resolved absolute destination when the response contains a Location header.
    std::optional<std::string> redirect_to;
    bool hostname_changed{};
    bool https_downgrade{};
};

struct RedirectChainReport {
    std::string initial_url;
    // Last URL that was actually requested and returned a response. It is empty if no request
    // returned a response. A blocked destination is kept separately and is never contacted.
    std::string final_url;
    std::optional<std::string> rejected_destination;
    std::vector<RedirectChainHop> hops;
    std::size_t redirect_count{};
    std::size_t hostname_change_count{};
    std::size_t https_downgrade_count{};
    RedirectChainStopReason stop_reason{RedirectChainStopReason::completed};
    RedirectChainNetworkFailure network_failure{RedirectChainNetworkFailure::none};
    std::string explanation;
};

struct RedirectHopResponse {
    int status_code{};
    std::optional<std::string> location;
    RedirectChainNetworkFailure network_failure{RedirectChainNetworkFailure::none};
};

// A fetcher performs one request only: it must not follow redirects, forward credentials, use ambient
// cookies, or contact a non-public address. It must honor cancellation and impose its own transport
// time/body limits. The production overload below supplies a libcurl implementation that enforces
// these requirements, including checking every resolved socket address immediately before connect.
using RedirectHopFetcher = std::function<OperationResult<RedirectHopResponse>(
    std::string_view url, std::stop_token cancellation)>;

[[nodiscard]] OperationResult<std::vector<RedirectChainReport>>
audit_redirect_chains(std::span<const std::string> urls, const RedirectChainOptions& options,
                      std::stop_token cancellation = {});

// Deterministic transport seam for tests and explicitly controlled integrations. Lexically private
// destinations are still rejected here; callers that replace the fetcher must enforce DNS/IP safety.
[[nodiscard]] OperationResult<std::vector<RedirectChainReport>>
audit_redirect_chains_with_fetcher(std::span<const std::string> urls, const RedirectHopFetcher& fetcher,
                                  const RedirectChainOptions& options,
                                  std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(RedirectChainStopReason reason) noexcept;
[[nodiscard]] std::string_view to_string(RedirectChainNetworkFailure failure) noexcept;

} // namespace nudglet::diagnostics
