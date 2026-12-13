// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kPdfFormDoctorMaximumInputBytes = 32U << 20U;
inline constexpr std::size_t kPdfFormDoctorMaximumPages = 10'000U;
inline constexpr std::size_t kPdfFormDoctorMaximumTreeNodes = 100'000U;
inline constexpr std::size_t kPdfFormDoctorMaximumFields = 20'000U;
inline constexpr std::size_t kPdfFormDoctorMaximumAnnotations = 50'000U;
inline constexpr std::size_t kPdfFormDoctorMaximumActions = 10'000U;
inline constexpr std::size_t kPdfFormDoctorMaximumDepth = 64U;
inline constexpr std::size_t kPdfFormDoctorMaximumFindings = 1'000U;
inline constexpr std::size_t kPdfFormDoctorMaximumFieldNameBytes = 4'096U;
inline constexpr std::size_t kPdfFormDoctorMaximumTotalFieldNameBytes = 4U << 20U;

enum class PdfFormDoctorSeverity { information, warning, error };
enum class PdfFormDoctorFindingKind {
    acroform_absent,
    malformed_acroform,
    xfa_form_unsupported,
    page_tree_incomplete,
    field_tree_incomplete,
    malformed_field,
    duplicate_field_name,
    missing_field_value,
    widget_parent_unresolved,
    widget_missing_page_annotation,
    appearance_missing,
    appearance_malformed,
    appearance_normal_missing,
    appearance_stream_missing_for_value,
    appearance_resources_missing,
    appearance_structure_unknown,
    appearance_freshness_unknown,
    need_appearances_enabled,
    hidden_annotation,
    malformed_annotation,
    link_target_missing,
    link_destination_invalid,
    link_destination_unresolved,
    external_link_target_unchecked,
    embedded_action,
    action_structure_unknown,
    traversal_limit,
    qpdf_warning,
    parser_error
};

enum class PdfFormFieldValueStatus { present, missing, empty, malformed, unknown };
enum class PdfAnnotationAppearanceStatus { present, missing, malformed, unknown, not_applicable };
enum class PdfFormDoctorCoverage { complete, partial, unavailable };

struct PdfFormDoctorFinding {
    PdfFormDoctorFindingKind kind{PdfFormDoctorFindingKind::field_tree_incomplete};
    PdfFormDoctorSeverity severity{PdfFormDoctorSeverity::warning};
    std::string message;
    std::size_t page_number{};       // 1-based; zero means document-wide.
    std::size_t field_index{};       // 1-based; zero means not field-specific.
    std::size_t annotation_index{};  // 1-based; zero means not annotation-specific.
    std::uint32_t object_number{};
    std::uint16_t generation{};
};

struct PdfFormFieldRecord {
    std::size_t field_index{};
    std::uint32_t object_number{};
    std::uint16_t generation{};
    std::string field_type; // Restricted to standard /FT names, or "unknown".
    bool full_name_present{};
    bool terminal_field{};
    bool required{};
    std::size_t widget_count{};
    PdfFormFieldValueStatus value_status{PdfFormFieldValueStatus::unknown};
    std::string duplicate_name_group; // Opaque generated group ID; field names are never returned.
};

struct PdfAnnotationRecord {
    std::size_t annotation_index{};
    std::size_t page_number{};
    std::uint32_t object_number{};
    std::uint16_t generation{};
    std::string subtype_name; // Sanitized PDF annotation subtype, or "unknown".
    std::uint32_t flags{};
    bool hidden_or_not_viewable{};
    PdfAnnotationAppearanceStatus appearance_status{PdfAnnotationAppearanceStatus::unknown};
    std::vector<std::string> action_types; // Whitelisted action names; parameters/targets are omitted.
    bool action_structure_complete{};
    bool external_target_semantics_known{};
};

struct PdfFormDoctorOptions {
    // Limits may be lowered but not raised above the public hard limits.
    std::size_t maximum_input_bytes{kPdfFormDoctorMaximumInputBytes};
    std::size_t maximum_pages{kPdfFormDoctorMaximumPages};
    std::size_t maximum_tree_nodes{kPdfFormDoctorMaximumTreeNodes};
    std::size_t maximum_fields{kPdfFormDoctorMaximumFields};
    std::size_t maximum_annotations{kPdfFormDoctorMaximumAnnotations};
    std::size_t maximum_actions{kPdfFormDoctorMaximumActions};
    std::size_t maximum_depth{kPdfFormDoctorMaximumDepth};
    std::size_t maximum_findings{kPdfFormDoctorMaximumFindings};
};

struct PdfFormDoctorReport {
    std::size_t input_bytes{};
    std::size_t page_count{}; // Enumerated pages; may be partial when page_tree_complete is false.
    std::size_t page_tree_nodes_visited{};
    std::size_t field_nodes_visited{};
    std::size_t field_count{}; // Number of returned field records, not an estimate of omitted records.
    std::size_t terminal_field_count{}; // Count among visited records; may be partial.
    std::size_t duplicate_field_name_groups{};
    std::size_t annotation_count{}; // Annotations examined, including malformed entries.
    std::size_t hidden_annotation_count{};
    std::size_t widget_annotation_count{};
    std::size_t action_nodes_visited{};
    std::size_t qpdf_warning_count{};
    bool parsing_completed{};
    bool page_tree_complete{};
    bool form_tree_complete{};
    bool annotation_traversal_complete{};
    bool action_traversal_complete{};
    bool field_records_truncated{};
    bool annotation_records_truncated{};
    bool findings_truncated{};
    bool acroform_present{};
    bool xfa_present{};
    bool need_appearances_enabled{};
    bool appearance_stream_semantics_validated{};
    bool appearance_freshness_validated{};
    bool action_execution_or_external_targets_checked{};
    PdfFormDoctorCoverage appearance_semantics_coverage{PdfFormDoctorCoverage::unavailable};
    PdfFormDoctorCoverage action_semantics_coverage{PdfFormDoctorCoverage::unavailable};
    std::vector<PdfFormFieldRecord> fields;
    std::vector<PdfAnnotationRecord> annotations;
    std::vector<PdfFormDoctorFinding> findings;
};

// Read-only qpdf inspection of AcroForm field trees, widget appearances, page annotations,
// actions, and simple local-link destinations. Appearance checks are structural only: normal
// appearance presence, emptiness, and resource availability when a field value exists. It does not
// execute actions, render or refresh appearance streams, compare visual appearances to current
// field values, or contact external link targets.
// Unknown or unsupported structures are reported as incomplete/unknown rather than treated as
// valid. Cancellation is checked between qpdf operations; an active qpdf parse cannot be stopped.
[[nodiscard]] OperationResult<PdfFormDoctorReport>
inspect_pdf_forms_and_annotations(std::span<const std::byte> pdf_bytes,
                                  const PdfFormDoctorOptions& options = {},
                                  std::stop_token cancellation = {});

[[nodiscard]] const char* to_string(PdfFormDoctorFindingKind kind) noexcept;
[[nodiscard]] const char* to_string(PdfFormDoctorSeverity severity) noexcept;
[[nodiscard]] const char* to_string(PdfFormFieldValueStatus status) noexcept;
[[nodiscard]] const char* to_string(PdfAnnotationAppearanceStatus status) noexcept;
[[nodiscard]] const char* to_string(PdfFormDoctorCoverage coverage) noexcept;

} // namespace nudglet::diagnostics
