// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/redirect_chain_auditor.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::audit_redirect_chains_with_fetcher;
using nudglet::diagnostics::RedirectChainOptions;
using nudglet::diagnostics::RedirectChainReport;
using nudglet::diagnostics::RedirectChainStopReason;
using nudglet::diagnostics::RedirectHopFetcher;
using nudglet::diagnostics::RedirectHopResponse;

[[nodiscard]] RedirectChainOptions confirmed_options() {
    RedirectChainOptions options;
    options.user_confirmed_network_access = true;
    return options;
}

template <typename T> T value_of(const OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<T>(result));
    return std::get<T>(result);
}

template <typename T> OperationError error_of(const OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

[[nodiscard]] RedirectHopFetcher sequence_fetcher(std::vector<RedirectHopResponse> responses,
                                                  std::vector<std::string>& requested) {
    auto next_response = std::make_shared<std::size_t>(0U);
    return [responses = std::move(responses), next_response,
            &requested](std::string_view url, std::stop_token) -> OperationResult<RedirectHopResponse> {
        requested.emplace_back(url);
        if (*next_response >= responses.size()) {
            return OperationError{OperationErrorCode::io_error, "Unexpected additional hop."};
        }
        return responses[(*next_response)++];
    };
}

} // namespace

TEST_CASE("Redirect Chain Auditor follows relative locations one response at a time") {
    const std::vector<std::string> urls{"HTTPS://Start.Example:443/a/b?first=1#client-only"};
    std::vector<std::string> requested;
    const auto fetcher =
        sequence_fetcher({{302, "../landing?step=2#fragment"}, {200, "/must-not-follow"}}, requested);

    const auto result = audit_redirect_chains_with_fetcher(urls, fetcher, confirmed_options());
    const auto reports = value_of(result);

    REQUIRE(reports.size() == 1U);
    const auto& report = reports.front();
    CHECK(report.initial_url == "https://start.example.com/a/b?first=1");
    CHECK(report.final_url == "https://start.example.com/landing?step=2");
    CHECK(report.stop_reason == RedirectChainStopReason::completed);
    CHECK(report.redirect_count == 1U);
    REQUIRE(report.hops.size() == 2U);
    CHECK(report.hops[0].url == "https://start.example.com/a/b?first=1");
    CHECK(report.hops[0].status_code == 302);
    REQUIRE(report.hops[0].redirect_to.has_value());
    CHECK(*report.hops[0].redirect_to == "https://start.example.com/landing?step=2");
    CHECK_FALSE(report.hops[0].hostname_changed);
    CHECK_FALSE(report.hops[0].https_downgrade);
    CHECK(report.hops[1].status_code == 200);
    CHECK_FALSE(report.hops[1].redirect_to.has_value());
    CHECK((requested == std::vector<std::string>{"https://start.example.com/a/b?first=1",
                                                 "https://start.example.com/landing?step=2"}));
}

TEST_CASE("Redirect Chain Auditor follows only recognized redirect status codes") {
    const std::vector<std::string> urls{"https://status.example.com/300", "https://status.example.com/301",
                                        "https://status.example.com/302", "https://status.example.com/303",
                                        "https://status.example.com/304", "https://status.example.com/307",
                                        "https://status.example.com/308", "https://status.example.com/404"};
    std::vector<std::string> requested;
    const RedirectHopFetcher fetcher = [&requested](std::string_view url,
                                                    std::stop_token) -> OperationResult<RedirectHopResponse> {
        requested.emplace_back(url);
        if (url.ends_with("/final")) {
            return RedirectHopResponse{200, std::nullopt};
        }
        for (const auto status : {300, 301, 302, 303, 304, 307, 308, 404}) {
            const auto expected_path = "/" + std::to_string(status);
            if (url.ends_with(expected_path)) {
                return RedirectHopResponse{status, "/final"};
            }
        }
        return OperationError{OperationErrorCode::io_error, "Unexpected status test URL."};
    };

    const auto reports = value_of(audit_redirect_chains_with_fetcher(urls, fetcher, confirmed_options()));

    REQUIRE(reports.size() == urls.size());
    for (const auto& report : reports) {
        CHECK(report.stop_reason == RedirectChainStopReason::completed);
    }
    for (std::size_t index = 0U; index < 4U; ++index) {
        CHECK(reports[index].redirect_count == 1U);
        REQUIRE(reports[index].hops.size() == 2U);
        CHECK(reports[index].hops.front().status_code == 300 + static_cast<int>(index));
        CHECK(reports[index].final_url == "https://status.example.com/final");
    }
    CHECK(reports[4].redirect_count == 0U);
    CHECK(reports[4].hops.size() == 1U);
    CHECK(reports[5].redirect_count == 1U);
    CHECK(reports[6].redirect_count == 1U);
    CHECK(reports[7].redirect_count == 0U);
    CHECK(requested.size() == urls.size() + 6U);
}

