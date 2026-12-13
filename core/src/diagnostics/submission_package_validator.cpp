// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/submission_package_validator.h"

#include "nudglet/diagnostics/file_identity.h"
#include "nudglet/diagnostics/filename_portability_resolver.h"
#include "nudglet/diagnostics/submission_package_validator_qpdf_backend.h"
#include "nudglet/utility/utf8.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

struct PackageEntry {
    std::filesystem::path absolute_path;
    std::string relative_path;
    std::string comparison_key;
    std::filesystem::file_type type{std::filesystem::file_type::none};
    std::uint64_t size_bytes{};
    bool content_scan_skipped{};
};

class SensitiveStringWiper final {
  public:
    explicit SensitiveStringWiper(std::string& value) noexcept : value_(value) {}
    ~SensitiveStringWiper() {
        volatile char* data = value_.data();
        for (std::size_t index = 0U; index < value_.size(); ++index) data[index] = '\0';
        value_.clear();
    }
    SensitiveStringWiper(const SensitiveStringWiper&) = delete;
    SensitiveStringWiper& operator=(const SensitiveStringWiper&) = delete;

  private:
    std::string& value_;
};

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] std::string lower_ascii(std::string_view value) {
    std::string result{value};
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char byte) {
        return byte >= 'A' && byte <= 'Z' ? static_cast<char>(byte + ('a' - 'A')) : static_cast<char>(byte);
    });
    return result;
}

[[nodiscard]] std::string path_utf8(const std::filesystem::path& path) {
    return utility::to_utf8(path.generic_u8string());
}

[[nodiscard]] bool valid_relative_path(std::string_view value) {
    if (value.empty() || value.size() > kSubmissionValidatorMaximumPathBytes || value.front() == '/' ||
        value.find('\\') != std::string_view::npos || value.find(':') != std::string_view::npos ||
        value.find('\0') != std::string_view::npos) {
        return false;
    }
    if (std::any_of(value.begin(), value.end(), [](unsigned char byte) { return byte < 0x20U || byte == 0x7fU; })) {
        return false;
    }
    std::size_t start = 0U;
    while (start <= value.size()) {
        const auto end = value.find('/', start);
        const auto segment = value.substr(start, end == std::string_view::npos ? value.size() - start : end - start);
        if (segment.empty() || segment == "." || segment == "..") return false;
        if (end == std::string_view::npos) break;
        start = end + 1U;
    }
    return true;
}

[[nodiscard]] OperationResult<std::string> comparison_key(std::string_view relative_path) {
    std::string result;
    std::size_t start = 0U;
    while (start <= relative_path.size()) {
        const auto end = relative_path.find('/', start);
        const auto segment = relative_path.substr(start,
            end == std::string_view::npos ? relative_path.size() - start : end - start);
        auto keys = filename_collision_keys(segment, DriveTarget::windows);
        if (const auto* error = std::get_if<OperationError>(&keys)) return *error;
        result.append(std::get<FilenameCollisionKeys>(keys).target_comparison_key);
        if (end == std::string_view::npos) break;
        result.push_back('/');
        start = end + 1U;
    }
    return result;
}

void add_finding(SubmissionPackageReport& report, const SubmissionPackageOptions& options,
                 SubmissionFindingKind kind, SubmissionFindingSeverity severity,
                 std::string_view path, std::string_view related, std::string_view message) {
    if (report.findings.size() >= options.maximum_findings) {
        ++report.findings_truncated;
        return;
    }
    report.findings.push_back(SubmissionFinding{kind, severity, std::string{path}, std::string{related},
                                                 std::string{message}});
}

[[nodiscard]] bool requested_document_inspection(const SubmissionFileRequirement& requirement) noexcept {
    return requirement.require_unencrypted || requirement.required_page_size.has_value() ||
           requirement.minimum_signatures != 0U || !requirement.required_attachment_names.empty();
}

[[nodiscard]] bool is_pdf_attachment_name(std::string_view name) {
    return lower_ascii(name).ends_with(".pdf");
}

