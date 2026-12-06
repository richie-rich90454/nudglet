// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/capabilities/capability_registry.h"
#include "nudglet/diagnostics/citation_auditor.h"
#include "nudglet/diagnostics/csv_repair.h"
#include "nudglet/diagnostics/drive_preflight.h"
#include "nudglet/diagnostics/email_thread_cleaner.h"
#include "nudglet/diagnostics/file_identity.h"
#include "nudglet/diagnostics/markdown_asset_auditor.h"
#include "nudglet/diagnostics/markdown_repair.h"
#include "nudglet/diagnostics/natural_rewrite.h"
#include "nudglet/diagnostics/terminology_auditor.h"
#include "nudglet/diagnostics/text_cleanup.h"
#include "nudglet/diagnostics/text_compare.h"
#include "nudglet/diagnostics/text_secret_scrubber.h"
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
#include <initializer_list>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nlohmann::json;
using nudglet::diagnostics::CitationAuditReport;
using nudglet::diagnostics::CitationFinding;
using nudglet::diagnostics::CitationNetworkCheck;
using nudglet::diagnostics::DrivePreflightIssue;
using nudglet::diagnostics::DrivePreflightReport;
using nudglet::diagnostics::DriveTarget;
using nudglet::diagnostics::FileIdentityReport;
using nudglet::diagnostics::IssueSeverity;
using nudglet::diagnostics::MarkdownAssetAuditReport;
using nudglet::diagnostics::MarkdownAssetFinding;
using nudglet::diagnostics::MarkdownFinding;
using nudglet::diagnostics::MarkdownRepairReport;
using nudglet::diagnostics::TerminologyAuditReport;
using nudglet::diagnostics::TerminologyFinding;
using nudglet::diagnostics::TextChange;
using nudglet::diagnostics::TextCompareGranularity;
using nudglet::diagnostics::TextCompareReport;
using nudglet::diagnostics::TextMergePreview;
using nudglet::diagnostics::TextThreeWayMergeReport;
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

[[nodiscard]] nudglet::OperationResult<std::string>
read_named_text_source(const std::optional<std::string>& argument, const std::optional<std::string>& file,
                       std::string_view operation_name) {
    const auto file_path =
        file.has_value() ? std::optional<std::filesystem::path>(path_from_utf8(*file)) : std::nullopt;
    const nudglet::utility::TextInputRequest request{argument, file_path, false};
    return nudglet::utility::read_text_input(request, std::cin, operation_name);
}

[[nodiscard]] nudglet::OperationResult<TextCompareGranularity>
parse_text_compare_granularity(std::string_view value) {
    if (value == "word") {
        return TextCompareGranularity::word;
    }
    if (value == "sentence") {
        return TextCompareGranularity::sentence;
    }
    if (value == "paragraph") {
        return TextCompareGranularity::paragraph;
    }
    return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                   "Choose word, sentence, or paragraph comparison granularity."};
}

[[nodiscard]] json to_json(const TextChange& change) {
    return {{"id", change.id},
            {"group_id", change.group_id},
            {"kind", nudglet::diagnostics::to_string(change.kind)},
            {"original_offset", change.original_offset},
            {"original_length", change.original_length},
            {"revision_offset", change.revision_offset},
            {"revision_length", change.revision_length},
            {"original_text", change.original_text},
            {"revision_text", change.revision_text}};
}

[[nodiscard]] json to_json(const TextCompareReport& report) {
    json changes = json::array();
    for (const auto& change : report.changes) {
        changes.push_back(to_json(change));
    }
    return {{"original_bytes", report.original_bytes},
            {"revision_bytes", report.revision_bytes},
            {"granularity", nudglet::diagnostics::to_string(report.granularity)},
            {"change_count", report.changes.size()},
            {"group_count", report.group_count},
            {"changes", std::move(changes)}};
}

[[nodiscard]] json to_json(const TextMergePreview& preview) {
    return {{"merged_preview", preview.merged_text},
            {"accepted_change_count", preview.accepted_change_count},
            {"rejected_change_count", preview.rejected_change_count}};
}

[[nodiscard]] json to_json(const TextThreeWayMergeReport& report) {
    json conflicts = json::array();
    for (const auto& conflict : report.conflicts) {
        conflicts.push_back({{"original_offset", conflict.original_offset},
                             {"original_length", conflict.original_length},
                             {"local_change_id", conflict.local_change_id},
                             {"incoming_change_id", conflict.incoming_change_id},
                             {"original_text", conflict.original_text},
                             {"local_text", conflict.local_text},
                             {"incoming_text", conflict.incoming_text}});
    }
    return {{"merged_preview", report.merged_preview},
            {"applied_local_change_count", report.applied_local_change_count},
            {"applied_incoming_change_count", report.applied_incoming_change_count},
            {"conflict_count", report.conflicts.size()},
            {"conflicts", std::move(conflicts)}};
}

[[nodiscard]] json to_json(const CitationFinding& finding) {
    return {{"kind", nudglet::diagnostics::to_string(finding.kind)},
            {"byte_offset", finding.byte_offset},
            {"byte_length", finding.byte_length},
            {"found_text", finding.found_text},
            {"explanation", finding.explanation}};
}

[[nodiscard]] json to_json(const CitationAuditReport& report) {
    json findings = json::array();
    for (const auto& finding : report.findings) {
        findings.push_back(to_json(finding));
    }
    return {{"input_bytes", report.input_bytes},
            {"citation_count", report.citation_count},
            {"reference_count", report.reference_count},
            {"doi_count", report.doi_count},
            {"citation_style", nudglet::diagnostics::to_string(report.citation_style)},
            {"findings_truncated", report.findings_truncated},
            {"findings", std::move(findings)}};
}

[[nodiscard]] json to_json(const MarkdownFinding& finding) {
    return {{"kind", nudglet::diagnostics::to_string(finding.kind)},
            {"byte_offset", finding.byte_offset},
            {"byte_length", finding.byte_length},
            {"line", finding.line},
            {"repaired", finding.repaired},
            {"explanation", finding.explanation}};
}

[[nodiscard]] json to_json(const MarkdownRepairReport& report) {
    json findings = json::array();
    for (const auto& finding : report.findings) {
        findings.push_back(to_json(finding));
    }
    return {{"repaired_text", report.repaired_text},
            {"input_bytes", report.input_bytes},
            {"output_bytes", report.output_bytes},
            {"repair_count", report.repair_count},
            {"findings_truncated", report.findings_truncated},
            {"findings", std::move(findings)}};
}

[[nodiscard]] json to_json(const MarkdownAssetFinding& finding) {
    return {{"kind", nudglet::diagnostics::to_string(finding.kind)},
            {"source_path", finding.source_path},
            {"target", finding.target},
            {"line", finding.line},
            {"explanation", finding.explanation}};
}

