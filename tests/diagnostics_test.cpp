// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/drive_preflight.h"
#include "nudglet/diagnostics/file_identity.h"
#include "nudglet/operation/operation_result.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

class TemporaryDirectory {
  public:
    TemporaryDirectory() {
        const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() / ("nudglet-test-" + std::to_string(suffix));
        std::filesystem::create_directories(path_);
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  private:
    std::filesystem::path path_;
};

void write_bytes(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream output(path, std::ios::binary);
    REQUIRE(output);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(output.good());
}

} // namespace

TEST_CASE("File Identity Doctor matches content and reports extension mismatches") {
    TemporaryDirectory temporary_directory;
    const auto file_path = temporary_directory.path() / "report.txt";
    write_bytes(file_path, "%PDF-1.7\n");

    const auto result = nudglet::diagnostics::inspect_file_identity(file_path);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::FileIdentityReport>(result));
    const auto& report = std::get<nudglet::diagnostics::FileIdentityReport>(result);
    CHECK(report.state == nudglet::diagnostics::FileIdentityState::identified);
    CHECK(report.format_name == "PDF document");
    CHECK(report.actual_extension == ".txt");
    CHECK(report.extension_mismatch);
    CHECK(report.expected_extensions == std::vector<std::string>{".pdf"});
}

TEST_CASE("File Identity Doctor accepts a valid signature with a supported extension") {
    TemporaryDirectory temporary_directory;
    const auto file_path = temporary_directory.path() / "photo.PNG";
    const std::string png_signature{"\x89PNG\r\n\x1a\n", 8};
    write_bytes(file_path, png_signature);

    const auto result = nudglet::diagnostics::inspect_file_identity(file_path);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::FileIdentityReport>(result));
    const auto& report = std::get<nudglet::diagnostics::FileIdentityReport>(result);
    CHECK(report.format_name == "PNG image");
    CHECK_FALSE(report.extension_mismatch);
}

TEST_CASE("File Identity Doctor distinguishes truncated, empty, and unknown files") {
    TemporaryDirectory temporary_directory;
    const auto truncated_path = temporary_directory.path() / "partial.pdf";
    const auto incomplete_header_path = temporary_directory.path() / "incomplete-header.pdf";
    const auto empty_path = temporary_directory.path() / "empty.bin";
    const auto unknown_path = temporary_directory.path() / "data.bin";
    write_bytes(truncated_path, "%PDF");
    write_bytes(incomplete_header_path, "%PDF-");
    write_bytes(empty_path, "");
    write_bytes(unknown_path, "not a recognized signature");

    const auto truncated = nudglet::diagnostics::inspect_file_identity(truncated_path);
    const auto incomplete_header = nudglet::diagnostics::inspect_file_identity(incomplete_header_path);
    const auto empty = nudglet::diagnostics::inspect_file_identity(empty_path);
    const auto unknown = nudglet::diagnostics::inspect_file_identity(unknown_path);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::FileIdentityReport>(truncated));
    REQUIRE(std::holds_alternative<nudglet::diagnostics::FileIdentityReport>(incomplete_header));
    REQUIRE(std::holds_alternative<nudglet::diagnostics::FileIdentityReport>(empty));
    REQUIRE(std::holds_alternative<nudglet::diagnostics::FileIdentityReport>(unknown));
    CHECK(std::get<nudglet::diagnostics::FileIdentityReport>(truncated).state ==
          nudglet::diagnostics::FileIdentityState::probable_truncated_signature);
    CHECK(std::get<nudglet::diagnostics::FileIdentityReport>(incomplete_header).state ==
          nudglet::diagnostics::FileIdentityState::probable_truncated_signature);
    CHECK(std::get<nudglet::diagnostics::FileIdentityReport>(empty).state ==
          nudglet::diagnostics::FileIdentityState::empty);
    CHECK(std::get<nudglet::diagnostics::FileIdentityReport>(unknown).state ==
          nudglet::diagnostics::FileIdentityState::unknown);
}

TEST_CASE("File Identity Doctor requires the RIFF container signature for WebP") {
    TemporaryDirectory temporary_directory;
    const auto file_path = temporary_directory.path() / "image.webp";
    std::string false_marker(8, 'x');
    false_marker += "WEBP";
    write_bytes(file_path, false_marker);

    const auto result = nudglet::diagnostics::inspect_file_identity(file_path);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::FileIdentityReport>(result));
    CHECK(std::get<nudglet::diagnostics::FileIdentityReport>(result).state ==
          nudglet::diagnostics::FileIdentityState::unknown);
}

TEST_CASE("File Identity Doctor returns an explicit error for a missing path") {
    TemporaryDirectory temporary_directory;
    const auto result =
        nudglet::diagnostics::inspect_file_identity(temporary_directory.path() / "missing.pdf");

    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::not_found);
}

