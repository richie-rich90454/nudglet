// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/url_query_inspector.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::diagnostics::UrlQueryEdit;
using nudglet::diagnostics::UrlQueryEditAction;
using nudglet::diagnostics::UrlQueryInspectionRequest;
using nudglet::diagnostics::UrlQueryInspectorOptions;
using nudglet::diagnostics::UrlQueryReport;
using nudglet::diagnostics::inspect_url_query;

UrlQueryReport inspect(std::string_view url,
                       std::optional<std::string_view> compare = std::nullopt,
                       const std::vector<UrlQueryEdit>& edits = {},
                       UrlQueryInspectorOptions options = {}) {
    const auto result = inspect_url_query(UrlQueryInspectionRequest{url, compare, edits}, options);
    REQUIRE(std::holds_alternative<UrlQueryReport>(result));
    return std::get<UrlQueryReport>(result);
}

} // namespace

TEST_CASE("URL query inspection redacts sensitive values and identifies structural issues",
          "[url-query-inspector]") {
    const auto report = inspect("https://example.org/search?token=hidden&email=person%40example.org&x=one&x=two&flag");

    REQUIRE(report.parameter_count == 5U);
    REQUIRE(report.duplicate_parameter_count == 1U);
    REQUIRE(report.missing_value_count == 1U);
    REQUIRE(report.sensitive_value_count == 2U);
    REQUIRE(report.normalized_url.find("token=REDACTED") != std::string::npos);
    REQUIRE(report.normalized_url.find("person%40example.org") == std::string::npos);
    REQUIRE(report.parameters.at(0U).value_redacted);
    REQUIRE_FALSE(report.parameters.at(0U).value.has_value());
    REQUIRE(report.parameters.at(3U).duplicate_of_position == 3U);
    REQUIRE_FALSE(report.parameters.at(4U).has_equals);
    REQUIRE(report.missing_value_positions == std::vector<std::size_t>{5U});
}

TEST_CASE("URL query comparisons report multiplicity and edits preserve order",
          "[url-query-inspector]") {
    const std::vector<UrlQueryEdit> edits{
        UrlQueryEdit{UrlQueryEditAction::set, "q", "new value"},
        UrlQueryEdit{UrlQueryEditAction::append, "tag", "two"},
        UrlQueryEdit{UrlQueryEditAction::remove, "token", ""},
    };
    const auto report = inspect("https://example.org/?q=old&token=hidden&tag=one&mode=dark",
                                "https://example.org/?q=other&tag=one&tag=two&extra=yes&mode=dark", edits);

    REQUIRE(report.comparison.has_value());
    REQUIRE(report.comparison->changed_count == 2U);
    REQUIRE(report.comparison->removed_count == 1U);
    REQUIRE(report.comparison->added_count == 1U);
    REQUIRE(report.comparison->unchanged_count == 1U);
    REQUIRE(report.edited_url.has_value());
    REQUIRE(report.edited_url->find("q=new+value") != std::string::npos);
    REQUIRE(report.edited_url->find("tag=one&tag=two") != std::string::npos);
    REQUIRE(report.edited_url->find("token") == std::string::npos);
}

TEST_CASE("URL query inspector supports plus-literal and explicit sensitive disclosure",
          "[url-query-inspector]") {
    UrlQueryInspectorOptions options;
    options.plus_as_space = false;
    options.reveal_sensitive_values = true;
    const auto report = inspect("https://example.org/?token=a+b", std::nullopt, {}, options);

    REQUIRE(report.sensitive_values_revealed);
    REQUIRE(report.normalized_url.find("token=a%2Bb") != std::string::npos);
    REQUIRE(report.parameters.at(0U).value == "a+b");
}

TEST_CASE("URL query inspector rejects malformed URLs and over-limit edit batches",
          "[url-query-inspector]") {
    const auto invalid_url = inspect_url_query(UrlQueryInspectionRequest{"file:///private", std::nullopt, {}});
    REQUIRE(std::holds_alternative<OperationError>(invalid_url));

    std::vector<UrlQueryEdit> edits(257U, UrlQueryEdit{UrlQueryEditAction::append, "x", "y"});
    const auto excessive = inspect_url_query(UrlQueryInspectionRequest{"https://example.org/", std::nullopt, edits});
    REQUIRE(std::holds_alternative<OperationError>(excessive));
}
