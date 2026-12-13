// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/broken_link_checker_workspace.h"

#include <catch2/catch_test_macros.hpp>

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
using nudglet::diagnostics::BrokenLinkCheckerInput;
using nudglet::diagnostics::BrokenLinkCheckerOptions;
using nudglet::diagnostics::BrokenLinkCheckerReport;
using nudglet::diagnostics::BrokenLinkFinding;
using nudglet::diagnostics::BrokenLinkSourceKind;
using nudglet::diagnostics::BrokenLinkStatus;
using nudglet::desktop::BrokenLinkCheckerWorkspaceReview;
using nudglet::desktop::BrokenLinkCheckerWorkspaceScanner;
using nudglet::desktop::BrokenLinkCheckerWorkspaceSession;

template <typename T> T value_of(const OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<T>(result));
    return std::get<T>(result);
}

template <typename T> OperationError error_of(const OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

[[nodiscard]] BrokenLinkCheckerReport offline_report(std::string target) {
    BrokenLinkCheckerReport report;
    report.files_scanned = 1U;
    report.links_found = 2U;
    report.findings.push_back(BrokenLinkFinding{
        .source_kind = BrokenLinkSourceKind::markdown,
        .source_path = "C:/private/project/docs/index.md",
        .line = 4U,
        .target = "images/missing.png",
        .status = BrokenLinkStatus::missing_local_target,
        .explanation = "The local target does not exist.",
    });
    report.findings.push_back(BrokenLinkFinding{
        .source_kind = BrokenLinkSourceKind::markdown,
        .source_path = "C:/private/project/docs/index.md",
        .line = 7U,
        .target = std::move(target),
        .status = BrokenLinkStatus::network_not_authorized,
        .explanation = "Public network access was not confirmed.",
    });
    return report;
}

} // namespace

TEST_CASE("Broken Link Checker desktop session reviews offline before one-shot network consent") {
    const std::string target = "https://alice:password@example.test/private?q=secret#section";
    std::vector<bool> network_options;
    std::vector<BrokenLinkCheckerInput> scanned_inputs;
    const BrokenLinkCheckerWorkspaceScanner scanner =
        [&network_options, &scanned_inputs, target](const BrokenLinkCheckerInput& input,
                                                   const BrokenLinkCheckerOptions& options,
                                                   std::stop_token) -> OperationResult<BrokenLinkCheckerReport> {
        network_options.push_back(options.user_confirmed_network_access);
        scanned_inputs.push_back(input);
        if (!options.user_confirmed_network_access) {
            return offline_report(target);
        }
        auto report = offline_report(target);
        report.unique_remote_urls_checked = 1U;
        report.findings.back().status = BrokenLinkStatus::valid;
        report.findings.back().http_status = 200;
        return report;
    };

    BrokenLinkCheckerWorkspaceSession session(scanner);
    BrokenLinkCheckerInput input;
    input.selected_paths.emplace_back("C:/private/project/docs");
    input.supplied_urls.push_back(target);

    const auto offline_result = session.inspect_offline(input);
    const auto offline = value_of(offline_result);
    REQUIRE(network_options.size() == 1U);
    CHECK_FALSE(network_options.front());
    CHECK(offline.report.findings.front().status == BrokenLinkStatus::missing_local_target);
    CHECK(offline.report.findings.back().status == BrokenLinkStatus::network_not_authorized);
    CHECK(offline.network_authorization_pending);
    CHECK_FALSE(offline.network_authorization_used);
    CHECK(session.authorization_pending());
    REQUIRE(offline.disclosure.unique_target_count == 1U);
    REQUIRE(offline.disclosure.public_targets.size() == 1U);
    CHECK(offline.disclosure.complete);
    CHECK(offline.disclosure.public_targets.front() ==
          "https://[REDACTED]\\x40example.test/private?q=[REDACTED]#[FRAGMENT OMITTED]");

    const auto summary = nudglet::desktop::format_broken_link_checker_workspace_summary(offline);
    CHECK(summary.find("offline review") != std::string::npos);
    CHECK(summary.find("Query values may be sent") != std::string::npos);
    CHECK(summary.find("redirects may reach additional public hosts") != std::string::npos);
    CHECK(summary.find("example.test/private?q=[REDACTED]") != std::string::npos);
    CHECK(summary.find("password") == std::string::npos);
    CHECK(summary.find("secret") == std::string::npos);

    const auto authorized_result = session.authorize_disclosed_targets();
    const auto authorized = value_of(authorized_result);
    REQUIRE(network_options.size() == 2U);
    CHECK(network_options.back());
    REQUIRE(scanned_inputs.size() == 2U);
    CHECK(scanned_inputs.back().selected_paths == input.selected_paths);
    CHECK(scanned_inputs.back().supplied_urls == input.supplied_urls);
    CHECK(authorized.report.unique_remote_urls_checked == 1U);
    CHECK(authorized.report.findings.back().status == BrokenLinkStatus::valid);
    CHECK_FALSE(authorized.network_authorization_pending);
    CHECK(authorized.network_authorization_used);
    CHECK_FALSE(session.authorization_pending());

    const auto repeated_authorization = session.authorize_disclosed_targets();
    CHECK(error_of(repeated_authorization).code == OperationErrorCode::invalid_input);
    CHECK(network_options.size() == 2U);
}

