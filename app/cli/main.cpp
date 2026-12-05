// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/drive_preflight.h"
#include "nudglet/diagnostics/file_identity.h"
#include "nudglet/operation/operation_result.h"

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <string>
#include <variant>

namespace {

using nlohmann::json;
using nudglet::diagnostics::DrivePreflightIssue;
using nudglet::diagnostics::DrivePreflightReport;
using nudglet::diagnostics::DriveTarget;
using nudglet::diagnostics::FileIdentityReport;
using nudglet::diagnostics::IssueSeverity;

[[nodiscard]] std::string to_utf8(const std::filesystem::path& path) {
    const auto value = path.generic_u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] json to_json(const FileIdentityReport& report) {
    return {{"path", to_utf8(report.path)},
            {"state", nudglet::diagnostics::to_string(report.state)},
            {"format", report.format_name},
            {"expected_extensions", report.expected_extensions},
            {"actual_extension", report.actual_extension},
            {"extension_mismatch", report.extension_mismatch},
            {"explanation", report.explanation}};
}

[[nodiscard]] json to_json(const DrivePreflightIssue& issue) {
    return {{"path", issue.relative_path},
            {"code", issue.code},
            {"message", issue.message},
            {"severity", nudglet::diagnostics::to_string(issue.severity)}};
}

[[nodiscard]] json to_json(const DrivePreflightReport& report) {
    json issues = json::array();
    std::size_t errors = 0;
    std::size_t warnings = 0;
    for (const auto& issue : report.issues) {
        issues.push_back(to_json(issue));
        if (issue.severity == IssueSeverity::error) {
            ++errors;
        } else {
            ++warnings;
        }
    }

    return {{"target", nudglet::diagnostics::to_string(report.target)},
            {"files_scanned", report.files_scanned},
            {"directories_scanned", report.directories_scanned},
            {"error_count", errors},
            {"warning_count", warnings},
            {"issues_truncated", report.issues_truncated},
            {"collision_checks_truncated", report.collision_checks_truncated},
            {"issues", std::move(issues)},
            {"limitations", report.limitations}};
}

void print_error(const nudglet::OperationError& error, bool as_json) {
    if (as_json) {
        std::cout
            << json{{"error", {{"code", nudglet::to_string(error.code)}, {"message", error.message}}}}.dump(2)
            << '\n';
    }
    spdlog::error("{}: {}", nudglet::to_string(error.code), error.message);
}

void print_identity(const FileIdentityReport& report, bool as_json) {
    if (as_json) {
        std::cout << to_json(report).dump(2) << '\n';
        return;
    }

    std::cout << to_utf8(report.path) << ": " << report.format_name << " ("
              << nudglet::diagnostics::to_string(report.state) << ")\n"
              << report.explanation << '\n';
    if (report.extension_mismatch) {
        std::cout << "Actual extension: " << report.actual_extension << "\nExpected: ";
        for (std::size_t index = 0; index < report.expected_extensions.size(); ++index) {
            if (index != 0) {
                std::cout << ", ";
            }
            std::cout << report.expected_extensions[index];
        }
        std::cout << '\n';
    }
}

void print_preflight(const DrivePreflightReport& report, bool as_json) {
    if (as_json) {
        std::cout << to_json(report).dump(2) << '\n';
        return;
    }

    std::cout << "Checked " << report.files_scanned << " files and " << report.directories_scanned
              << " directories for " << nudglet::diagnostics::to_string(report.target) << ".\n";
    for (const auto& issue : report.issues) {
        std::cout << '[' << nudglet::diagnostics::to_string(issue.severity) << "] " << issue.relative_path
                  << ": " << issue.message << '\n';
    }
    if (report.issues.empty()) {
        std::cout << "No compatibility issues were found by the enabled checks.\n";
    }
    for (const auto& limitation : report.limitations) {
        std::cout << "Limitation: " << limitation << '\n';
    }
    if (report.issues_truncated) {
        std::cout << "The issue limit was reached; additional findings were not retained.\n";
    }
}

[[nodiscard]] DriveTarget parse_target(const std::string& value) {
    if (value == "windows") {
        return DriveTarget::windows;
    }
    if (value == "macos") {
        return DriveTarget::macos;
    }
    if (value == "linux") {
        return DriveTarget::linux;
    }
    return DriveTarget::fat32;
}

} // namespace

int main(int argc, char** argv) {
    spdlog::set_level(spdlog::level::warn);
    int operation_exit_code = 0;

    CLI::App app{"Nudglet: small fixes, one shortcut away."};
    app.require_subcommand(1);

    auto* file_command = app.add_subcommand("file", "Inspect individual files.");
    file_command->require_subcommand(1);
    auto* identify_command =
        file_command->add_subcommand("identify", "Identify a file from its content signature.");
    std::filesystem::path file_path;
    bool identify_json = false;
    identify_command->add_option("path", file_path, "File to inspect")->required();
    identify_command->add_flag("--json", identify_json, "Write structured JSON output.");
    identify_command->callback([&]() {
        const auto result = nudglet::diagnostics::inspect_file_identity(file_path);
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            print_error(*error, identify_json);
            operation_exit_code = 2;
            return;
        }
        const auto& report = std::get<FileIdentityReport>(result);
        print_identity(report, identify_json);
        if (report.state == nudglet::diagnostics::FileIdentityState::unknown ||
            report.state == nudglet::diagnostics::FileIdentityState::empty ||
            report.state == nudglet::diagnostics::FileIdentityState::probable_truncated_signature ||
            report.extension_mismatch) {
            operation_exit_code = 2;
        }
    });

    auto* files_command = app.add_subcommand("files", "Inspect filesystems and directory trees.");
    files_command->require_subcommand(1);
    auto* portability_command = files_command->add_subcommand(
        "portability-check", "Check a directory against a destination filesystem profile.");
    std::filesystem::path directory_path;
    std::string target_name = "windows";
    std::size_t max_path_length = 0;
    std::uintmax_t max_file_size = 4'294'967'295ULL;
    bool preflight_json = false;
    portability_command->add_option("path", directory_path, "Directory to inspect")->required();
    portability_command->add_option("--target", target_name, "windows, macos, linux, or fat32")
        ->check(CLI::IsMember({"windows", "macos", "linux", "fat32"}));
    portability_command->add_option("--max-path", max_path_length,
                                    "Override the destination path-length limit.");
    portability_command->add_option("--max-file-size", max_file_size, "Override the per-file size limit.");
    portability_command->add_flag("--json", preflight_json, "Write structured JSON output.");
    portability_command->callback([&]() {
        nudglet::diagnostics::DrivePreflightOptions options;
        options.target = parse_target(target_name);
        options.max_path_length = max_path_length;
        options.max_file_size = max_file_size;
        const auto result = nudglet::diagnostics::preflight_directory(directory_path, options);
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            print_error(*error, preflight_json);
            operation_exit_code = 2;
            return;
        }

        const auto& report = std::get<DrivePreflightReport>(result);
        print_preflight(report, preflight_json);
        if (std::any_of(report.issues.begin(), report.issues.end(),
                        [](const auto& issue) { return issue.severity == IssueSeverity::error; })) {
            operation_exit_code = 1;
        }
    });

    CLI11_PARSE(app, argc, argv);
    return operation_exit_code;
}
