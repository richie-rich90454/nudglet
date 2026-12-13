// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/domain_homograph_inspector_workflow.h"

#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

using nudglet::desktop::DomainHomographInspectorWorkflow;
using nudglet::diagnostics::DomainHomographReport;
using nudglet::diagnostics::inspect_domain_homograph;

} // namespace

TEST_CASE("Domain homograph workspace reviews Unicode and reference domains locally") {
    std::size_t invocations = 0U;
    std::string received_domain;
    std::optional<std::string> received_reference;
    DomainHomographInspectorWorkflow workflow(
        [&](std::string_view input, const nudglet::diagnostics::DomainHomographOptions& options) {
            ++invocations;
            received_domain.assign(input);
            received_reference = options.comparison_domain;
            return inspect_domain_homograph(input, options);
        });

    const auto& state = workflow.inspect("pаypal.example", std::string("paypal.example"));
    REQUIRE(state.report.has_value());
    CHECK(invocations == 1U);
    CHECK(received_domain == "pаypal.example");
    REQUIRE(received_reference.has_value());
    CHECK(*received_reference == "paypal.example");
    CHECK(state.report->unicode_domain == "pаypal.example");
    CHECK(state.report->ascii_domain.compare(0U, 4U, "xn--") == 0);
    REQUIRE(state.report->comparison.has_value());
    CHECK(state.report->comparison->skeletons_match);
    CHECK(state.message.find("not an ownership or threat verdict") != std::string::npos);
}

TEST_CASE("Domain homograph workspace discloses local-only heuristic review") {
    CHECK(DomainHomographInspectorWorkflow::privacy_disclosure().find("locally") != std::string_view::npos);
    CHECK(DomainHomographInspectorWorkflow::privacy_disclosure().find("no network") != std::string_view::npos);
    CHECK(DomainHomographInspectorWorkflow::privacy_disclosure().find("reputation lookup") != std::string_view::npos);
    CHECK(DomainHomographInspectorWorkflow::privacy_disclosure().find("does not read or write files") != std::string_view::npos);
    CHECK(DomainHomographInspectorWorkflow::interpretation_disclosure().find("maliciousness") != std::string_view::npos);
    CHECK(DomainHomographInspectorWorkflow::interpretation_disclosure().find("browser appearance") != std::string_view::npos);
}

TEST_CASE("Domain homograph workspace clears a prior report after input rejection") {
    DomainHomographInspectorWorkflow workflow;
    REQUIRE(workflow.inspect("bücher.example").report.has_value());

    const auto& invalid = workflow.inspect("https://example.com/path");
    CHECK_FALSE(invalid.report.has_value());
    CHECK(invalid.message.find("bare domain") != std::string::npos);

    workflow.clear();
    CHECK_FALSE(workflow.state().report.has_value());
    CHECK(workflow.state().message.empty());
}

TEST_CASE("Domain homograph workspace hides unexpected analyzer exception details") {
    DomainHomographInspectorWorkflow workflow(
        [](std::string_view, const nudglet::diagnostics::DomainHomographOptions&) ->
            nudglet::OperationResult<DomainHomographReport> {
            throw std::runtime_error("local implementation detail");
        });

    const auto& failed = workflow.inspect("example.com");
    CHECK_FALSE(failed.report.has_value());
    CHECK(failed.message == "The local domain review could not be completed.");
    CHECK(failed.message.find("local implementation detail") == std::string::npos);
}

TEST_CASE("Domain homograph workspace safely displays Unicode formatting and control characters") {
    const std::string input = "pay\xE2\x80\xAEpal\xE2\x80\x8B@example.com\n";
    const auto displayed = nudglet::desktop::safe_domain_review_display(input);
    CHECK(displayed == "pay\\u202Epal\\u200B\\x40example.com ");
}

TEST_CASE("Domain homograph workspace does not retain file or network output state") {
    DomainHomographInspectorWorkflow workflow;
    const auto& state = workflow.inspect("bücher.example");
    REQUIRE(state.report.has_value());
    CHECK(state.report->input_domain == "bücher.example");
    CHECK_FALSE(state.message.find("http://") != std::string::npos);
    CHECK_FALSE(state.message.find("https://") != std::string::npos);
    // The workflow stores only an in-memory report and status. Cancellation and file publication
    // are inapplicable because the accepted input is bounded and analysis is synchronous.
}
