// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/release_artifact_preflight.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stop_token>
#include <string>
#include <system_error>
#include <variant>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace {

using namespace nudglet::diagnostics;

class TemporaryPackage {
  public:
    TemporaryPackage() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root_ = std::filesystem::temp_directory_path() /
                std::filesystem::path("nudglet-release-preflight-" + std::to_string(stamp));
        std::filesystem::create_directories(root_);
    }

    ~TemporaryPackage() {
        std::error_code ignored;
        std::filesystem::remove_all(root_, ignored);
    }

    TemporaryPackage(const TemporaryPackage&) = delete;
    TemporaryPackage& operator=(const TemporaryPackage&) = delete;

    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }

    void write(std::string_view relative_path, std::string_view contents) const {
        const auto path = root_ / std::filesystem::path(relative_path);
        std::filesystem::create_directories(path.parent_path());
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        output.close();
        REQUIRE(output.good());
    }

    void write(std::string_view relative_path, const std::vector<unsigned char>& contents) const {
        const auto path = root_ / std::filesystem::path(relative_path);
        std::filesystem::create_directories(path.parent_path());
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(contents.data()),
                     static_cast<std::streamsize>(contents.size()));
        output.close();
        REQUIRE(output.good());
    }

  private:
    std::filesystem::path root_;
};

[[nodiscard]] ReleaseArtifactPreflightOptions valid_options() {
    ReleaseArtifactPreflightOptions options;
    options.platform = ReleaseArtifactPlatform::linux;
    options.architecture = ReleaseArtifactArchitecture::x86_64;
    options.expected_version = "1.2.3";
    options.required_runtime_libraries = {"libsample.so"};
    options.required_resources = {"share/app/resource.dat"};
    options.required_license_paths = {"LICENSE"};
    options.version_metadata = {{"VERSION", ReleaseArtifactVersionFormat::plain_text}};
    return options;
}

[[nodiscard]] ReleaseArtifactPreflightOptions
quiet_options(ReleaseArtifactPlatform platform = ReleaseArtifactPlatform::linux,
              ReleaseArtifactArchitecture architecture = ReleaseArtifactArchitecture::x86_64,
              ReleaseArtifactVersionFormat version_format = ReleaseArtifactVersionFormat::plain_text) {
    ReleaseArtifactPreflightOptions options;
    options.platform = platform;
    options.architecture = architecture;
    options.expected_version = "1.2.3";
    options.version_metadata = {{"VERSION", version_format}};
    return options;
}

[[nodiscard]] bool has_finding(const ReleaseArtifactPreflightReport& report,
                               ReleaseArtifactFindingKind kind) {
    for (const auto& finding : report.findings) {
        if (finding.kind == kind) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] ReleaseArtifactPreflightReport
report_of(const nudglet::OperationResult<ReleaseArtifactPreflightReport>& result) {
    REQUIRE(std::holds_alternative<ReleaseArtifactPreflightReport>(result));
    return std::get<ReleaseArtifactPreflightReport>(result);
}

void check_binary_architecture(ReleaseArtifactPlatform platform,
                               ReleaseArtifactArchitecture expected_architecture,
                               const std::vector<unsigned char>& bytes, bool matches) {
    TemporaryPackage package;
    package.write("VERSION", "1.2.3\n");
    package.write("LICENSE", "license text\n");
    package.write("payload.bin", bytes);

    const auto options = quiet_options(platform, expected_architecture);
    const auto report = report_of(preflight_release_artifact(package.root(), options));
    REQUIRE(has_finding(report, ReleaseArtifactFindingKind::incorrect_architecture) == !matches);
}

} // namespace

