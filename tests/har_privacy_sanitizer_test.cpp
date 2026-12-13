// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/har_privacy_sanitizer.h"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::HarPrivacyCategory;
using nudglet::diagnostics::HarPrivacySanitizerOptions;
using nudglet::diagnostics::HarPrivacySanitizerReport;
using nudglet::diagnostics::kHarPrivacySanitizerMaximumFindingPathBytes;
using nudglet::diagnostics::kHarPrivacySanitizerMaximumInputBytes;
using nudglet::diagnostics::kHarPrivacySanitizerMaximumStringBytes;
using nudglet::diagnostics::sanitize_har_privacy;

template <typename T> const T& value_of(const OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<T>(result));
    return std::get<T>(result);
}

template <typename T> const OperationError& error_of(const OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

const std::string kSampleHar = R"json({
  "log": {
    "version": "1.2",
    "creator": {"name": "Nudglet test", "version": "1"},
    "entries": [
      {
        "startedDateTime": "2026-12-08T10:11:12.000Z",
        "time": 37,
        "request": {
          "method": "POST",
          "url": "https://example.test/submit?access_token=from-url&debug=keep&email=person%40example.test",
          "headers": [
            {"name": "Authorization", "value": "Bearer request-secret-value"},
            {"name": "Cookie", "value": "sid=session-cookie-value"},
            {"name": "X-Debug-Label", "value": "ready"}
          ],
          "cookies": [{"name": "sid", "value": "structured-cookie-value"}],
          "queryString": [
            {"name": "access_token", "value": "from-har-query"},
            {"name": "debug", "value": "keep-this-debug-value"},
            {"name": "contact", "value": "person@example.test"}
          ],
          "postData": {
            "mimeType": "application/json; charset=utf-8",
            "text": "{\"password\":\"body-password-value\",\"debug\":\"trace-42\",\"contact\":\"person@example.test\",\"note\":\"Call +1 (415) 555-2671\",\"token_count\":3}"
          }
        },
        "response": {
          "status": 201,
          "statusText": "Created",
          "headers": [{"name": "Set-Cookie", "value": "sid=response-cookie-value; HttpOnly"}],
          "cookies": [{"name": "sid", "value": "response-structured-cookie"}],
          "content": {
            "size": 56,
            "mimeType": "text/plain",
            "text": "Bearer response-secret-token; contact=person@example.test"
          }
        },
        "timings": {"send": 0, "wait": 31, "receive": 6}
      }
    ]
  }
})json";

} // namespace

TEST_CASE("HAR Privacy Sanitizer redacts credentials and personal data while preserving diagnostics") {
    const auto result = sanitize_har_privacy(kSampleHar);
    const HarPrivacySanitizerReport& report = value_of(result);
    const auto sanitized = nlohmann::ordered_json::parse(report.sanitized_har_json);

    CHECK(report.input_bytes == kSampleHar.size());
    CHECK(report.output_bytes == report.sanitized_har_json.size());
    CHECK(report.entries_scanned == 1U);
    CHECK(report.redaction_count >= 9U);
    CHECK(report.redactions_by_category.at(HarPrivacyCategory::authorization) == 1U);
    CHECK(report.redactions_by_category.at(HarPrivacyCategory::cookie) == 4U);
    CHECK(report.redactions_by_category.at(HarPrivacyCategory::sensitive_query) == 2U);
    CHECK(report.redactions_by_category.at(HarPrivacyCategory::sensitive_field) == 1U);
    CHECK(report.redactions_by_category.at(HarPrivacyCategory::email_address) >= 2U);
    CHECK(report.redactions_by_category.at(HarPrivacyCategory::telephone_number) == 1U);

    CHECK(sanitized["log"]["entries"][0]["request"]["headers"][0]["value"] == "[REDACTED]");
    CHECK(sanitized["log"]["entries"][0]["request"]["headers"][1]["value"] == "[REDACTED]");
    CHECK(sanitized["log"]["entries"][0]["request"]["cookies"][0]["value"] == "[REDACTED]");
    CHECK(sanitized["log"]["entries"][0]["response"]["headers"][0]["value"] == "[REDACTED]");
    CHECK(sanitized["log"]["entries"][0]["response"]["cookies"][0]["value"] == "[REDACTED]");
    CHECK(sanitized["log"]["entries"][0]["request"]["queryString"][0]["value"] == "[REDACTED]");
    CHECK(sanitized["log"]["entries"][0]["request"]["queryString"][1]["value"] == "keep-this-debug-value");
    CHECK(sanitized["log"]["entries"][0]["request"]["postData"]["text"].get<std::string>().find(
              "body-password-value") == std::string::npos);
    CHECK(sanitized["log"]["entries"][0]["request"]["postData"]["text"].get<std::string>().find(
              "trace-42") != std::string::npos);
    CHECK(sanitized["log"]["entries"][0]["request"]["postData"]["text"].get<std::string>().find(
              "token_count") != std::string::npos);
    CHECK(sanitized["log"]["entries"][0]["response"]["status"] == 201);
    CHECK(sanitized["log"]["entries"][0]["timings"]["wait"] == 31);

    CHECK(report.sanitized_har_json.find("request-secret-value") == std::string::npos);
    CHECK(report.sanitized_har_json.find("session-cookie-value") == std::string::npos);
    CHECK(report.sanitized_har_json.find("person@example.test") == std::string::npos);
    CHECK(report.sanitized_har_json.find("415) 555-2671") == std::string::npos);
    REQUIRE_FALSE(report.findings.empty());
    CHECK(report.findings.front().source_path.find("$.log.entries[0]") == 0U);

    const auto repeated = sanitize_har_privacy(report.sanitized_har_json);
    const auto& repeated_report = value_of(repeated);
    CHECK(repeated_report.sanitized_har_json == report.sanitized_har_json);
    CHECK(repeated_report.redaction_count == 0U);
}

