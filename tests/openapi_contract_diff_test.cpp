// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/openapi_contract_diff.h"

#include <catch2/catch_test_macros.hpp>

#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::diff_openapi_contracts;
using nudglet::diagnostics::OpenApiChangeKind;
using nudglet::diagnostics::OpenApiChangeSeverity;
using nudglet::diagnostics::OpenApiContractDiffReport;

OpenApiContractDiffReport report_of(const OperationResult<OpenApiContractDiffReport>& result) {
    REQUIRE(std::holds_alternative<OpenApiContractDiffReport>(result));
    return std::get<OpenApiContractDiffReport>(result);
}

OperationError error_of(const OperationResult<OpenApiContractDiffReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

bool has_change(const OpenApiContractDiffReport& report, OpenApiChangeKind kind,
                OpenApiChangeSeverity severity) {
    for (const auto& change : report.changes) {
        if (change.kind == kind && change.severity == severity) {
            return true;
        }
    }
    return false;
}

TEST_CASE("OpenAPI Contract Diff classifies endpoint changes without echoing source values") {
    const std::string previous = R"({
      "openapi":"3.0.3","info":{"title":"Private service","version":"1"},
      "paths":{"/v1/items":{"get":{"responses":{"200":{"description":"ok"}}}}}
    })";
    const std::string current = R"({
      "openapi":"3.1.0","info":{"title":"Private service","version":"2"},
      "paths":{"/v1/items":{"get":{"responses":{"200":{"description":"ok"}}}},
               "/v1/new":{"post":{"responses":{"201":{"description":"created"}}}}}
    })";

    const auto report = report_of(diff_openapi_contracts(previous, current));
    CHECK(report.previous_endpoint_count == 1U);
    CHECK(report.current_endpoint_count == 2U);
    CHECK(report.previous_format == "json");
    CHECK(report.previous_version == "1");
    CHECK(has_change(report, OpenApiChangeKind::endpoint_added, OpenApiChangeSeverity::non_breaking));
    CHECK(has_change(report, OpenApiChangeKind::specification_version_changed,
                     OpenApiChangeSeverity::informational));
    CHECK(report.breaking_change_count == 0U);
    for (const auto& change : report.changes) {
        CHECK(change.message.find("Private service") == std::string::npos);
    }
}

TEST_CASE("OpenAPI Contract Diff reports removed operations and changed response schemas") {
    const std::string previous = R"({"openapi":"3.0.0","info":{"title":"API","version":"1"},"paths":{
      "/items":{"get":{"responses":{"200":{"description":"ok","content":{"application/json":{"schema":{"type":"object","properties":{"id":{"type":"string"}}}}}}}}},
      "/old":{"delete":{"responses":{"204":{"description":"gone"}}}}}})";
    const std::string current = R"({"openapi":"3.0.0","info":{"title":"API","version":"2"},"paths":{
      "/items":{"get":{"responses":{"200":{"description":"ok","content":{"application/json":{"schema":{"type":"array"}}}}}}}}})";

    const auto report = report_of(diff_openapi_contracts(previous, current));
    CHECK(has_change(report, OpenApiChangeKind::endpoint_removed, OpenApiChangeSeverity::breaking));
    CHECK(has_change(report, OpenApiChangeKind::response_type_changed, OpenApiChangeSeverity::breaking));
    CHECK(report.breaking_change_count >= 2U);
}

TEST_CASE("OpenAPI Contract Diff detects required request fields, parameters, auth, and deprecation") {
    const std::string previous =
        R"({"openapi":"3.0.2","info":{"title":"API","version":"1"},"security":[],"paths":{
      "/users":{"post":{"parameters":[{"name":"x-client","in":"header","required":false,"schema":{"type":"string"}}],
      "requestBody":{"content":{"application/json":{"schema":{"type":"object","properties":{"name":{"type":"string"}},"required":["name"]}}}},
      "responses":{"200":{"description":"ok"}}}}}})";
    const std::string current =
        R"({"openapi":"3.0.2","info":{"title":"API","version":"1"},"security":[{"apiKey":[]}],"paths":{
      "/users":{"post":{"deprecated":true,"parameters":[{"name":"x-client","in":"header","required":true,"schema":{"type":"string"}}],
      "requestBody":{"content":{"application/json":{"schema":{"type":"object","properties":{"name":{"type":"string"},"role":{"type":"string"}},"required":["name","role"]}}}},
      "responses":{"200":{"description":"ok"}}}}}})";

    const auto report = report_of(diff_openapi_contracts(previous, current));
    CHECK(has_change(report, OpenApiChangeKind::new_required_field, OpenApiChangeSeverity::breaking));
    CHECK(has_change(report, OpenApiChangeKind::parameter_changed, OpenApiChangeSeverity::breaking));
    CHECK(has_change(report, OpenApiChangeKind::authentication_changed, OpenApiChangeSeverity::breaking));
    CHECK(has_change(report, OpenApiChangeKind::operation_deprecated, OpenApiChangeSeverity::informational));
}

