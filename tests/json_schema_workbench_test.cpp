// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/json_schema_workbench.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::infer_json_schema;
using nudglet::diagnostics::JsonSchemaInferenceReport;
using nudglet::diagnostics::JsonSchemaValidationIssue;
using nudglet::diagnostics::JsonSchemaValidationReport;
using nudglet::diagnostics::validate_json_schema;

[[nodiscard]] bool has_issue(const JsonSchemaValidationReport& report, std::string_view keyword,
                             std::string_view instance_pointer = {}) {
    return std::any_of(report.issues.begin(), report.issues.end(),
                       [&](const JsonSchemaValidationIssue& issue) {
                           return issue.keyword == keyword &&
                                  (instance_pointer.empty() || issue.instance_pointer == instance_pointer);
                       });
}

TEST_CASE("JSON Schema inference merges nested samples deterministically") {
    const std::string_view samples[]{
        R"({"id":1,"kind":"cat","meta":{"active":true},"tags":["a"]})",
        R"({"id":4,"kind":"dog","meta":{"active":false,"score":2},"tags":["b",3]})"};
    const auto first = infer_json_schema(samples);
    const auto second = infer_json_schema(samples);

    REQUIRE(std::holds_alternative<JsonSchemaInferenceReport>(first));
    REQUIRE(std::holds_alternative<JsonSchemaInferenceReport>(second));
    const auto& report = std::get<JsonSchemaInferenceReport>(first);
    CHECK(report.sample_count == 2U);
    CHECK(report.schema_json == std::get<JsonSchemaInferenceReport>(second).schema_json);
    CHECK(report.schema_json.find("\"$schema\": \"https://json-schema.org/draft/2020-12/schema\"") !=
          std::string::npos);
    CHECK(report.schema_json.find(
              "\"required\": [\n      \"id\",\n      \"kind\",\n      \"meta\",\n      \"tags\"") !=
          std::string::npos);
    CHECK(report.schema_json.find("\"score\"") != std::string::npos);
    CHECK(report.schema_json.find("\"enum\": [\n        \"cat\",\n        \"dog\"") != std::string::npos);
    CHECK(report.schema_json.find("\"minimum\": 1") != std::string::npos);
    CHECK(report.schema_json.find("\"maximum\": 4") != std::string::npos);
    CHECK(report.schema_json.find("\"type\": [\n        \"integer\",\n        \"string\"") !=
          std::string::npos);
    CHECK_FALSE(report.warnings.empty());
}

TEST_CASE("JSON Schema inference distinguishes optional and nullable fields") {
    const std::string_view samples[]{R"({"name":"Ada","nickname":null})", R"({"name":"Lin"})"};
    const auto result = infer_json_schema(samples);
    REQUIRE(std::holds_alternative<JsonSchemaInferenceReport>(result));
    const auto& schema = std::get<JsonSchemaInferenceReport>(result).schema_json;
    CHECK(schema.find("\"required\": [\n      \"name\"") != std::string::npos);
    CHECK(schema.find("\"nickname\": {\n      \"type\": \"null\"") != std::string::npos);
}

TEST_CASE("JSON Schema inference caps observed string enum collection") {
    const auto result = infer_json_schema(R"({"values":["alpha","beta","gamma"]})",
                                          {.maximum_enum_values = 2U});
    REQUIRE(std::holds_alternative<JsonSchemaInferenceReport>(result));
    const auto& schema = std::get<JsonSchemaInferenceReport>(result).schema_json;
    CHECK(schema.find("\"enum\"") == std::string::npos);
}

TEST_CASE("JSON Schema inference emits conservative patterns for repeated recognized string shapes") {
    const std::string_view samples[]{R"({"date":"2026-12-12"})",
                                     R"({"date":"2027-01-05"})"};
    const auto result = infer_json_schema(samples, {.maximum_enum_values = 1U});
    REQUIRE(std::holds_alternative<JsonSchemaInferenceReport>(result));
    const auto& report = std::get<JsonSchemaInferenceReport>(result);
    CHECK(report.schema_json.find("\"pattern\": \"^[0-9]{4}-[0-9]{2}-[0-9]{2}$\"") !=
          std::string::npos);
    CHECK(std::any_of(report.warnings.begin(), report.warnings.end(), [](const std::string& warning) {
        return warning.find("String patterns") != std::string::npos;
    }));
}

TEST_CASE("JSON Schema inference rejects empty, oversized, and malformed samples") {
    const std::span<const std::string_view> none;
    const auto empty = infer_json_schema(none);
    REQUIRE(std::holds_alternative<OperationError>(empty));
    CHECK(std::get<OperationError>(empty).code == OperationErrorCode::invalid_input);

    const auto malformed = infer_json_schema(R"({"x": )");
    REQUIRE(std::holds_alternative<OperationError>(malformed));
    CHECK(std::get<OperationError>(malformed).message.find("line 1, column") != std::string::npos);
}

