// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/text_secret_scrubber.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::scrub_text_secrets;
using nudglet::diagnostics::SecretKind;
using nudglet::diagnostics::TextSecretScrubberOptions;
using nudglet::diagnostics::TextSecretScrubberReport;

[[nodiscard]] const TextSecretScrubberReport&
report_of(const nudglet::OperationResult<TextSecretScrubberReport>& result) {
    return std::get<TextSecretScrubberReport>(result);
}

[[nodiscard]] bool has_kind(const TextSecretScrubberReport& report, SecretKind kind) {
    return std::any_of(report.findings.begin(), report.findings.end(), [kind](const auto& finding) {
        return std::find(finding.kinds.begin(), finding.kinds.end(), kind) != finding.kinds.end();
    });
}

} // namespace

TEST_CASE("Text Secret Scrubber previews common secrets without modifying the source") {
    std::string original =
        "api_key=sk-proj-0123456789abcdefghijklmnop\n"
        "Authorization: Bearer eyJhbGciOiJIUzI1NiJ9.payload.signature\n"
        "password=\"correct horse battery staple\"\n"
        "key block:\n-----BEGIN PRIVATE KEY-----\nprivate-material\n-----END PRIVATE KEY-----\n"
        "contact alice@example.org. call +1 (415) 555-2671\n"
        "url https://alice:verySecretPassword@example.net\n"
        "employee marker: EMP-42-SECRET";
    const auto unchanged = original;
    TextSecretScrubberOptions options;
    options.custom_patterns.push_back({"EMP-42-SECRET"});

    const auto result = scrub_text_secrets(original, options);
    REQUIRE(std::holds_alternative<TextSecretScrubberReport>(result));
    const auto& report = report_of(result);

    CHECK(original == unchanged);
    CHECK(report.input_bytes == original.size());
    CHECK(report.preview_bytes == report.redacted_preview.size());
    CHECK(report.findings.size() == 8U);
    std::size_t previous_end = 0U;
    for (const auto& finding : report.findings) {
        CHECK(finding.start_byte >= previous_end);
        CHECK(finding.start_byte < finding.end_byte);
        CHECK(finding.end_byte <= original.size());
        CHECK_FALSE(finding.kinds.empty());
        previous_end = finding.end_byte;
    }
    CHECK(has_kind(report, SecretKind::api_key));
    CHECK(has_kind(report, SecretKind::access_token));
    CHECK(has_kind(report, SecretKind::password));
    CHECK(has_kind(report, SecretKind::private_key));
    CHECK(has_kind(report, SecretKind::email_address));
    CHECK(has_kind(report, SecretKind::telephone_number));
    CHECK(has_kind(report, SecretKind::credential));
    CHECK(has_kind(report, SecretKind::custom_pattern));
    CHECK(report.redacted_preview.find("sk-proj-0123456789abcdefghijklmnop") == std::string::npos);
    CHECK(report.redacted_preview.find("correct horse battery staple") == std::string::npos);
    CHECK(report.redacted_preview.find("private-material") == std::string::npos);
    CHECK(report.redacted_preview.find("alice@example.org") == std::string::npos);
    CHECK(report.redacted_preview.find("verySecretPassword") == std::string::npos);
    CHECK(report.redacted_preview.find("EMP-42-SECRET") == std::string::npos);
    CHECK(report.redacted_preview.find("[REDACTED]") != std::string::npos);

    const auto repeated = scrub_text_secrets(original, options);
    REQUIRE(std::holds_alternative<TextSecretScrubberReport>(repeated));
    CHECK(report_of(repeated).findings == report.findings);
    CHECK(report_of(repeated).redacted_preview == report.redacted_preview);
}

TEST_CASE("Text Secret Scrubber merges overlapping built-in and configured findings") {
    TextSecretScrubberOptions options;
    options.custom_patterns.push_back({"alice@example.org"});
    options.custom_patterns.push_back({"example"});
    const auto result = scrub_text_secrets("contact alice@example.org", options);
    REQUIRE(std::holds_alternative<TextSecretScrubberReport>(result));
    const auto& report = report_of(result);
    REQUIRE(report.findings.size() == 1U);
    CHECK(report.findings.front().start_byte == 8U);
    CHECK(report.findings.front().end_byte == 25U);
    CHECK(std::find(report.findings.front().kinds.begin(), report.findings.front().kinds.end(),
                    SecretKind::email_address) != report.findings.front().kinds.end());
    CHECK(std::find(report.findings.front().kinds.begin(), report.findings.front().kinds.end(),
                    SecretKind::custom_pattern) != report.findings.front().kinds.end());
    CHECK(report.redacted_preview == "contact [REDACTED]");
}