TEST_CASE("HAR Privacy Sanitizer recognizes token-shaped values without hiding unrelated fields") {
    const std::string har = R"json({"log":{"entries":[{"request":{"headers":[{"name":"X-Debug","value":"token_count=12; value=ghp_abcdefghijklmnopqrstuvwxyz0123456789AB"}],"queryString":[{"name":"build","value":"2026-12-08T10:30:00Z"}]},"response":{"content":{"mimeType":"text/plain","text":"jwt eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxMjM0NTY3ODkwIn0.signaturevalue0123456789"}}}]}})json";
    const auto result = sanitize_har_privacy(har);
    const auto& report = value_of(result);
    const auto sanitized = nlohmann::ordered_json::parse(report.sanitized_har_json);
    const std::string header = sanitized["log"]["entries"][0]["request"]["headers"][0]["value"];
    const std::string query = sanitized["log"]["entries"][0]["request"]["queryString"][0]["value"];
    const std::string body = sanitized["log"]["entries"][0]["response"]["content"]["text"];

    CHECK(header.find("token_count=12") != std::string::npos);
    CHECK(header.find("ghp_abcdefghijklmnopqrstuvwxyz") == std::string::npos);
    CHECK(query == "2026-12-08T10:30:00Z");
    CHECK(body.find("eyJhbGciOiJIUzI1NiJ9") == std::string::npos);
    CHECK(report.redactions_by_category.at(HarPrivacyCategory::token_like) >= 2U);
}

TEST_CASE("HAR Privacy Sanitizer removes Proxy-Authorization values as complete credentials") {
    const std::string har = R"json({"log":{"entries":[{"request":{"url":"https://example.test/"},"response":{"status":407,"headers":[{"name":"pRoXy-AuThOrIzAtIoN","value":"Basic QWxhZGRpbjpvcGVuIHNlc2FtZQ=="}]}}]}})json";
    const auto result = sanitize_har_privacy(har);
    const auto& report = value_of(result);
    const auto sanitized = nlohmann::ordered_json::parse(report.sanitized_har_json);

    CHECK(sanitized["log"]["entries"][0]["response"]["headers"][0]["value"] == "[REDACTED]");
    CHECK(report.redactions_by_category.at(HarPrivacyCategory::authorization) == 1U);
}

TEST_CASE("HAR Privacy Sanitizer supports configured query names and form bodies") {
    const std::string har = R"json({"log":{"entries":[{"request":{"url":"https://example.test/?trace=keep&tenant=private","postData":{"mimeType":"application/x-www-form-urlencoded","text":"debug=keep&client_secret=form-secret&email=person%40example.test&message=hello"}},"response":{"status":200}}]}})json";
    HarPrivacySanitizerOptions options;
    options.sensitive_query_names.push_back("tenant");
    const auto result = sanitize_har_privacy(har, options);
    const auto& report = value_of(result);
    const auto sanitized = nlohmann::ordered_json::parse(report.sanitized_har_json);
    const std::string url = sanitized["log"]["entries"][0]["request"]["url"];
    const std::string form = sanitized["log"]["entries"][0]["request"]["postData"]["text"];

    CHECK(url.find("trace=keep") != std::string::npos);
    CHECK(url.find("tenant=%5BREDACTED%5D") == std::string::npos);
    CHECK(url.find("tenant=[REDACTED]") != std::string::npos);
    CHECK(form.find("debug=keep") != std::string::npos);
    CHECK(form.find("form-secret") == std::string::npos);
    CHECK(form.find("person%40example.test") == std::string::npos);
    CHECK(report.redactions_by_category.at(HarPrivacyCategory::sensitive_query) == 1U);
    CHECK(report.redactions_by_category.at(HarPrivacyCategory::sensitive_field) == 1U);
}