TEST_CASE("Redirect Chain Auditor records hostname changes and HTTPS downgrades") {
    const std::vector<std::string> urls{"https://secure.example.com/start"};
    std::vector<std::string> requested;
    const auto fetcher = sequence_fetcher(
        {{301, "//cdn.example.com/asset"}, {302, "http://plain.example.com/final"}, {200, std::nullopt}},
        requested);

    const auto reports = value_of(audit_redirect_chains_with_fetcher(urls, fetcher, confirmed_options()));
    REQUIRE(reports.size() == 1U);
    const auto& report = reports.front();
    CHECK(report.stop_reason == RedirectChainStopReason::completed);
    CHECK(report.redirect_count == 2U);
    CHECK(report.hostname_change_count == 2U);
    CHECK(report.https_downgrade_count == 1U);
    REQUIRE(report.hops.size() == 3U);
    CHECK(report.hops[0].hostname_changed);
    CHECK_FALSE(report.hops[0].https_downgrade);
    CHECK(report.hops[1].hostname_changed);
    CHECK(report.hops[1].https_downgrade);
    CHECK(report.final_url == "http://plain.example.com/final");
}

TEST_CASE("Redirect Chain Auditor detects loops before requesting a repeated URL") {
    const std::vector<std::string> urls{"https://loop.example.com/start"};
    std::vector<std::string> requested;
    const auto fetcher = sequence_fetcher({{302, "/middle"}, {301, "/start#ignored-fragment"}}, requested);

    const auto reports = value_of(audit_redirect_chains_with_fetcher(urls, fetcher, confirmed_options()));
    REQUIRE(reports.size() == 1U);
    const auto& report = reports.front();
    CHECK(report.stop_reason == RedirectChainStopReason::redirect_loop);
    CHECK(report.redirect_count == 1U);
    CHECK(report.final_url == "https://loop.example.com/middle");
    CHECK(report.hops.size() == 2U);
    REQUIRE(report.hops.back().redirect_to.has_value());
    CHECK(*report.hops.back().redirect_to == "https://loop.example.com/start");
    CHECK(requested.size() == 2U);
}

TEST_CASE("Redirect Chain Auditor rejects a private redirect destination before fetching it") {
    const std::vector<std::string> urls{"https://public.example.com/start"};
    std::vector<std::string> requested;
    const auto fetcher = sequence_fetcher({{302, "http://127.0.0.1/admin"}}, requested);

    const auto reports = value_of(audit_redirect_chains_with_fetcher(urls, fetcher, confirmed_options()));
    REQUIRE(reports.size() == 1U);
    const auto& report = reports.front();
    CHECK(report.stop_reason == RedirectChainStopReason::blocked_address);
    CHECK(report.final_url == "https://public.example.com/start");
    REQUIRE(report.rejected_destination.has_value());
    CHECK(*report.rejected_destination == "http://127.0.0.1/admin");
    REQUIRE(report.hops.size() == 1U);
    REQUIRE(report.hops.front().redirect_to.has_value());
    CHECK(*report.hops.front().redirect_to == "http://127.0.0.1/admin");
    CHECK(requested == std::vector<std::string>{"https://public.example.com/start"});

    const std::vector<std::string> private_initial{"http://192.168.1.1/"};
    std::size_t calls = 0U;
    const RedirectHopFetcher should_not_be_called =
        [&calls](std::string_view, std::stop_token) -> OperationResult<RedirectHopResponse> {
        ++calls;
        return RedirectHopResponse{200, std::nullopt};
    };
    const auto private_result = value_of(
        audit_redirect_chains_with_fetcher(private_initial, should_not_be_called, confirmed_options()));
    REQUIRE(private_result.size() == 1U);
    CHECK(private_result.front().stop_reason == RedirectChainStopReason::blocked_address);
    CHECK(private_result.front().hops.empty());
    CHECK(private_result.front().rejected_destination == "http://192.168.1.1/");
    CHECK(calls == 0U);
}