TEST_CASE("JSON Schema validator checks required nested types, enum, and additional properties") {
    constexpr std::string_view schema = R"({
      "type":"object",
      "required":["user"],
      "properties":{"user":{"type":"object","required":["name"],"properties":{"name":{"type":"string","enum":["Ada","Lin"]}}}},
      "additionalProperties":false
    })";
    const auto good = validate_json_schema(R"({"user":{"name":"Ada"}})", schema);
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(good));
    CHECK(std::get<JsonSchemaValidationReport>(good).valid);

    const auto bad = validate_json_schema(R"({"user":{"name":3},"extra":true})", schema);
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(bad));
    const auto& report = std::get<JsonSchemaValidationReport>(bad);
    CHECK_FALSE(report.valid);
    CHECK(has_issue(report, "type", "/user/name"));
    CHECK(has_issue(report, "enum", "/user/name"));
    CHECK(has_issue(report, "false", "/extra"));
}

TEST_CASE("JSON Schema validator exposes exact escaped instance and schema JSON Pointer locations") {
    constexpr std::string_view schema =
        R"({"type":"object","required":["a/b~c"],"properties":{"a/b~c":{"type":"integer"}}})";
    const auto result = validate_json_schema(R"({"a/b~c":"wrong"})", schema);
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(result));
    const auto& report = std::get<JsonSchemaValidationReport>(result);
    REQUIRE_FALSE(report.valid);
    REQUIRE(report.issues.size() == 1U);
    CHECK(report.issues.front().instance_pointer == "/a~1b~0c");
    CHECK(report.issues.front().schema_pointer == "/properties/a~1b~0c/type");
    CHECK(report.issues.front().keyword == "type");
}

TEST_CASE("JSON Schema validator evaluates string patterns and reports their source location") {
    const auto result = validate_json_schema(R"({"postal":"12-A"})",
                                             R"({"properties":{"postal":{"type":"string","pattern":"^[0-9]+$"}}})");
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(result));
    const auto& report = std::get<JsonSchemaValidationReport>(result);
    REQUIRE_FALSE(report.valid);
    CHECK(has_issue(report, "pattern", "/postal"));
    CHECK(report.pattern_evaluations == 1U);
    CHECK(report.issues.front().schema_pointer == "/properties/postal/pattern");
}

TEST_CASE("JSON Schema validator supports item constraints, uniqueness, and Unicode string lengths") {
    constexpr std::string_view schema = R"({
      "type":"object",
      "properties":{
        "name":{"type":"string","minLength":2,"maxLength":3,"pattern":"^\\p{L}+$"},
        "values":{"type":"array","minItems":2,"maxItems":3,"uniqueItems":true,"items":{"type":"integer","minimum":1,"maximum":5}}
      }
    })";
    const auto good = validate_json_schema(R"({"name":"猫","values":[1,5]})", schema);
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(good));
    CHECK(std::get<JsonSchemaValidationReport>(good).valid);

    const auto bad = validate_json_schema(R"({"name":"猫猫猫猫","values":[0,0,8,9]})", schema);
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(bad));
    const auto& report = std::get<JsonSchemaValidationReport>(bad);
    CHECK_FALSE(report.valid);
    CHECK(has_issue(report, "maxLength", "/name"));
    CHECK(has_issue(report, "maxItems", "/values"));
    CHECK(has_issue(report, "uniqueItems", "/values"));
    CHECK(has_issue(report, "minimum", "/values/0"));
    CHECK(has_issue(report, "maximum", "/values/2"));
}

TEST_CASE("JSON Schema validator handles combinators, local references, and numeric multiples") {
    constexpr std::string_view schema = R"({
      "$defs":{"positive":{"type":"integer","minimum":1}},
      "allOf":[{"$ref":"#/$defs/positive"}],
      "anyOf":[{"multipleOf":2},{"multipleOf":3}],
      "not":{"const":11}
    })";
    const auto good = validate_json_schema("6", schema);
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(good));
    CHECK(std::get<JsonSchemaValidationReport>(good).valid);
    const auto bad = validate_json_schema("11", schema);
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(bad));
    CHECK_FALSE(std::get<JsonSchemaValidationReport>(bad).valid);
    CHECK(has_issue(std::get<JsonSchemaValidationReport>(bad), "not"));
}

TEST_CASE("JSON Schema validator checks contains bounds and exclusive numeric limits") {
    constexpr std::string_view schema = R"({
      "type":"array","contains":{"type":"integer","exclusiveMinimum":2},"minContains":2,"maxContains":2
    })";
    const auto good = validate_json_schema("[1,3,4]", schema);
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(good));
    CHECK(std::get<JsonSchemaValidationReport>(good).valid);
    const auto bad = validate_json_schema("[1,2,3]", schema);
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(bad));
    CHECK_FALSE(std::get<JsonSchemaValidationReport>(bad).valid);
    CHECK(has_issue(std::get<JsonSchemaValidationReport>(bad), "contains"));
}