TEST_CASE("Text Secret Scrubber handles chained credential labels in one bounded pass") {
    std::string text;
    for (std::size_t index = 0; index < 20'001U; ++index) {
        text += "token=token=";
    }
    text += "final-secret-value";
    const auto result = scrub_text_secrets(text);
    REQUIRE(std::holds_alternative<TextSecretScrubberReport>(result));
    const auto& report = report_of(result);
    REQUIRE(report.findings.size() == 1U);
    CHECK(report.redacted_preview == "token=[REDACTED]");
}

TEST_CASE("Text Secret Scrubber does not treat arbitrary bracketed values as placeholders") {
    std::string text;
    for (std::size_t index = 0; index < 20'001U; ++index) {
        text += "token=<token=";
    }
    text += "sensitive-value>";
    const auto result = scrub_text_secrets(text);
    REQUIRE(std::holds_alternative<TextSecretScrubberReport>(result));
    const auto& report = report_of(result);
    REQUIRE(report.findings.size() == 1U);
    CHECK(report.redacted_preview == "token=[REDACTED]");

    const auto explicit_placeholder = scrub_text_secrets("token=<your-api-key>");
    REQUIRE(std::holds_alternative<TextSecretScrubberReport>(explicit_placeholder));
    CHECK(report_of(explicit_placeholder).findings.empty());
}

TEST_CASE("Text Secret Scrubber recognizes literal credentials and private key variants") {
    const std::string text = "token: abcdefghijklmnop\n"
                             "Authorization: Basic dXNlcjpwYXNzd29yZA==\n"
                             "-----BEGIN RSA PRIVATE KEY-----\nprivate bytes\n-----END RSA PRIVATE KEY-----\n"
                             "AKIA1234567890ABCDEF";
    const auto result = scrub_text_secrets(text);
    REQUIRE(std::holds_alternative<TextSecretScrubberReport>(result));
    const auto& report = report_of(result);
    CHECK(has_kind(report, SecretKind::access_token));
    CHECK(has_kind(report, SecretKind::credential));
    CHECK(has_kind(report, SecretKind::private_key));
    CHECK(has_kind(report, SecretKind::api_key));
    CHECK(report.redacted_preview.find("dXNlcjpwYXNzd29yZA==") == std::string::npos);
    CHECK(report.redacted_preview.find("1234567890ABCDEF") == std::string::npos);
}

TEST_CASE("Text Secret Scrubber recognizes fixed vendor token shapes without matching near misses") {
    // Assembled at runtime so this fixture never embeds a vendor-key-shaped literal.
    const std::string stripe_test_key = std::string{"sk_"} + "test_BQokikJOvBiI2HlWgH4olfQ2";
    const std::string stripe_restricted_key = std::string{"rk_"} + "live_abcdefghijklmnopqrstuvwx";
    const std::string text =
        "GitLab glpat-abcdefghij1234567890\n"
        "Stripe " + stripe_test_key + " " + stripe_restricted_key + "\n"
        "public Stripe key pk_live_TYooMQauvdEDq54NiTphI7jx\n"
        "short GitLab glpat-abcdefghij123456789\n"
        "long GitLab glpat-abcdefghij1234567890x\n"
        "bad GitLab character glpat-abcdefghij123456789!\n"
        "short Stripe sk_live_abcdefghijklmnopqrstuvw\n"
        "bad Stripe character rk_test_abcdefghijklmnopqrstuvw!\n"
        "embedded xglpat-abcdefghij1234567890";
    const auto result = scrub_text_secrets(text);
    REQUIRE(std::holds_alternative<TextSecretScrubberReport>(result));
    const auto& report = report_of(result);

    REQUIRE(report.findings.size() == 3U);
    CHECK(has_kind(report, SecretKind::access_token));
    CHECK(has_kind(report, SecretKind::api_key));
    CHECK(report.redacted_preview.find("glpat-abcdefghij1234567890\n") == std::string::npos);
    CHECK(report.redacted_preview.find(stripe_test_key) == std::string::npos);
    CHECK(report.redacted_preview.find(stripe_restricted_key) == std::string::npos);
    CHECK(report.redacted_preview.find("pk_live_TYooMQauvdEDq54NiTphI7jx") != std::string::npos);
    CHECK(report.redacted_preview.find("glpat-abcdefghij123456789") != std::string::npos);
    CHECK(report.redacted_preview.find("glpat-abcdefghij1234567890x") != std::string::npos);
    CHECK(report.redacted_preview.find("sk_live_abcdefghijklmnopqrstuvw") != std::string::npos);
    CHECK(report.redacted_preview.find("rk_test_abcdefghijklmnopqrstuvw!") != std::string::npos);
    CHECK(report.redacted_preview.find("xglpat-abcdefghij1234567890") != std::string::npos);
}