TEST_CASE("release artifact preflight verifies declared package contents", "[release-artifact]") {
    TemporaryPackage package;
    package.write("VERSION", "1.2.3\n");
    package.write("LICENSE", "license text\n");
    package.write("lib/libsample.so", "runtime bytes\n");
    package.write("share/app/resource.dat", "resource bytes\n");
    package.write("share/app/empty.marker", "");

    const auto report = report_of(preflight_release_artifact(package.root(), valid_options()));
    REQUIRE(report.files_scanned == 5U);
    REQUIRE_FALSE(report.architecture_checks_truncated);
    REQUIRE(report.package_size_bytes > 0U);
    REQUIRE_FALSE(has_finding(report, ReleaseArtifactFindingKind::missing_runtime_library));
    REQUIRE_FALSE(has_finding(report, ReleaseArtifactFindingKind::missing_resource));
    REQUIRE_FALSE(has_finding(report, ReleaseArtifactFindingKind::missing_license));
    REQUIRE_FALSE(has_finding(report, ReleaseArtifactFindingKind::missing_version_metadata));
    REQUIRE_FALSE(has_finding(report, ReleaseArtifactFindingKind::incorrect_version_metadata));
}

TEST_CASE("release artifact preflight reports missing files and wrong versions", "[release-artifact]") {
    TemporaryPackage package;
    package.write("VERSION.json", R"({"version":"9.9.9"})");
    auto options = valid_options();
    options.version_metadata = {{"VERSION.json", ReleaseArtifactVersionFormat::json}};

    const auto report = report_of(preflight_release_artifact(package.root(), options));
    REQUIRE(has_finding(report, ReleaseArtifactFindingKind::missing_runtime_library));
    REQUIRE(has_finding(report, ReleaseArtifactFindingKind::missing_resource));
    REQUIRE(has_finding(report, ReleaseArtifactFindingKind::missing_license));
    REQUIRE(has_finding(report, ReleaseArtifactFindingKind::incorrect_version_metadata));
}

TEST_CASE("release artifact preflight detects exact duplicate files and package size excess",
          "[release-artifact]") {
    TemporaryPackage package;
    package.write("VERSION", "1.2.3\n");
    package.write("LICENSE", "license text\n");
    package.write("lib/libsample.so", "identical payload\n");
    package.write("share/app/resource.dat", "identical payload\n");
    auto options = valid_options();
    options.maximum_package_size_bytes = 4U;

    const auto report = report_of(preflight_release_artifact(package.root(), options));
    REQUIRE(has_finding(report, ReleaseArtifactFindingKind::duplicate_file_contents));
    REQUIRE(has_finding(report, ReleaseArtifactFindingKind::excessive_package_size));
}

TEST_CASE("release artifact preflight checks target platform naming and resource limits",
          "[release-artifact]") {
    TemporaryPackage package;
    package.write("VERSION.txt", "1.2.3\n");
    package.write("LICENSE", "license\n");
    package.write("README", "one\n");
    package.write("readme", "two\n");
    package.write("CON.txt", "reserved\n");
    auto options = valid_options();
    options.platform = ReleaseArtifactPlatform::windows;
    options.version_metadata = {{"VERSION.txt", ReleaseArtifactVersionFormat::plain_text}};

    const auto naming_report = report_of(preflight_release_artifact(package.root(), options));
    // A case-insensitive filesystem stores README and readme as one entry, so the collision input
    // cannot exist there; the check is meaningful only where both names remain distinct.
    std::error_code equivalence_error;
    const bool case_distinct = !std::filesystem::equivalent(package.root() / "README",
                                                            package.root() / "readme", equivalence_error) &&
                               !equivalence_error;
    if (case_distinct) {
        REQUIRE(has_finding(naming_report, ReleaseArtifactFindingKind::platform_name_collision));
    } else {
        SUCCEED("Case-only distinct entries are unavailable on this filesystem.");
    }
    REQUIRE(has_finding(naming_report, ReleaseArtifactFindingKind::invalid_platform_name));

    options.maximum_entries = 2U;
    const auto limited_report = report_of(preflight_release_artifact(package.root(), options));
    REQUIRE(limited_report.scan_truncated);
}

TEST_CASE("release artifact preflight rejects unsafe expectations and symbolic package roots",
          "[release-artifact]") {
    TemporaryPackage package;
    auto options = valid_options();
    options.required_resources = {"../outside"};
    const auto invalid = preflight_release_artifact(package.root(), options);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(invalid));
    REQUIRE(std::get<nudglet::OperationError>(invalid).code == nudglet::OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    options = valid_options();
    const auto cancelled = preflight_release_artifact(package.root(), options, cancellation.get_token());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(cancelled));
    REQUIRE(std::get<nudglet::OperationError>(cancelled).code == nudglet::OperationErrorCode::cancelled);
}