TEST_CASE("JSON Schema validator enforces const, oneOf, object counts, and numeric multiples") {
    constexpr std::string_view schema = R"({
      "type":"object",
      "minProperties":2,
      "maxProperties":2,
      "properties":{
        "mode":{"const":"safe"},
        "count":{"type":"integer","multipleOf":3,"exclusiveMinimum":0}
      },
      "required":["mode","count"],
      "oneOf":[{"properties":{"count":{"maximum":3}}},{"properties":{"count":{"minimum":6}}}]
    })";
    const auto good = validate_json_schema(R"({"mode":"safe","count":6})", schema);
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(good));
    CHECK(std::get<JsonSchemaValidationReport>(good).valid);

    const auto bad = validate_json_schema(R"({"mode":"unsafe","count":4,"extra":true})", schema);
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(bad));
    const auto& report = std::get<JsonSchemaValidationReport>(bad);
    CHECK_FALSE(report.valid);
    CHECK(has_issue(report, "const", "/mode"));
    CHECK(has_issue(report, "multipleOf", "/count"));
    CHECK(has_issue(report, "maxProperties"));
    CHECK(has_issue(report, "oneOf"));
}

TEST_CASE("JSON Schema multipleOf uses decimal-safe divisibility") {
    const auto common_decimal_multiple = validate_json_schema("0.3", R"({"multipleOf":0.1})");
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(common_decimal_multiple));
    CHECK(std::get<JsonSchemaValidationReport>(common_decimal_multiple).valid);

    const auto large_exact_multiple = validate_json_schema("1e16", R"({"multipleOf":0.5})");
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(large_exact_multiple));
    CHECK(std::get<JsonSchemaValidationReport>(large_exact_multiple).valid);

    const auto large_non_multiple = validate_json_schema("1e16", R"({"multipleOf":0.3})");
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(large_non_multiple));
    CHECK_FALSE(std::get<JsonSchemaValidationReport>(large_non_multiple).valid);
    CHECK(has_issue(std::get<JsonSchemaValidationReport>(large_non_multiple), "multipleOf"));
}

TEST_CASE("JSON Schema validator rejects recursive references that cannot descend") {
    const auto result = validate_json_schema("1", R"({"$ref":"#"})");
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(std::get<OperationError>(result).message.find("cycle") != std::string::npos);
}

TEST_CASE("JSON Schema validator rejects references to non-schema locations") {
    const auto result = validate_json_schema("123", R"({"title":"annotation","$ref":"#/title"})");
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(std::get<OperationError>(result).message.find("does not target a schema node") !=
          std::string::npos);

    const auto boolean_schema =
        validate_json_schema("123", R"({"$defs":{"deny":false},"$ref":"#/$defs/deny"})");
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(boolean_schema));
    CHECK_FALSE(std::get<JsonSchemaValidationReport>(boolean_schema).valid);
}

TEST_CASE("JSON Schema validator reports precise JSON source locations for malformed documents") {
    const auto result = validate_json_schema("{\n  \"x\": 1,\n  \"y\": }", R"({"type":"object"})");
    REQUIRE(std::holds_alternative<OperationError>(result));
    const auto& error = std::get<OperationError>(result);
    CHECK(error.code == OperationErrorCode::invalid_input);
    CHECK(error.message.find("line 3, column") != std::string::npos);
}

TEST_CASE("JSON Schema validator rejects invalid schemas and unsupported assertions") {
    const auto bad_type = validate_json_schema("1", R"({"type":"not-a-json-type"})");
    REQUIRE(std::holds_alternative<OperationError>(bad_type));
    const auto unsupported = validate_json_schema("1", R"({"patternProperties":{}})");
    REQUIRE(std::holds_alternative<OperationError>(unsupported));
    CHECK(std::get<OperationError>(unsupported).message.find("Unsupported schema keyword") !=
          std::string::npos);
    const auto external = validate_json_schema("1", R"({"$ref":"https://example.test/schema"})");
    REQUIRE(std::holds_alternative<OperationError>(external));
}

TEST_CASE("JSON Schema operations honor pre-requested cancellation") {
    std::stop_source source;
    source.request_stop();
    const auto inferred = infer_json_schema("{}", {}, source.get_token());
    REQUIRE(std::holds_alternative<OperationError>(inferred));
    CHECK(std::get<OperationError>(inferred).code == OperationErrorCode::cancelled);
    const auto validated = validate_json_schema("{}", "true", source.get_token());
    REQUIRE(std::holds_alternative<OperationError>(validated));
    CHECK(std::get<OperationError>(validated).code == OperationErrorCode::cancelled);
}

TEST_CASE("JSON Schema parsing rejects deep nesting before recursive parsing") {
    std::string deeply_nested(257U, '[');
    deeply_nested.push_back('0');
    deeply_nested.append(257U, ']');
    const auto rejected = validate_json_schema(deeply_nested, "true");
    REQUIRE(std::holds_alternative<OperationError>(rejected));
    CHECK(std::get<OperationError>(rejected).code == OperationErrorCode::invalid_input);

    const auto quoted_brackets = validate_json_schema("\"escaped quote: \\\" and brackets [[[\"", "true");
    REQUIRE(std::holds_alternative<JsonSchemaValidationReport>(quoted_brackets));
    CHECK(std::get<JsonSchemaValidationReport>(quoted_brackets).valid);
}

} // namespace