TEST_CASE("Drive Preflight detects Windows-invalid names and reserved devices") {
    nudglet::diagnostics::DrivePreflightOptions options;
    options.target = nudglet::diagnostics::DriveTarget::windows;

    const auto reserved = nudglet::diagnostics::validate_filename("CON.txt", options);
    const auto invalid = nudglet::diagnostics::validate_filename("bad:name.txt", options);
    const auto trailing = nudglet::diagnostics::validate_filename("trailing. ", options);

    CHECK(std::any_of(reserved.begin(), reserved.end(),
                      [](const auto& issue) { return issue.code == "reserved_windows_name"; }));
    CHECK(std::any_of(invalid.begin(), invalid.end(),
                      [](const auto& issue) { return issue.code == "invalid_windows_character"; }));
    CHECK(std::any_of(trailing.begin(), trailing.end(),
                      [](const auto& issue) { return issue.code == "trailing_dot_or_space"; }));
}

TEST_CASE("Drive Preflight scans a directory and applies configured FAT32 size limits") {
    TemporaryDirectory temporary_directory;
    const auto nested_directory = temporary_directory.path() / "nested";
    std::filesystem::create_directories(nested_directory);
    write_bytes(nested_directory / "small.bin", "1234");

    nudglet::diagnostics::DrivePreflightOptions options;
    options.target = nudglet::diagnostics::DriveTarget::fat32;
    options.max_file_size = 3;
    const auto result = nudglet::diagnostics::preflight_directory(temporary_directory.path(), options);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::DrivePreflightReport>(result));
    const auto& report = std::get<nudglet::diagnostics::DrivePreflightReport>(result);
    CHECK(report.files_scanned == 1);
    CHECK(report.directories_scanned == 1);
    CHECK(std::any_of(report.issues.begin(), report.issues.end(),
                      [](const auto& issue) { return issue.code == "fat32_file_too_large"; }));
}

TEST_CASE("Drive Preflight validates relative path limits") {
    nudglet::diagnostics::DrivePreflightOptions options;
    options.target = nudglet::diagnostics::DriveTarget::windows;
    options.max_path_length = 4;

    const auto issues = nudglet::diagnostics::validate_filename("folder/file.txt", options);

    CHECK(std::any_of(issues.begin(), issues.end(),
                      [](const auto& issue) { return issue.code == "path_too_long"; }));
}

TEST_CASE("Drive Preflight counts supplementary Unicode characters as two Windows path units") {
    nudglet::diagnostics::DrivePreflightOptions options;
    options.target = nudglet::diagnostics::DriveTarget::windows;
    options.max_component_length = 5;
    const auto filename = std::filesystem::path(u8"\U0001F680.txt");

    const auto issues = nudglet::diagnostics::validate_filename(filename, options);

    CHECK(std::any_of(issues.begin(), issues.end(),
                      [](const auto& issue) { return issue.code == "filename_too_long"; }));
}

TEST_CASE("Drive Preflight reports case collisions on case-sensitive source filesystems") {
    TemporaryDirectory temporary_directory;
    const auto lower_path = temporary_directory.path() / "report.txt";
    const auto upper_path = temporary_directory.path() / "REPORT.txt";
    write_bytes(lower_path, "one");
    if (std::filesystem::exists(upper_path)) {
        SKIP("The source filesystem is case-insensitive and cannot represent both names.");
    }
    write_bytes(upper_path, "two");

    nudglet::diagnostics::DrivePreflightOptions options;
    options.target = nudglet::diagnostics::DriveTarget::windows;
    const auto result = nudglet::diagnostics::preflight_directory(temporary_directory.path(), options);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::DrivePreflightReport>(result));
    const auto& report = std::get<nudglet::diagnostics::DrivePreflightReport>(result);
    CHECK(std::any_of(report.issues.begin(), report.issues.end(),
                      [](const auto& issue) { return issue.code == "case_collision"; }));
}

TEST_CASE("Drive Preflight bounds the memory used to track collision candidates") {
    TemporaryDirectory temporary_directory;
    write_bytes(temporary_directory.path() / "first.txt", "one");
    write_bytes(temporary_directory.path() / "second.txt", "two");

    nudglet::diagnostics::DrivePreflightOptions options;
    options.target = nudglet::diagnostics::DriveTarget::windows;
    options.max_collision_entries = 1;
    const auto result = nudglet::diagnostics::preflight_directory(temporary_directory.path(), options);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::DrivePreflightReport>(result));
    const auto& report = std::get<nudglet::diagnostics::DrivePreflightReport>(result);
    CHECK(report.collision_checks_truncated);
    CHECK(std::any_of(report.limitations.begin(), report.limitations.end(), [](const auto& limitation) {
        return limitation.find("Case-collision checking stopped") != std::string::npos;
    }));
}

TEST_CASE("Drive Preflight honors cancellation before enumerating the directory") {
    TemporaryDirectory temporary_directory;
    std::stop_source cancellation;
    cancellation.request_stop();

    const auto result =
        nudglet::diagnostics::preflight_directory(temporary_directory.path(), {}, cancellation.get_token());

    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::cancelled);
}