TEST_CASE("Redirect Chain Auditor marks malformed redirect locations without following them") {
    const std::vector<std::string> locations{"",
                                             "relative path",
                                             "javascript:alert(1)",
                                             "https://user:pass@other.example.com/",
                                             "https://other.example.com:8443/",
                                             "https://other.example.com/a\nheader",
                                             "https://other.example.com/"};
    for (const auto& location : locations) {
        DYNAMIC_SECTION("Location is rejected: " << location) {
            const std::vector<std::string> urls{"https://source.example.com/start"};
            std::vector<std::string> requested;
            const auto fetcher = sequence_fetcher({{302, location}}, requested);

            const auto reports =
                value_of(audit_redirect_chains_with_fetcher(urls, fetcher, confirmed_options()));
            REQUIRE(reports.size() == 1U);
            const auto& report = reports.front();
            CHECK(report.stop_reason == RedirectChainStopReason::invalid_redirect);
            CHECK(report.redirect_count == 0U);
            CHECK(report.hops.size() == 1U);
            CHECK_FALSE(report.hops.front().redirect_to.has_value());
            CHECK(requested.size() == 1U);
        }
    }

    const std::vector<std::string> oversized_location{
        "https://other.example.com/" +
        std::string(nudglet::diagnostics::kRedirectChainAuditorMaximumUrlBytes, 'x')};
    std::vector<std::string> requested;
    const auto fetcher = sequence_fetcher({{302, oversized_location.front()}}, requested);
    const auto reports = value_of(audit_redirect_chains_with_fetcher(
        std::vector<std::string>{"https://source.example.com/start"}, fetcher, confirmed_options()));
    CHECK(reports.front().stop_reason == RedirectChainStopReason::invalid_redirect);
    CHECK(requested.size() == 1U);
}

TEST_CASE("Redirect Chain Auditor stops after the configured redirect limit") {
    const std::vector<std::string> urls{"https://limit.example.com/start"};
    auto options = confirmed_options();
    options.maximum_redirects = 1U;
    std::vector<std::string> requested;
    const auto fetcher = sequence_fetcher({{302, "/one"}, {302, "/two"}}, requested);

    const auto reports = value_of(audit_redirect_chains_with_fetcher(urls, fetcher, options));
    REQUIRE(reports.size() == 1U);
    const auto& report = reports.front();
    CHECK(report.stop_reason == RedirectChainStopReason::redirect_limit);
    CHECK(report.redirect_count == 1U);
    CHECK(report.final_url == "https://limit.example.com/one");
    CHECK(report.hops.size() == 2U);
    CHECK(report.hops.back().redirect_to == "https://limit.example.com/two");
    CHECK(requested.size() == 2U);
}

TEST_CASE("Redirect Chain Auditor requires consent before using the fetcher") {
    const std::vector<std::string> urls{"https://consent.example.com/"};
    auto options = confirmed_options();
    options.user_confirmed_network_access = false;
    std::size_t calls = 0U;
    const RedirectHopFetcher fetcher = [&calls](std::string_view,
                                                std::stop_token) -> OperationResult<RedirectHopResponse> {
        ++calls;
        return RedirectHopResponse{200, std::nullopt};
    };

    const auto result = audit_redirect_chains_with_fetcher(urls, fetcher, options);
    CHECK(error_of(result).code == OperationErrorCode::permission_denied);
    CHECK(calls == 0U);

    options.user_confirmed_network_access = true;
    const auto no_fetcher = audit_redirect_chains_with_fetcher(urls, RedirectHopFetcher{}, options);
    CHECK(error_of(no_fetcher).code == OperationErrorCode::invalid_input);
    CHECK(calls == 0U);
}

