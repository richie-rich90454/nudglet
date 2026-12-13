// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/dependency_sbom_auditor.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::audit_dependency_sbom;
using nudglet::diagnostics::DependencySbomComponent;
using nudglet::diagnostics::DependencySbomDocument;
using nudglet::diagnostics::DependencySbomFindingKind;
using nudglet::diagnostics::DependencySbomFormat;
using nudglet::diagnostics::DependencySbomLicenseStatus;
using nudglet::diagnostics::DependencySbomReport;
using nudglet::diagnostics::DependencySbomResolution;
using nudglet::diagnostics::DependencySbomScope;
using nudglet::diagnostics::DependencySbomUsage;

DependencySbomReport report_of(const OperationResult<DependencySbomReport>& result) {
    REQUIRE(std::holds_alternative<DependencySbomReport>(result));
    return std::get<DependencySbomReport>(result);
}

OperationError error_of(const OperationResult<DependencySbomReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

const DependencySbomComponent* find_component(const DependencySbomReport& report, std::string_view name) {
    for (const auto& component : report.components) {
        if (component.name == name) {
            return &component;
        }
    }
    return nullptr;
}

bool has_finding(const DependencySbomReport& report, DependencySbomFindingKind kind) {
    for (const auto& finding : report.findings) {
        if (finding.kind == kind) {
            return true;
        }
    }
    return false;
}

TEST_CASE("Dependency SBOM Auditor reconciles npm manifests and lockfile graph edges") {
    const std::array documents{
        DependencySbomDocument{
            "package.json", DependencySbomFormat::npm_package_json,
            R"({"name":"sample-app","version":"1.2.0","license":"MIT","dependencies":{"alpha":"^1.0.0"},"devDependencies":{"test-kit":"~2.0"}})"},
        DependencySbomDocument{
            "package-lock.json", DependencySbomFormat::npm_package_lock,
            R"({"name":"sample-app","lockfileVersion":3,"packages":{"":{"name":"sample-app","version":"1.2.0","license":"MIT","dependencies":{"alpha":"^1.0.0"},"devDependencies":{"test-kit":"~2.0"}},"node_modules/alpha":{"version":"1.4.0","license":"Apache-2.0","dependencies":{"leaf":"^3.0"}},"node_modules/alpha/node_modules/leaf":{"version":"3.2.1","license":"BSD-3-Clause"},"node_modules/test-kit":{"version":"2.1.0","dev":true,"license":"MIT"}}})"}};

    const auto report = report_of(audit_dependency_sbom(documents));
    CHECK(report.documents_inspected == 2U);
    CHECK(report.project_name == "sample-app");
    CHECK(report.project_version == "1.2.0");
    CHECK(report.project_license_status == DependencySbomLicenseStatus::declared_spdx_expression);
    CHECK(report.project_license_expression == "MIT");

    const auto* alpha = find_component(report, "alpha");
    REQUIRE(alpha != nullptr);
    CHECK(alpha->version == "1.4.0");
    CHECK(alpha->resolution == DependencySbomResolution::lockfile_resolved);
    CHECK(alpha->scope == DependencySbomScope::direct);
    CHECK(alpha->usage == DependencySbomUsage::required);
    CHECK(alpha->license_expression == "Apache-2.0");
    CHECK(alpha->purl == "pkg:npm/alpha@1.4.0");

    const auto* leaf = find_component(report, "leaf");
    REQUIRE(leaf != nullptr);
    CHECK(leaf->scope == DependencySbomScope::transitive);
    CHECK(leaf->resolution == DependencySbomResolution::lockfile_resolved);
    CHECK(
        std::any_of(report.relationships.begin(), report.relationships.end(), [&](const auto& relationship) {
            return relationship.from_id == alpha->id && relationship.to_id == leaf->id &&
                   relationship.resolved;
        }));

    const auto* test_kit = find_component(report, "test-kit");
    REQUIRE(test_kit != nullptr);
    CHECK(test_kit->usage == DependencySbomUsage::development);
    CHECK(test_kit->scope == DependencySbomScope::direct);
    CHECK_FALSE(has_finding(report, DependencySbomFindingKind::unresolved_dependency));
}

TEST_CASE("Dependency SBOM Auditor labels missing or unsupported licenses unresolved") {
    const std::array documents{
        DependencySbomDocument{"package.json", DependencySbomFormat::npm_package_json,
                               R"({"name":"app","dependencies":{"no-license":"1.0.0"}})"},
        DependencySbomDocument{
            "package-lock.json", DependencySbomFormat::npm_package_lock,
            R"({"lockfileVersion":3,"packages":{"":{"name":"app"},"node_modules/no-license":{"version":"1.0.0","license":"Custom-Private-License"}}})"}};
    const auto report = report_of(audit_dependency_sbom(documents));
    const auto* component = find_component(report, "no-license");
    REQUIRE(component != nullptr);
    CHECK(component->license_status == DependencySbomLicenseStatus::unresolved);
    CHECK_FALSE(component->license_expression.has_value());
    CHECK(has_finding(report, DependencySbomFindingKind::unresolved_license));
    for (const auto& finding : report.findings) {
        CHECK(finding.message.find("Custom-Private-License") == std::string::npos);
        CHECK(finding.message.find("no-license") == std::string::npos);
    }
}

TEST_CASE("Dependency SBOM Auditor parses Cargo and vcpkg inputs without resolving unsupported data") {
    const std::array documents{
        DependencySbomDocument{
            "rust/Cargo.toml", DependencySbomFormat::cargo_manifest,
            "[package]\nname = \"rust-app\"\nversion = \"0.1.0\"\nlicense = \"MIT OR Apache-2.0\"\n"
            "[dependencies]\nserde = \"1\"\n"},
        DependencySbomDocument{"rust/Cargo.lock", DependencySbomFormat::cargo_lock,
                               "version = 3\n\n[[package]]\nname = \"serde\"\nversion = \"1.0.0\"\n"
                               "source = \"registry+https://example.invalid\"\n"},
        DependencySbomDocument{
            "native/vcpkg.json", DependencySbomFormat::vcpkg_manifest,
            R"({"name":"native-app","version-string":"1.0.0","dependencies":["zlib",{"name":"openssl","version>=":"3.0.0"}]})"}};

    const auto report = report_of(audit_dependency_sbom(documents));
    CHECK(report.documents_inspected == 3U);
    CHECK(report.components.size() >= 3U);
    const auto* serde = find_component(report, "serde");
    REQUIRE(serde != nullptr);
    CHECK(serde->ecosystem == "cargo");
    CHECK(serde->resolution == DependencySbomResolution::lockfile_resolved);
    CHECK(serde->scope == DependencySbomScope::direct);
    CHECK(serde->license_status == DependencySbomLicenseStatus::unresolved);
    CHECK(find_component(report, "zlib") != nullptr);
    CHECK(find_component(report, "openssl") != nullptr);
}

TEST_CASE("Dependency SBOM Auditor retains local Cargo path dependencies and their graph") {
    constexpr std::string_view cargo_lock =
        "version = 4\n\n"
        "[[package]]\nname = \"workspace-app\"\nversion = \"0.1.0\"\n"
        "dependencies = [\"local-lib 0.1.0\"]\n\n"
        "[[package]]\nname = \"local-lib\"\nversion = \"0.1.0\"\n"
        "dependencies = [\"serde 1.0.0 (registry+https://github.com/rust-lang/crates.io-index)\"]\n\n"
        "[[package]]\nname = \"serde\"\nversion = \"1.0.0\"\n"
        "source = \"registry+https://github.com/rust-lang/crates.io-index\"\n";
    const std::array documents{
        DependencySbomDocument{"Cargo.lock", DependencySbomFormat::cargo_lock, cargo_lock}};
    const auto report = report_of(audit_dependency_sbom(documents));
    const auto* local = find_component(report, "local-lib");
    const auto* serde = find_component(report, "serde");
    REQUIRE(local != nullptr);
    REQUIRE(serde != nullptr);
    CHECK(local->scope == DependencySbomScope::direct);
    CHECK(serde->scope == DependencySbomScope::transitive);
    CHECK(std::any_of(report.relationships.begin(), report.relationships.end(), [&](const auto& edge) {
        return edge.from_id == "root" && edge.to_id == local->id && edge.resolved;
    }));
    CHECK(std::any_of(report.relationships.begin(), report.relationships.end(), [&](const auto& edge) {
        return edge.from_id == local->id && edge.to_id == serde->id && edge.resolved;
    }));
}

TEST_CASE("Dependency SBOM Auditor resolves dense same-name Cargo lockfile versions by index") {
    std::string cargo_lock = "version = 4\n\n[[package]]\nname = \"app\"\nversion = \"1.0.0\"\n";
    constexpr std::size_t package_count = 512U;
    cargo_lock += "dependencies = [\n";
    for (std::size_t index = 0U; index < package_count; ++index) {
        cargo_lock += "  \"shared 1.0." + std::to_string(index) + "\",\n";
    }
    cargo_lock += "]\n\n";
    for (std::size_t index = 0U; index < package_count; ++index) {
        cargo_lock += "[[package]]\nname = \"shared\"\nversion = \"1.0." + std::to_string(index) +
                      "\"\nsource = \"registry+https://example.invalid\"\n\n";
    }
    const std::array documents{
        DependencySbomDocument{"Cargo.lock", DependencySbomFormat::cargo_lock, cargo_lock}};
    const auto report = report_of(audit_dependency_sbom(documents));
    CHECK(report.components.size() == package_count);
    CHECK_FALSE(has_finding(report, DependencySbomFindingKind::unresolved_dependency));
    CHECK(std::count_if(report.relationships.begin(), report.relationships.end(), [](const auto& edge) {
              return edge.from_id == "root" && edge.resolved;
          }) == static_cast<std::ptrdiff_t>(package_count));
}

TEST_CASE("Dependency SBOM Auditor emits reproducible SPDX and CycloneDX JSON") {
    const std::array documents{DependencySbomDocument{
        "vcpkg.json", DependencySbomFormat::vcpkg_manifest,
        R"({"name":"demo","version-string":"1.0.0","license":"MIT","dependencies":["zlib"]})"}};
    const auto report = report_of(audit_dependency_sbom(documents));
    const auto cyclonedx_first = nudglet::diagnostics::generate_cyclonedx_json(report);
    const auto cyclonedx_second = nudglet::diagnostics::generate_cyclonedx_json(report);
    REQUIRE(std::holds_alternative<std::string>(cyclonedx_first));
    REQUIRE(std::holds_alternative<std::string>(cyclonedx_second));
    CHECK(std::get<std::string>(cyclonedx_first) == std::get<std::string>(cyclonedx_second));
    CHECK(std::get<std::string>(cyclonedx_first).find("CycloneDX") != std::string::npos);
    CHECK(std::get<std::string>(cyclonedx_first).find("zlib") != std::string::npos);

    const auto spdx = nudglet::diagnostics::generate_spdx_json(report, "2026-12-06T12:34:56Z");
    REQUIRE(std::holds_alternative<std::string>(spdx));
    CHECK(std::get<std::string>(spdx).find("SPDX-2.3") != std::string::npos);
    CHECK(std::get<std::string>(spdx).find("2026-12-06T12:34:56Z") != std::string::npos);
    CHECK(std::holds_alternative<OperationError>(
        nudglet::diagnostics::generate_spdx_json(report, "not-a-UTC-timestamp")));
}

TEST_CASE("Dependency SBOM exports reject malformed local license references and oversized fields") {
    SECTION("a local SPDX reference requires a nonempty valid identifier") {
        const std::array documents{DependencySbomDocument{"vcpkg.json", DependencySbomFormat::vcpkg_manifest,
                                                          R"({"name":"app","license":"LicenseRef-"})"}};
        const auto report = report_of(audit_dependency_sbom(documents));
        CHECK(report.project_license_status == DependencySbomLicenseStatus::unresolved);
        CHECK_FALSE(report.project_license_expression.has_value());
    }

    SECTION("caller-created reports are preflighted before export construction") {
        DependencySbomReport report;
        report.project_name = "app";
        DependencySbomComponent component;
        component.id = "component-1";
        component.ecosystem = std::string(5'000U, 'x');
        component.name = "package";
        report.components.push_back(std::move(component));
        const auto spdx = nudglet::diagnostics::generate_spdx_json(report, "2026-12-06T12:34:56Z");
        const auto cyclonedx = nudglet::diagnostics::generate_cyclonedx_json(report);
        REQUIRE(std::holds_alternative<OperationError>(spdx));
        REQUIRE(std::holds_alternative<OperationError>(cyclonedx));
        CHECK(std::get<OperationError>(spdx).code == OperationErrorCode::invalid_input);
        CHECK(std::get<OperationError>(cyclonedx).code == OperationErrorCode::invalid_input);
    }

    SECTION("large component counts are rejected before constructing export trees") {
        DependencySbomReport report;
        report.project_name = "app";
        constexpr std::size_t component_count = 9'000U;
        report.components.reserve(component_count);
        for (std::size_t index = 0U; index < component_count; ++index) {
            DependencySbomComponent component;
            component.id = "component-" + std::to_string(index);
            component.ecosystem = "npm";
            component.name = "package";
            report.components.push_back(std::move(component));
        }
        CHECK(std::holds_alternative<OperationError>(
            nudglet::diagnostics::generate_cyclonedx_json(report)));
    }
}

TEST_CASE("Dependency SBOM Auditor rejects unsafe, oversized, and duplicate inputs deterministically") {
    SECTION("relative paths and format declarations are validated") {
        const std::array unsafe{
            DependencySbomDocument{"../package.json", DependencySbomFormat::npm_package_json, "{}"}};
        CHECK(error_of(audit_dependency_sbom(unsafe)).code == OperationErrorCode::invalid_input);

        const std::array duplicate{
            DependencySbomDocument{"package.json", DependencySbomFormat::npm_package_json, "{}"},
            DependencySbomDocument{"package.json", DependencySbomFormat::npm_package_json, "{}"}};
        CHECK(error_of(audit_dependency_sbom(duplicate)).code == OperationErrorCode::invalid_input);
    }

    SECTION("a pre-cancelled request returns cancellation") {
        const std::array documents{
            DependencySbomDocument{"package.json", DependencySbomFormat::npm_package_json, "{}"}};
        std::stop_source stop;
        stop.request_stop();
        CHECK(error_of(audit_dependency_sbom(documents, {}, stop.get_token())).code ==
              OperationErrorCode::cancelled);
    }

    SECTION("output is deterministic for identical documents") {
        const std::array documents{DependencySbomDocument{"package.json",
                                                          DependencySbomFormat::npm_package_json,
                                                          R"({"name":"app","dependencies":{"alpha":"^1"}})"}};
        const auto first = report_of(audit_dependency_sbom(documents));
        const auto second = report_of(audit_dependency_sbom(documents));
        REQUIRE(first.findings.size() == second.findings.size());
        REQUIRE(first.components.size() == second.components.size());
        REQUIRE(first.relationships.size() == second.relationships.size());
        for (std::size_t index = 0U; index < first.components.size(); ++index) {
            CHECK(first.components[index].id == second.components[index].id);
            CHECK(first.components[index].name == second.components[index].name);
            CHECK(first.components[index].source_locator == second.components[index].source_locator);
        }
    }
}

} // namespace
