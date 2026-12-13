// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/jwt_inspector.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::inspect_jwt_jws;
using nudglet::diagnostics::JwtInspectorFinding;
using nudglet::diagnostics::JwtInspectorFindingKind;
using nudglet::diagnostics::JwtInspectorReport;

std::string base64url(std::string_view input) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string output;
    output.reserve((input.size() * 4U + 2U) / 3U);
    std::uint32_t accumulator = 0U;
    std::size_t bits = 0U;
    for (const unsigned char byte : input) {
        accumulator = (accumulator << 8U) | byte;
        bits += 8U;
        while (bits >= 6U) {
            bits -= 6U;
            output.push_back(alphabet[(accumulator >> bits) & 0x3FU]);
            accumulator &= bits == 0U ? 0U : (1U << bits) - 1U;
        }
    }
    if (bits != 0U) {
        output.push_back(alphabet[(accumulator << (6U - bits)) & 0x3FU]);
    }
    return output;
}

std::string compact_token(std::string_view header, std::string_view payload, std::string_view signature) {
    return base64url(header) + "." + base64url(payload) + "." + base64url(signature);
}

JwtInspectorReport report_of(const OperationResult<JwtInspectorReport>& result) {
    REQUIRE(std::holds_alternative<JwtInspectorReport>(result));
    return std::get<JwtInspectorReport>(result);
}