TEST_CASE("Redirect Chain Auditor observes cancellation before and during one-hop fetching") {
    const std::vector<std::string> urls{"https://cancel.example.com/start"};
    const auto options = confirmed_options();
    std::stop_source pre_cancelled;
    pre_cancelled.request_stop();
    std::size_t calls = 0U;
    const RedirectHopFetcher fetcher = [&calls](std::string_view,
                                                std::stop_token) -> OperationResult<RedirectHopResponse> {
        ++calls;
        return RedirectHopResponse{200, std::nullopt};
    };

    const auto before_result =
        audit_redirect_chains_with_fetcher(urls, fetcher, options, pre_cancelled.get_token());
    CHECK(error_of(before_result).code == OperationErrorCode::cancelled);
    CHECK(calls == 0U);

    std::stop_source cancelled_during_fetch;
    const RedirectHopFetcher cancelling_fetcher =
        [&calls, &cancelled_during_fetch](std::string_view,
                                          std::stop_token token) -> OperationResult<RedirectHopResponse> {
        ++calls;
        CHECK(token.stop_possible());
        cancelled_during_fetch.request_stop();
        return RedirectHopResponse{200, std::nullopt};
    };
    const auto during_result = audit_redirect_chains_with_fetcher(urls, cancelling_fetcher, options,
                                                                  cancelled_during_fetch.get_token());
    CHECK(error_of(during_result).code == OperationErrorCode::cancelled);
    CHECK(calls == 1U);
}

