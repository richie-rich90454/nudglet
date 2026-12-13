// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kSubmissionValidatorMaximumRequirements = 10'000U;
inline constexpr std::size_t kSubmissionValidatorMaximumEntries = 250'000U;
inline constexpr std::size_t kSubmissionValidatorMaximumDepth = 128U;
inline constexpr std::size_t kSubmissionValidatorMaximumFindings = 50'000U;
inline constexpr std::size_t kSubmissionValidatorMaximumDocumentPages = 100'000U;
inline constexpr std::size_t kSubmissionValidatorMaximumAttachments = 10'000U;
inline constexpr std::size_t kSubmissionValidatorMaximumSignatures = 1'000U;
inline constexpr std::size_t kSubmissionValidatorMaximumPathBytes = 16U << 10U;
inline constexpr std::size_t kSubmissionValidatorMaximumPasswordBytes = 4U << 10U;
inline constexpr std::size_t kSubmissionValidatorMaximumAttachmentContentBytes = 32U << 20U;
inline constexpr std::size_t kSubmissionValidatorMaximumTotalAttachmentContentBytes = 128U << 20U;
inline constexpr std::uint64_t kSubmissionValidatorMaximumFileBytes = 64ULL << 30U;
inline constexpr std::uint64_t kSubmissionValidatorMaximumTotalBytes = 1ULL << 40U;

enum class SubmissionFindingSeverity { info, warning, error };
enum class SubmissionFindingKind {
    missing_file,
    incorrect_name,
    ambiguous_name,
    unexpected_file,
    symbolic_link,
    unreadable_file,
    file_too_large,
    format_mismatch,
    format_check_unavailable,
    mime_mismatch,
    document_preflight_unavailable,
    password_protected,
    password_required,
    page_size_mismatch,
    page_size_unavailable,
    encryption_status_unavailable,
    signature_missing,
    signature_unavailable,
    attachment_missing,
    attachment_check_unavailable,
    attachment_content_unavailable,
    attachment_content_invalid,
    scan_limit_reached
};

struct SubmissionPageSize {
    double width_points{};
    double height_points{};
};

struct SubmissionDocumentFacts {
    std::optional<bool> encrypted;
    bool page_sizes_available{};
    std::vector<SubmissionPageSize> page_sizes;
    std::optional<std::size_t> signature_count;
    bool attachment_names_available{};
    std::vector<std::string> attachment_names;
    struct AttachmentContent {
        std::string name;
        std::size_t decoded_size_bytes{};
        bool content_available{};
        std::optional<bool> pdf_structure_valid;
        std::optional<bool> encrypted;
        std::optional<std::size_t> page_count;
    };
    std::vector<AttachmentContent> attachment_content;
    // True only when qpdf rejected the empty password and no supplied password opened the PDF.
    bool password_required{};
};

struct SubmissionDocumentInspectionLimits {
    std::size_t maximum_file_bytes{};
    std::size_t maximum_pages{10'000U};
    std::size_t maximum_attachments{1'000U};
    std::size_t maximum_attachment_name_bytes{4U << 10U};
    std::size_t maximum_attachment_content_bytes{kSubmissionValidatorMaximumAttachmentContentBytes};
    std::size_t maximum_total_attachment_content_bytes{kSubmissionValidatorMaximumTotalAttachmentContentBytes};
};

using SubmissionDocumentInspector = std::function<OperationResult<SubmissionDocumentFacts>(
    const std::filesystem::path& file, const SubmissionDocumentInspectionLimits& limits,
    std::stop_token cancellation)>;

// The callback is invoked only by the built-in qpdf inspector when an encrypted PDF needs decrypted
// facts. Password text is bounded, rejected if it contains NUL, and wiped by the core after use.
// Callers should load secrets from a protected local source; passwords are never report data.
using SubmissionDocumentPasswordProvider = std::function<std::optional<std::string>(
    const std::filesystem::path& file, std::stop_token cancellation)>;

struct SubmissionFileRequirement {
    // UTF-8 project-relative path, with forward slashes. Absolute paths and dot segments are rejected.
    std::string relative_path;
    std::uint64_t maximum_size_bytes{}; // Zero means no per-file limit.
    std::vector<std::string> expected_extensions; // Include the leading period, such as ".pdf".
    std::optional<std::string> expected_format_name; // Compared to the bounded file-signature result.
    std::optional<std::string> declared_mime_type;
    bool require_unencrypted{};
    std::optional<SubmissionPageSize> required_page_size;
    double page_size_tolerance_points{1.0};
    std::size_t minimum_signatures{};
    std::vector<std::string> required_attachment_names;
};

struct SubmissionPackageOptions {
    std::vector<SubmissionFileRequirement> requirements;
    bool report_unlisted_files{false};
    std::size_t maximum_entries{100'000U};
    std::size_t maximum_depth{64U};
    std::size_t maximum_findings{20'000U};
    std::size_t maximum_document_pages{10'000U};
    std::size_t maximum_document_attachments{1'000U};
    std::size_t maximum_attachment_name_bytes{4U << 10U};
    std::size_t maximum_path_bytes{4U << 10U};
    std::uint64_t maximum_file_bytes{8ULL << 30U};
    std::uint64_t maximum_total_bytes{256ULL << 30U};
    SubmissionDocumentInspector document_inspector;
    SubmissionDocumentPasswordProvider document_password_provider;
};

struct SubmissionFinding {
    SubmissionFindingKind kind{SubmissionFindingKind::unreadable_file};
    SubmissionFindingSeverity severity{SubmissionFindingSeverity::warning};
    std::string relative_path;
    std::string related_path;
    std::string message;
};

struct SubmissionPackageReport {
    std::size_t entries_scanned{};
    std::size_t files_scanned{};
    std::uint64_t total_file_bytes{};
    std::vector<SubmissionFinding> findings;
    std::size_t findings_truncated{};
    bool scan_truncated{};
    bool ready{};
};

// Validates an explicitly selected local package directory. The operation is read-only and rejects
// symbolic-link entries. Requested document checks use the bounded local qpdf PDF inspector by
// default; required embedded attachments named as PDFs also have their decoded content and nested
// PDF page tree checked within strict byte, object, and page limits. Callers may provide a replacement
// inspector for other document formats or controlled fixtures.
[[nodiscard]] OperationResult<SubmissionPackageReport>
validate_submission_package(const std::filesystem::path& package_root, const SubmissionPackageOptions& options,
                           std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(SubmissionFindingKind value) noexcept;
[[nodiscard]] std::string_view to_string(SubmissionFindingSeverity value) noexcept;

} // namespace nudglet::diagnostics
