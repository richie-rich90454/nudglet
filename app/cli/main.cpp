// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/capabilities/capability_registry.h"
#include "nudglet/diagnostics/drive_preflight.h"
#include "nudglet/diagnostics/file_identity.h"
#include "nudglet/diagnostics/natural_rewrite.h"
#include "nudglet/diagnostics/text_cleanup.h"
#include "nudglet/diagnostics/unicode_detective.h"
#include "nudglet/operation/operation_result.h"
#include "nudglet/platform/command_line.h"
#include "nudglet/utility/text_input.h"
#include "nudglet/utility/utf8.h"

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nlohmann::json;
using nudglet::diagnostics::DrivePreflightIssue;
using nudglet::diagnostics::DrivePreflightReport;
using nudglet::diagnostics::DriveTarget;
using nudglet::diagnostics::FileIdentityReport;
using nudglet::diagnostics::IssueSeverity;
using nudglet::diagnostics::UnicodeFinding;
using nudglet::diagnostics::UnicodeReport;

[[nodiscard]] json to_json(const nudglet::capabilities::CapabilityDescriptor& descriptor) {
    json input_formats = json::array();
    for (const auto format : descriptor.supported_input_formats) {
        input_formats.push_back(format);
    }
    json output_formats = json::array();
    for (const auto format : descriptor.supported_output_formats) {
        output_formats.push_back(format);
    }
    json platforms = json::array();
    for (const auto platform : descriptor.supported_platforms) {
        platforms.push_back(nudglet::capabilities::to_string(platform));
    }
    json permissions = json::array();
    for (const auto permission : descriptor.required_permissions) {
        permissions.push_back(nudglet::capabilities::to_string(permission));
    }
    json dependencies = json::array();
    for (const auto& dependency : descriptor.optional_dependencies) {
        dependencies.push_back({{"identifier", dependency.identifier}, {"optional", dependency.optional}});
    }
    return {{"id", descriptor.identifier},
            {"name", descriptor.name},
            {"category", nudglet::capabilities::to_string(descriptor.category)},
            {"description", descriptor.description},
            {"search_keywords", descriptor.search_keywords},
            {"supported_input_formats", std::move(input_formats)},
            {"supported_output_formats", std::move(output_formats)},
            {"supported_platforms", std::move(platforms)},
            {"required_permissions", std::move(permissions)},
            {"optional_dependencies", std::move(dependencies)},
            {"supports_batch", descriptor.supports_batch},
            {"supports_preview", descriptor.supports_preview},
            {"supports_cancellation", descriptor.supports_cancellation},
            {"reversibility", nudglet::capabilities::to_string(descriptor.reversibility)},
            {"documentation_reference", descriptor.documentation_reference},
            {"implementation_state", nudglet::capabilities::to_string(descriptor.implementation_state)},
            {"metadata_complete", descriptor.metadata_complete}};
}