TEST_CASE("Broken Link Checker desktop session invalidates consent when inputs or coverage change") {
    std::size_t calls = 0U;
    const BrokenLinkCheckerWorkspaceScanner scanner =
        [&calls](const BrokenLinkCheckerInput&, const BrokenLinkCheckerOptions&,
                 std::stop_token) -> OperationResult<BrokenLinkCheckerReport> {
        ++calls;
        auto report = offline_report("https://docs.example.test/guide");
        report.links_truncated = true;
        return report;
    };

    BrokenLinkCheckerWorkspaceSession session(scanner);
    const auto result = session.inspect_offline(BrokenLinkCheckerInput{});
    const auto review = value_of(result);
    CHECK(calls == 1U);
    CHECK_FALSE(review.disclosure.complete);
    CHECK_FALSE(review.network_authorization_pending);
    CHECK_FALSE(session.authorization_pending());
    CHECK(nudglet::desktop::format_broken_link_checker_workspace_summary(review).find(
              "network checking is disabled") != std::string::npos);

    const BrokenLinkCheckerWorkspaceScanner complete_scanner =
        [](const BrokenLinkCheckerInput&, const BrokenLinkCheckerOptions&,
           std::stop_token) -> OperationResult<BrokenLinkCheckerReport> {
        return offline_report("https://docs.example.test/guide");
    };
    BrokenLinkCheckerWorkspaceSession invalidated(complete_scanner);
    REQUIRE(value_of(invalidated.inspect_offline(BrokenLinkCheckerInput{})).network_authorization_pending);
    invalidated.invalidate();
    CHECK_FALSE(invalidated.authorization_pending());
    CHECK(error_of(invalidated.authorize_disclosed_targets()).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Broken Link Checker desktop session discards cancelled and failed partial results") {
    std::size_t calls = 0U;
    const BrokenLinkCheckerWorkspaceScanner scanner =
        [&calls](const BrokenLinkCheckerInput&, const BrokenLinkCheckerOptions& options,
                 std::stop_token cancellation) -> OperationResult<BrokenLinkCheckerReport> {
        ++calls;
        if (options.user_confirmed_network_access) {
            return OperationError{OperationErrorCode::internal_error,
                                  "C:/private/project/index.md https://user:secret@example.test/?token=hidden"};
        }
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "private source details"};
        }
        return offline_report("https://docs.example.test/guide");
    };

    BrokenLinkCheckerWorkspaceSession cancelled_session(scanner);
    std::stop_source stopped;
    stopped.request_stop();
    const auto cancelled = error_of(cancelled_session.inspect_offline(BrokenLinkCheckerInput{}, stopped.get_token()));
    CHECK(cancelled.code == OperationErrorCode::cancelled);
    CHECK_FALSE(cancelled_session.authorization_pending());
    const auto cancelled_message = nudglet::desktop::broken_link_checker_workspace_error(cancelled);
    CHECK(cancelled_message.find("private source") == std::string::npos);
    CHECK(cancelled_message.find("partial results") != std::string::npos);

    BrokenLinkCheckerWorkspaceSession failed_authorization(scanner);
    REQUIRE(value_of(failed_authorization.inspect_offline(BrokenLinkCheckerInput{})).network_authorization_pending);
    const auto failure = error_of(failed_authorization.authorize_disclosed_targets());
    CHECK(failure.code == OperationErrorCode::internal_error);
    CHECK_FALSE(failed_authorization.authorization_pending());
    const auto failure_message = nudglet::desktop::broken_link_checker_workspace_error(failure);
    CHECK(failure_message.find("C:/private") == std::string::npos);
    CHECK(failure_message.find("secret") == std::string::npos);
    CHECK(failure_message.find("token=hidden") == std::string::npos);
    CHECK(calls == 3U);
}

TEST_CASE("Broken Link Checker desktop result formatting hides paths, credentials, query values, and controls") {
    BrokenLinkFinding finding{
        .source_kind = BrokenLinkSourceKind::markdown,
        .source_path = "C:/private/customer-project/docs/\xE2\x80\xAEindex.md",
        .line = 12U,
        .target = "https://alice:password@example.test/path?token=secret#private-fragment",
        .status = BrokenLinkStatus::redirected,
        .final_url = "https://example.test/final?session=hidden",
        .http_status = 200,
        .redirect_count = 1U,
        .explanation = "The redirect completed.",
    };

    const auto line = nudglet::desktop::format_broken_link_finding_line(finding);
    const auto detail = nudglet::desktop::format_broken_link_finding_detail(finding);
    for (const auto* output : {&line, &detail}) {
        CHECK(output->find("customer-project") == std::string::npos);
        CHECK(output->find("password") == std::string::npos);
        CHECK(output->find("secret") == std::string::npos);
        CHECK(output->find("private-fragment") == std::string::npos);
        CHECK(output->find("hidden") == std::string::npos);
        CHECK(output->find("\\u202E") != std::string::npos);
    }
    CHECK(line.find("index.md") != std::string::npos);
    CHECK(detail.find("Source: ") != std::string::npos);
    CHECK(detail.find("Final URL: https://example.test/final?session=[REDACTED]") != std::string::npos);
}

