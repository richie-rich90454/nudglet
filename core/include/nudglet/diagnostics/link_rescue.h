// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kLinkRescueMaximumUrlBytes = 8U * 1'024U;
inline constexpr std::size_t kLinkRescueMaximumBatchTargets = 1'000U;
inline constexpr std::size_t kLinkRescueMaximumBatchBytes = 1U << 20U;
inline constexpr std::size_t kLinkRescueMaximumBatchDuplicateParameters = 20'000U;
inline constexpr std::size_t kLinkRescueMaximumHtmlBytes = 1U << 20U;
inline constexpr std::size_t kLinkRescueMaximumCanonicalLinks = 1'000U;
inline constexpr std::size_t kLinkRescueMaximumNetworkTargets = 20U;
inline constexpr std::size_t kLinkRescueMaximumRedirects = 5U;

struct LinkRescueOptions {
    bool remove_tracking_parameters{true};
    bool detect_duplicate_parameters{true};
};

struct LinkRescueDuplicateParameter {
    // Parameter names are decoded for comparison. Values are never returned.
    std::string name;
    // One-based positions in the original query, including parameters that are later removed.
    std::size_t first_occurrence{};
    std::size_t duplicate_occurrence{};
};

struct LinkRescueResult {
    std::string url;
    std::size_t removed_tracking_parameters{};
    std::vector<LinkRescueDuplicateParameter> duplicate_parameters;
};

// Normalizes an absolute HTTP(S) URL, removing only well-known tracking parameters. User-info is
// rejected so credentials cannot accidentally be carried into a cleaned or shared link. Query
// order and all non-tracking parameters are retained.
[[nodiscard]] OperationResult<LinkRescueResult> clean_link_url(std::string_view url,
                                                               const LinkRescueOptions& options = {},
                                                               std::stop_token cancellation = {});

// Cleans a bounded list atomically. Inputs are supplied as complete URL strings; this function
// does not split pasted text into lines.
[[nodiscard]] OperationResult<std::vector<LinkRescueResult>>
clean_link_urls(std::span<const std::string> urls, const LinkRescueOptions& options = {},
                std::stop_token cancellation = {});

// Decodes one URL component (path segment, query key/value, or fragment), not an entire URL.
// Reserved delimiters decoded from escapes remain data because callers control the component
// boundary. Invalid escapes, control bytes, NUL, invalid UTF-8, and oversized input are rejected.
[[nodiscard]] OperationResult<std::string> percent_decode_url_component(std::string_view component);

struct CanonicalLinkExtraction {
    std::optional<std::string> url;
    std::size_t canonical_link_count{};
};

// Extracts <link rel="canonical" href="…"> candidates from bounded HTML, decodes HTML
// character references in href, and applies the same normalization and tracking cleanup.
// Conflicting canonical destinations are rejected rather than guessed between.
[[nodiscard]] OperationResult<CanonicalLinkExtraction>
extract_canonical_url(std::string_view html, const LinkRescueOptions& options = {},
                      std::stop_token cancellation = {});

struct LinkRescueResolutionOptions {
    // Must be true only after the user has been shown the destinations and explicitly agreed to
    // network access. Resolution is never attempted by the local cleanup APIs.
    bool user_confirmed_network_access{};
    std::size_t maximum_targets{kLinkRescueMaximumNetworkTargets};
    std::size_t maximum_redirects{kLinkRescueMaximumRedirects};
};

// The callback performs exactly one HTTP(S) request with automatic redirect following disabled.
// It returns the response's Location value for a redirect, or nullopt when the current URL is
// final. Network integrations must apply public-address/SSRF checks to every DNS result and every
// hop, validate TLS, avoid forwarding credentials/cookies, and enforce their own time/body limits.
using LinkRescueHopResolver =
    std::function<OperationResult<std::optional<std::string>>(std::string_view, std::stop_token)>;

struct LinkRescueResolvedUrl {
    std::string final_url;
    std::size_t redirect_count{};
};

// Resolves only the explicit URLs passed to this operation. It requires explicit consent and a
// caller-provided one-hop transport, and enforces bounded targets/redirects, URL validation,
// relative Location resolution, cancellation, and redirect-loop detection.
[[nodiscard]] OperationResult<std::vector<LinkRescueResolvedUrl>>
resolve_short_links(std::span<const std::string> urls, const LinkRescueHopResolver& resolver,
                    const LinkRescueResolutionOptions& options, std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