TEST_CASE("Text Secret Scrubber avoids common placeholders and numeric false positives") {
    const std::string text = "api_key=your_api_key password=change-me secret=<redacted> token=short\n"
                             "date 2024-12-31, count 1234567, mail test@localhost, marker sk-short";
    const auto result = scrub_text_secrets(text);
    REQUIRE(std::holds_alternative<TextSecretScrubberReport>(result));
    CHECK(report_of(result).findings.empty());
    CHECK(report_of(result).redacted_preview == text);
}

TEST_CASE("Text Secret Scrubber rejects oversized and invalid UTF-8 input") {
    const std::string oversized(nudglet::diagnostics::kTextSecretScrubberMaximumInputBytes + 1U, 'a');
    const auto too_large = scrub_text_secrets(oversized);
    REQUIRE(std::holds_alternative<OperationError>(too_large));
    CHECK(std::get<OperationError>(too_large).code == OperationErrorCode::invalid_input);

    const std::string invalid_utf8{"valid\xF0\x28\x8C\x28", 9U};
    const auto invalid = scrub_text_secrets(invalid_utf8);
    REQUIRE(std::holds_alternative<OperationError>(invalid));
    CHECK(std::get<OperationError>(invalid).code == OperationErrorCode::invalid_input);
    CHECK(std::get<OperationError>(invalid).message.find("offset 5") != std::string::npos);
}

TEST_CASE("Text Secret Scrubber bounds custom literal patterns") {
    TextSecretScrubberOptions too_many;
    too_many.custom_patterns.resize(nudglet::diagnostics::kTextSecretScrubberMaximumCustomPatterns + 1U,
                                    nudglet::diagnostics::SecretScrubberPattern{"identifier"});
    const auto count_result = scrub_text_secrets("ordinary text", too_many);
    REQUIRE(std::holds_alternative<OperationError>(count_result));
    CHECK(std::get<OperationError>(count_result).code == OperationErrorCode::invalid_input);

    TextSecretScrubberOptions short_pattern;
    short_pattern.custom_patterns.push_back({"x"});
    const auto short_pattern_result = scrub_text_secrets("x marks the spot", short_pattern);
    REQUIRE(std::holds_alternative<TextSecretScrubberReport>(short_pattern_result));
    CHECK(report_of(short_pattern_result).redacted_preview == "[REDACTED] marks the spot");

    TextSecretScrubberOptions bad_utf8_pattern;
    bad_utf8_pattern.custom_patterns.push_back({std::string{"abc\xFF", 4U}});
    const auto utf8_result = scrub_text_secrets("ordinary text", bad_utf8_pattern);
    REQUIRE(std::holds_alternative<OperationError>(utf8_result));
    CHECK(std::get<OperationError>(utf8_result).code == OperationErrorCode::invalid_input);

    TextSecretScrubberOptions too_many_pattern_bytes;
    for (char character = 'a'; character < 'a' + 17; ++character) {
        too_many_pattern_bytes.custom_patterns.push_back({std::string(256U, character)});
    }
    const auto total_bytes_result = scrub_text_secrets("ordinary text", too_many_pattern_bytes);
    REQUIRE(std::holds_alternative<OperationError>(total_bytes_result));
    CHECK(std::get<OperationError>(total_bytes_result).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Text Secret Scrubber honors a pre-requested cancellation") {
    std::stop_source stop_source;
    stop_source.request_stop();
    const auto result = scrub_text_secrets("password=hunter2", {}, stop_source.get_token());
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(std::get<OperationError>(result).code == OperationErrorCode::cancelled);
}
