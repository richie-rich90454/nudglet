// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/structured_data_workbench.h"

#include <catch2/catch_test_macros.hpp>

#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::inspect_structured_data;
using nudglet::diagnostics::StructuredDataFormat;
using nudglet::diagnostics::StructuredDataWorkbenchReport;

StructuredDataWorkbenchReport report_of(const OperationResult<StructuredDataWorkbenchReport>& result) {
    REQUIRE(std::holds_alternative<StructuredDataWorkbenchReport>(result));
    return std::get<StructuredDataWorkbenchReport>(result);
}

OperationError error_of(const OperationResult<StructuredDataWorkbenchReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

TEST_CASE("Structured data formats produce deterministic canonical previews") {
    SECTION("JSON uses stable indented output and preserves the input") {
        const std::string source = "{\"z\":1,\"a\":[true,\"x\"]}";
        const auto first = inspect_structured_data(source, StructuredDataFormat::json);
        const auto second = inspect_structured_data(source, StructuredDataFormat::json);
        const auto& first_report = report_of(first);
        const auto& second_report = report_of(second);
        REQUIRE(first_report.valid);
        CHECK(first_report.canonical_text == "{\n  \"a\": [\n    true,\n    \"x\"\n  ],\n  \"z\": 1\n}\n");
        CHECK(first_report.canonical_text == second_report.canonical_text);
        CHECK(first_report.input_bytes == source.size());
        CHECK(first_report.canonical_bytes == first_report.canonical_text.size());
        CHECK(source == "{\"z\":1,\"a\":[true,\"x\"]}");
    }

    SECTION("YAML emits a stable block-style preview") {
        const std::string source = "name: nudglet\nitems: [one, two]\n";
        const auto first = inspect_structured_data(source, StructuredDataFormat::yaml);
        const auto second = inspect_structured_data(source, StructuredDataFormat::yaml);
        const auto& first_report = report_of(first);
        const auto& second_report = report_of(second);
        REQUIRE(first_report.valid);
        CHECK_FALSE(first_report.canonical_text.empty());
        CHECK(first_report.canonical_text == second_report.canonical_text);
        CHECK(first_report.canonical_text.find("items:") != std::string::npos);

        const auto reordered = inspect_structured_data("b: 2\na: 1\n", StructuredDataFormat::yaml);
        const auto sorted = inspect_structured_data("a: 1\nb: 2\n", StructuredDataFormat::yaml);
        CHECK(report_of(reordered).canonical_text == report_of(sorted).canonical_text);

        const auto flow =
            inspect_structured_data("{name: nudglet, items: [one, two]}\n", StructuredDataFormat::yaml);
        CHECK(first_report.canonical_text == report_of(flow).canonical_text);
    }

    SECTION("Repeated scalar aliases are stopped by the expanded-output budget") {
        const std::string scalar(32U << 10U, 'x');
        std::string source = "payload: &payload \"" + scalar + "\"\nitems:\n";
        for (std::size_t index = 0U; index < 400U; ++index) {
            source += "  - *payload\n";
        }
        const auto result = inspect_structured_data(source, StructuredDataFormat::yaml);
        REQUIRE(std::holds_alternative<OperationError>(result));
        CHECK(std::get<OperationError>(result).code == OperationErrorCode::invalid_input);
        CHECK(std::get<OperationError>(result).message.find("output limit") != std::string::npos);
    }

    SECTION("TOML normalizes whitespace without changing values") {
        const auto source = "z=2\na = 'one'\n";
        const auto result = inspect_structured_data(source, StructuredDataFormat::toml);
        const auto repeated = inspect_structured_data(source, StructuredDataFormat::toml);
        const auto& report = report_of(result);
        REQUIRE(report.valid);
        CHECK(report.canonical_text.find("a = ") != std::string::npos);
        CHECK(report.canonical_text.find("z = 2") != std::string::npos);
        CHECK(report.canonical_text == report_of(repeated).canonical_text);
    }

    SECTION("XML sorts attributes and pretty prints element-only content") {
        const auto result = inspect_structured_data("<root z=\"1\" a=\"2\"><child>v&amp;x</child></root>",
                                                    StructuredDataFormat::xml);
        const auto& report = report_of(result);
        REQUIRE(report.valid);
        CHECK(report.canonical_text == "<root a=\"2\" z=\"1\">\n  <child>v&amp;x</child>\n</root>\n");
    }

    SECTION("XML preserves whitespace in mixed content") {
        const auto result = inspect_structured_data("<p> <b/> </p>", StructuredDataFormat::xml);
        const auto& report = report_of(result);
        REQUIRE(report.valid);
        CHECK(report.canonical_text == "<p> <b/> </p>\n");
    }

    SECTION("XML declarations accurately identify the UTF-8 output") {
        const auto result = inspect_structured_data("<?xml version=\"1.0\" encoding=\"iso-8859-1\"?><root/>",
                                                    StructuredDataFormat::xml);
        const auto& report = report_of(result);
        REQUIRE(report.valid);
        CHECK(report.canonical_text.find("encoding=\"UTF-8\"") != std::string::npos);
    }

    SECTION("INI trims syntactic padding, sorts keys, and documents its stable profile") {
        const auto result = inspect_structured_data(
            "z = 2\n; comment\n[server]\nb = 1\na = two # literal value\n", StructuredDataFormat::ini);
        const auto& report = report_of(result);
        REQUIRE(report.valid);
        CHECK(report.canonical_text == "z = 2\n\n[server]\na = two # literal value\nb = 1\n");
    }
}

TEST_CASE("Structured data comparisons ignore unordered member order and retain ordered values") {
    SECTION("JSON object order is ignored but array order is significant") {
        const auto equal = inspect_structured_data("{\"a\":1,\"b\":[1,2]}", StructuredDataFormat::json,
                                                   "{\"b\":[1,2],\"a\":1}");
        const auto unequal =
            inspect_structured_data("{\"a\":[1,2]}", StructuredDataFormat::json, "{\"a\":[2,1]}");
        REQUIRE(report_of(equal).semantically_equal.has_value());
        CHECK(*report_of(equal).semantically_equal);
        REQUIRE(report_of(unequal).semantically_equal.has_value());
        CHECK_FALSE(*report_of(unequal).semantically_equal);
    }

    SECTION("YAML mapping order is ignored") {
        const auto result = inspect_structured_data("b: 2\na: [1, true]\n", StructuredDataFormat::yaml,
                                                    "a: [1, true]\nb: 2\n");
        const auto& report = report_of(result);
        REQUIRE(report.valid);
        REQUIRE(report.semantically_equal.has_value());
        CHECK(*report.semantically_equal);
    }

    SECTION("YAML document-stream order is significant and scalar types are retained") {
        const auto equal = inspect_structured_data("---\na: 1\n---\nb: true\n", StructuredDataFormat::yaml,
                                                   "---\na: 1\n---\nb: true\n");
        const auto reordered = inspect_structured_data(
            "---\na: 1\n---\nb: true\n", StructuredDataFormat::yaml, "---\nb: true\n---\na: 1\n");
        const auto different_type =
            inspect_structured_data("value: 1\n", StructuredDataFormat::yaml, "value: \"1\"\n");
        REQUIRE(report_of(equal).semantically_equal.has_value());
        CHECK(*report_of(equal).semantically_equal);
        REQUIRE(report_of(reordered).semantically_equal.has_value());
        CHECK_FALSE(*report_of(reordered).semantically_equal);
        REQUIRE(report_of(different_type).semantically_equal.has_value());
        CHECK_FALSE(*report_of(different_type).semantically_equal);

        const auto numerically_equal =
            inspect_structured_data("value: 0x10\n", StructuredDataFormat::yaml, "value: 16\n");
        REQUIRE(report_of(numerically_equal).semantically_equal.has_value());
        CHECK(*report_of(numerically_equal).semantically_equal);
    }

    SECTION("TOML table order is ignored") {
        const auto result =
            inspect_structured_data("z = 2\na = 1\n", StructuredDataFormat::toml, "a = 1\nz = 2\n");
        const auto& report = report_of(result);
        REQUIRE(report.valid);
        REQUIRE(report.semantically_equal.has_value());
        CHECK(*report.semantically_equal);
    }

    SECTION("XML attribute order is ignored and child order remains significant") {
        const auto equal = inspect_structured_data("<root b=\"2\" a=\"1\"></root>", StructuredDataFormat::xml,
                                                   "<root a=\"1\" b=\"2\"/>");
        const auto unequal = inspect_structured_data("<root><a/><b/></root>", StructuredDataFormat::xml,
                                                     "<root><b/><a/></root>");
        REQUIRE(report_of(equal).semantically_equal.has_value());
        CHECK(*report_of(equal).semantically_equal);
        REQUIRE(report_of(unequal).semantically_equal.has_value());
        CHECK_FALSE(*report_of(unequal).semantically_equal);

        const auto equivalent_text = inspect_structured_data(
            "<root>a&amp;b</root>", StructuredDataFormat::xml, "<root>a&#38;b</root>");
        REQUIRE(report_of(equivalent_text).semantically_equal.has_value());
        CHECK(*report_of(equivalent_text).semantically_equal);

        const auto equivalent_cdata = inspect_structured_data(
            "<root><![CDATA[a & b]]></root>", StructuredDataFormat::xml,
            "<root>a &amp; b</root>");
        REQUIRE(report_of(equivalent_cdata).semantically_equal.has_value());
        CHECK(*report_of(equivalent_cdata).semantically_equal);
    }

    SECTION("INI section and key order is ignored") {
        const auto result = inspect_structured_data("b=2\na=1\n[s]\ny=4\nx=3\n", StructuredDataFormat::ini,
                                                    "a = 1\nb = 2\n[s]\nx = 3\ny = 4\n");
        const auto& report = report_of(result);
        REQUIRE(report.valid);
        REQUIRE(report.semantically_equal.has_value());
        CHECK(*report.semantically_equal);
    }
}

TEST_CASE("Structured parser errors report bounded UTF-8 source positions") {
    SECTION("JSON points to the unexpected token") {
        const std::string source = "{\n \"a\": }\n";
        const auto& report = report_of(inspect_structured_data(source, StructuredDataFormat::json));
        REQUIRE_FALSE(report.valid);
        REQUIRE(report.error.has_value());
        CHECK(report.error->location.line == 2U);
        CHECK(report.error->location.column == 7U);
        CHECK(report.error->location.byte_offset == source.find('}'));
        CHECK(report.error->message.find("}") == std::string::npos);
    }

    SECTION("JSON columns count Unicode code points while byte offsets remain UTF-8 offsets") {
        const std::string source = "{\"é\": }";
        const auto& report = report_of(inspect_structured_data(source, StructuredDataFormat::json));
        REQUIRE(report.error.has_value());
        CHECK(report.error->location.line == 1U);
        CHECK(report.error->location.column == 7U);
        CHECK(report.error->location.byte_offset == source.find('}'));
    }

    SECTION("YAML locates an unterminated flow sequence") {
        const std::string source = "root:\n  values: [1,\n";
        const auto& report = report_of(inspect_structured_data(source, StructuredDataFormat::yaml));
        REQUIRE_FALSE(report.valid);
        REQUIRE(report.error.has_value());
        CHECK(report.error->location.line >= 2U);
        CHECK(report.error->location.byte_offset <= source.size());
    }

    SECTION("TOML reports the malformed line rather than only a generic parse failure") {
        const std::string source = "name = 'ok'\nvalue = 0xGG\n";
        const auto& report = report_of(inspect_structured_data(source, StructuredDataFormat::toml));
        REQUIRE_FALSE(report.valid);
        REQUIRE(report.error.has_value());
        CHECK(report.error->location.line == 2U);
        CHECK(report.error->location.byte_offset >= source.find("0x"));
        CHECK(report.error->location.byte_offset <= source.find("GG") + 1U);
    }

    SECTION("XML points into the mismatched closing tag") {
        const std::string source = "<root>\n  <item></root>";
        const auto& report = report_of(inspect_structured_data(source, StructuredDataFormat::xml));
        REQUIRE_FALSE(report.valid);
        REQUIRE(report.error.has_value());
        CHECK(report.error->location.line == 2U);
        CHECK(report.error->location.byte_offset >= source.find("</root>"));
    }

    SECTION("INI reports a malformed section at its source line") {
        const std::string source = "[valid]\na=1\n[missing-close\n";
        const auto& report = report_of(inspect_structured_data(source, StructuredDataFormat::ini));
        REQUIRE_FALSE(report.valid);
        REQUIRE(report.error.has_value());
        CHECK(report.error->location.line == 3U);
        CHECK(report.error->location.column == 1U);
    }

    SECTION("Malformed comparison input has its own source location") {
        const std::string comparison = "{\n  \"value\": }";
        const auto& report = report_of(inspect_structured_data("{}", StructuredDataFormat::json, comparison));
        REQUIRE(report.valid);
        REQUIRE(report.comparison_error.has_value());
        CHECK(report.comparison_error->location.line == 2U);
        CHECK(report.comparison_error->location.byte_offset == comparison.find('}'));
        CHECK_FALSE(report.semantically_equal.has_value());
    }
}

TEST_CASE("Structured data work is bounded, UTF-8 checked, and cancellable") {
    SECTION("Input over the byte limit returns a controlled error") {
        const std::string source(nudglet::diagnostics::kStructuredDataMaximumInputBytes + 1U, ' ');
        const auto& error = error_of(inspect_structured_data(source, StructuredDataFormat::json));
        CHECK(error.code == OperationErrorCode::invalid_input);
        CHECK(error.message.find("byte limit") != std::string::npos);
    }

    SECTION("Invalid UTF-8 is rejected before parser invocation") {
        const std::string source{"{\"x\":\"\xC0\xAF\"}"};
        const auto& error = error_of(inspect_structured_data(source, StructuredDataFormat::json));
        CHECK(error.code == OperationErrorCode::invalid_input);
        CHECK(error.message.find("byte offset") != std::string::npos);
    }

    SECTION("NUL bytes are rejected before any format can discard or truncate them") {
        std::string source = "# comment";
        source.push_back('\0');
        source += "\nkey=value\n";
        const auto& error = error_of(inspect_structured_data(source, StructuredDataFormat::ini));
        CHECK(error.code == OperationErrorCode::invalid_input);
        CHECK(error.message.find("NUL byte") != std::string::npos);
        CHECK(error.message.find(std::to_string(source.find('\0'))) != std::string::npos);
    }

    SECTION("A comparison NUL byte is located without invalidating the primary report") {
        std::string comparison = "{\"value\": 1}";
        comparison.push_back('\0');
        const auto& report = report_of(inspect_structured_data("{}", StructuredDataFormat::json, comparison));
        REQUIRE(report.valid);
        REQUIRE(report.comparison_error.has_value());
        CHECK(report.comparison_error->location.byte_offset == comparison.find('\0'));
        CHECK_FALSE(report.semantically_equal.has_value());
    }

    SECTION("Excessive JSON nesting returns a controlled resource error") {
        std::string source(nudglet::diagnostics::kStructuredDataMaximumDepth + 1U, '[');
        source += '0';
        source.append(nudglet::diagnostics::kStructuredDataMaximumDepth + 1U, ']');
        const auto& error = error_of(inspect_structured_data(source, StructuredDataFormat::json));
        CHECK(error.code == OperationErrorCode::invalid_input);
        CHECK(error.message.find("depth") != std::string::npos);
    }

    SECTION("Pre-cancelled inspection returns the standard cancellation result") {
        std::stop_source source;
        source.request_stop();
        const auto& error = error_of(
            inspect_structured_data("{}", StructuredDataFormat::json, std::nullopt, source.get_token()));
        CHECK(error.code == OperationErrorCode::cancelled);
    }

    SECTION("Duplicate INI keys are rejected with a precise source position") {
        const std::string input = "[app]\nname=first\nname=second\n";
        const auto& report = report_of(inspect_structured_data(input, StructuredDataFormat::ini));
        REQUIRE_FALSE(report.valid);
        REQUIRE(report.error.has_value());
        CHECK(report.error->location.line == 3U);
        CHECK(report.error->location.column == 1U);
    }

    SECTION("Duplicate YAML mapping keys are rejected at the repeated key") {
        const std::string input = "name: first\nname: second\n";
        const auto& report = report_of(inspect_structured_data(input, StructuredDataFormat::yaml));
        REQUIRE_FALSE(report.valid);
        REQUIRE(report.error.has_value());
        CHECK(report.error->location.line == 2U);
        CHECK(report.error->location.byte_offset == input.find("name", input.find('\n')));
    }

    SECTION("INI accepts and removes an optional UTF-8 byte-order mark") {
        const std::string input = "\xEF\xBB\xBFname = nudglet\n";
        const auto& report = report_of(inspect_structured_data(input, StructuredDataFormat::ini));
        REQUIRE(report.valid);
        CHECK(report.canonical_text == "name = nudglet\n");
    }
}

} // namespace