TEST_CASE("OpenAPI Contract Diff detects changes to referenced authentication schemes") {
    const std::string previous = R"({
      "openapi":"3.0.0","info":{"title":"API","version":"1"},
      "components":{"securitySchemes":{"apiKey":{"type":"apiKey","in":"header","name":"X-Key"}}},
      "paths":{"/items":{"get":{"security":[{"apiKey":[]}],"responses":{"200":{"description":"ok"}}}}}
    })";
    const std::string current = R"({
      "openapi":"3.0.0","info":{"title":"API","version":"1"},
      "components":{"securitySchemes":{"apiKey":{"type":"apiKey","in":"header","name":"X-Token"}}},
      "paths":{"/items":{"get":{"security":[{"apiKey":[]}],"responses":{"200":{"description":"ok"}}}}}
    })";

    const auto report = report_of(diff_openapi_contracts(previous, current));
    CHECK(has_change(report, OpenApiChangeKind::authentication_changed, OpenApiChangeSeverity::breaking));
}

TEST_CASE("OpenAPI Contract Diff ignores authentication scheme description changes") {
    const std::string previous = R"({
      "openapi":"3.0.0","info":{"title":"API","version":"1"},
      "components":{"securitySchemes":{"apiKey":{"type":"apiKey","in":"header","name":"X-Key","description":"Old docs"}}},
      "paths":{"/items":{"get":{"security":[{"apiKey":[]}],"responses":{"200":{"description":"ok"}}}}}
    })";
    const std::string current = R"({
      "openapi":"3.0.0","info":{"title":"API","version":"1"},
      "components":{"securitySchemes":{"apiKey":{"type":"apiKey","in":"header","name":"X-Key","description":"Updated docs"}}},
      "paths":{"/items":{"get":{"security":[{"apiKey":[]}],"responses":{"200":{"description":"ok"}}}}}
    })";

    const auto report = report_of(diff_openapi_contracts(previous, current));
    CHECK_FALSE(
        has_change(report, OpenApiChangeKind::authentication_changed, OpenApiChangeSeverity::breaking));
}

TEST_CASE("OpenAPI Contract Diff ignores ordering of equivalent authentication requirements") {
    const std::string previous = R"({
      "openapi":"3.0.0","info":{"title":"API","version":"1"},
      "components":{"securitySchemes":{"oauth":{"type":"oauth2","flows":{"implicit":{"authorizationUrl":"https://example.invalid/auth","scopes":{"read":"read","write":"write"}}}},"apiKey":{"type":"apiKey","in":"header","name":"X-Key"}}},
      "paths":{"/items":{"get":{"security":[{"oauth":["read","write"]},{"apiKey":[]}],"responses":{"200":{"description":"ok"}}}}}
    })";
    const std::string current = R"({
      "openapi":"3.0.0","info":{"title":"API","version":"1"},
      "components":{"securitySchemes":{"oauth":{"type":"oauth2","flows":{"implicit":{"authorizationUrl":"https://example.invalid/auth","scopes":{"read":"read","write":"write"}}}},"apiKey":{"type":"apiKey","in":"header","name":"X-Key"}}},
      "paths":{"/items":{"get":{"security":[{"apiKey":[]},{"oauth":["write","read"]}],"responses":{"200":{"description":"ok"}}}}}
    })";

    const auto report = report_of(diff_openapi_contracts(previous, current));
    CHECK_FALSE(
        has_change(report, OpenApiChangeKind::authentication_changed, OpenApiChangeSeverity::breaking));
}

TEST_CASE("OpenAPI Contract Diff detects a newly required field when the old schema has no properties") {
    const std::string previous = R"({
      "openapi":"3.0.0","info":{"title":"API","version":"1"},"paths":{
        "/items":{"post":{"requestBody":{"content":{"application/json":{"schema":{"type":"object"}}}},
        "responses":{"200":{"description":"ok"}}}}
      }
    })";
    const std::string current = R"({
      "openapi":"3.0.0","info":{"title":"API","version":"1"},"paths":{
        "/items":{"post":{"requestBody":{"content":{"application/json":{"schema":{"type":"object",
          "properties":{"id":{"type":"string"}},"required":["id"]}}}},
        "responses":{"200":{"description":"ok"}}}}
      }
    })";

    const auto report = report_of(diff_openapi_contracts(previous, current));
    CHECK(has_change(report, OpenApiChangeKind::new_required_field, OpenApiChangeSeverity::breaking));
}