[[nodiscard]] json to_json(const MarkdownAssetAuditReport& report) {
    json findings = json::array();
    for (const auto& finding : report.findings) {
        findings.push_back(to_json(finding));
    }
    return {{"markdown_files_scanned", report.markdown_files_scanned},
            {"image_assets_scanned", report.image_assets_scanned},
            {"references_scanned", report.references_scanned},
            {"findings_truncated", report.findings_truncated},
            {"references_truncated", report.references_truncated},
            {"findings", std::move(findings)},
            {"limitations", report.limitations}};
}

[[nodiscard]] json to_json(const CitationNetworkCheck& check) {
    return {{"target_kind", nudglet::diagnostics::to_string(check.target_kind)},
            {"status", nudglet::diagnostics::to_string(check.status)},
            {"target", check.target},
            {"final_url", check.final_url},
            {"http_status", check.http_status},
            {"redirect_count", check.redirect_count},
            {"explanation", check.explanation}};
}

void print_text_compare_report(const TextCompareReport& report) {
    std::cout << "Compared at " << nudglet::diagnostics::to_string(report.granularity)
              << " granularity: " << report.changes.size() << " changes in " << report.group_count
              << " groups.\n";
    for (const auto& change : report.changes) {
        std::cout << '[' << change.id << ", group " << change.group_id << "] "
                  << nudglet::diagnostics::to_string(change.kind) << " at original byte "
                  << change.original_offset << ": " << std::quoted(change.original_text) << " -> "
                  << std::quoted(change.revision_text) << '\n';
    }
    if (report.changes.empty()) {
        std::cout << "The revisions are identical.\n";
    }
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

[[nodiscard]] nudglet::OperationResult<nudglet::diagnostics::TerminologyGlossary>
parse_terminology_glossary(const json& value) {
    using nudglet::diagnostics::TerminologyAbbreviation;
    using nudglet::diagnostics::TerminologyEntry;
    using nudglet::diagnostics::TerminologyGlossary;

    if (!value.is_object()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "The terminology glossary root must be a JSON object."};
    }
    const auto reject_unknown_keys = [](const json& object, std::initializer_list<std::string_view> allowed,
                                        std::string_view description) -> std::optional<std::string> {
        for (auto iterator = object.begin(); iterator != object.end(); ++iterator) {
            const auto key = std::string_view(iterator.key());
            if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) {
                return "The " + std::string(description) + " contains an unsupported field.";
            }
        }
        return std::nullopt;
    };
    if (const auto error =
            reject_unknown_keys(value, {"terms", "abbreviations", "known_abbreviations"}, "glossary root");
        error.has_value()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input, *error};
    }
    TerminologyGlossary glossary;
    std::size_t parsed_form_count = 0;
    const auto parse_array = [&](std::string_view field, std::size_t maximum_items,
                                 auto&& parse_item) -> std::optional<std::string> {
        const auto key = std::string(field);
        if (!value.contains(key)) {
            return std::nullopt;
        }
        const auto& array = value.at(key);
        if (!array.is_array()) {
            return "The glossary field '" + key + "' must be an array.";
        }
        if (array.size() > maximum_items) {
            return "The glossary field '" + key + "' exceeds its " + std::to_string(maximum_items) +
                   "-item limit.";
        }
        for (std::size_t index = 0; index < array.size(); ++index) {
            if (const auto error = parse_item(array[index], index); error.has_value()) {
                return error;
            }
        }
        return std::nullopt;
    };

    if (const auto error = parse_array(
            "terms", nudglet::diagnostics::kTerminologyMaximumEntries,
            [&](const json& item, std::size_t index) -> std::optional<std::string> {
                if (!item.is_object()) {
                    return "Glossary term " + std::to_string(index) + " must be an object.";
                }
                if (const auto error = reject_unknown_keys(
                        item, {"preferred", "variants", "enforce_capitalization"}, "glossary term");
                    error.has_value()) {
                    return error;
                }
                if (!item.is_object() || !item.contains("preferred") || !item.at("preferred").is_string()) {
                    return "Glossary term " + std::to_string(index) + " needs a string 'preferred' value.";
                }
                TerminologyEntry entry;
                entry.preferred_term = item.at("preferred").get<std::string>();
                if (++parsed_form_count > nudglet::diagnostics::kTerminologyMaximumForms) {
                    return "The glossary exceeds the terminology form limit.";
                }
                if (item.contains("variants")) {
                    if (!item.at("variants").is_array()) {
                        return "Glossary term " + std::to_string(index) +
                               " has a non-array 'variants' field.";
                    }
                    if (item.at("variants").size() >= nudglet::diagnostics::kTerminologyMaximumForms) {
                        return "A glossary term exceeds the terminology form limit.";
                    }
                    for (const auto& variant : item.at("variants")) {
                        if (!variant.is_string()) {
                            return "Every glossary variant must be a string.";
                        }
                        if (++parsed_form_count > nudglet::diagnostics::kTerminologyMaximumForms) {
                            return "The glossary exceeds the terminology form limit.";
                        }
                        entry.variants.push_back(variant.get<std::string>());
                    }
                }
                if (item.contains("enforce_capitalization")) {
                    if (!item.at("enforce_capitalization").is_boolean()) {
                        return "Glossary field 'enforce_capitalization' must be a boolean.";
                    }
                    entry.enforce_capitalization = item.at("enforce_capitalization").get<bool>();
                }
                glossary.terms.push_back(std::move(entry));
                return std::nullopt;
            });
        error.has_value()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input, *error};
    }
    if (const auto error = parse_array(
            "abbreviations", nudglet::diagnostics::kTerminologyMaximumEntries,
            [&](const json& item, std::size_t index) -> std::optional<std::string> {
                if (!item.is_object()) {
                    return "Glossary abbreviation " + std::to_string(index) + " must be an object.";
                }
                if (const auto error =
                        reject_unknown_keys(item, {"abbreviation", "definition"}, "glossary abbreviation");
                    error.has_value()) {
                    return error;
                }
                if (!item.is_object() || !item.contains("abbreviation") ||
                    !item.at("abbreviation").is_string() || !item.contains("definition") ||
                    !item.at("definition").is_string()) {
                    return "Glossary abbreviation " + std::to_string(index) +
                           " needs string 'abbreviation' and 'definition' values.";
                }
                glossary.abbreviations.push_back(TerminologyAbbreviation{
                    item.at("abbreviation").get<std::string>(), item.at("definition").get<std::string>()});
                return std::nullopt;
            });
        error.has_value()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input, *error};
    }
    if (const auto error =
            parse_array("known_abbreviations", nudglet::diagnostics::kTerminologyMaximumEntries,
                        [&](const json& item, std::size_t) -> std::optional<std::string> {
                            if (!item.is_string()) {
                                return "Every known abbreviation must be a string.";
                            }
                            glossary.known_abbreviations.push_back(item.get<std::string>());
                            return std::nullopt;
                        });
        error.has_value()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input, *error};
    }
    return glossary;
}