[[nodiscard]] bool valid_requirement(const SubmissionFileRequirement& requirement) {
    if (!valid_relative_path(requirement.relative_path) || requirement.maximum_size_bytes > kSubmissionValidatorMaximumFileBytes ||
        !std::isfinite(requirement.page_size_tolerance_points) || requirement.page_size_tolerance_points < 0.0 ||
        requirement.page_size_tolerance_points > 10'000.0 ||
        requirement.minimum_signatures > kSubmissionValidatorMaximumSignatures ||
        requirement.expected_extensions.size() > 32U || requirement.required_attachment_names.size() > 10'000U) {
        return false;
    }
    if (requirement.required_page_size.has_value()) {
        const auto& page = *requirement.required_page_size;
        if (!std::isfinite(page.width_points) || !std::isfinite(page.height_points) || page.width_points <= 0.0 ||
            page.height_points <= 0.0 || page.width_points > 100'000.0 || page.height_points > 100'000.0) return false;
    }
    for (const auto& extension : requirement.expected_extensions) {
        if (extension.size() < 2U || extension.size() > 32U || extension.front() != '.' ||
            extension.find_first_of("/\\") != std::string::npos ||
            std::any_of(extension.begin(), extension.end(), [](unsigned char byte) {
                return byte < 0x20U || byte == 0x7fU;
            })) return false;
    }
    for (const auto& attachment : requirement.required_attachment_names) {
        if (attachment.empty() || attachment.size() > kSubmissionValidatorMaximumPathBytes ||
            std::any_of(attachment.begin(), attachment.end(), [](unsigned char byte) {
                return byte < 0x20U || byte == 0x7fU;
            })) return false;
    }
    if (requirement.expected_format_name.has_value() &&
        (requirement.expected_format_name->empty() || requirement.expected_format_name->size() > 128U ||
         requirement.expected_format_name->find_first_of("\r\n") != std::string::npos ||
         requirement.expected_format_name->find('\0') != std::string::npos)) return false;
    if (requirement.declared_mime_type.has_value() &&
        (requirement.declared_mime_type->empty() || requirement.declared_mime_type->size() > 255U ||
         requirement.declared_mime_type->find_first_of("\r\n") != std::string::npos ||
         requirement.declared_mime_type->find('\0') != std::string::npos)) return false;
    return true;
}

[[nodiscard]] bool within_tolerance(double actual, double expected, double tolerance) noexcept {
    return std::isfinite(actual) && std::isfinite(expected) && std::abs(actual - expected) <= tolerance;
}

[[nodiscard]] bool page_size_matches(const SubmissionPageSize& actual, const SubmissionPageSize& expected,
                                     double tolerance) noexcept {
    const bool direct = within_tolerance(actual.width_points, expected.width_points, tolerance) &&
                        within_tolerance(actual.height_points, expected.height_points, tolerance);
    const bool rotated = within_tolerance(actual.width_points, expected.height_points, tolerance) &&
                         within_tolerance(actual.height_points, expected.width_points, tolerance);
    return direct || rotated;
}