TEST_CASE("OpenAPI Contract Diff detects numeric and boolean enum narrowing") {
    const std::string previous = R"({
      "openapi":"3.0.0","info":{"title":"API","version":"1"},"paths":{
        "/items":{"post":{"requestBody":{"content":{"application/json":{"schema":{"enum":[1,2]}}}},
        "responses":{"200":{"description":"ok","content":{"application/json":{"schema":{"enum":[true,false]}}}}}}}
      }
    })";
    const std::string current = R"({
      "openapi":"3.0.0","info":{"title":"API","version":"1"},"paths":{
        "/items":{"post":{"requestBody":{"content":{"application/json":{"schema":{"enum":[1]}}}},
        "responses":{"200":{"description":"ok","content":{"application/json":{"schema":{"enum":[true]}}}}}}}
      }
    })";

    const auto report = report_of(diff_openapi_contracts(previous, current));
    CHECK(report.breaking_change_count == 2U);
}

TEST_CASE("OpenAPI Contract Diff classifies removal of a required request body as breaking") {
    const std::string previous = R"({
      "openapi":"3.0.0","info":{"title":"API","version":"1"},"paths":{
        "/items":{"post":{"requestBody":{"required":true,
          "content":{"application/json":{"schema":{"type":"object"}}}},
        "responses":{"200":{"description":"ok"}}}}
      }
    })";
    const std::string current = R"({
      "openapi":"3.0.0","info":{"title":"API","version":"1"},"paths":{
        "/items":{"post":{"responses":{"200":{"description":"ok"}}}}
      }
    })";

    const auto report = report_of(diff_openapi_contracts(previous, current));
    CHECK(has_change(report, OpenApiChangeKind::breaking_schema_change, OpenApiChangeSeverity::breaking));
}

TEST_CASE("OpenAPI Contract Diff merges path-level and operation-level parameters") {
    const std::string previous = R"({"openapi":"3.0.0","info":{"title":"API","version":"1"},"paths":{
      "/items":{"parameters":[{"name":"tenant","in":"header","required":false}],
      "get":{"responses":{"200":{"description":"ok"}}}}}})";
    const std::string current = R"({"openapi":"3.0.0","info":{"title":"API","version":"1"},"paths":{
      "/items":{"parameters":[{"name":"tenant","in":"header","required":true}],
      "get":{"responses":{"200":{"description":"ok"}}}}}})";

    const auto report = report_of(diff_openapi_contracts(previous, current));
    CHECK(has_change(report, OpenApiChangeKind::parameter_changed, OpenApiChangeSeverity::breaking));
}

TEST_CASE("OpenAPI Contract Diff parses YAML, rejects non OpenAPI schemas, and checks cancellation") {
    const auto yaml = diff_openapi_contracts(
        "openapi: '3.0.0'\ninfo:\n  title: API\n  version: '1'\npaths:\n  /a:\n    get:\n      responses:\n  "
        "      '200':\n          description: ok\n",
        R"({"openapi":"3.0.0","info":{"title":"API","version":"2"},"paths":{"/a":{"get":{"responses":{"200":{"description":"ok"}}},"post":{"responses":{"201":{"description":"ok"}}}}}})");
    const auto report = report_of(yaml);
    CHECK(report.previous_format == "yaml");
    CHECK(report.current_format == "json");
    CHECK(has_change(report, OpenApiChangeKind::endpoint_added, OpenApiChangeSeverity::non_breaking));

    const auto unsupported =
        diff_openapi_contracts(R"({"swagger":"2.0","info":{"title":"API","version":"1"},"paths":{}})",
                               R"({"openapi":"3.0.0","info":{"title":"API","version":"1"},"paths":{}})");
    REQUIRE(std::holds_alternative<OperationError>(unsupported));
    CHECK(error_of(unsupported).code == OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = diff_openapi_contracts(
        R"({"openapi":"3.0.0","info":{"title":"API","version":"1"},"paths":{}})",
        R"({"openapi":"3.0.0","info":{"title":"API","version":"1"},"paths":{}})", cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    CHECK(error_of(cancelled).code == OperationErrorCode::cancelled);
}

} // namespace