TEST_CASE("release artifact preflight rejects an actual symbolic package root where supported",
          "[release-artifact][symlink]") {
    TemporaryPackage package;
    package.write("VERSION", "1.2.3\n");

    TemporaryPackage container;
    const auto link = container.root() / "package-link";
    std::error_code error;
    std::filesystem::create_directory_symlink(package.root(), link, error);
    if (error) {
        SUCCEED("Directory symbolic links are unavailable in this environment.");
        return;
    }

    const auto result = preflight_release_artifact(link, quiet_options());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    REQUIRE(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::invalid_input);
}

TEST_CASE("release artifact preflight counts symbolic links as scanned package entries where supported",
          "[release-artifact][symlink]") {
    TemporaryPackage package;
    package.write("VERSION", "1.2.3\n");
    package.write("LICENSE", "license text\n");
    package.write("target.txt", "target\n");
    package.write("other.txt", "other\n");

    std::error_code error;
    std::filesystem::create_symlink("target.txt", package.root() / "linked.txt", error);
    if (error) {
        SUCCEED("File symbolic links are unavailable in this environment.");
        return;
    }

    auto options = quiet_options();
    options.maximum_entries = 4U;
    const auto limited_report = report_of(preflight_release_artifact(package.root(), options));
    REQUIRE(limited_report.entries_scanned == 4U);
    REQUIRE(limited_report.scan_truncated);

    options.maximum_entries = 5U;
    const auto report = report_of(preflight_release_artifact(package.root(), options));
    REQUIRE(report.entries_scanned == 5U);
    REQUIRE_FALSE(report.scan_truncated);
    REQUIRE(has_finding(report, ReleaseArtifactFindingKind::symbolic_link));
}

#ifndef _WIN32
TEST_CASE("release artifact preflight counts special entries toward the scan limit", "[release-artifact]") {
    TemporaryPackage package;
    package.write("VERSION", "1.2.3\n");
    package.write("LICENSE", "license text\n");
    package.write("regular-a", "first\n");
    package.write("regular-b", "second\n");
    REQUIRE(::mkfifo((package.root() / "named-pipe").c_str(), 0600) == 0);

    auto options = quiet_options();
    options.maximum_entries = 4U;
    const auto limited_report = report_of(preflight_release_artifact(package.root(), options));
    REQUIRE(limited_report.entries_scanned == 4U);
    REQUIRE(limited_report.scan_truncated);

    options.maximum_entries = 5U;
    const auto report = report_of(preflight_release_artifact(package.root(), options));
    REQUIRE(report.entries_scanned == 5U);
    REQUIRE_FALSE(report.scan_truncated);
    REQUIRE(has_finding(report, ReleaseArtifactFindingKind::unreadable_entry));
}

TEST_CASE("release artifact preflight does not treat a POSIX backslash filename as a Windows path",
          "[release-artifact][platform-names]") {
    TemporaryPackage package;
    package.write("VERSION", "1.2.3\n");
    package.write("LICENSE", "license text\n");
    package.write("assets\\logo.svg", "<svg/>\n");

    auto options = quiet_options(ReleaseArtifactPlatform::windows, ReleaseArtifactArchitecture::x86_64);
    options.required_resources = {"assets/logo.svg"};
    const auto report = report_of(preflight_release_artifact(package.root(), options));
    REQUIRE(has_finding(report, ReleaseArtifactFindingKind::missing_resource));
}
#endif

TEST_CASE("release artifact preflight suppresses missing-content findings after a truncated scan",
          "[release-artifact][limits]") {
    TemporaryPackage package;
    package.write("first.txt", "first\n");
    package.write("second.txt", "second\n");

    auto options = valid_options();
    options.maximum_entries = 1U;
    const auto report = report_of(preflight_release_artifact(package.root(), options));
    REQUIRE(report.scan_truncated);
    REQUIRE(report.entries_scanned == 1U);
    REQUIRE_FALSE(has_finding(report, ReleaseArtifactFindingKind::missing_runtime_library));
    REQUIRE_FALSE(has_finding(report, ReleaseArtifactFindingKind::missing_resource));
    REQUIRE_FALSE(has_finding(report, ReleaseArtifactFindingKind::missing_license));
    REQUIRE_FALSE(has_finding(report, ReleaseArtifactFindingKind::missing_version_metadata));
}