void inspect_requirement_file(const PackageEntry& entry, const SubmissionFileRequirement& requirement,
                              const SubmissionPackageOptions& options, SubmissionPackageReport& report,
                              std::stop_token cancellation) {
    const auto actual_extension = lower_ascii(path_utf8(entry.absolute_path.extension()));
    if (!requirement.expected_extensions.empty() &&
        std::none_of(requirement.expected_extensions.begin(), requirement.expected_extensions.end(),
                     [&](const std::string& extension) { return lower_ascii(extension) == actual_extension; })) {
        add_finding(report, options, SubmissionFindingKind::format_mismatch, SubmissionFindingSeverity::error,
                    entry.relative_path, requirement.relative_path, "The file extension does not match the required formats.");
    }
    if (requirement.maximum_size_bytes != 0U && entry.size_bytes > requirement.maximum_size_bytes) {
        add_finding(report, options, SubmissionFindingKind::file_too_large, SubmissionFindingSeverity::error,
                    entry.relative_path, requirement.relative_path, "The file exceeds its configured size limit.");
    }

    if (entry.content_scan_skipped) {
        if (requirement.expected_format_name.has_value() || requirement.declared_mime_type.has_value()) {
            add_finding(report, options, SubmissionFindingKind::format_check_unavailable,
                        SubmissionFindingSeverity::warning, entry.relative_path, requirement.relative_path,
                        "Format checks were skipped because the file exceeds the configured scan size limit.");
        }
        if (requested_document_inspection(requirement)) {
            add_finding(report, options, SubmissionFindingKind::document_preflight_unavailable,
                        SubmissionFindingSeverity::warning, entry.relative_path, requirement.relative_path,
                        "Document checks were skipped because the file exceeds the configured scan size limit.");
        }
        return;
    }

    if (requirement.expected_format_name.has_value() || requirement.declared_mime_type.has_value()) {
        auto identity = requirement.declared_mime_type.has_value()
            ? inspect_file_identity(entry.absolute_path, *requirement.declared_mime_type)
            : inspect_file_identity(entry.absolute_path);
        if (const auto* identity_error = std::get_if<OperationError>(&identity)) {
            (void)identity_error;
            add_finding(report, options, SubmissionFindingKind::format_check_unavailable,
                        SubmissionFindingSeverity::warning, entry.relative_path, requirement.relative_path,
                        "The file signature could not be read for format validation.");
        } else {
            const auto& identity_report = std::get<FileIdentityReport>(identity);
            if (requirement.expected_format_name.has_value()) {
                if (identity_report.state == FileIdentityState::unknown || identity_report.state == FileIdentityState::empty) {
                    add_finding(report, options, SubmissionFindingKind::format_check_unavailable,
                                SubmissionFindingSeverity::warning, entry.relative_path, requirement.relative_path,
                                "The file signature does not identify a supported format.");
                } else if (lower_ascii(identity_report.format_name) != lower_ascii(*requirement.expected_format_name)) {
                    add_finding(report, options, SubmissionFindingKind::format_mismatch,
                                SubmissionFindingSeverity::error, entry.relative_path, requirement.relative_path,
                                "The detected file format does not match the required format.");
                }
            }
            if (requirement.declared_mime_type.has_value()) {
                if (!identity_report.mime_comparison_available) {
                    add_finding(report, options, SubmissionFindingKind::format_check_unavailable,
                                SubmissionFindingSeverity::warning, entry.relative_path, requirement.relative_path,
                                "The detected format has no unambiguous MIME comparison.");
                } else if (identity_report.mime_mismatch) {
                    add_finding(report, options, SubmissionFindingKind::mime_mismatch,
                                SubmissionFindingSeverity::error, entry.relative_path, requirement.relative_path,
                                "The detected file type does not match the declared MIME type.");
                }
            }
        }
    }

    if (!requested_document_inspection(requirement)) return;
    if (cancellation.stop_requested()) return;
    const SubmissionDocumentInspectionLimits inspection_limits{
        static_cast<std::size_t>(std::min<std::uint64_t>(entry.size_bytes, options.maximum_file_bytes)),
        options.maximum_document_pages, options.maximum_document_attachments,
        options.maximum_attachment_name_bytes};
    OperationResult<SubmissionDocumentFacts> facts_result =
        failure(OperationErrorCode::internal_error, "The configured document inspector failed.");
    try {
        if (options.document_inspector) {
            facts_result = options.document_inspector(entry.absolute_path, inspection_limits, cancellation);
        } else {
            facts_result = inspect_submission_pdf_with_qpdf(entry.absolute_path, inspection_limits, cancellation);
            const bool needs_decrypted_facts = requirement.required_page_size.has_value() ||
                requirement.minimum_signatures != 0U || !requirement.required_attachment_names.empty();
            const auto* initial_facts = std::get_if<SubmissionDocumentFacts>(&facts_result);
            if (initial_facts != nullptr && initial_facts->password_required && needs_decrypted_facts &&
                options.document_password_provider && !cancellation.stop_requested()) {
                std::optional<std::string> supplied_password;
                try {
                    supplied_password = options.document_password_provider(entry.absolute_path, cancellation);
                } catch (...) {
                    // Provider failures are represented by the existing unavailable-evidence findings.
                }
                if (supplied_password.has_value()) {
                    SensitiveStringWiper wipe_password{*supplied_password};
                    const bool valid_password = !supplied_password->empty() &&
                        supplied_password->size() <= kSubmissionValidatorMaximumPasswordBytes &&
                        supplied_password->find('\0') == std::string::npos;
                    if (valid_password && !cancellation.stop_requested()) {
                        auto unlocked_facts = inspect_submission_pdf_with_qpdf(
                            entry.absolute_path, inspection_limits, cancellation, *supplied_password);
                        const auto* retry_facts = std::get_if<SubmissionDocumentFacts>(&unlocked_facts);
                        if (retry_facts != nullptr && !retry_facts->password_required) {
                            facts_result = std::move(unlocked_facts);
                        }
                    }
                }
            }
        }
    } catch (...) {
        add_finding(report, options, SubmissionFindingKind::document_preflight_unavailable,
                    SubmissionFindingSeverity::warning, entry.relative_path, requirement.relative_path,
                    "The configured document inspector could not complete the requested checks.");
        return;
    }
    if (std::holds_alternative<OperationError>(facts_result)) {
        add_finding(report, options, SubmissionFindingKind::document_preflight_unavailable,
                    SubmissionFindingSeverity::warning, entry.relative_path, requirement.relative_path,
                    "The configured document inspector could not complete the requested checks.");
        return;
    }
    const auto& facts = std::get<SubmissionDocumentFacts>(facts_result);
    if ((facts.password_required && (!facts.encrypted.has_value() || !*facts.encrypted)) ||
        facts.page_sizes.size() > options.maximum_document_pages ||
        facts.attachment_names.size() > options.maximum_document_attachments ||
        facts.attachment_content.size() > options.maximum_document_attachments) {
        add_finding(report, options, SubmissionFindingKind::document_preflight_unavailable,
                    SubmissionFindingSeverity::warning, entry.relative_path, requirement.relative_path,
                    "The document inspector returned more facts than the configured bounds allow.");
        return;
    }
    const bool invalid_attachment_name = std::any_of(facts.attachment_names.begin(), facts.attachment_names.end(),
        [&](const std::string& name) {
            return name.size() > options.maximum_attachment_name_bytes ||
                   std::any_of(name.begin(), name.end(), [](unsigned char byte) {
                       return byte < 0x20U || byte == 0x7fU;
                   });
        });
    if (invalid_attachment_name) {
        add_finding(report, options, SubmissionFindingKind::document_preflight_unavailable,
                    SubmissionFindingSeverity::warning, entry.relative_path, requirement.relative_path,
                    "The document inspector returned an attachment name outside the configured text bounds.");
        return;
    }
    if (facts.password_required) {
        add_finding(report, options, SubmissionFindingKind::password_required,
                    SubmissionFindingSeverity::warning, entry.relative_path, requirement.relative_path,
                    "The PDF needs a password for the requested document facts; provide an optional password file and retry.");
    }
    std::size_t total_attachment_content_bytes = 0U;
    for (const auto& attachment : facts.attachment_content) {
        const bool invalid_name = attachment.name.empty() ||
            attachment.name.size() > options.maximum_attachment_name_bytes ||
            std::any_of(attachment.name.begin(), attachment.name.end(), [](unsigned char byte) {
                return byte == 0U || byte < 0x20U || byte == 0x7fU;
            });
        if (invalid_name || attachment.decoded_size_bytes > kSubmissionValidatorMaximumAttachmentContentBytes ||
            (!attachment.content_available && (attachment.decoded_size_bytes != 0U ||
                                               attachment.pdf_structure_valid.has_value() ||
                                               attachment.page_count.has_value())) ||
            (attachment.page_count.has_value() && *attachment.page_count > options.maximum_document_pages) ||
            attachment.decoded_size_bytes > kSubmissionValidatorMaximumTotalAttachmentContentBytes -
                std::min(kSubmissionValidatorMaximumTotalAttachmentContentBytes, total_attachment_content_bytes)) {
            add_finding(report, options, SubmissionFindingKind::document_preflight_unavailable,
                        SubmissionFindingSeverity::warning, entry.relative_path, requirement.relative_path,
                        "The document inspector returned embedded attachment evidence outside the configured bounds.");
            return;
        }
        total_attachment_content_bytes += attachment.decoded_size_bytes;
    }
    if (requirement.require_unencrypted) {
        if (!facts.encrypted.has_value()) {
            add_finding(report, options, SubmissionFindingKind::encryption_status_unavailable,
                        SubmissionFindingSeverity::warning, entry.relative_path, requirement.relative_path,
                        "The document inspector could not determine whether the file is encrypted.");
        } else if (*facts.encrypted) {
            add_finding(report, options, SubmissionFindingKind::password_protected,
                        SubmissionFindingSeverity::error, entry.relative_path, requirement.relative_path,
                        "The PDF uses encryption and does not meet the unencrypted-file requirement.");
        }
    }
    if (requirement.required_page_size.has_value()) {
        if (!facts.page_sizes_available || facts.page_sizes.empty()) {
            add_finding(report, options, SubmissionFindingKind::page_size_unavailable,
                        SubmissionFindingSeverity::warning, entry.relative_path, requirement.relative_path,
                        "Page dimensions were unavailable from the configured document inspector.");
        } else {
            for (const auto& page : facts.page_sizes) {
                if (!page_size_matches(page, *requirement.required_page_size, requirement.page_size_tolerance_points)) {
                    add_finding(report, options, SubmissionFindingKind::page_size_mismatch,
                                SubmissionFindingSeverity::error, entry.relative_path, requirement.relative_path,
                                "At least one page does not match the required page dimensions.");
                    break;
                }
            }
        }
    }
    if (requirement.minimum_signatures != 0U) {
        if (!facts.signature_count.has_value()) {
            add_finding(report, options, SubmissionFindingKind::signature_unavailable,
                        SubmissionFindingSeverity::warning, entry.relative_path, requirement.relative_path,
                        "Digital-signature count was unavailable from the configured document inspector.");
        } else if (*facts.signature_count < requirement.minimum_signatures) {
            add_finding(report, options, SubmissionFindingKind::signature_missing,
                        SubmissionFindingSeverity::error, entry.relative_path, requirement.relative_path,
                        "The document has fewer digital signatures than required.");
        }
    }
    if (!requirement.required_attachment_names.empty()) {
        if (!facts.attachment_names_available) {
            add_finding(report, options, SubmissionFindingKind::attachment_check_unavailable,
                        SubmissionFindingSeverity::warning, entry.relative_path, requirement.relative_path,
                        "The document inspector could not enumerate embedded attachments.");
            return;
        }
        std::set<std::string> actual_names;
        for (const auto& name : facts.attachment_names) actual_names.insert(lower_ascii(name));
        for (const auto& expected : requirement.required_attachment_names) {
            if (!actual_names.contains(lower_ascii(expected))) {
                add_finding(report, options, SubmissionFindingKind::attachment_missing,
                            SubmissionFindingSeverity::error, entry.relative_path, expected,
                            "A required embedded attachment is missing.");
                continue;
            }
            if (!is_pdf_attachment_name(expected)) continue;

            bool content_unavailable = false;
            bool content_invalid = false;
            bool matching_content_seen = false;
            for (const auto& attachment : facts.attachment_content) {
                if (lower_ascii(attachment.name) != lower_ascii(expected)) continue;
                matching_content_seen = true;
                if (!attachment.content_available || !attachment.pdf_structure_valid.has_value()) {
                    content_unavailable = true;
                } else if (!*attachment.pdf_structure_valid || attachment.encrypted.value_or(false)) {
                    content_invalid = true;
                }
            }
            if (content_invalid) {
                add_finding(report, options, SubmissionFindingKind::attachment_content_invalid,
                            SubmissionFindingSeverity::error, entry.relative_path, expected,
                            "A required embedded PDF is encrypted or has invalid PDF structure.");
            } else if (!matching_content_seen || content_unavailable) {
                add_finding(report, options, SubmissionFindingKind::attachment_content_unavailable,
                            SubmissionFindingSeverity::warning, entry.relative_path, expected,
                            "The required embedded PDF content could not be validated within the configured bounds.");
            }
        }
    }
}

} // namespace