OperationError error_of(const OperationResult<JwtInspectorReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

bool has_finding(const JwtInspectorReport& report, JwtInspectorFindingKind kind) {
    return std::any_of(report.findings.begin(), report.findings.end(),
                       [kind](const auto& finding) { return finding.kind == kind; });
}

const JwtInspectorFinding* finding_of(const JwtInspectorReport& report, JwtInspectorFindingKind kind) {
    const auto found = std::find_if(report.findings.begin(), report.findings.end(),
                                    [kind](const auto& finding) { return finding.kind == kind; });
    return found == report.findings.end() ? nullptr : &*found;
}

const nudglet::diagnostics::JwtClaimPreview* claim_of(const JwtInspectorReport& report,
                                                      std::string_view name) {
    const auto found = std::find_if(report.claims.begin(), report.claims.end(),
                                    [name](const auto& claim) { return claim.name == name; });
    return found == report.claims.end() ? nullptr : &*found;
}

TEST_CASE("JWT inspector decodes compact JWS segments and presents claims without verifying signatures") {
    const std::string header = R"({"alg":"HS256","typ":"JWT"})";
    const std::string payload =
        R"({"iss":"issuer.example","aud":["billing","profile"],"exp":1893456000,"sub":"user-7"})";
    const auto token = compact_token(header, payload, "sig");
    const auto original = token;
    const auto report = report_of(inspect_jwt_jws(token));

    CHECK(token == original);
    CHECK(report.token_bytes == token.size());
    CHECK(report.compact_structure_valid);
    CHECK(report.header_valid);
    CHECK(report.header_json.has_value());
    CHECK(report.header_json->find("HS256") != std::string::npos);
    CHECK(report.algorithm == "HS256");
    CHECK(report.payload_decoded);
    CHECK(report.payload_utf8_valid);
    CHECK(report.payload_json_valid);
    CHECK(report.payload_is_claim_set);
    REQUIRE(report.payload_json.has_value());
    CHECK(report.payload_json->find("issuer.example") != std::string::npos);
    CHECK(report.signature_present);
    CHECK(report.signature_structure_valid);
    CHECK(report.signature_segment.decoded_bytes == 3U);
    CHECK_FALSE(report.signature_verification_attempted);
    CHECK(report.verification_status == "not_attempted");
    CHECK(report.verification_note.find("not cryptographically verified") != std::string::npos);

    CHECK(report.issuer_present);
    CHECK(report.issuer == "issuer.example");
    CHECK(report.audience_present);
    CHECK(report.audience_claim_valid);
    CHECK((report.audience == std::vector<std::string>{"billing", "profile"}));
    CHECK(report.expiration_present);
    CHECK(report.expiration_claim_valid);
    CHECK(report.expiration_value == "1893456000");
    REQUIRE(report.expiration_unix_seconds.has_value());
    CHECK(*report.expiration_unix_seconds == 1893456000.0);

    const auto* issuer_claim = claim_of(report, "iss");
    REQUIRE(issuer_claim != nullptr);
    CHECK(issuer_claim->type == "string");
    CHECK(issuer_claim->value_preview == R"("issuer.example")");
}

TEST_CASE("JWT inspector accepts the structurally unsecured none form but still does not verify it") {
    const auto report = report_of(inspect_jwt_jws(compact_token(R"({"alg":"none"})", "{}", "")));

    CHECK(report.compact_structure_valid);
    CHECK(report.algorithm == "none");
    CHECK_FALSE(report.signature_present);
    CHECK(report.signature_structure_valid);
    CHECK_FALSE(report.signature_verification_attempted);
}

TEST_CASE("JWT inspector rejects malformed compact segment counts") {
    SECTION("Two segments are rejected") {
        const auto report = report_of(inspect_jwt_jws("a.b"));
        CHECK_FALSE(report.compact_structure_valid);
        CHECK(has_finding(report, JwtInspectorFindingKind::invalid_compact_structure));
    }

    SECTION("Extra segments are rejected") {
        const auto report = report_of(inspect_jwt_jws("a.b.c.d"));
        CHECK_FALSE(report.compact_structure_valid);
        CHECK(has_finding(report, JwtInspectorFindingKind::invalid_compact_structure));
    }

    SECTION("An empty protected header is rejected") {
        const auto report = report_of(inspect_jwt_jws(".e30.sig"));
        CHECK_FALSE(report.compact_structure_valid);
        CHECK(has_finding(report, JwtInspectorFindingKind::invalid_compact_structure));
    }
}

TEST_CASE("JWT inspector accepts only canonical unpadded base64url") {
    const std::string valid_header = base64url(R"({"alg":"HS256"})");

    SECTION("Padding is rejected at its token byte") {
        const auto token = valid_header + "=.e30.c2ln";
        const auto report = report_of(inspect_jwt_jws(token));
        const auto* finding = finding_of(report, JwtInspectorFindingKind::invalid_base64url);
        REQUIRE(finding != nullptr);
        CHECK(finding->segment == nudglet::diagnostics::JwtSegmentKind::protected_header);
        CHECK(finding->token_byte_length == 1U);
        CHECK(finding->token_byte_offset == valid_header.size());
    }

    SECTION("Illegal alphabet characters are rejected") {
        const auto token = valid_header + ".e30$.c2ln";
        const auto report = report_of(inspect_jwt_jws(token));
        CHECK(has_finding(report, JwtInspectorFindingKind::invalid_base64url));
        CHECK_FALSE(report.payload_decoded);
    }

    SECTION("Impossible lengths and non-zero unused bits are rejected") {
        const auto impossible = report_of(inspect_jwt_jws(valid_header + ".A.c2ln"));
        CHECK(has_finding(impossible, JwtInspectorFindingKind::invalid_base64url));

        const auto noncanonical = report_of(inspect_jwt_jws(valid_header + ".AB.c2ln"));
        CHECK(has_finding(noncanonical, JwtInspectorFindingKind::invalid_base64url));
    }
}

TEST_CASE("JWT inspector rejects duplicate keys and invalid JSON without echoing token contents") {
    SECTION("Duplicate protected-header keys are rejected") {
        const auto token = compact_token(R"({"alg":"HS256","alg":"none"})", "{}", "sig");
        const auto report = report_of(inspect_jwt_jws(token));
        CHECK_FALSE(report.header_valid);
        CHECK_FALSE(report.compact_structure_valid);
        CHECK(has_finding(report, JwtInspectorFindingKind::duplicate_json_key));
        CHECK_FALSE(report.header_json.has_value());
    }

    SECTION("Duplicate payload keys are rejected after JSON escape decoding") {
        const auto token =
            compact_token(R"({"alg":"HS256"})", R"({"iss":"public","\u0069ss":"private-value"})", "sig");
        const auto report = report_of(inspect_jwt_jws(token));
        CHECK(report.compact_structure_valid);
        CHECK_FALSE(report.payload_json_valid);
        CHECK_FALSE(report.payload_is_claim_set);
        CHECK(report.claims.empty());
        const auto* finding = finding_of(report, JwtInspectorFindingKind::duplicate_json_key);
        REQUIRE(finding != nullptr);
        CHECK(finding->message.find("private-value") == std::string::npos);
    }

    SECTION("Malformed header JSON is rejected with a generic message") {
        const auto token = compact_token(R"({"alg":)", R"({"secret":"do-not-echo"})", "sig");
        const auto report = report_of(inspect_jwt_jws(token));
        CHECK_FALSE(report.header_valid);
        const auto* finding = finding_of(report, JwtInspectorFindingKind::invalid_header_json);
        REQUIRE(finding != nullptr);
        CHECK(finding->message.find("do-not-echo") == std::string::npos);
        CHECK(finding->message.find("secret") == std::string::npos);
    }
}

TEST_CASE("JWT inspector displays generic UTF-8 JWS payloads while declining invalid JSON claims") {
    const auto token = compact_token(R"({"alg":"HS256"})", "not-json/private", "sig");
    const auto report = report_of(inspect_jwt_jws(token));

    CHECK(report.compact_structure_valid);
    CHECK(report.payload_decoded);
    CHECK(report.payload_utf8_valid);
    CHECK_FALSE(report.payload_json_valid);
    CHECK_FALSE(report.payload_is_claim_set);
    CHECK(report.payload_text == "not-json/private");
    CHECK(report.claims.empty());
    const auto* finding = finding_of(report, JwtInspectorFindingKind::payload_not_json);
    REQUIRE(finding != nullptr);
    CHECK(finding->message.find("private") == std::string::npos);
}

TEST_CASE("JWT inspector bounds individual claim previews and labels invalid registered claim types") {
    SECTION("Long claim strings are visibly truncated in the bounded preview") {
        const std::string long_value(5'000U, 'x');
        const auto payload = std::string("{\"custom\":\"") + long_value + "\"}";
        const auto report = report_of(inspect_jwt_jws(compact_token(R"({"alg":"HS256"})", payload, "sig")));
        const auto* claim = claim_of(report, "custom");
        REQUIRE(claim != nullptr);
        CHECK(claim->value_truncated);
        CHECK(claim->value_preview.size() <=
              nudglet::diagnostics::kJwtInspectorMaximumClaimValuePreviewBytes);
        CHECK(report.claims_truncated);
    }

    SECTION("Issuer, audience, and expiration claim types are reported") {
        const auto report = report_of(inspect_jwt_jws(
            compact_token(R"({"alg":"HS256"})", R"({"iss":7,"aud":["ok",false],"exp":"tomorrow"})", "sig")));
        CHECK(report.issuer_present);
        CHECK_FALSE(report.issuer_claim_valid);
        CHECK(report.audience_present);
        CHECK_FALSE(report.audience_claim_valid);
        CHECK(report.audience.empty());
        CHECK(report.expiration_present);
        CHECK_FALSE(report.expiration_claim_valid);
        CHECK_FALSE(report.expiration_unix_seconds.has_value());
    }
}

TEST_CASE("JWT inspector handles non-UTF-8 JWS payload bytes without treating them as text") {
    const std::string binary_payload{"\xFF\x00\xC0", 3U};
    const auto token = compact_token(R"({"alg":"HS256"})", binary_payload, "sig");
    const auto report = report_of(inspect_jwt_jws(token));

    CHECK(report.compact_structure_valid);
    CHECK(report.payload_decoded);
    CHECK_FALSE(report.payload_utf8_valid);
    CHECK_FALSE(report.payload_text.has_value());
    CHECK(report.payload_segment.decoded_bytes == binary_payload.size());
    CHECK(has_finding(report, JwtInspectorFindingKind::invalid_payload_utf8));
}

TEST_CASE("JWT inspector validates UTF-8 in the decoded protected header") {
    std::string header = R"({"alg":"HS256","x":")";
    header.push_back(static_cast<char>(0xFF));
    header += "\"}";
    const auto report = report_of(inspect_jwt_jws(compact_token(header, "{}", "sig")));

    CHECK_FALSE(report.header_valid);
    CHECK_FALSE(report.header_json.has_value());
    CHECK(has_finding(report, JwtInspectorFindingKind::invalid_header_utf8));
}

TEST_CASE("JWT inspector validates required algorithm and critical header semantics") {
    SECTION("Missing alg invalidates the protected header") {
        const auto report = report_of(inspect_jwt_jws(compact_token(R"({"typ":"JWT"})", "{}", "sig")));
        CHECK_FALSE(report.header_valid);
        CHECK(has_finding(report, JwtInspectorFindingKind::invalid_header_semantics));
    }

    SECTION("Unsupported critical parameters are not silently accepted") {
        const auto header = R"({"alg":"HS256","crit":["custom"],"custom":true})";
        const auto report = report_of(inspect_jwt_jws(compact_token(header, "{}", "sig")));
        CHECK_FALSE(report.header_valid);
        CHECK(has_finding(report, JwtInspectorFindingKind::unsupported_critical_header));
    }

    SECTION("Unencoded payload mode is explicitly unsupported") {
        const auto header = R"({"alg":"HS256","b64":false,"crit":["b64"]})";
        const auto report = report_of(inspect_jwt_jws(compact_token(header, "{}", "sig")));
        CHECK_FALSE(report.compact_structure_valid);
        CHECK(has_finding(report, JwtInspectorFindingKind::unsupported_payload_encoding));
    }

    SECTION("Signature presence must agree with the declared algorithm structure") {
        const auto missing_signature =
            report_of(inspect_jwt_jws(compact_token(R"({"alg":"HS256"})", "{}", "")));
        CHECK(missing_signature.header_valid);
        CHECK_FALSE(missing_signature.signature_structure_valid);
        CHECK_FALSE(missing_signature.compact_structure_valid);
        CHECK(has_finding(missing_signature, JwtInspectorFindingKind::invalid_signature_structure));

        const auto none_with_signature =
            report_of(inspect_jwt_jws(compact_token(R"({"alg":"none"})", "{}", "unexpected")));
        CHECK(none_with_signature.header_valid);
        CHECK_FALSE(none_with_signature.signature_structure_valid);
        CHECK_FALSE(none_with_signature.compact_structure_valid);
    }
}

TEST_CASE("JWT inspector bounds token segments, JSON depth, parser events, and claim previews") {
    SECTION("Oversized token is rejected as an operation error") {
        const std::string token(nudglet::diagnostics::kJwtInspectorMaximumTokenBytes + 1U, 'x');
        const auto error = error_of(inspect_jwt_jws(token));
        CHECK(error.code == OperationErrorCode::invalid_input);
        CHECK(error.message.find("1 MiB") != std::string::npos);
        CHECK(error.message.find(token) == std::string::npos);
    }

    SECTION("Oversized encoded header segment is bounded") {
        const std::string oversized_header(nudglet::diagnostics::kJwtInspectorMaximumHeaderSegmentBytes + 1U,
                                           'A');
        const auto report = report_of(inspect_jwt_jws(oversized_header + ".e30.c2ln"));
        CHECK(has_finding(report, JwtInspectorFindingKind::segment_too_large));
        CHECK_FALSE(report.compact_structure_valid);
    }

    SECTION("Decoded payload size is bounded") {
        const std::string oversized_payload(
            nudglet::diagnostics::kJwtInspectorMaximumDecodedPayloadBytes + 1U, 'x');
        const auto report =
            report_of(inspect_jwt_jws(compact_token(R"({"alg":"HS256"})", oversized_payload, "sig")));
        CHECK(has_finding(report, JwtInspectorFindingKind::segment_too_large));
        CHECK_FALSE(report.payload_decoded);
    }

    SECTION("Excessive JSON nesting and parser event counts are rejected") {
        std::string deep_header = R"({"alg":"HS256","x":)";
        deep_header.append(nudglet::diagnostics::kJwtInspectorMaximumJsonDepth + 1U, '[');
        deep_header += '0';
        deep_header.append(nudglet::diagnostics::kJwtInspectorMaximumJsonDepth + 1U, ']');
        deep_header += '}';
        const auto deep = report_of(inspect_jwt_jws(compact_token(deep_header, "{}", "sig")));
        CHECK(has_finding(deep, JwtInspectorFindingKind::json_resource_limit));
        CHECK_FALSE(deep.header_valid);

        std::string many_values = "[";
        for (std::size_t index = 0U; index < nudglet::diagnostics::kJwtInspectorMaximumJsonEvents; ++index) {
            many_values += "0,";
        }
        many_values += "0]";
        const auto many = report_of(inspect_jwt_jws(compact_token(R"({"alg":"HS256"})", many_values, "sig")));
        CHECK(has_finding(many, JwtInspectorFindingKind::json_resource_limit));
        CHECK_FALSE(many.payload_json_valid);
    }

    SECTION("Claim preview count is capped and truncation is explicit") {
        std::string payload = "{";
        for (std::size_t index = 0U; index < nudglet::diagnostics::kJwtInspectorMaximumClaims + 1U; ++index) {
            if (index != 0U) {
                payload += ',';
            }
            payload += "\"" + std::to_string(index) + "\":0";
        }
        payload += '}';
        const auto report = report_of(inspect_jwt_jws(compact_token(R"({"alg":"HS256"})", payload, "sig")));
        REQUIRE(report.payload_is_claim_set);
        CHECK(report.claim_count == nudglet::diagnostics::kJwtInspectorMaximumClaims + 1U);
        CHECK(report.claims.size() == nudglet::diagnostics::kJwtInspectorMaximumClaims);
        CHECK(report.claims_truncated);
    }
}

TEST_CASE("JWT inspector validates token UTF-8 and honors cancellation") {
    SECTION("Invalid token UTF-8 returns a location without echoing bytes") {
        const std::string token{"ab\xC0", 3U};
        const auto error = error_of(inspect_jwt_jws(token));
        CHECK(error.code == OperationErrorCode::invalid_input);
        CHECK(error.message.find("byte 2") != std::string::npos);
    }

    SECTION("A pre-cancelled inspection returns the standard cancellation result") {
        std::stop_source cancellation;
        cancellation.request_stop();
        const auto error = error_of(inspect_jwt_jws("a.b.c", cancellation.get_token()));
        CHECK(error.code == OperationErrorCode::cancelled);
    }
}

} // namespace