TEST_CASE("release artifact preflight recognizes macOS dSYM debug artifacts", "[release-artifact]") {
    TemporaryPackage package;
    package.write("VERSION", "1.2.3\n");
    package.write("LICENSE", "license text\n");
    package.write("Nudglet.dSYM/Contents/Resources/DWARF/Nudglet", "debug symbols\n");

    const auto options = quiet_options(ReleaseArtifactPlatform::macos, ReleaseArtifactArchitecture::arm64);
    const auto report = report_of(preflight_release_artifact(package.root(), options));
    REQUIRE(has_finding(report, ReleaseArtifactFindingKind::unexpected_debug_binary));
}

TEST_CASE("release artifact preflight recognizes matching and mismatching PE, ELF, and Mach-O headers",
          "[release-artifact][architecture]") {
    std::vector<unsigned char> pe(70U, 0U);
    pe[0] = 'M';
    pe[1] = 'Z';
    pe[0x3CU] = 64U;
    pe[64U] = 'P';
    pe[65U] = 'E';
    pe[68U] = 0x64U;
    pe[69U] = 0x86U;
    check_binary_architecture(ReleaseArtifactPlatform::windows, ReleaseArtifactArchitecture::x86_64, pe,
                              true);
    pe[68U] = 0x4CU;
    pe[69U] = 0x01U;
    check_binary_architecture(ReleaseArtifactPlatform::windows, ReleaseArtifactArchitecture::x86_64, pe,
                              false);

    std::vector<unsigned char> elf(20U, 0U);
    elf[0] = 0x7FU;
    elf[1] = 'E';
    elf[2] = 'L';
    elf[3] = 'F';
    elf[4] = 2U;
    elf[5] = 1U;
    elf[18U] = 62U;
    check_binary_architecture(ReleaseArtifactPlatform::linux, ReleaseArtifactArchitecture::x86_64, elf, true);
    elf[18U] = 183U;
    elf[19U] = 0U;
    check_binary_architecture(ReleaseArtifactPlatform::linux, ReleaseArtifactArchitecture::x86_64, elf,
                              false);

    const std::vector<unsigned char> macho_arm64{0xCFU, 0xFAU, 0xEDU, 0xFEU, 0x0CU, 0x00U, 0x00U, 0x01U};
    check_binary_architecture(ReleaseArtifactPlatform::macos, ReleaseArtifactArchitecture::arm64, macho_arm64,
                              true);
    const std::vector<unsigned char> macho_x86_64{0xCFU, 0xFAU, 0xEDU, 0xFEU, 0x07U, 0x00U, 0x00U, 0x01U};
    check_binary_architecture(ReleaseArtifactPlatform::macos, ReleaseArtifactArchitecture::arm64,
                              macho_x86_64, false);
}

TEST_CASE("release artifact preflight ignores plist version keys inside comments", "[release-artifact]") {
    TemporaryPackage package;
    package.write("LICENSE", "license text\n");
    package.write("Info.plist", "<?xml version=\"1.0\"?><plist><dict>"
                                "<!-- <key>CFBundleShortVersionString</key><string>1.2.3</string> -->"
                                "<key>CFBundleVersion</key><string>9.9.9</string>"
                                "</dict></plist>");

    auto options = quiet_options(ReleaseArtifactPlatform::macos, ReleaseArtifactArchitecture::arm64,
                                 ReleaseArtifactVersionFormat::plist_xml);
    options.version_metadata = {{"Info.plist", ReleaseArtifactVersionFormat::plist_xml}};
    const auto report = report_of(preflight_release_artifact(package.root(), options));
    REQUIRE(has_finding(report, ReleaseArtifactFindingKind::incorrect_version_metadata));
}