OperationResult<SubmissionPackageReport>
validate_submission_package(const std::filesystem::path& package_root, const SubmissionPackageOptions& options,
                            std::stop_token cancellation) {
    if (options.requirements.empty() || options.requirements.size() > kSubmissionValidatorMaximumRequirements ||
        options.maximum_entries == 0U || options.maximum_entries > kSubmissionValidatorMaximumEntries ||
        options.maximum_depth == 0U || options.maximum_depth > kSubmissionValidatorMaximumDepth ||
        options.maximum_findings == 0U || options.maximum_findings > kSubmissionValidatorMaximumFindings ||
        options.maximum_document_pages == 0U ||
        options.maximum_document_pages > kSubmissionValidatorMaximumDocumentPages ||
        options.maximum_document_attachments == 0U ||
        options.maximum_document_attachments > kSubmissionValidatorMaximumAttachments ||
        options.maximum_attachment_name_bytes == 0U ||
        options.maximum_attachment_name_bytes > kSubmissionValidatorMaximumPathBytes ||
        options.maximum_path_bytes == 0U || options.maximum_path_bytes > kSubmissionValidatorMaximumPathBytes ||
        options.maximum_file_bytes == 0U || options.maximum_file_bytes > kSubmissionValidatorMaximumFileBytes ||
        options.maximum_total_bytes == 0U || options.maximum_total_bytes > kSubmissionValidatorMaximumTotalBytes) {
        return failure(OperationErrorCode::invalid_input, "Submission validation limits or requirements are invalid.");
    }
    if (cancellation.stop_requested()) return failure(OperationErrorCode::cancelled, "Submission validation was cancelled.");
    for (const auto& requirement : options.requirements) {
        if (!valid_requirement(requirement) || requirement.relative_path.size() > options.maximum_path_bytes) {
            return failure(OperationErrorCode::invalid_input, "A submission file requirement is invalid or exceeds its bounds.");
        }
    }
    std::set<std::string> required_paths;
    std::set<std::string> required_keys;
    for (const auto& requirement : options.requirements) {
        auto key = comparison_key(requirement.relative_path);
        if (const auto* key_error = std::get_if<OperationError>(&key)) return *key_error;
        if (!required_paths.insert(requirement.relative_path).second ||
            !required_keys.insert(std::get<std::string>(std::move(key))).second) {
            return failure(OperationErrorCode::invalid_input,
                           "Submission requirements contain duplicate or case-colliding paths.");
        }
    }

    std::error_code error_code;
    const auto root_status = std::filesystem::status(package_root, error_code);
    if (error_code || !std::filesystem::is_directory(root_status)) {
        return failure(error_code ? OperationErrorCode::io_error : OperationErrorCode::invalid_input,
                       "The selected submission package is not a readable directory.");
    }
    const auto canonical_root = std::filesystem::canonical(package_root, error_code);
    if (error_code) return failure(OperationErrorCode::io_error, "The selected submission package could not be resolved.");

    SubmissionPackageReport report;
    std::vector<PackageEntry> entries;
    entries.reserve(std::min(options.maximum_entries, options.requirements.size() * 4U + 64U));
    std::filesystem::recursive_directory_iterator iterator(canonical_root,
        std::filesystem::directory_options::none, error_code);
    if (error_code) return failure(OperationErrorCode::permission_denied, "The selected submission package could not be scanned.");
    const std::filesystem::recursive_directory_iterator end;
    for (; iterator != end; iterator.increment(error_code)) {
        if (cancellation.stop_requested()) return failure(OperationErrorCode::cancelled, "Submission validation was cancelled.");
        if (error_code) return failure(OperationErrorCode::io_error, "A submission package entry could not be enumerated.");
        if (report.entries_scanned >= options.maximum_entries) {
            report.scan_truncated = true;
            add_finding(report, options, SubmissionFindingKind::scan_limit_reached, SubmissionFindingSeverity::error,
                        {}, {}, "The package entry limit was reached before the scan completed.");
            break;
        }
        if (iterator.depth() < 0 || static_cast<std::size_t>(iterator.depth()) >= options.maximum_depth) {
            report.scan_truncated = true;
            add_finding(report, options, SubmissionFindingKind::scan_limit_reached, SubmissionFindingSeverity::error,
                        {}, {}, "The package depth limit was reached before the scan completed.");
            iterator.disable_recursion_pending();
            continue;
        }
        ++report.entries_scanned;
        const auto absolute_path = iterator->path();
        const auto relative = absolute_path.lexically_relative(canonical_root);
        if (relative.empty() || relative.is_absolute()) {
            return failure(OperationErrorCode::io_error, "A relative package path could not be resolved.");
        }
        const auto relative_text = path_utf8(relative);
        if (relative_text.empty() || relative_text.size() > options.maximum_path_bytes) {
            add_finding(report, options, SubmissionFindingKind::scan_limit_reached, SubmissionFindingSeverity::error,
                        {}, {}, "A package path exceeded the configured path limit.");
            report.scan_truncated = true;
            iterator.disable_recursion_pending();
            continue;
        }
        const auto status = iterator->symlink_status(error_code);
        if (error_code) {
            error_code.clear();
            add_finding(report, options, SubmissionFindingKind::unreadable_file, SubmissionFindingSeverity::error,
                        relative_text, {}, "A package entry could not be inspected.");
            continue;
        }
        if (std::filesystem::is_symlink(status)) {
            add_finding(report, options, SubmissionFindingKind::symbolic_link, SubmissionFindingSeverity::error,
                        relative_text, {}, "Symbolic links are not accepted in submission packages.");
            iterator.disable_recursion_pending();
            continue;
        }
        if (std::filesystem::is_directory(status)) continue;
        if (!std::filesystem::is_regular_file(status)) {
            add_finding(report, options, SubmissionFindingKind::unreadable_file, SubmissionFindingSeverity::error,
                        relative_text, {}, "A package entry is not a regular file.");
            continue;
        }
        const auto size = iterator->file_size(error_code);
        if (error_code) {
            error_code.clear();
            add_finding(report, options, SubmissionFindingKind::unreadable_file, SubmissionFindingSeverity::error,
                        relative_text, {}, "The package file size could not be read.");
            continue;
        }
        if (size > std::numeric_limits<std::uint64_t>::max() - report.total_file_bytes) {
            report.scan_truncated = true;
            add_finding(report, options, SubmissionFindingKind::scan_limit_reached, SubmissionFindingSeverity::error,
                        relative_text, {}, "The aggregate package byte counter reached its maximum value.");
            break;
        }
        if (size > options.maximum_total_bytes || report.total_file_bytes > options.maximum_total_bytes - size) {
            report.scan_truncated = true;
            add_finding(report, options, SubmissionFindingKind::scan_limit_reached, SubmissionFindingSeverity::error,
                        relative_text, {}, "The aggregate package size limit was reached before the scan completed.");
            break;
        }
        report.total_file_bytes += size;
        ++report.files_scanned;
        auto key = comparison_key(relative_text);
        if (const auto* key_error = std::get_if<OperationError>(&key)) {
            (void)key_error;
            continue;
        }
        const bool content_scan_skipped = size > options.maximum_file_bytes;
        if (content_scan_skipped) {
            add_finding(report, options, SubmissionFindingKind::file_too_large, SubmissionFindingSeverity::error,
                        relative_text, {}, "The file exceeds the configured scan size limit.");
        }
        entries.push_back(PackageEntry{absolute_path, relative_text, std::get<std::string>(std::move(key)),
                                       status.type(), static_cast<std::uint64_t>(size), content_scan_skipped});
    }
    if (error_code) return failure(OperationErrorCode::io_error, "A submission package entry could not be enumerated.");

    std::sort(entries.begin(), entries.end(), [](const PackageEntry& left, const PackageEntry& right) {
        return left.relative_path < right.relative_path;
    });
    std::map<std::string, std::vector<std::size_t>> by_comparison_key;
    std::map<std::string, std::size_t> by_exact_path;
    for (std::size_t index = 0U; index < entries.size(); ++index) {
        by_comparison_key[entries[index].comparison_key].push_back(index);
        by_exact_path.emplace(entries[index].relative_path, index);
    }
    for (const auto& [key, indexes] : by_comparison_key) {
        (void)key;
        if (indexes.size() < 2U) continue;
        for (std::size_t position = 1U; position < indexes.size(); ++position) {
            add_finding(report, options, SubmissionFindingKind::ambiguous_name, SubmissionFindingSeverity::error,
                        entries[indexes[position]].relative_path, entries[indexes.front()].relative_path,
                        "Package paths collide after Unicode normalization and case folding.");
        }
    }
    std::set<std::size_t> matched_entries;
    for (const auto& requirement : options.requirements) {
        const auto exact = by_exact_path.find(requirement.relative_path);
        std::size_t matched_index = 0U;
        bool has_match = false;
        if (exact != by_exact_path.end()) {
            matched_index = exact->second;
            has_match = true;
        } else {
            auto required_key = comparison_key(requirement.relative_path);
            if (const auto* key_error = std::get_if<OperationError>(&required_key)) return *key_error;
            const auto candidates = by_comparison_key.find(std::get<std::string>(required_key));
            if (candidates == by_comparison_key.end()) {
                add_finding(report, options,
                            report.scan_truncated ? SubmissionFindingKind::scan_limit_reached
                                                  : SubmissionFindingKind::missing_file,
                            SubmissionFindingSeverity::error, requirement.relative_path, {},
                            report.scan_truncated ? "The scan ended before this required path could be confirmed."
                                                  : "A required file is missing from the package.");
                continue;
            }
            if (candidates->second.size() != 1U) {
                add_finding(report, options, SubmissionFindingKind::ambiguous_name, SubmissionFindingSeverity::error,
                            requirement.relative_path, {}, "Multiple package paths collide with the required filename.");
                continue;
            }
            matched_index = candidates->second.front();
            has_match = true;
            add_finding(report, options, SubmissionFindingKind::incorrect_name, SubmissionFindingSeverity::error,
                        entries[matched_index].relative_path, requirement.relative_path,
                        "A package file matches the required path after Unicode normalization and case folding, but its spelling differs.");
        }
        if (!has_match) continue;
        const auto& entry = entries[matched_index];
        matched_entries.insert(matched_index);
        if (entry.type != std::filesystem::file_type::regular) {
            add_finding(report, options, SubmissionFindingKind::missing_file, SubmissionFindingSeverity::error,
                        entry.relative_path, requirement.relative_path, "The required path is not a regular file.");
            continue;
        }
        inspect_requirement_file(entry, requirement, options, report, cancellation);
        if (cancellation.stop_requested()) return failure(OperationErrorCode::cancelled, "Submission validation was cancelled.");
    }

    if (options.report_unlisted_files) {
        for (std::size_t index = 0U; index < entries.size(); ++index) {
            if (!matched_entries.contains(index)) {
                add_finding(report, options, SubmissionFindingKind::unexpected_file, SubmissionFindingSeverity::warning,
                            entries[index].relative_path, {}, "The package contains a file that is not listed in the requirements.");
            }
        }
    }
    report.ready = !report.scan_truncated && report.findings_truncated == 0U &&
        std::none_of(report.findings.begin(), report.findings.end(), [](const SubmissionFinding& finding) {
            return finding.severity == SubmissionFindingSeverity::error ||
                   finding.kind == SubmissionFindingKind::document_preflight_unavailable ||
                   finding.kind == SubmissionFindingKind::format_check_unavailable ||
                   finding.kind == SubmissionFindingKind::page_size_unavailable ||
                   finding.kind == SubmissionFindingKind::signature_unavailable ||
                   finding.kind == SubmissionFindingKind::encryption_status_unavailable ||
                   finding.kind == SubmissionFindingKind::attachment_check_unavailable ||
                   finding.kind == SubmissionFindingKind::attachment_content_unavailable ||
                   finding.kind == SubmissionFindingKind::password_required;
        });
    return report;
}

