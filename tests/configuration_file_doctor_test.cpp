// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/configuration_file_doctor.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::ConfigurationFileDoctorOptions;
using nudglet::diagnostics::ConfigurationFileDoctorReport;
using nudglet::diagnostics::ConfigurationFileDocument;
using nudglet::diagnostics::ConfigurationFileFormat;
using nudglet::diagnostics::ConfigurationFindingKind;
using nudglet::diagnostics::inspect_configuration_files;

ConfigurationFileDoctorReport report_of(const OperationResult<ConfigurationFileDoctorReport>& result) {
    REQUIRE(std::holds_alternative<ConfigurationFileDoctorReport>(result));
    return std::get<ConfigurationFileDoctorReport>(result);
}

OperationError error_of(const OperationResult<ConfigurationFileDoctorReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

bool has_kind(const ConfigurationFileDoctorReport& report, ConfigurationFindingKind kind) {
    for (const auto& finding : report.findings) {
        if (finding.kind == kind) {
            return true;
        }
    }
    return false;
}

std::size_t count_kind(const ConfigurationFileDoctorReport& report, ConfigurationFindingKind kind) {
    std::size_t count = 0U;
    for (const auto& finding : report.findings) {
        count += finding.kind == kind ? 1U : 0U;
    }
    return count;
}

TEST_CASE("Configuration File Doctor detects repeated keys in every supported format") {
    SECTION("JSON duplicate detection retains repeated names discarded by ordinary object parsing") {
        const std::array documents{ConfigurationFileDocument{"app.json", ConfigurationFileFormat::json,
                                                             "{\"server\":{\"port\":80,\"port\":81}}"}};
        const auto report = report_of(inspect_configuration_files(documents));
        REQUIRE(count_kind(report, ConfigurationFindingKind::duplicate_key) == 1U);
        CHECK(report.findings.front().relative_path == "app.json");
        CHECK(report.findings.front().key_path == "/server/port");
        CHECK(report.findings.front().line == 1U);
        CHECK(report.findings.front().column > 1U);
    }

    SECTION("YAML duplicate detection works for nested mappings") {
        const std::array documents{ConfigurationFileDocument{"app.yaml", ConfigurationFileFormat::yaml,
                                                             "server:\n  port: 80\n  port: 81\n"}};
        const auto report = report_of(inspect_configuration_files(documents));
        REQUIRE(count_kind(report, ConfigurationFindingKind::duplicate_key) == 1U);
        CHECK(report.findings.front().line == 3U);
        CHECK(report.findings.front().key_path == "/server/port");
    }

    SECTION("TOML parser rejects repeated assignments and reports them as duplicate keys") {
        const std::array documents{
            ConfigurationFileDocument{"app.toml", ConfigurationFileFormat::toml, "port = 80\nport = 81\n"}};
        const auto report = report_of(inspect_configuration_files(documents));
        REQUIRE(count_kind(report, ConfigurationFindingKind::duplicate_key) == 1U);
        CHECK_FALSE(has_kind(report, ConfigurationFindingKind::malformed_value));
    }

    SECTION("INI duplicates are scoped to their section") {
        const std::array documents{ConfigurationFileDocument{
            "app.ini", ConfigurationFileFormat::ini, "port=80\n[server]\nport=81\n[server]\nport=82\n"}};
        const auto report = report_of(inspect_configuration_files(documents));
        REQUIRE(count_kind(report, ConfigurationFindingKind::duplicate_key) == 1U);
        CHECK(report.findings.front().line == 5U);
        CHECK(report.findings.front().key_path == "/server/port");
    }

    SECTION("INI colon assignments participate in duplicate and type checks") {
        const std::array documents{ConfigurationFileDocument{
            "app.ini", ConfigurationFileFormat::ini, "[server]\nport: 70000\nport = 70001\n"}};
        const auto report = report_of(inspect_configuration_files(documents));
        CHECK(count_kind(report, ConfigurationFindingKind::duplicate_key) == 1U);
        CHECK(has_kind(report, ConfigurationFindingKind::incorrect_type));
    }

    SECTION(".env duplicates are reported without echoing values") {
        const std::array documents{ConfigurationFileDocument{".env", ConfigurationFileFormat::env,
                                                             "TOKEN=first-secret\nTOKEN=second-secret\n"}};
        const auto report = report_of(inspect_configuration_files(documents));
        REQUIRE(count_kind(report, ConfigurationFindingKind::duplicate_key) == 1U);
        CHECK(report.findings.front().message.find("secret") == std::string::npos);
        CHECK(report.findings.front().key_path == "/TOKEN");
    }
}

TEST_CASE("Configuration File Doctor reports malformed syntax without retaining source values") {
    SECTION("JSON parser errors are reported with safe source locations") {
        const std::array documents{
            ConfigurationFileDocument{"broken.json", ConfigurationFileFormat::json, "{\"port\": }"}};
        const auto report = report_of(inspect_configuration_files(documents));
        REQUIRE(count_kind(report, ConfigurationFindingKind::malformed_value) == 1U);
        CHECK(report.findings.front().relative_path == "broken.json");
        CHECK(report.findings.front().message.find("port") == std::string::npos);
    }

    SECTION("YAML and TOML syntax failures are reported rather than treated as absent settings") {
        const std::array documents{
            ConfigurationFileDocument{"broken.yaml", ConfigurationFileFormat::yaml, "items: [one, two\n"},
            ConfigurationFileDocument{"broken.toml", ConfigurationFileFormat::toml, "port = 0xGG\n"}};
        const auto report = report_of(inspect_configuration_files(documents));
        CHECK(count_kind(report, ConfigurationFindingKind::malformed_value) == 2U);
    }

    SECTION(".env lines require a valid assignment and closed simple quotes") {
        const std::array documents{ConfigurationFileDocument{".env", ConfigurationFileFormat::env,
                                                             "NO_EQUALS\nAPI_URL=\"unterminated\n"}};
        const auto report = report_of(inspect_configuration_files(documents));
        CHECK(count_kind(report, ConfigurationFindingKind::malformed_value) == 2U);
    }

    SECTION("An escaped final double quote does not close a .env value") {
        const std::array documents{ConfigurationFileDocument{
            ".env", ConfigurationFileFormat::env, "TOKEN=\"value\\\"\n"}};
        const auto report = report_of(inspect_configuration_files(documents));
        REQUIRE(count_kind(report, ConfigurationFindingKind::malformed_value) == 1U);
        // The generic message may say "value"; the quoted source fragment must never be echoed.
        CHECK(report.findings.front().message.find("\"value") == std::string::npos);
    }

    SECTION("Empty environment reference expressions are reported without echoing contents") {
        const std::array documents{ConfigurationFileDocument{
            "app.json", ConfigurationFileFormat::json, "{\"value\":\"${}\"}"}};
        const auto report = report_of(inspect_configuration_files(documents));
        REQUIRE(count_kind(report, ConfigurationFindingKind::malformed_value) == 1U);
        CHECK(report.findings.front().message.find("${}") == std::string::npos);
    }

    SECTION("INI malformed lines are isolated so later settings remain inspectable") {
        const std::array documents{ConfigurationFileDocument{"settings.ini", ConfigurationFileFormat::ini,
                                                             "[server]\nnot-an-assignment\nport=8080\n"}};
        const auto report = report_of(inspect_configuration_files(documents));
        CHECK(count_kind(report, ConfigurationFindingKind::malformed_value) == 1U);
        CHECK(count_kind(report, ConfigurationFindingKind::incorrect_type) == 0U);
        CHECK(report.files_inspected == 1U);
    }
}

TEST_CASE("Configuration File Doctor checks references, common types, project paths, and environment names") {
    const std::array documents{
        ConfigurationFileDocument{".env.production", ConfigurationFileFormat::env,
                                  "APP_ENV=development\nPORT=70000\nENABLED=maybe\n"},
        ConfigurationFileDocument{"service.json", ConfigurationFileFormat::json,
                                  "{\"token\":\"${MISSING_TOKEN}\",\"data_path\":\"missing.csv\","
                                  "\"outside_path\":\"../outside.txt\",\"service_url\":\"localhost\","
                                  "\"timeout\":-1,\"enabled\":\"sometimes\","
                                  "\"download_url\":\"https://?token=private-value\","
                                  "\"valid_url\":\"https://service.example/path\"}"}};
    ConfigurationFileDoctorOptions options;
    options.project_file_inventory_complete = true;
    options.project_relative_paths = {".env.production", "service.json", "README.md"};
    const auto report = report_of(inspect_configuration_files(documents, options));

    CHECK(has_kind(report, ConfigurationFindingKind::missing_reference));
    CHECK(has_kind(report, ConfigurationFindingKind::incorrect_type));
    CHECK(has_kind(report, ConfigurationFindingKind::invalid_path));
    CHECK(has_kind(report, ConfigurationFindingKind::inconsistent_environment_setting));
    bool invalid_url_found = false;
    bool valid_url_rejected = false;
    CHECK(report.input_bytes > 0U);
    CHECK(report.result_bytes > 0U);
    for (const auto& finding : report.findings) {
        CHECK(finding.message.find("MISSING_TOKEN") == std::string::npos);
        CHECK(finding.message.find("70000") == std::string::npos);
        CHECK(finding.message.find("private-value") == std::string::npos);
        invalid_url_found = invalid_url_found ||
                            (finding.kind == ConfigurationFindingKind::incorrect_type &&
                             finding.key_path == "/download_url");
        valid_url_rejected = valid_url_rejected ||
                             (finding.kind == ConfigurationFindingKind::incorrect_type &&
                              finding.key_path == "/valid_url");
    }
    CHECK(invalid_url_found);
    CHECK_FALSE(valid_url_rejected);
}

TEST_CASE("Configuration File Doctor resolves common environment reference operators safely") {
    const std::string source =
        "DEFINED=value\n"
        "MESSAGE=${MISSING:?sensitive diagnostic text} ${OPTIONAL:-fallback} ${DEFINED} "
        "$LEGACY \\$ESCAPED $$LITERAL\n"
        "MORE=${OPTIONAL_DEFAULT-fallback} ${OPTIONAL_ALT+value} ${OPTIONAL_ALT_COLON:+value} "
        "${REQUIRED?private message} ${REQUIRED_COLON:?private message}\n";
    const std::array documents{
        ConfigurationFileDocument{".env", ConfigurationFileFormat::env, source}};
    const auto report = report_of(inspect_configuration_files(documents));
    REQUIRE(count_kind(report, ConfigurationFindingKind::missing_reference) == 4U);
    for (const auto& finding : report.findings) {
        CHECK(finding.message.find("sensitive diagnostic text") == std::string::npos);
        CHECK(finding.message.find("MISSING") == std::string::npos);
        CHECK(finding.message.find("LEGACY") == std::string::npos);
    }
}

TEST_CASE("Configuration File Doctor treats local configuration as development") {
    const std::array documents{ConfigurationFileDocument{
        "config.local.env", ConfigurationFileFormat::env, "APP_ENV=development\n"}};
    const auto report = report_of(inspect_configuration_files(documents));
    CHECK_FALSE(has_kind(report, ConfigurationFindingKind::inconsistent_environment_setting));
}

TEST_CASE("Configuration File Doctor treats environment names as strings") {
    const std::array documents{ConfigurationFileDocument{
        "config.production.json", ConfigurationFileFormat::json, "{\"environment\":true}"}};
    const auto report = report_of(inspect_configuration_files(documents));
    CHECK(has_kind(report, ConfigurationFindingKind::incorrect_type));
    CHECK_FALSE(has_kind(report, ConfigurationFindingKind::inconsistent_environment_setting));
}

TEST_CASE("Configuration File Doctor keeps complex YAML keys private and type-aware") {
    SECTION("complex key contents never appear in report fields") {
        const std::array documents{ConfigurationFileDocument{
            "complex.yaml", ConfigurationFileFormat::yaml,
            "? { secret: VERY_PRIVATE_KEY_TEXT }\n: { port: 70000 }\n"}};
        const auto report = report_of(inspect_configuration_files(documents));
        REQUIRE(has_kind(report, ConfigurationFindingKind::incorrect_type));
        for (const auto& finding : report.findings) {
            CHECK(finding.relative_path.find("VERY_PRIVATE_KEY_TEXT") == std::string::npos);
            CHECK(finding.key_path.find("VERY_PRIVATE_KEY_TEXT") == std::string::npos);
            CHECK(finding.message.find("VERY_PRIVATE_KEY_TEXT") == std::string::npos);
        }
    }

    SECTION("quoted and typed scalar keys remain distinct") {
        const std::array documents{ConfigurationFileDocument{
            "typed-keys.yaml", ConfigurationFileFormat::yaml,
            "1: numeric\n\"1\": text\ntrue: boolean\n\"true\": text\n"}};
        const auto report = report_of(inspect_configuration_files(documents));
        CHECK_FALSE(has_kind(report, ConfigurationFindingKind::duplicate_key));
    }
}

TEST_CASE("Configuration File Doctor bounds retained value and path memory") {
    std::string key(3'000U, 'k');
    std::string document = "{\"" + key + "\":[";
    constexpr std::size_t item_count = 10'000U;
    for (std::size_t index = 0U; index < item_count; ++index) {
        if (index != 0U) {
            document.push_back(',');
        }
        document += "null";
    }
    document += "]}";
    const std::array documents{
        ConfigurationFileDocument{"large-paths.json", ConfigurationFileFormat::json, document}};
    const auto error = error_of(inspect_configuration_files(documents));
    CHECK(error.code == OperationErrorCode::invalid_input);
}

TEST_CASE("Configuration File Doctor supports declared environment names and incomplete path inventories") {
    SECTION("A supplied external environment name resolves a reference") {
        const std::array documents{
            ConfigurationFileDocument{"app.yaml", ConfigurationFileFormat::yaml, "token: ${INJECTED}\n"}};
        ConfigurationFileDoctorOptions options;
        options.known_environment_variable_names = {"INJECTED"};
        const auto report = report_of(inspect_configuration_files(documents, options));
        CHECK_FALSE(has_kind(report, ConfigurationFindingKind::missing_reference));
    }

    SECTION("Path existence is not guessed without a complete project inventory") {
        const std::array documents{ConfigurationFileDocument{"app.json", ConfigurationFileFormat::json,
                                                             "{\"data_path\":\"missing.csv\"}"}};
        const auto report = report_of(inspect_configuration_files(documents));
        CHECK_FALSE(has_kind(report, ConfigurationFindingKind::missing_reference));
        CHECK_FALSE(has_kind(report, ConfigurationFindingKind::invalid_path));
    }
}

TEST_CASE("Configuration File Doctor results are deterministic and obey limits") {
    SECTION("Finding order is stable across repeated inspections") {
        const std::array documents{
            ConfigurationFileDocument{"app.json", ConfigurationFileFormat::json,
                                      "{\"timeout\":-1,\"port\":70000,\"debug\":\"perhaps\"}"}};
        const auto first = report_of(inspect_configuration_files(documents));
        const auto second = report_of(inspect_configuration_files(documents));
        REQUIRE(first.findings.size() == second.findings.size());
        for (std::size_t index = 0U; index < first.findings.size(); ++index) {
            CHECK(first.findings[index].kind == second.findings[index].kind);
            CHECK(first.findings[index].relative_path == second.findings[index].relative_path);
            CHECK(first.findings[index].line == second.findings[index].line);
            CHECK(first.findings[index].key_path == second.findings[index].key_path);
        }
    }

    SECTION("Document size and unsafe relative names are rejected") {
        const std::string too_large(nudglet::diagnostics::kConfigurationDoctorMaximumDocumentBytes + 1U, 'x');
        const std::array oversized{
            ConfigurationFileDocument{"app.env", ConfigurationFileFormat::env, too_large}};
        CHECK(error_of(inspect_configuration_files(oversized)).code == OperationErrorCode::invalid_input);

        const std::array unsafe{
            ConfigurationFileDocument{"../secrets.env", ConfigurationFileFormat::env, "TOKEN=x\n"}};
        CHECK(error_of(inspect_configuration_files(unsafe)).code == OperationErrorCode::invalid_input);

        const std::array unsupported{ConfigurationFileDocument{
            "settings.xml", static_cast<ConfigurationFileFormat>(99), "<settings/>"}};
        CHECK(error_of(inspect_configuration_files(unsupported)).code == OperationErrorCode::invalid_input);
    }

    SECTION("Finding and result limits truncate reports deterministically") {
        const std::array documents{ConfigurationFileDocument{"app.json", ConfigurationFileFormat::json,
                                                             "{\"port\":70000,\"timeout\":-1}"}};
        ConfigurationFileDoctorOptions finding_options;
        finding_options.maximum_findings = 1U;
        const auto finding_limited = report_of(inspect_configuration_files(documents, finding_options));
        CHECK(finding_limited.findings.size() == 1U);
        CHECK(finding_limited.findings_truncated);

        ConfigurationFileDoctorOptions byte_options;
        byte_options.maximum_result_bytes = 1U;
        const auto byte_limited = report_of(inspect_configuration_files(documents, byte_options));
        CHECK(byte_limited.findings.empty());
        CHECK(byte_limited.findings_truncated);
        CHECK(byte_limited.result_truncated);
    }

    SECTION("Cancellation is returned as an operation error") {
        const std::array documents{
            ConfigurationFileDocument{"app.env", ConfigurationFileFormat::env, "PORT=8080\n"}};
        std::stop_source source;
        source.request_stop();
        CHECK(error_of(inspect_configuration_files(documents, {}, source.get_token())).code ==
              OperationErrorCode::cancelled);
    }
}

} // namespace