TEST_CASE("Redirect Chain Auditor validates per-target, batch, and policy bounds before fetching") {
    const std::vector<std::string> one_url{"https://bounds.example.com/"};
    std::size_t calls = 0U;
    const RedirectHopFetcher fetcher = [&calls](std::string_view,
                                                std::stop_token) -> OperationResult<RedirectHopResponse> {
        ++calls;
        return RedirectHopResponse{200, std::nullopt};
    };
    auto options = confirmed_options();

    options.maximum_targets = 0U;
    CHECK(error_of(audit_redirect_chains_with_fetcher(one_url, fetcher, options)).code ==
          OperationErrorCode::invalid_input);
    options = confirmed_options();
    options.maximum_targets = nudglet::diagnostics::kRedirectChainAuditorMaximumTargets + 1U;
    CHECK(error_of(audit_redirect_chains_with_fetcher(one_url, fetcher, options)).code ==
          OperationErrorCode::invalid_input);
    options = confirmed_options();
    options.maximum_redirects = nudglet::diagnostics::kRedirectChainAuditorMaximumRedirects + 1U;
    CHECK(error_of(audit_redirect_chains_with_fetcher(one_url, fetcher, options)).code ==
          OperationErrorCode::invalid_input);
    options = confirmed_options();
    options.maximum_duration = std::chrono::milliseconds::zero();
    CHECK(error_of(audit_redirect_chains_with_fetcher(one_url, fetcher, options)).code ==
          OperationErrorCode::invalid_input);
    options = confirmed_options();
    options.maximum_duration =
        nudglet::diagnostics::kRedirectChainAuditorMaximumDuration + std::chrono::milliseconds{1};
    CHECK(error_of(audit_redirect_chains_with_fetcher(one_url, fetcher, options)).code ==
          OperationErrorCode::invalid_input);
    CHECK(calls == 0U);

    options = confirmed_options();
    options.maximum_targets = 1U;
    const std::vector<std::string> too_many{"https://bounds.example.com/one",
                                            "https://bounds.example.com/two"};
    CHECK(error_of(audit_redirect_chains_with_fetcher(too_many, fetcher, options)).code ==
          OperationErrorCode::invalid_input);

    const std::string oversized_url =
        "https://bounds.example.com/" +
        std::string(nudglet::diagnostics::kRedirectChainAuditorMaximumUrlBytes, 'x');
    const std::vector<std::string> oversized_input{oversized_url};
    CHECK(error_of(audit_redirect_chains_with_fetcher(oversized_input, fetcher, confirmed_options())).code ==
          OperationErrorCode::invalid_input);

    const std::string large_valid_url = "https://bounds.example.com/" + std::string(7'970U, 'x');
    const std::vector<std::string> oversized_batch(9U, large_valid_url);
    CHECK(error_of(audit_redirect_chains_with_fetcher(oversized_batch, fetcher, confirmed_options())).code ==
          OperationErrorCode::invalid_input);
    CHECK(calls == 0U);
}

TEST_CASE("Redirect Chain Auditor reports malformed transport responses and network errors") {
    const std::vector<std::string> urls{"https://response.example.com/"};
    const auto options = confirmed_options();
    const RedirectHopFetcher invalid_status = [](std::string_view,
                                                 std::stop_token) -> OperationResult<RedirectHopResponse> {
        return RedirectHopResponse{99, std::nullopt};
    };

    const auto invalid_reports = value_of(audit_redirect_chains_with_fetcher(urls, invalid_status, options));
    REQUIRE(invalid_reports.size() == 1U);
    CHECK(invalid_reports.front().stop_reason == RedirectChainStopReason::network_error);
    CHECK(invalid_reports.front().hops.empty());
    CHECK(invalid_reports.front().final_url.empty());

    const RedirectHopFetcher failed_fetch = [](std::string_view,
                                               std::stop_token) -> OperationResult<RedirectHopResponse> {
        return OperationError{OperationErrorCode::io_error, "Synthetic failure."};
    };
    const auto failed_reports = value_of(audit_redirect_chains_with_fetcher(urls, failed_fetch, options));
    REQUIRE(failed_reports.size() == 1U);
    CHECK(failed_reports.front().stop_reason == RedirectChainStopReason::network_error);
    CHECK(failed_reports.front().hops.empty());

    const RedirectHopFetcher blocked_fetch = [](std::string_view,
                                                std::stop_token) -> OperationResult<RedirectHopResponse> {
        return OperationError{OperationErrorCode::permission_denied, "Synthetic address block."};
    };
    const auto blocked_reports = value_of(audit_redirect_chains_with_fetcher(urls, blocked_fetch, options));
    REQUIRE(blocked_reports.size() == 1U);
    CHECK(blocked_reports.front().stop_reason == RedirectChainStopReason::blocked_address);
    CHECK(blocked_reports.front().rejected_destination == "https://response.example.com/");
}

TEST_CASE("Redirect Chain Auditor preserves typed network failures") {
    using nudglet::diagnostics::RedirectChainNetworkFailure;
    const std::vector<std::string> urls{"https://failure.example.com/"};
    for (const auto failure : {RedirectChainNetworkFailure::dns_resolution,
                               RedirectChainNetworkFailure::timeout,
                               RedirectChainNetworkFailure::tls,
                               RedirectChainNetworkFailure::connection,
                               RedirectChainNetworkFailure::response_limit,
                               RedirectChainNetworkFailure::transport}) {
        DYNAMIC_SECTION("failure type " << nudglet::diagnostics::to_string(failure)) {
            const RedirectHopFetcher fetcher = [failure](std::string_view,
                                                         std::stop_token) -> OperationResult<RedirectHopResponse> {
                return RedirectHopResponse{0, std::nullopt, failure};
            };
            const auto reports = value_of(audit_redirect_chains_with_fetcher(urls, fetcher, confirmed_options()));
            REQUIRE(reports.size() == 1U);
            CHECK(reports.front().stop_reason == RedirectChainStopReason::network_error);
            CHECK(reports.front().network_failure == failure);
        }
    }
}
