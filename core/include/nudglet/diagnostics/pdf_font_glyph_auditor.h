// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <functional>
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
inline constexpr std::size_t kPdfFontAuditorMaximumTextBytesPerPage = 160U << 10U;
inline constexpr std::size_t kPdfFontAuditorMaximumTextBytes = 4U << 20U;

enum class PdfFontAuditorSeverity { information, warning, error };
enum class PdfFontProgramStatus { embedded_program_found, no_embedded_program_reference, unknown };
enum class PdfFontSubstitutionRisk {
    elevated_due_to_missing_program,
    not_indicated_by_embedding_evidence,
    unknown
};
enum class PdfFontUnicodeMapStatus { stream_present, absent, invalid_reference, unknown };
enum class PdfFontGlyphCoverageStatus { not_evaluated };
enum class PdfFontTextExtractionStatus {
    // No page-text provider was configured, so characters were not extracted.
    unavailable,
    // The page produced text and this font is its only font resource. Attribution is inferred from
    // page exclusivity, not from per-glyph font evidence.
    extractable_text_attributed_by_page_exclusivity,
    // The page produced text, but several font resources share it, so the producing font is unknown.
    text_present_but_unattributed,
    // The page produced no extractable characters. This does not prove the font lacks glyphs: the
    // page may be image-only, may not paint this font, or may hold text outside the extracted area.
    no_extractable_text_observed,
    // Page text could not be obtained for this font's page.
    provider_failed
};

enum class PdfFontAuditorFindingKind {
    missing_font_program,
    unicode_map_absent,
    malformed_font_resource,
    page_tree_incomplete,
    resource_traversal_incomplete,
    unusable_unicode_mapping_observed,
    text_extraction_incomplete,
    qpdf_warning,
    parser_error
};

struct PdfFontAuditorFinding {
    PdfFontAuditorFindingKind kind{PdfFontAuditorFindingKind::resource_traversal_incomplete};
    PdfFontAuditorSeverity severity{PdfFontAuditorSeverity::warning};
    std::string message;
    std::size_t page_number{}; // 1-based; zero means document-wide.
};

// Page text returned by an optional caller-supplied provider. The auditor counts code points,
// enforces its own byte bounds, and never copies the text into its report.
struct PdfFontPageText {
    std::string text_utf8;
    bool truncated{};
};

// Optional page-text seam. The auditor never opens files or links a PDF engine itself; a caller can
// adapt PdfiumWorkerClient::extract_page_text by binding the input path and request identifier.
// Page indexes are zero-based and stay within the page count established by the qpdf traversal. The
// callback must be bounded and cancellation-aware; the auditor checks the token around each call.
struct PdfFontTextProvider {
    std::function<OperationResult<PdfFontPageText>(std::uint32_t page_index,
                                                  std::stop_token cancellation)>
        extract_page_text;
};

// Per-page text evidence. Only counters are retained; extracted text is discarded after counting.
struct PdfFontAuditorPageTextEvidence {
    std::size_t page_number{}; // 1-based.
    std::size_t font_resource_uses{};
    std::size_t extracted_characters{};
    // Invalid UTF-8 sequences, U+FFFD replacement characters, and NUL.
    std::size_t unusable_code_points{};
    bool text_obtained{};
    bool text_truncated{};
    bool provider_failed{};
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
    // Populated only when the page's text is attributable by page exclusivity.
    std::size_t attributed_extracted_characters{};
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
    std::size_t maximum_text_bytes_per_page{kPdfFontAuditorMaximumTextBytesPerPage};
    std::size_t maximum_text_bytes{kPdfFontAuditorMaximumTextBytes};
    // Optional page-text provider; it must outlive the inspection call. When null, character
    // extraction and font text coverage stay explicitly unavailable.
    const PdfFontTextProvider* text_provider{};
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
    std::size_t text_pages_attempted{};
    std::size_t text_pages_with_extractable_text{};
    std::size_t text_pages_without_extractable_text{};
    std::size_t text_pages_failed{};
    std::size_t text_pages_skipped_due_to_limit{};
    std::size_t extracted_character_count{};
    std::size_t unusable_code_point_count{};
    std::size_t font_uses_with_attributed_text{};
    std::size_t font_uses_with_unattributed_text{};
    std::size_t font_uses_without_extractable_text{};
    std::size_t font_uses_with_failed_text_extraction{};
    bool parsing_completed{};
    bool page_tree_complete{};
    bool resource_traversal_complete{};
    bool font_use_list_truncated{};
    bool findings_truncated{};
    bool messages_truncated{};
    bool resource_names_truncated{};
    // True when a page-text provider was configured, even if no page was reached.
    bool text_extraction_available{};
    // True only when every page was examined without provider failure or byte-limit truncation.
    bool text_extraction_complete{};
    bool text_evidence_truncated{};
    bool character_extraction_performed{};
    bool unsupported_glyph_detection_performed{};
    bool unicode_map_contents_validated{};
    std::vector<PdfFontAuditorFontUse> font_uses;
    std::vector<PdfFontAuditorFinding> findings;
    std::vector<PdfFontAuditorPageTextEvidence> page_text_evidence;
};

// Read-only qpdf inspection of page dictionaries, inherited page resources, and nested Form
// XObject resources. A reported ToUnicode stream means only that a stream object is present; its
// CMap contents and code-space coverage are not interpreted. Text-showing operators are not
// decoded by qpdf, so font-level text coverage comes only from the optional page-text provider:
// characters are counted per page, unusable code points are counted, and a font is credited with
// text only when it is the sole font resource on its page (an inference from exclusivity, not
// per-glyph proof). With no provider, character extraction and font text coverage are reported as
// unavailable. Extracted text is never retained in the report. Names returned in reports are
// byte-escaped and bounded; resource_names_truncated marks clipped values. Cancellation is checked
// between qpdf operations and around provider calls; an active qpdf parse call cannot be interrupted.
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