[[nodiscard]] bool has_excessive_json_nesting(std::string_view text) noexcept {
    constexpr std::size_t maximum_depth = 64U;
    std::size_t depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (const char character : text) {
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (character == '\\') {
                escaped = true;
            } else if (character == '"') {
                in_string = false;
            }
            continue;
        }
        if (character == '"') {
            in_string = true;
        } else if (character == '{' || character == '[') {
            if (++depth > maximum_depth) {
                return true;
            }
        } else if ((character == '}' || character == ']') && depth > 0U) {
            --depth;
        }
    }
    return false;
}

[[nodiscard]] json to_json(const TerminologyFinding& finding) {
    return {{"kind", nudglet::diagnostics::to_string(finding.kind)},
            {"byte_offset", finding.byte_offset},
            {"byte_length", finding.byte_length},
            {"found_text", finding.found_text},
            {"preferred_term", finding.preferred_term},
            {"explanation", finding.explanation}};
}

[[nodiscard]] json to_json(const TerminologyAuditReport& report) {
    json findings = json::array();
    for (const auto& finding : report.findings) {
        findings.push_back(to_json(finding));
    }
    return {{"input_bytes", report.input_bytes},
            {"glossary_entry_count", report.glossary_entry_count},
            {"abbreviation_count", report.abbreviation_count},
            {"finding_count", report.findings.size()},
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

    auto* data_command = app.add_subcommand("data", "Inspect and diagnose structured data.");
    data_command->require_subcommand(1);
    auto* csv_repair_command = data_command->add_subcommand(
        "csv-repair", "Diagnose CSV structure and preview safe row-level repair candidates.");
    std::optional<std::string> csv_repair_input;
    std::optional<std::string> csv_repair_file;
    std::string csv_repair_delimiter = "auto";
    bool csv_repair_stdin = false;
    bool csv_repair_no_header = false;
    bool csv_repair_keep_bom = false;
    bool csv_repair_hide_embedded_newlines = false;
    bool csv_repair_json = false;
    csv_repair_command->add_option("text", csv_repair_input, "UTF-8 delimited text to inspect.");
    csv_repair_command->add_option("--file", csv_repair_file,
                                   "Read UTF-8 delimited text from a regular file; it is never modified.");
    csv_repair_command->add_flag("--stdin", csv_repair_stdin,
                                 "Read UTF-8 delimited text from standard input.");
    csv_repair_command->add_option(
        "--delimiter", csv_repair_delimiter,
        "Delimiter: auto, comma, semicolon, tab, pipe, or one printable ASCII character.");
    csv_repair_command->add_flag("--no-header", csv_repair_no_header,
                                 "Treat the first row as data instead of a header.");
    csv_repair_command->add_flag("--keep-bom", csv_repair_keep_bom,
                                 "Keep a leading UTF-8 BOM in the review preview.");
    csv_repair_command->add_flag("--hide-embedded-newlines", csv_repair_hide_embedded_newlines,
                                 "Do not report valid embedded newlines in quoted fields.");
    csv_repair_command->add_flag("--json", csv_repair_json, "Write row previews and diagnostics as JSON.");
    csv_repair_command->callback([&]() {
        const auto csv_repair_file_path =
            csv_repair_file.has_value()
                ? std::optional<std::filesystem::path>(path_from_utf8(*csv_repair_file))
                : std::nullopt;
        const nudglet::utility::TextInputRequest request{csv_repair_input, csv_repair_file_path,
                                                         csv_repair_stdin};
        const auto text_result = nudglet::utility::read_text_input(request, std::cin, "CSV Repair");
        if (const auto* error = std::get_if<nudglet::OperationError>(&text_result)) {
            print_error(*error, csv_repair_json);
            operation_exit_code = 2;
            return;
        }

        nudglet::diagnostics::CsvRepairOptions options;
        options.first_row_is_header = !csv_repair_no_header;
        options.remove_utf8_bom_in_preview = !csv_repair_keep_bom;
        options.report_valid_embedded_newlines = !csv_repair_hide_embedded_newlines;
        if (csv_repair_delimiter != "auto") {
            if (csv_repair_delimiter == "comma") {
                options.delimiter = ',';
            } else if (csv_repair_delimiter == "semicolon") {
                options.delimiter = ';';
            } else if (csv_repair_delimiter == "tab") {
                options.delimiter = '\t';
            } else if (csv_repair_delimiter == "pipe") {
                options.delimiter = '|';
            } else if (csv_repair_delimiter.size() == 1U) {
                options.delimiter = csv_repair_delimiter.front();
            } else {
                print_error(
                    nudglet::OperationError{
                        nudglet::OperationErrorCode::invalid_input,
                        "Choose auto, comma, semicolon, tab, pipe, or one printable ASCII delimiter."},
                    csv_repair_json);
                operation_exit_code = 2;
                return;
            }
        }

        const auto result = nudglet::diagnostics::repair_csv(std::get<std::string>(text_result), options);
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            print_error(*error, csv_repair_json);
            operation_exit_code = 2;
            return;
        }

        const auto& report = std::get<nudglet::diagnostics::CsvRepairReport>(result);
        if (csv_repair_json) {
            json findings = json::array();
            for (const auto& finding : report.findings) {
                findings.push_back({{"kind", nudglet::diagnostics::to_string(finding.kind)},
                                    {"severity", nudglet::diagnostics::to_string(finding.severity)},
                                    {"byte_offset", finding.byte_offset},
                                    {"byte_length", finding.byte_length},
                                    {"row_number", finding.row_number},
                                    {"physical_line_start", finding.physical_line_start},
                                    {"physical_line_end", finding.physical_line_end},
                                    {"explanation", finding.explanation}});
            }
            json rows = json::array();
            for (const auto& row : report.rows) {
                rows.push_back({{"row_number", row.row_number},
                                {"physical_line_start", row.physical_line_start},
                                {"physical_line_end", row.physical_line_end},
                                {"byte_offset", row.byte_offset},
                                {"byte_length", row.byte_length},
                                {"field_count", row.field_count},
                                {"structurally_valid", row.structurally_valid},
                                {"contains_embedded_newline", row.contains_embedded_newline},
                                {"original_text", row.original_text},
                                {"suggested_text", row.suggested_text},
                                {"suggestion_reason", row.suggestion_reason}});
            }
            std::cout << json{{"preview_text", report.preview_text},
                              {"delimiter",
                               report.delimiter == '\t' ? "tab" : std::string(1U, report.delimiter)},
                              {"delimiter_was_detected", report.delimiter_was_detected},
                              {"delimiter_detection_ambiguous", report.delimiter_detection_ambiguous},
                              {"valid_utf8", report.valid_utf8},
                              {"parsing_skipped", report.parsing_skipped},
                              {"findings_truncated", report.findings_truncated},
                              {"input_bytes", report.input_bytes},
                              {"preview_bytes", report.preview_bytes},
                              {"candidate_count", report.candidate_count},
                              {"rows", std::move(rows)},
                              {"findings", std::move(findings)}}
                             .dump(2)
                      << '\n';
        } else {
            const std::string delimiter_name =
                report.delimiter == '\t' ? "tab" : std::string(1U, report.delimiter);
            std::cout << "CSV Repair: " << report.rows.size() << " logical rows, " << report.findings.size()
                      << " findings, " << report.candidate_count
                      << " review candidates. Delimiter: " << delimiter_name
                      << (report.delimiter_was_detected ? " (detected)" : " (selected)")
                      << (report.delimiter_detection_ambiguous ? " [ambiguous detection]" : "") << ".\n";
            for (const auto& finding : report.findings) {
                std::cout << nudglet::diagnostics::to_string(finding.severity) << ": ";
                if (finding.row_number == 0U) {
                    std::cout << "input";
                } else {
                    std::cout << "row " << finding.row_number;
                }
                std::cout << " (physical lines " << finding.physical_line_start << "-"
                          << finding.physical_line_end
                          << "): " << nudglet::diagnostics::to_string(finding.kind) << " - "
                          << finding.explanation << '\n';
            }
            for (const auto& row : report.rows) {
                if (!row.suggested_text.has_value()) {
                    continue;
                }
                std::cout << "Candidate for row " << row.row_number << " only: " << *row.suggested_text;
                if (row.suggested_text->empty() || row.suggested_text->back() != '\n') {
                    std::cout << '\n';
                }
                std::cout << "Reason: " << row.suggestion_reason << '\n';
            }
        }
        if (!report.findings.empty() || report.findings_truncated) {
            operation_exit_code = 1;
        }
    });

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

    auto* email_clean_command = text_command->add_subcommand(
        "email-clean", "Preview removal of quoted history and common email thread boilerplate.");
    std::optional<std::string> email_clean_input;
    std::optional<std::string> email_clean_file;
    bool email_clean_stdin = false;
    bool email_clean_json = false;
    bool keep_email_quotes = false;
    bool keep_email_signatures = false;
    bool keep_email_forward_headers = false;
    bool keep_email_duplicate_footers = false;
    bool keep_email_list_footer = false;
    email_clean_command->add_option("text", email_clean_input, "Copied UTF-8 email conversation to clean.");
    email_clean_command->add_option("--file", email_clean_file,
                                    "Read copied email text from a regular file.");
    email_clean_command->add_flag("--stdin", email_clean_stdin,
                                  "Read copied email text from standard input.");
    email_clean_command->add_flag("--keep-quoted-history", keep_email_quotes,
                                  "Keep recognized quoted replies and original-message blocks.");
    email_clean_command->add_flag("--keep-signatures", keep_email_signatures,
                                  "Keep signature delimiters and recognized mobile signatures.");
    email_clean_command->add_flag("--keep-forwarding-headers", keep_email_forward_headers,
                                  "Keep recognized forwarded-message headers.");
    email_clean_command->add_flag("--keep-duplicate-footers", keep_email_duplicate_footers,
                                  "Keep repeated confidentiality or rights footers.");
    email_clean_command->add_flag("--keep-mailing-list-boilerplate", keep_email_list_footer,
                                  "Keep recognized mailing-list subscription footers.");
    email_clean_command->add_flag("--json", email_clean_json,
                                  "Write cleaned preview and removal ranges as JSON.");
    email_clean_command->callback([&]() {
        const auto email_clean_file_path =
            email_clean_file.has_value()
                ? std::optional<std::filesystem::path>(path_from_utf8(*email_clean_file))
                : std::nullopt;
        const nudglet::utility::TextInputRequest request{email_clean_input, email_clean_file_path,
                                                         email_clean_stdin};
        const auto text_result = nudglet::utility::read_text_input(request, std::cin, "Email Thread Cleaner");
        if (const auto* error = std::get_if<nudglet::OperationError>(&text_result)) {
            print_error(*error, email_clean_json);
            operation_exit_code = 2;
            return;
        }

        const nudglet::diagnostics::EmailThreadCleanerOptions options{
            .remove_quoted_history = !keep_email_quotes,
            .remove_signatures = !keep_email_signatures,
            .remove_forwarding_headers = !keep_email_forward_headers,
            .remove_duplicate_footers = !keep_email_duplicate_footers,
            .remove_mailing_list_boilerplate = !keep_email_list_footer};
        const auto result =
            nudglet::diagnostics::clean_email_thread(std::get<std::string>(text_result), options);
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            print_error(*error, email_clean_json);
            operation_exit_code = 2;
            return;
        }

        const auto& report = std::get<nudglet::diagnostics::EmailThreadCleanerReport>(result);
        if (email_clean_json) {
            json removals = json::array();
            for (const auto& removal : report.removals) {
                removals.push_back({{"kind", nudglet::diagnostics::to_string(removal.kind)},
                                    {"first_line", removal.first_line},
                                    {"last_line", removal.last_line},
                                    {"removed_lines", removal.removed_lines}});
            }
            std::cout << json{{"cleaned_text", report.cleaned_text},
                              {"input_bytes", report.input_bytes},
                              {"output_bytes", report.output_bytes},
                              {"removed_lines", report.removed_lines},
                              {"removals", std::move(removals)}}
                             .dump(2)
                      << '\n';
        } else {
            std::cout << report.cleaned_text;
        }
    });

    auto* scrub_secrets_command = text_command->add_subcommand(
        "scrub-secrets", "Preview redaction of likely secrets and personal identifiers in UTF-8 text.");
    std::optional<std::string> scrub_secrets_input;
    std::optional<std::string> scrub_secrets_file;
    std::vector<std::string> scrub_secrets_patterns;
    bool scrub_secrets_stdin = false;
    bool scrub_secrets_json = false;
    scrub_secrets_command->add_option("text", scrub_secrets_input, "UTF-8 text to inspect.");
    scrub_secrets_command->add_option("--file", scrub_secrets_file,
                                      "Read UTF-8 text from a regular file; the file is never modified.");
    scrub_secrets_command->add_flag("--stdin", scrub_secrets_stdin, "Read UTF-8 text from standard input.");
    scrub_secrets_command
        ->add_option("--pattern", scrub_secrets_patterns,
                     "Add an exact UTF-8 identifier to redact; repeat for multiple identifiers.")
        ->expected(1)
        ->multi_option_policy(CLI::MultiOptionPolicy::TakeAll);
    scrub_secrets_command->add_flag("--json", scrub_secrets_json,
                                    "Write the redacted preview and findings as JSON without matched text.");
    scrub_secrets_command->callback([&]() {
        const auto scrub_secrets_file_path =
            scrub_secrets_file.has_value()
                ? std::optional<std::filesystem::path>(path_from_utf8(*scrub_secrets_file))
                : std::nullopt;
        const nudglet::utility::TextInputRequest request{scrub_secrets_input, scrub_secrets_file_path,
                                                         scrub_secrets_stdin};
        const auto text_result =
            nudglet::utility::read_text_input(request, std::cin, "Text & Document Secret Scrubber");
        if (const auto* error = std::get_if<nudglet::OperationError>(&text_result)) {
            print_error(*error, scrub_secrets_json);
            operation_exit_code = 2;
            return;
        }

        nudglet::diagnostics::TextSecretScrubberOptions options;
        options.custom_patterns.reserve(scrub_secrets_patterns.size());
        for (auto& pattern : scrub_secrets_patterns) {
            options.custom_patterns.push_back({std::move(pattern)});
        }
        const auto result =
            nudglet::diagnostics::scrub_text_secrets(std::get<std::string>(text_result), options);
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            print_error(*error, scrub_secrets_json);
            operation_exit_code = 2;
            return;
        }

        const auto& report = std::get<nudglet::diagnostics::TextSecretScrubberReport>(result);
        if (scrub_secrets_json) {
            json findings = json::array();
            for (const auto& finding : report.findings) {
                json kinds = json::array();
                for (const auto kind : finding.kinds) {
                    kinds.push_back(nudglet::diagnostics::to_string(kind));
                }
                findings.push_back({{"start_byte", finding.start_byte},
                                    {"end_byte", finding.end_byte},
                                    {"kinds", std::move(kinds)}});
            }
            std::cout << json{{"redacted_preview", report.redacted_preview},
                              {"input_bytes", report.input_bytes},
                              {"preview_bytes", report.preview_bytes},
                              {"finding_count", report.findings.size()},
                              {"findings", std::move(findings)}}
                             .dump(2)
                      << '\n';
        } else {
            std::cout << report.redacted_preview;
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

    auto* terminology_command =
        text_command->add_subcommand("terminology-audit", "Check text against a user-defined glossary.");
    std::optional<std::string> terminology_input;
    std::optional<std::string> terminology_file;
    std::string terminology_glossary_file;
    bool terminology_stdin = false;
    bool terminology_json = false;
    terminology_command->add_option("text", terminology_input, "UTF-8 text to audit.");
    terminology_command->add_option("--file", terminology_file, "Read UTF-8 text from a regular file.");
    terminology_command->add_flag("--stdin", terminology_stdin, "Read UTF-8 text from standard input.");
    terminology_command->add_option("--glossary", terminology_glossary_file, "JSON glossary file.")
        ->required();
    terminology_command->add_flag("--json", terminology_json, "Write structured JSON output.");
    terminology_command->callback([&]() {
        const nudglet::utility::TextInputRequest glossary_request{
            std::nullopt, path_from_utf8(terminology_glossary_file), false};
        const auto glossary_text_result =
            nudglet::utility::read_text_input(glossary_request, std::cin, "Terminology glossary");
        if (const auto* error = std::get_if<nudglet::OperationError>(&glossary_text_result)) {
            print_error(*error, terminology_json);
            operation_exit_code = 2;
            return;
        }

        const auto& glossary_json_text = std::get<std::string>(glossary_text_result);
        if (has_excessive_json_nesting(glossary_json_text)) {
            print_error(nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                                "The terminology glossary JSON exceeds the 64-level nesting "
                                                "limit."},
                        terminology_json);
            operation_exit_code = 2;
            return;
        }

        json glossary_json;
        bool duplicate_json_key = false;
        std::vector<std::unordered_set<std::string>> object_keys;
        const auto duplicate_key_callback = [&duplicate_json_key,
                                             &object_keys](int, json::parse_event_t event, json& parsed) {
            if (event == json::parse_event_t::object_start) {
                object_keys.emplace_back();
            } else if (event == json::parse_event_t::key && parsed.is_string()) {
                if (object_keys.empty() || !object_keys.back().insert(parsed.get<std::string>()).second) {
                    duplicate_json_key = true;
                }
            } else if (event == json::parse_event_t::object_end && !object_keys.empty()) {
                object_keys.pop_back();
            }
            return true;
        };
        try {
            glossary_json = json::parse(glossary_json_text, duplicate_key_callback);
        } catch (const json::parse_error& error) {
            print_error(nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                                "Could not parse the terminology glossary JSON near byte " +
                                                    std::to_string(error.byte) + "."},
                        terminology_json);
            operation_exit_code = 2;
            return;
        }
        if (duplicate_json_key) {
            print_error(
                nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                        "The terminology glossary JSON contains a duplicate object key."},
                terminology_json);
            operation_exit_code = 2;
            return;
        }
        const auto glossary_result = parse_terminology_glossary(glossary_json);
        if (const auto* error = std::get_if<nudglet::OperationError>(&glossary_result)) {
            print_error(*error, terminology_json);
            operation_exit_code = 2;
            return;
        }

        const auto terminology_file_path =
            terminology_file.has_value()
                ? std::optional<std::filesystem::path>(path_from_utf8(*terminology_file))
                : std::nullopt;
        const nudglet::utility::TextInputRequest text_request{terminology_input, terminology_file_path,
                                                              terminology_stdin};
        const auto text_result =
            nudglet::utility::read_text_input(text_request, std::cin, "Terminology Auditor");
        if (const auto* error = std::get_if<nudglet::OperationError>(&text_result)) {
            print_error(*error, terminology_json);
            operation_exit_code = 2;
            return;
        }

        const auto result = nudglet::diagnostics::audit_terminology(
            std::get<std::string>(text_result),
            std::get<nudglet::diagnostics::TerminologyGlossary>(glossary_result));
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            print_error(*error, terminology_json);
            operation_exit_code = 2;
            return;
        }

        const auto& report = std::get<TerminologyAuditReport>(result);
        if (terminology_json) {
            std::cout << to_json(report).dump(2) << '\n';
        } else {
            std::cout << "Terminology audit checked " << report.glossary_entry_count << " glossary terms and "
                      << report.abbreviation_count << " declared abbreviations.\n";
            for (const auto& finding : report.findings) {
                std::cout << '[' << nudglet::diagnostics::to_string(finding.kind) << "] at byte "
                          << finding.byte_offset << ": " << std::quoted(finding.found_text);
                if (!finding.preferred_term.empty()) {
                    std::cout << "; preferred: " << std::quoted(finding.preferred_term);
                }
                std::cout << ". " << finding.explanation << '\n';
            }
            if (report.findings.empty()) {
                std::cout << "No terminology consistency issues were found.\n";
            }
            if (report.findings_truncated) {
                std::cout << "Some findings were omitted because the report reached its safety limit.\n";
            }
        }
        if (!report.findings.empty()) {
            operation_exit_code = 1;
        }
    });

    auto* markdown_command = text_command->add_subcommand(
        "markdown-repair", "Lint Markdown and produce a conservative repaired preview.");
    std::optional<std::string> markdown_input;
    std::optional<std::string> markdown_file;
    bool markdown_stdin = false;
    bool markdown_json = false;
    bool markdown_text_only = false;
    bool markdown_lint_only = false;
    markdown_command->add_option("text", markdown_input, "UTF-8 Markdown text to inspect.");
    markdown_command->add_option("--file", markdown_file, "Read Markdown from a regular file.");
    markdown_command->add_flag("--stdin", markdown_stdin, "Read Markdown from standard input.");
    markdown_command->add_flag("--json", markdown_json, "Write a structured report and repaired preview.");
    markdown_command->add_flag("--text-only", markdown_text_only, "Write only the repaired preview.");
    markdown_command->add_flag("--lint-only", markdown_lint_only,
                               "Report findings without applying safe repairs to the preview.");
    markdown_command->callback([&]() {
        if (markdown_json && markdown_text_only) {
            print_error(nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                                "Choose either --json or --text-only, not both."},
                        markdown_json);
            operation_exit_code = 2;
            return;
        }
        const auto markdown_file_path =
            markdown_file.has_value() ? std::optional<std::filesystem::path>(path_from_utf8(*markdown_file))
                                      : std::nullopt;
        const nudglet::utility::TextInputRequest request{markdown_input, markdown_file_path, markdown_stdin};
        const auto text_result = nudglet::utility::read_text_input(request, std::cin, "Markdown Repair");
        if (const auto* error = std::get_if<nudglet::OperationError>(&text_result)) {
            print_error(*error, markdown_json);
            operation_exit_code = 2;
            return;
        }
        const nudglet::diagnostics::MarkdownRepairOptions options{.apply_repairs = !markdown_lint_only};
        const auto result =
            nudglet::diagnostics::repair_markdown(std::get<std::string>(text_result), options);
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            print_error(*error, markdown_json);
            operation_exit_code = 2;
            return;
        }
        const auto& report = std::get<MarkdownRepairReport>(result);
        if (markdown_text_only) {
            std::cout << report.repaired_text;
        } else if (markdown_json) {
            std::cout << to_json(report).dump(2) << '\n';
        } else {
            std::cout << "Markdown inspection found " << report.findings.size() << " issue(s); "
                      << report.repair_count << " safe preview repair(s) applied.\n";
            for (const auto& finding : report.findings) {
                std::cout << '[' << nudglet::diagnostics::to_string(finding.kind) << "] line " << finding.line
                          << ": " << finding.explanation << '\n';
            }
            std::cout << "\nRepaired preview (source file unchanged):\n" << report.repaired_text;
            if (report.repaired_text.empty() || report.repaired_text.back() != '\n') {
                std::cout << '\n';
            }
        }
        if (!report.findings.empty()) {
            operation_exit_code = 1;
        }
    });

    auto* citation_audit_command = text_command->add_subcommand(
        "citation-audit", "Audit citations, bibliography entries, and DOI structure.");
    std::optional<std::string> citation_input;
    std::optional<std::string> citation_file;
    bool citation_stdin = false;
    bool citation_json = false;
    bool citation_resolve_dois = false;
    bool citation_check_urls = false;
    bool citation_confirm_network = false;
    citation_audit_command->add_option("text", citation_input, "UTF-8 document text to audit.");
    citation_audit_command->add_option("--file", citation_file,
                                       "Read UTF-8 document text from a regular file.");
    citation_audit_command->add_flag("--stdin", citation_stdin,
                                     "Read UTF-8 document text from standard input.");
    citation_audit_command->add_flag("--json", citation_json, "Write a structured citation audit report.");
    citation_audit_command->add_flag("--resolve-dois", citation_resolve_dois,
                                     "Resolve DOI identifiers through doi.org and validated redirect "
                                     "destinations (requires --confirm-network).");
    citation_audit_command->add_flag(
        "--check-urls", citation_check_urls,
        "Check extracted HTTP(S) URLs at their public hosts (requires --confirm-network).");
    citation_audit_command->add_flag("--confirm-network", citation_confirm_network,
                                     "Confirm that only DOI and URL strings, not document text, may be sent "
                                     "to the resolver and target hosts.");
    citation_audit_command->callback([&]() {
        const auto citation_file_path =
            citation_file.has_value() ? std::optional<std::filesystem::path>(path_from_utf8(*citation_file))
                                      : std::nullopt;
        const nudglet::utility::TextInputRequest request{citation_input, citation_file_path, citation_stdin};
        const auto input_result = nudglet::utility::read_text_input(request, std::cin, "Citation Auditor");
        if (const auto* error = std::get_if<nudglet::OperationError>(&input_result)) {
            print_error(*error, citation_json);
            operation_exit_code = 2;
            return;
        }
        const auto result = nudglet::diagnostics::audit_citations(std::get<std::string>(input_result));
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            print_error(*error, citation_json);
            operation_exit_code = 2;
            return;
        }
        const auto& report = std::get<CitationAuditReport>(result);
        const bool network_requested = citation_resolve_dois || citation_check_urls;
        std::vector<CitationNetworkCheck> network_checks;
        if (network_requested) {
            if (!citation_confirm_network) {
                print_error(
                    nudglet::OperationError{
                        nudglet::OperationErrorCode::permission_denied,
                        "Remote citation checks send DOI and URL strings to doi.org and validated "
                        "public target hosts; remote hosts may log requests. The document text is not "
                        "sent. Review this disclosure and repeat the command with --confirm-network "
                        "to authorize those checks."},
                    citation_json);
                operation_exit_code = 2;
                return;
            }
            std::cerr
                << "Network disclosure: this sends DOI identifiers to doi.org and extracted HTTP(S) URLs "
                   "to their public hosts; redirects are rechecked before following. Remote hosts may log "
                   "requests. The document text is not sent. --confirm-network records your consent.\n";
            const nudglet::diagnostics::CitationNetworkOptions network_options{
                .resolve_dois = citation_resolve_dois,
                .check_urls = citation_check_urls,
                .user_confirmed_network_access = citation_confirm_network};
            const auto network_result = nudglet::diagnostics::check_citation_network_targets(
                report.doi_identifiers, report.urls, network_options);
            if (const auto* error = std::get_if<nudglet::OperationError>(&network_result)) {
                print_error(*error, citation_json);
                operation_exit_code = 2;
                return;
            }
            network_checks = std::get<std::vector<CitationNetworkCheck>>(network_result);
        }
        if (citation_json) {
            auto output = to_json(report);
            if (network_requested) {
                output["network_checks"] = json::array();
                for (const auto& check : network_checks) {
                    output["network_checks"].push_back(to_json(check));
                }
            }
            std::cout << output.dump(2) << '\n';
        } else {
            std::cout << "Citation audit found " << report.citation_count << " citation markers, "
                      << report.reference_count << " bibliography entries, and " << report.doi_count
                      << " DOI strings. Detected style: "
                      << nudglet::diagnostics::to_string(report.citation_style) << ".\n";
            for (const auto& finding : report.findings) {
                std::cout << '[' << nudglet::diagnostics::to_string(finding.kind) << "] at byte "
                          << finding.byte_offset << ": " << finding.explanation;
                if (!finding.found_text.empty()) {
                    std::cout << " Found: " << std::quoted(finding.found_text) << '.';
                }
                std::cout << '\n';
            }
            if (report.findings.empty()) {
                std::cout << "No citation or bibliography issues were detected.\n";
            }
            if (report.findings_truncated) {
                std::cout << "Some findings were omitted because the report reached its safety limit.\n";
            }
            for (const auto& check : network_checks) {
                std::cout << '[' << nudglet::diagnostics::to_string(check.target_kind) << ": "
                          << nudglet::diagnostics::to_string(check.status) << "] "
                          << std::quoted(check.target);
                if (check.http_status != 0) {
                    std::cout << " (HTTP " << check.http_status << ')';
                }
                std::cout << ". " << check.explanation << '\n';
            }
        }
        if (!report.findings.empty()) {
            operation_exit_code = 1;
        }
        if (std::any_of(network_checks.begin(), network_checks.end(), [](const auto& check) {
                return check.status != nudglet::diagnostics::CitationNetworkStatus::accessible;
            })) {
            operation_exit_code = 1;
        }
    });

    auto* text_compare_command = text_command->add_subcommand("compare", "Compare two text revisions.");
    std::optional<std::string> compare_base;
    std::optional<std::string> compare_base_file;
    std::optional<std::string> compare_revision;
    std::optional<std::string> compare_revision_file;
    std::string compare_granularity = "word";
    bool compare_json = false;
    text_compare_command->add_option("base", compare_base, "Original UTF-8 text.");
    text_compare_command->add_option("--base-file", compare_base_file,
                                     "Read the original from a regular file.");
    text_compare_command->add_option("revision", compare_revision, "Updated UTF-8 text.");
    text_compare_command->add_option("--revision-file", compare_revision_file,
                                     "Read the updated revision from a regular file.");
    text_compare_command
        ->add_option("--granularity", compare_granularity, "Change units: word, sentence, or paragraph.")
        ->check(CLI::IsMember({"word", "sentence", "paragraph"}));
    text_compare_command->add_flag("--json", compare_json, "Write a structured change report.");
    text_compare_command->callback([&]() {
        const auto granularity_result = parse_text_compare_granularity(compare_granularity);
        if (const auto* error = std::get_if<nudglet::OperationError>(&granularity_result)) {
            print_error(*error, compare_json);
            operation_exit_code = 2;
            return;
        }
        const auto base_result =
            read_named_text_source(compare_base, compare_base_file, "Text Compare original");
        if (const auto* error = std::get_if<nudglet::OperationError>(&base_result)) {
            print_error(*error, compare_json);
            operation_exit_code = 2;
            return;
        }
        const auto revision_result =
            read_named_text_source(compare_revision, compare_revision_file, "Text Compare revision");
        if (const auto* error = std::get_if<nudglet::OperationError>(&revision_result)) {
            print_error(*error, compare_json);
            operation_exit_code = 2;
            return;
        }
        const nudglet::diagnostics::TextCompareOptions options{
            .granularity = std::get<TextCompareGranularity>(granularity_result)};
        const auto result = nudglet::diagnostics::compare_text_revisions(
            std::get<std::string>(base_result), std::get<std::string>(revision_result), options);
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            print_error(*error, compare_json);
            operation_exit_code = 2;
            return;
        }
        const auto& report = std::get<TextCompareReport>(result);
        if (compare_json) {
            std::cout << to_json(report).dump(2) << '\n';
        } else {
            print_text_compare_report(report);
        }
        if (!report.changes.empty()) {
            operation_exit_code = 1;
        }
    });

    auto* merge_preview_command =
        text_command->add_subcommand("merge-preview", "Preview selected changes from one text revision.");
    std::optional<std::string> merge_base;
    std::optional<std::string> merge_base_file;
    std::optional<std::string> merge_revision;
    std::optional<std::string> merge_revision_file;
    std::string merge_granularity = "word";
    std::vector<std::size_t> accepted_change_ids;
    std::vector<std::size_t> accepted_group_ids;
    bool merge_preview_json = false;
    merge_preview_command->add_option("base", merge_base, "Original UTF-8 text.");
    merge_preview_command->add_option("--base-file", merge_base_file,
                                      "Read the original from a regular file.");
    merge_preview_command->add_option("revision", merge_revision, "Updated UTF-8 text.");
    merge_preview_command->add_option("--revision-file", merge_revision_file,
                                      "Read the updated revision from a regular file.");
    merge_preview_command
        ->add_option("--granularity", merge_granularity, "Change units: word, sentence, or paragraph.")
        ->check(CLI::IsMember({"word", "sentence", "paragraph"}));
    merge_preview_command
        ->add_option("--accept-change", accepted_change_ids,
                     "Change ID to accept; repeat or provide multiple IDs.")
        ->expected(1, -1);
    merge_preview_command
        ->add_option("--accept-group", accepted_group_ids,
                     "Group ID to accept; repeat or provide multiple IDs.")
        ->expected(1, -1);
    merge_preview_command->add_flag("--json", merge_preview_json, "Write comparison and preview as JSON.");
    merge_preview_command->callback([&]() {
        const auto granularity_result = parse_text_compare_granularity(merge_granularity);
        if (const auto* error = std::get_if<nudglet::OperationError>(&granularity_result)) {
            print_error(*error, merge_preview_json);
            operation_exit_code = 2;
            return;
        }
        const auto base_result = read_named_text_source(merge_base, merge_base_file, "Text Merge original");
        if (const auto* error = std::get_if<nudglet::OperationError>(&base_result)) {
            print_error(*error, merge_preview_json);
            operation_exit_code = 2;
            return;
        }
        const auto revision_result =
            read_named_text_source(merge_revision, merge_revision_file, "Text Merge revision");
        if (const auto* error = std::get_if<nudglet::OperationError>(&revision_result)) {
            print_error(*error, merge_preview_json);
            operation_exit_code = 2;
            return;
        }
        const nudglet::diagnostics::TextCompareOptions options{
            .granularity = std::get<TextCompareGranularity>(granularity_result)};
        const auto original_text = std::get<std::string>(base_result);
        const auto revision_text = std::get<std::string>(revision_result);
        const auto compared =
            nudglet::diagnostics::compare_text_revisions(original_text, revision_text, options);
        if (const auto* error = std::get_if<nudglet::OperationError>(&compared)) {
            print_error(*error, merge_preview_json);
            operation_exit_code = 2;
            return;
        }
        const auto& comparison_report = std::get<TextCompareReport>(compared);
        const auto preview = nudglet::diagnostics::preview_text_merge(
            original_text, revision_text, comparison_report, accepted_change_ids, accepted_group_ids);
        if (const auto* error = std::get_if<nudglet::OperationError>(&preview)) {
            print_error(*error, merge_preview_json);
            operation_exit_code = 2;
            return;
        }
        if (merge_preview_json) {
            std::cout << json{{"comparison", to_json(comparison_report)},
                              {"merge_preview", to_json(std::get<TextMergePreview>(preview))}}
                             .dump(2)
                      << '\n';
        } else {
            print_text_compare_report(comparison_report);
            std::cout << "\nSelected merge preview:\n" << std::get<TextMergePreview>(preview).merged_text;
            if (std::get<TextMergePreview>(preview).merged_text.empty() ||
                std::get<TextMergePreview>(preview).merged_text.back() != '\n') {
                std::cout << '\n';
            }
        }
    });

    auto* three_way_merge_command =
        text_command->add_subcommand("merge-three-way", "Merge two text revisions against a common base.");
    std::optional<std::string> merge3_base;
    std::optional<std::string> merge3_base_file;
    std::optional<std::string> merge3_local;
    std::optional<std::string> merge3_local_file;
    std::optional<std::string> merge3_incoming;
    std::optional<std::string> merge3_incoming_file;
    std::string merge3_granularity = "word";
    bool merge3_json = false;
    three_way_merge_command->add_option("base", merge3_base, "Common UTF-8 ancestor revision.");
    three_way_merge_command->add_option("--base-file", merge3_base_file, "Read the common base from a file.");
    three_way_merge_command->add_option("local", merge3_local, "Local UTF-8 revision.");
    three_way_merge_command->add_option("--local-file", merge3_local_file,
                                        "Read the local revision from a file.");
    three_way_merge_command->add_option("incoming", merge3_incoming, "Incoming UTF-8 revision.");
    three_way_merge_command->add_option("--incoming-file", merge3_incoming_file,
                                        "Read the incoming revision from a file.");
    three_way_merge_command
        ->add_option("--granularity", merge3_granularity, "Change units: word, sentence, or paragraph.")
        ->check(CLI::IsMember({"word", "sentence", "paragraph"}));
    three_way_merge_command->add_flag("--json", merge3_json, "Write merge preview and conflicts as JSON.");
    three_way_merge_command->callback([&]() {
        const auto granularity_result = parse_text_compare_granularity(merge3_granularity);
        if (const auto* error = std::get_if<nudglet::OperationError>(&granularity_result)) {
            print_error(*error, merge3_json);
            operation_exit_code = 2;
            return;
        }
        const auto base_result = read_named_text_source(merge3_base, merge3_base_file, "Text Merge base");
        if (const auto* error = std::get_if<nudglet::OperationError>(&base_result)) {
            print_error(*error, merge3_json);
            operation_exit_code = 2;
            return;
        }
        const auto local_result = read_named_text_source(merge3_local, merge3_local_file, "Text Merge local");
        if (const auto* error = std::get_if<nudglet::OperationError>(&local_result)) {
            print_error(*error, merge3_json);
            operation_exit_code = 2;
            return;
        }
        const auto incoming_result =
            read_named_text_source(merge3_incoming, merge3_incoming_file, "Text Merge incoming");
        if (const auto* error = std::get_if<nudglet::OperationError>(&incoming_result)) {
            print_error(*error, merge3_json);
            operation_exit_code = 2;
            return;
        }
        const nudglet::diagnostics::TextCompareOptions options{
            .granularity = std::get<TextCompareGranularity>(granularity_result)};
        const auto result = nudglet::diagnostics::merge_text_revisions(
            std::get<std::string>(base_result), std::get<std::string>(local_result),
            std::get<std::string>(incoming_result), options);
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            print_error(*error, merge3_json);
            operation_exit_code = 2;
            return;
        }
        const auto& report = std::get<TextThreeWayMergeReport>(result);
        if (merge3_json) {
            std::cout << to_json(report).dump(2) << '\n';
        } else {
            std::cout << "Three-way merge preview:\n" << report.merged_preview;
            if (report.merged_preview.empty() || report.merged_preview.back() != '\n') {
                std::cout << '\n';
            }
            for (const auto& conflict : report.conflicts) {
                std::cout << "Conflict at base byte " << conflict.original_offset << ": "
                          << std::quoted(conflict.original_text) << " -> local "
                          << std::quoted(conflict.local_text) << ", incoming "
                          << std::quoted(conflict.incoming_text) << '\n';
            }
            if (report.conflicts.empty()) {
                std::cout << "No overlapping changes were found.\n";
            }
        }
        if (!report.conflicts.empty()) {
            operation_exit_code = 1;
        }
    });

    auto* docs_command = app.add_subcommand("docs", "Audit documentation projects.");
    docs_command->require_subcommand(1);
    auto* audit_links_command =
        docs_command->add_subcommand("audit-links", "Find broken local Markdown links and image references.");
    std::string audit_root = ".";
    bool audit_links_json = false;
    audit_links_command->add_option("directory", audit_root, "Documentation project root.")->default_val(".");
    audit_links_command->add_flag("--json", audit_links_json, "Write structured JSON output.");
    audit_links_command->callback([&]() {
        const auto result = nudglet::diagnostics::audit_markdown_project(path_from_utf8(audit_root));
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            print_error(*error, audit_links_json);
            operation_exit_code = 2;
            return;
        }
        const auto& report = std::get<MarkdownAssetAuditReport>(result);
        if (audit_links_json) {
            std::cout << to_json(report).dump(2) << '\n';
        } else {
            std::cout << "Scanned " << report.markdown_files_scanned << " Markdown file(s) and "
                      << report.image_assets_scanned << " image asset(s); checked "
                      << report.references_scanned << " reference(s).\n";
            for (const auto& finding : report.findings) {
                std::cout << '[' << nudglet::diagnostics::to_string(finding.kind) << "] "
                          << finding.source_path;
                if (finding.line != 0U) {
                    std::cout << ':' << finding.line;
                }
                std::cout << " -> " << std::quoted(finding.target) << ": " << finding.explanation << '\n';
            }
            for (const auto& limitation : report.limitations) {
                std::cout << "[limitation] " << limitation << '\n';
            }
            if (report.findings.empty() && report.limitations.empty()) {
                std::cout << "No local Markdown asset or link issues were found.\n";
            }
            if (report.findings_truncated) {
                std::cout << "Some findings were omitted because the report reached its safety limit.\n";
            }
        }
        if (!report.findings.empty() || !report.limitations.empty() || report.findings_truncated) {
            operation_exit_code = 1;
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
