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

inline constexpr std::size_t kPdfFontAuditorMaximumInputBytes = 32U * 1024U * 1024U;
inline constexpr std::size_t kPdfFontAuditorMaximumPages = 10'000U;
inline constexpr std::size_t kPdfFontAuditorMaximumTreeNodes = 100'000U;
inline constexpr std::size_t kPdfFontAuditorMaximumFontUses = 20'000U;
inline constexpr std::size_t kPdfFontAuditorMaximumFormDepth = 32U;
inline constexpr std::size_t kPdfFontAuditorMaximumFindings = 512U;
inline constexpr std::size_t kPdfFontAuditorMaximumMessageBytes = 512U;
inline constexpr std::size_t kPdfFontAuditorMaximumExportedNameBytes = 512U;
inline constexpr std::size_t kPdfFontAuditorMaximumResourcePathBytes = 4U << 10U;

enum class PdfFontAuditorSeverity { information, warning, error };
enum class PdfFontProgramStatus { embedded_program_found, no_embedded_program_reference, unknown };
enum class PdfFontSubstitutionRisk {
    elevated_due_to_missing_program,
    not_indicated_by_embedding_evidence,
    unknown
};
enum class PdfFontUnicodeMapStatus { stream_present, absent, invalid_reference, unknown };
enum class PdfFontGlyphCoverageStatus { not_evaluated };
enum class PdfFontTextExtractionStatus { unavailable };

enum class PdfFontAuditorFindingKind {
    missing_font_program,
    unicode_map_absent,
    malformed_font_resource,
    page_tree_incomplete,
    resource_traversal_incomplete,
    qpdf_warning,
    parser_error
};

struct PdfFontAuditorFinding {
    PdfFontAuditorFindingKind kind{PdfFontAuditorFindingKind::resource_traversal_incomplete};
    PdfFontAuditorSeverity severity{PdfFontAuditorSeverity::warning};
    std::string message;
    std::size_t page_number{}; // 1-based; zero means document-wide.
};

struct PdfFontAuditorFontUse {
    std::size_t page_number{}; // 1-based.
    std::string resource_name;
    // Empty for direct dictionaries or when qpdf could not identify the indirect object.
    std::int32_t object_number{};
    std::int32_t generation{};
    std::string base_font_name;
    std::string subtype;
    std::string encoding_name;
    bool encoding_differences_present{};
    bool standard_base14_font{};
    // This indicates the conventional six-uppercase-letter '+' subset name prefix only.
    bool subset_prefix_declared{};
    PdfFontProgramStatus program_status{PdfFontProgramStatus::unknown};
    PdfFontSubstitutionRisk substitution_risk{PdfFontSubstitutionRisk::unknown};
    PdfFontUnicodeMapStatus unicode_map_status{PdfFontUnicodeMapStatus::unknown};
    // qpdf exposes the stream object, but this implementation does not parse/validate CMap data.
    PdfFontGlyphCoverageStatus glyph_coverage{PdfFontGlyphCoverageStatus::not_evaluated};
    PdfFontTextExtractionStatus text_extraction{PdfFontTextExtractionStatus::unavailable};
    // A resource path may include Form XObject names, e.g. /XObjectName/Font.
    std::string resource_path;
};

struct PdfFontAuditorOptions {
    std::size_t maximum_input_bytes{kPdfFontAuditorMaximumInputBytes};
    std::size_t maximum_pages{kPdfFontAuditorMaximumPages};
    std::size_t maximum_tree_nodes{kPdfFontAuditorMaximumTreeNodes};
    std::size_t maximum_font_uses{kPdfFontAuditorMaximumFontUses};
    std::size_t maximum_form_depth{kPdfFontAuditorMaximumFormDepth};
    std::size_t maximum_findings{kPdfFontAuditorMaximumFindings};
};

struct PdfFontAuditorReport {
    std::size_t input_bytes{};
    std::size_t page_count{};
    std::size_t page_tree_nodes_visited{};
    std::size_t form_xobjects_visited{};
    std::size_t font_resource_uses{};
    std::size_t font_uses_with_embedded_programs{};
    std::size_t font_uses_without_embedded_program_references{};
    std::size_t font_uses_with_unknown_embedding_status{};
    std::size_t qpdf_warning_count{};
    std::size_t pages_without_resource_dictionary{};
    bool parsing_completed{};
    bool page_tree_complete{};
    bool resource_traversal_complete{};
    bool font_use_list_truncated{};
    bool findings_truncated{};
    bool messages_truncated{};
    bool resource_names_truncated{};
    bool character_extraction_performed{};
    bool unsupported_glyph_detection_performed{};
    bool unicode_map_contents_validated{};
    std::vector<PdfFontAuditorFontUse> font_uses;
    std::vector<PdfFontAuditorFinding> findings;
};

// Read-only qpdf inspection of page dictionaries, inherited page resources, and nested Form
// XObject resources. A reported ToUnicode stream means only that a stream object is present; its
// CMap contents and code-space coverage are not interpreted. Text-showing operators are not
// decoded, so actual character extraction and unsupported-glyph detection are unavailable. Names
// returned in reports are byte-escaped and bounded; resource_names_truncated marks clipped values.
// Cancellation is checked between qpdf operations; an active qpdf parse call cannot be interrupted.
[[nodiscard]] OperationResult<PdfFontAuditorReport>
inspect_pdf_fonts(std::span<const std::byte> pdf_bytes,
                  const PdfFontAuditorOptions& options = {},
                  std::stop_token cancellation = {});

[[nodiscard]] const char* to_string(PdfFontAuditorFindingKind kind) noexcept;
[[nodiscard]] const char* to_string(PdfFontAuditorSeverity severity) noexcept;
[[nodiscard]] const char* to_string(PdfFontProgramStatus status) noexcept;
[[nodiscard]] const char* to_string(PdfFontSubstitutionRisk risk) noexcept;
[[nodiscard]] const char* to_string(PdfFontUnicodeMapStatus status) noexcept;
[[nodiscard]] const char* to_string(PdfFontGlyphCoverageStatus status) noexcept;
[[nodiscard]] const char* to_string(PdfFontTextExtractionStatus status) noexcept;

} // namespace nudglet::diagnostics