TEST_CASE("HAR Privacy Sanitizer redacts URL user information and encoded sensitive query names") {
    const std::string har = R"json({"log":{"entries":[{"request":{"url":"https://person:password@example.test/?%61ccess_token=secret&keep=useful"},"response":{"status":302,"redirectURL":"https://user@example.test/next?session_id=private"}}]}})json";
    const auto result = sanitize_har_privacy(har);
    const auto& report = value_of(result);
    const auto sanitized = nlohmann::ordered_json::parse(report.sanitized_har_json);
    const std::string request_url = sanitized["log"]["entries"][0]["request"]["url"];
    const std::string redirect_url = sanitized["log"]["entries"][0]["response"]["redirectURL"];

    CHECK(request_url.find("person:password") == std::string::npos);
    CHECK(request_url.find("%61ccess_token=[REDACTED]") != std::string::npos);
    CHECK(request_url.find("keep=useful") != std::string::npos);
    CHECK(redirect_url.find("user@example.test") == std::string::npos);
    CHECK(redirect_url.find("session_id=[REDACTED]") != std::string::npos);
    CHECK(report.redactions_by_category.at(HarPrivacyCategory::authorization) == 2U);
}

TEST_CASE("HAR Privacy Sanitizer inspects UTF-8 textual content captured with base64 encoding") {
    const std::string har = R"json({"log":{"entries":[{"request":{"method":"GET","url":"https://example.test/"},"response":{"status":200,"content":{"mimeType":"text/plain","encoding":"base64","text":"cGVyc29uQGV4YW1wbGUuY29t"}}}]}})json";
    const auto result = sanitize_har_privacy(har);
    const auto& report = value_of(result);
    const auto sanitized = nlohmann::ordered_json::parse(report.sanitized_har_json);

    CHECK(sanitized["log"]["entries"][0]["response"]["content"]["text"] == "W1JFREFDVEVEXQ==");
    CHECK(report.redactions_by_category.at(HarPrivacyCategory::email_address) == 1U);
}

TEST_CASE("HAR Privacy Sanitizer treats XML media types as textual bodies") {
    const std::string har = R"json({"log":{"entries":[{"request":{"url":"https://example.test/"},"response":{"status":200,"content":{"mimeType":"application/xml","text":"<contact>person@example.test</contact>"}}}]}})json";
    const auto result = sanitize_har_privacy(har);
    const auto& report = value_of(result);

    CHECK(report.sanitized_har_json.find("person@example.test") == std::string::npos);
    CHECK(report.redactions_by_category.at(HarPrivacyCategory::email_address) == 1U);
}

TEST_CASE("HAR Privacy Sanitizer preserves already safe bodies and deterministic output") {
    const std::string har = R"json({"log":{"entries":[{"request":{"method":"GET","url":"https://example.test/?page=2","headers":[{"name":"X-Debug","value":"trace-ready"}]},"response":{"status":200,"content":{"mimeType":"application/json","text":"{\"ok\":true,\"count\":2}"}},"time":12}]}})json";
    const auto first = value_of(sanitize_har_privacy(har));
    const auto second = value_of(sanitize_har_privacy(har));

    CHECK(first.sanitized_har_json == second.sanitized_har_json);
    CHECK(first.redaction_count == 0U);
    CHECK(first.findings.empty());
    CHECK(first.sanitized_har_json.find("trace-ready") != std::string::npos);
    CHECK(first.sanitized_har_json.find("\"time\":12") != std::string::npos);
}

TEST_CASE("HAR Privacy Sanitizer rejects malformed JSON and malformed HAR structure") {
    const auto malformed_json = sanitize_har_privacy("{\"log\":");
    CHECK(error_of(malformed_json).code == OperationErrorCode::invalid_input);

    const auto missing_entries = sanitize_har_privacy(R"json({"log":{}})json");
    CHECK(error_of(missing_entries).code == OperationErrorCode::invalid_input);

    const auto malformed_entry = sanitize_har_privacy(R"json({"log":{"entries":[7]}})json");
    CHECK(error_of(malformed_entry).code == OperationErrorCode::invalid_input);

    const auto duplicate_property = sanitize_har_privacy(
        R"json({"log":{"entries":[],"entries":[]}})json");
    CHECK(error_of(duplicate_property).code == OperationErrorCode::invalid_input);

    const auto malformed_headers = sanitize_har_privacy(
        R"json({"log":{"entries":[{"request":{"headers":"not-an-array"}}]}})json");
    CHECK(error_of(malformed_headers).code == OperationErrorCode::invalid_input);
}