[[nodiscard]] json to_json(const FileIdentityReport& report) {
    return {{"path", nudglet::utility::to_utf8(report.path.generic_u8string())},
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

[[nodiscard]] std::string code_point_text(std::uint32_t code_point) {
    std::ostringstream output;
    output << "U+" << std::uppercase << std::hex << std::setfill('0')
           << std::setw(code_point <= 0xFFFFU ? 4 : 6) << code_point;
    return output.str();
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    std::u8string encoded;
    encoded.reserve(value.size());
    for (const auto byte : value) {
        encoded.push_back(static_cast<char8_t>(static_cast<unsigned char>(byte)));
    }
    return std::filesystem::path(std::move(encoded));
}

[[nodiscard]] json to_json(const UnicodeFinding& finding) {
    return {{"kind", nudglet::diagnostics::to_string(finding.kind)},
            {"byte_offset", finding.byte_offset},
            {"byte_length", finding.byte_length},
            {"character_index", finding.character_index},
            {"code_point", code_point_text(finding.code_point)},
            {"unicode_name", finding.unicode_name},
            {"category", finding.category},
            {"explanation", finding.explanation}};
}

[[nodiscard]] json to_json(const UnicodeReport& report) {
    json findings = json::array();
    for (const auto& finding : report.findings) {
        findings.push_back(to_json(finding));
    }
    return {{"byte_count", report.byte_count},
            {"character_count", report.character_count},
            {"is_nfc_normalized", report.is_nfc_normalized},
            {"is_nfkc_normalized", report.is_nfkc_normalized},
            {"finding_count", report.finding_count},
            {"findings_truncated", report.findings_truncated},
            {"findings", std::move(findings)}};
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

    std::cout << nudglet::utility::to_utf8(report.path.generic_u8string()) << ": " << report.format_name
              << " (" << nudglet::diagnostics::to_string(report.state) << ")\n"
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

void print_unicode_report(const UnicodeReport& report, bool as_json) {
    if (as_json) {
        std::cout << to_json(report).dump(2) << '\n';
        return;
    }

    std::cout << "Checked " << report.character_count << " Unicode characters (" << report.byte_count
              << " UTF-8 bytes); NFC normalized: " << (report.is_nfc_normalized ? "yes" : "no")
              << ", NFKC normalized: " << (report.is_nfkc_normalized ? "yes" : "no") << ".\n";
    for (const auto& finding : report.findings) {
        std::cout << '[' << nudglet::diagnostics::to_string(finding.kind) << "] "
                  << code_point_text(finding.code_point) << ' ' << finding.unicode_name << " ("
                  << finding.category << ") at byte " << finding.byte_offset << ": " << finding.explanation
                  << '\n';
    }
    if (report.finding_count == 0 && report.is_nfc_normalized && report.is_nfkc_normalized) {
        std::cout << "No suspicious Unicode characters or normalization differences were found.\n";
    } else if (report.finding_count == 0) {
        std::cout << "The text has a normalization difference.\n";
    }
    if (report.findings_truncated) {
        std::cout << "Showing " << report.findings.size() << " of " << report.finding_count
                  << " findings; the display limit was reached.\n";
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

    auto arguments_result = nudglet::platform::utf8_command_line_arguments(argc, argv);
    if (const auto* error = std::get_if<nudglet::OperationError>(&arguments_result)) {
        std::cerr << error->message << '\n';
        return 2;
    }
    auto argument_storage = std::get<std::vector<std::string>>(std::move(arguments_result));
    std::vector<char*> argument_pointers;
    argument_pointers.reserve(argument_storage.size());
    for (auto& argument : argument_storage) {
        argument_pointers.push_back(argument.data());
    }
    argc = static_cast<int>(argument_pointers.size());
    argv = argument_pointers.data();

    CLI::App app{"Nudglet: small fixes, one shortcut away."};
    app.require_subcommand(1);

    auto* file_command = app.add_subcommand("file", "Inspect individual files.");
    file_command->require_subcommand(1);
    auto* identify_command =
        file_command->add_subcommand("identify", "Identify a file from its content signature.");
    std::string file_path_argument;
    bool identify_json = false;
    identify_command->add_option("path", file_path_argument, "File to inspect")->required();
    identify_command->add_flag("--json", identify_json, "Write structured JSON output.");
    identify_command->callback([&]() {
        const auto result = nudglet::diagnostics::inspect_file_identity(path_from_utf8(file_path_argument));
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
    std::string directory_path_argument;
    std::string target_name = "windows";
    std::size_t max_path_length = 0;
    std::uintmax_t max_file_size = 4'294'967'295ULL;
    bool preflight_json = false;
    portability_command->add_option("path", directory_path_argument, "Directory to inspect")->required();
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
        const auto result =
            nudglet::diagnostics::preflight_directory(path_from_utf8(directory_path_argument), options);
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

    auto* text_command = app.add_subcommand("text", "Inspect and diagnose text.");
    text_command->require_subcommand(1);
    auto* unicode_command =
        text_command->add_subcommand("unicode-detect", "Find unusual, invisible, and confusable Unicode.");
    std::optional<std::string> unicode_input;
    std::optional<std::string> unicode_file;
    bool unicode_stdin = false;
    bool unicode_json = false;
    unicode_command->add_option("text", unicode_input, "UTF-8 text to inspect.");
    unicode_command->add_option("--file", unicode_file, "Read UTF-8 text from a file.");
    unicode_command->add_flag("--stdin", unicode_stdin, "Read UTF-8 text from standard input.");
    unicode_command->add_flag("--json", unicode_json, "Write structured JSON output.");
    unicode_command->callback([&]() {
        const auto unicode_file_path =
            unicode_file.has_value() ? std::optional<std::filesystem::path>(path_from_utf8(*unicode_file))
                                     : std::nullopt;
        const nudglet::diagnostics::UnicodeInputRequest request{unicode_input, unicode_file_path,
                                                                unicode_stdin};
        const auto text_result = nudglet::diagnostics::read_unicode_input(request, std::cin);
        if (const auto* error = std::get_if<nudglet::OperationError>(&text_result)) {
            print_error(*error, unicode_json);
            operation_exit_code = 2;
            return;
        }

        const auto result = nudglet::diagnostics::inspect_unicode_text(std::get<std::string>(text_result));
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            print_error(*error, unicode_json);
            operation_exit_code = 2;
            return;
        }

        const auto& report = std::get<UnicodeReport>(result);
        print_unicode_report(report, unicode_json);
        if (report.finding_count != 0 || !report.is_nfc_normalized || !report.is_nfkc_normalized) {
            operation_exit_code = 1;
        }
    });

    auto* cleanup_command =
        text_command->add_subcommand("cleanup", "Normalize spacing and copied text formatting.");
    std::optional<std::string> cleanup_input;
    std::optional<std::string> cleanup_file;
    bool cleanup_stdin = false;
    bool cleanup_json = false;
    bool keep_copy_artifacts = false;
    bool keep_duplicate_lines = false;
    bool keep_wrapped_lines = false;
    std::string cleanup_quotes = "straight";
    cleanup_command->add_option("text", cleanup_input, "UTF-8 text to clean.");
    cleanup_command->add_option("--file", cleanup_file, "Read UTF-8 text from a regular file.");
    cleanup_command->add_flag("--stdin", cleanup_stdin, "Read UTF-8 text from standard input.");
    cleanup_command->add_option("--quotes", cleanup_quotes, "Quote output style: straight or preserve.")
        ->check(CLI::IsMember({"straight", "preserve"}));
    cleanup_command->add_flag("--keep-copy-artifacts", keep_copy_artifacts,
                              "Keep soft hyphens and zero-width copy artifacts.");
    cleanup_command->add_flag("--keep-duplicate-lines", keep_duplicate_lines,
                              "Keep adjacent duplicate non-empty lines.");
    cleanup_command->add_flag("--no-join-wrapped-lines", keep_wrapped_lines,
                              "Keep source line breaks between prose lines.");
    cleanup_command->add_flag("--json", cleanup_json, "Write cleaned text and change counts as JSON.");
    cleanup_command->callback([&]() {
        const auto cleanup_file_path =
            cleanup_file.has_value() ? std::optional<std::filesystem::path>(path_from_utf8(*cleanup_file))
                                     : std::nullopt;
        const nudglet::utility::TextInputRequest request{cleanup_input, cleanup_file_path, cleanup_stdin};
        const auto text_result = nudglet::utility::read_text_input(request, std::cin, "Text Cleanup");
        if (const auto* error = std::get_if<nudglet::OperationError>(&text_result)) {
            print_error(*error, cleanup_json);
            operation_exit_code = 2;
            return;
        }

        const nudglet::diagnostics::TextCleanupOptions options{
            .quote_style = cleanup_quotes == "preserve" ? nudglet::diagnostics::QuoteStyle::preserve
                                                        : nudglet::diagnostics::QuoteStyle::straight,
            .remove_copied_formatting_artifacts = !keep_copy_artifacts,
            .join_wrapped_lines = !keep_wrapped_lines,
            .remove_consecutive_duplicate_lines = !keep_duplicate_lines};
        const auto result = nudglet::diagnostics::cleanup_text(std::get<std::string>(text_result), options);
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            print_error(*error, cleanup_json);
            operation_exit_code = 2;
            return;
        }

        const auto& report = std::get<nudglet::diagnostics::TextCleanupReport>(result);
        if (cleanup_json) {
            std::cout << json{{"cleaned_text", report.cleaned_text},
                              {"input_bytes", report.input_bytes},
                              {"output_bytes", report.output_bytes},
                              {"changes", report.changes}}
                             .dump(2)
                      << '\n';
        } else {
            std::cout << report.cleaned_text;
        }
    });

    auto* rewrite_command =
        text_command->add_subcommand("rewrite", "Analyze writing and suggest deterministic clarity edits.");
    std::optional<std::string> rewrite_input;
    std::optional<std::string> rewrite_file;
    bool rewrite_stdin = false;
    bool rewrite_json = false;
    bool rewrite_text_only = false;
    rewrite_command->add_option("text", rewrite_input, "UTF-8 text to analyze and rewrite.");
    rewrite_command->add_option("--file", rewrite_file, "Read UTF-8 text from a regular file.");
    rewrite_command->add_flag("--stdin", rewrite_stdin, "Read UTF-8 text from standard input.");
    rewrite_command->add_flag("--json", rewrite_json, "Write analysis, findings, and preview as JSON.");
    rewrite_command->add_flag("--text-only", rewrite_text_only,
                              "Write only the deterministic rewritten preview.");
    rewrite_command->callback([&]() {
        if (rewrite_json && rewrite_text_only) {
            print_error(nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                                "Choose either --json or --text-only, not both."},
                        rewrite_json);
            operation_exit_code = 2;
            return;
        }
        const auto rewrite_file_path =
            rewrite_file.has_value() ? std::optional<std::filesystem::path>(path_from_utf8(*rewrite_file))
                                     : std::nullopt;
        const nudglet::utility::TextInputRequest request{rewrite_input, rewrite_file_path, rewrite_stdin};
        const auto text_result = nudglet::utility::read_text_input(request, std::cin, "Natural Rewrite");
        if (const auto* error = std::get_if<nudglet::OperationError>(&text_result)) {
            print_error(*error, rewrite_json);
            operation_exit_code = 2;
            return;
        }

        const auto result = nudglet::diagnostics::analyze_natural_rewrite(std::get<std::string>(text_result));
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            print_error(*error, rewrite_json);
            operation_exit_code = 2;
            return;
        }

        const auto& report = std::get<nudglet::diagnostics::NaturalRewriteReport>(result);
        if (rewrite_text_only) {
            std::cout << report.rewritten_text;
            return;
        }
        if (rewrite_json) {
            json findings = json::array();
            for (const auto& finding : report.findings) {
                findings.push_back(json{{"kind", nudglet::diagnostics::to_string(finding.kind)},
                                        {"byte_offset", finding.byte_offset},
                                        {"byte_length", finding.byte_length},
                                        {"original_text", finding.original_text},
                                        {"suggested_text", finding.suggested_text},
                                        {"explanation", finding.explanation},
                                        {"safe_to_apply", finding.safe_to_apply}});
            }
            std::cout << json{{"rewritten_text", report.rewritten_text},
                              {"input_bytes", report.input_bytes},
                              {"output_bytes", report.output_bytes},
                              {"word_count", report.word_count},
                              {"sentence_count", report.sentence_count},
                              {"average_sentence_words", report.average_sentence_words},
                              {"sentence_length_standard_deviation",
                               report.sentence_length_standard_deviation},
                              {"flesch_reading_ease", report.flesch_reading_ease.has_value()
                                                          ? json(*report.flesch_reading_ease)
                                                          : json(nullptr)},
                              {"flesch_kincaid_grade", report.flesch_kincaid_grade.has_value()
                                                           ? json(*report.flesch_kincaid_grade)
                                                           : json(nullptr)},
                              {"applied_suggestion_count", report.applied_suggestion_count},
                              {"findings_truncated", report.findings_truncated},
                              {"findings", std::move(findings)}}
                             .dump(2)
                      << '\n';
            return;
        }

        std::cout << "Natural Rewrite analysis\n"
                  << "Words: " << report.word_count << '\n'
                  << "Sentences: " << report.sentence_count << '\n'
                  << std::fixed << std::setprecision(1)
                  << "Average sentence length: " << report.average_sentence_words << " words\n"
                  << "Sentence length standard deviation: " << report.sentence_length_standard_deviation
                  << " words\n";
        if (report.flesch_reading_ease.has_value() && report.flesch_kincaid_grade.has_value()) {
            std::cout << "English readability estimate (syllable heuristic): Flesch "
                      << *report.flesch_reading_ease << ", grade " << *report.flesch_kincaid_grade << '\n';
        } else {
            std::cout << "English readability estimate: unavailable for this text.\n";
        }
        if (report.findings.empty()) {
            std::cout << "Suggestions: none found.\n";
        } else {
            std::cout << "Suggestions:\n";
            for (const auto& finding : report.findings) {
                std::cout << "- " << nudglet::diagnostics::to_string(finding.kind) << " at byte "
                          << finding.byte_offset << ": " << finding.explanation;
                if (finding.safe_to_apply) {
                    std::cout << " Suggested edit: ";
                    if (finding.suggested_text.empty()) {
                        std::cout << "remove the repeated span";
                    } else {
                        std::cout << std::quoted(finding.suggested_text);
                    }
                } else if (!finding.suggested_text.empty()) {
                    std::cout << " " << finding.suggested_text;
                }
                std::cout << '\n';
            }
        }
        if (report.findings_truncated) {
            std::cout << "Some findings were omitted because the report reached its safety limit.\n";
        }
        std::cout << "\nDeterministic preview:\n" << report.rewritten_text;
        if (report.rewritten_text.empty() || report.rewritten_text.back() != '\n') {
            std::cout << '\n';
        }
    });

    auto* capabilities_command = app.add_subcommand("capabilities", "Browse the capability catalog.");
    capabilities_command->require_subcommand(1);
    auto* capabilities_list = capabilities_command->add_subcommand("list", "List registered capabilities.");
    std::string capability_search;
    bool capabilities_json = false;
    capabilities_list->add_option("--search", capability_search, "Filter by name, description, or keyword.");
    capabilities_list->add_flag("--json", capabilities_json, "Write structured JSON output.");
    capabilities_list->callback([&]() {
        std::vector<const nudglet::capabilities::Capability*> matches;
        if (capability_search.empty()) {
            for (const auto& capability : nudglet::capabilities::all_capabilities()) {
                matches.push_back(&capability);
            }
        } else {
            matches = nudglet::capabilities::search_capabilities(capability_search);
        }

        if (capabilities_json) {
            json output = json::array();
            for (const auto* capability : matches) {
                output.push_back(to_json(capability->descriptor));
            }
            std::cout << output.dump(2) << '\n';
            return;
        }

        std::cout << "Found " << matches.size() << " of " << nudglet::capabilities::all_capabilities().size()
                  << " registered capabilities. Implementation states are shown per entry.\n";
        for (const auto* capability : matches) {
            const auto& descriptor = capability->descriptor;
            std::cout << descriptor.identifier << " | " << descriptor.name << " | "
                      << nudglet::capabilities::to_string(descriptor.implementation_state) << "\n  "
                      << descriptor.description << '\n';
        }
    });

    CLI11_PARSE(app, argc, argv);
    return operation_exit_code;
}