std::string_view to_string(SubmissionFindingKind value) noexcept {
    switch (value) {
    case SubmissionFindingKind::missing_file: return "missing_file";
    case SubmissionFindingKind::incorrect_name: return "incorrect_name";
    case SubmissionFindingKind::ambiguous_name: return "ambiguous_name";
    case SubmissionFindingKind::unexpected_file: return "unexpected_file";
    case SubmissionFindingKind::symbolic_link: return "symbolic_link";
    case SubmissionFindingKind::unreadable_file: return "unreadable_file";
    case SubmissionFindingKind::file_too_large: return "file_too_large";
    case SubmissionFindingKind::format_mismatch: return "format_mismatch";
    case SubmissionFindingKind::format_check_unavailable: return "format_check_unavailable";
    case SubmissionFindingKind::mime_mismatch: return "mime_mismatch";
    case SubmissionFindingKind::document_preflight_unavailable: return "document_preflight_unavailable";
    case SubmissionFindingKind::encryption_status_unavailable: return "encryption_status_unavailable";
    case SubmissionFindingKind::password_protected: return "password_protected";
    case SubmissionFindingKind::password_required: return "password_required";
    case SubmissionFindingKind::page_size_mismatch: return "page_size_mismatch";
    case SubmissionFindingKind::page_size_unavailable: return "page_size_unavailable";
    case SubmissionFindingKind::signature_missing: return "signature_missing";
    case SubmissionFindingKind::signature_unavailable: return "signature_unavailable";
    case SubmissionFindingKind::attachment_missing: return "attachment_missing";
    case SubmissionFindingKind::attachment_check_unavailable: return "attachment_check_unavailable";
    case SubmissionFindingKind::attachment_content_unavailable: return "attachment_content_unavailable";
    case SubmissionFindingKind::attachment_content_invalid: return "attachment_content_invalid";
    case SubmissionFindingKind::scan_limit_reached: return "scan_limit_reached";
    }
    return "unknown";
}

std::string_view to_string(SubmissionFindingSeverity value) noexcept {
    switch (value) {
    case SubmissionFindingSeverity::info: return "info";
    case SubmissionFindingSeverity::warning: return "warning";
    case SubmissionFindingSeverity::error: return "error";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