TEST_CASE("HAR Privacy Sanitizer enforces input, entry, array, string, and depth bounds") {
    const std::string oversized_input(kHarPrivacySanitizerMaximumInputBytes + 1U, ' ');
    CHECK(error_of(sanitize_har_privacy(oversized_input)).code == OperationErrorCode::invalid_input);

    const std::string oversized_string =
        R"json({"log":{"entries":[],"comment":")json" +
        std::string(kHarPrivacySanitizerMaximumStringBytes + 1U, 'x') + R"json("}})json";
    CHECK(error_of(sanitize_har_privacy(oversized_string)).code == OperationErrorCode::invalid_input);

    std::string too_deep = R"json({"log":{"entries":[],"extension":)json";
    too_deep.append(140U, '[');
    too_deep.push_back('0');
    too_deep.append(140U, ']');
    too_deep += "}}";
    CHECK(error_of(sanitize_har_privacy(too_deep)).code == OperationErrorCode::invalid_input);

    std::string too_many_entries = R"json({"log":{"entries":[)json";
    for (std::size_t index = 0; index <= nudglet::diagnostics::kHarPrivacySanitizerMaximumEntries; ++index) {
        if (index != 0U) {
            too_many_entries.push_back(',');
        }
        too_many_entries += "{}";
    }
    too_many_entries += "]}}";
    CHECK(error_of(sanitize_har_privacy(too_many_entries)).code == OperationErrorCode::invalid_input);
}

TEST_CASE("HAR Privacy Sanitizer validates custom configuration and cancellation") {
    HarPrivacySanitizerOptions invalid_options;
    invalid_options.sensitive_query_names.push_back(std::string(129U, 'x'));
    CHECK(error_of(sanitize_har_privacy(kSampleHar, invalid_options)).code == OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = sanitize_har_privacy(kSampleHar, {}, cancellation.get_token());
    CHECK(error_of(cancelled).code == OperationErrorCode::cancelled);
}

TEST_CASE("HAR Privacy Sanitizer bounds source paths in its redaction report") {
    nlohmann::ordered_json embedded = {{"password", "nested-secret"}};
    for (std::size_t index = 0; index < 12U; ++index) {
        nlohmann::ordered_json wrapper = nlohmann::ordered_json::object();
        wrapper.emplace(std::string(64U, 'k'), std::move(embedded));
        embedded = std::move(wrapper);
    }
    const std::string encoded_body = nlohmann::ordered_json(embedded.dump()).dump();
    const std::string har = R"json({"log":{"entries":[{"request":{"url":"https://example.test/","postData":{"mimeType":"application/json","text":)json" +
                            encoded_body + R"json(}},"response":{}}]}})json";

    const auto result = sanitize_har_privacy(har);
    const auto& report = value_of(result);
    REQUIRE_FALSE(report.findings.empty());
    CHECK(report.findings.front().source_path.size() <= kHarPrivacySanitizerMaximumFindingPathBytes);
    CHECK(report.findings.front().source_path.ends_with("..."));
}

TEST_CASE("HAR Privacy Sanitizer honors personal data toggles but keeps credential redaction enabled") {
    HarPrivacySanitizerOptions options;
    options.redact_email_addresses = false;
    options.redact_telephone_numbers = false;
    const std::string har = R"json({"log":{"entries":[{"request":{"headers":[{"name":"X-Contact","value":"person@example.test; +1 (415) 555-2671"}],"queryString":[{"name":"access_token","value":"secret"}]},"response":{"status":200}}]}})json";
    const auto result = sanitize_har_privacy(har, options);
    const auto& report = value_of(result);

    CHECK(report.sanitized_har_json.find("person@example.test") != std::string::npos);
    CHECK(report.sanitized_har_json.find("415) 555-2671") != std::string::npos);
    CHECK(report.sanitized_har_json.find("\"value\":\"[REDACTED]\"") != std::string::npos);
    CHECK(report.redactions_by_category.at(HarPrivacyCategory::sensitive_query) == 1U);
    CHECK(report.redactions_by_category.count(HarPrivacyCategory::email_address) == 0U);
    CHECK(report.redactions_by_category.count(HarPrivacyCategory::telephone_number) == 0U);
}

