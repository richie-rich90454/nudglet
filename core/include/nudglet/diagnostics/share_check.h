// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kShareCheckMaximumFiles = 64U;
inline constexpr std::size_t kShareCheckMaximumTextBytes = 8U << 20U;
inline constexpr std::size_t kShareCheckMaximumTextSurfaceBytes = 1U << 20U;
inline constexpr std::size_t kShareCheckMaximumMetadataFields = 4'096U;
inline constexpr std::size_t kShareCheckMaximumTextSurfaces = 4'096U;
inline constexpr std::size_t kShareCheckMaximumImages = 32U;
inline constexpr std::size_t kShareCheckMaximumImagePixels = 32U << 20U;
inline constexpr std::size_t kShareCheckMaximumImageBytes = 128U << 20U;
inline constexpr std::uint32_t kShareCheckMaximumImageDimension = 16'384U;
inline constexpr std::size_t kShareCheckMaximumFindings = 16'384U;
inline constexpr std::size_t kShareCheckMaximumIdBytes = 64U;
inline constexpr std::size_t kShareCheckMaximumOcrBlocksPerImage = 128U;

enum class ShareCheckTextSource {
    document_text,
    comment,
    annotation,
    hidden_text,
    metadata_text,
    embedded_attachment
};
enum class ShareCheckFindingCategory {
    street_address,
    email_address,
    telephone_number,
    qr_code,
    credential,
    api_key,
    gps_metadata,
    face,
    comment,
    embedded_attachment,
    hidden_metadata,
    hidden_text
};
enum class ShareCheckFindingSource { document_text, comment, annotation, hidden_text, metadata, structure,
                                     embedded_attachment_content, ocr_text, qr_analysis, face_analysis };
enum class ShareCheckDisposition { needs_review, approved_for_disclosure, exclude_before_sharing, false_positive };

struct ShareCheckTextSurface {
    // Opaque ASCII token used to locate this surface in the host UI. Do not use a path or content.
    std::string_view surface_id;
    ShareCheckTextSource source{ShareCheckTextSource::document_text};
    std::string_view utf8_text;
};

struct ShareCheckMetadataField {
    // Opaque ASCII token used for review navigation; never copied into diagnostics as a value.
    std::string_view field_id;
    std::string_view name;
    std::string_view value;
    bool hidden{};
};

struct ShareCheckStructuralSignals {
    // These are parser-derived facts. The checker does not infer that an absent fact is false
    // unless the corresponding inspection-complete flag is true.
    bool gps_metadata_present{};
    bool comments_present{};
    bool hidden_metadata_present{};
    bool hidden_text_present{};
    std::size_t embedded_attachment_count{};
    bool metadata_inspection_complete{};
    bool structure_inspection_complete{};
    bool text_extraction_complete{};
};

struct ShareCheckRasterView {
    // Caller-owned, top-down RGB24 pixels; the checker never changes or retains the buffer.
    std::string_view image_id;
    std::span<const std::uint8_t> rgb24;
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
};

struct ShareCheckFileView {
    // Opaque ASCII token, not a path or filename. Identifies this explicitly selected file in UI.
    std::string_view file_id;
    std::span<const ShareCheckMetadataField> metadata;
    std::span<const ShareCheckTextSurface> text_surfaces;
    std::span<const ShareCheckRasterView> images;
    ShareCheckStructuralSignals structure;
};

struct ShareCheckImageAnalysis {
    // OCR strings are scanned and discarded; they are never copied into the report.
    std::vector<std::string> ocr_text_blocks;
    std::size_t qr_code_count{};
    std::size_t face_count{};
    bool ocr_complete{};
    bool qr_analysis_complete{};
    bool face_analysis_complete{};
};

// This optional callback is invoked synchronously on caller-supplied, decoded RGB24 data. It must
// perform local analysis only and must not transmit, retain, or modify the pixels. Its returned
// OCR strings are treated as sensitive input and discarded after scanning. The core cannot audit
// callback internals, so callers are responsible for using a trusted local implementation.
using ShareCheckImageAnalysisCallback =
    std::function<OperationResult<ShareCheckImageAnalysis>(const ShareCheckRasterView&, std::stop_token)>;

struct ShareCheckOptions {
    std::size_t maximum_text_bytes{kShareCheckMaximumTextBytes};
    std::size_t maximum_metadata_fields{kShareCheckMaximumMetadataFields};
    std::size_t maximum_text_surfaces{kShareCheckMaximumTextSurfaces};
    std::size_t maximum_images{kShareCheckMaximumImages};
    std::size_t maximum_image_pixels{kShareCheckMaximumImagePixels};
    std::size_t maximum_image_bytes{kShareCheckMaximumImageBytes};
    std::size_t maximum_findings{kShareCheckMaximumFindings};
};

struct ShareCheckFinding {
    std::size_t finding_id{};
    std::string file_id;
    std::string source_id;
    ShareCheckFindingSource source{ShareCheckFindingSource::document_text};
    ShareCheckFindingCategory category{ShareCheckFindingCategory::street_address};
    std::size_t occurrence_count{};
    // First matching byte span in the supplied UTF-8 source, when available. No matched text is
    // ever included. A host may use the location to open a local review surface.
    std::optional<std::size_t> first_byte_offset;
    std::optional<std::size_t> first_byte_length;
    ShareCheckDisposition disposition{ShareCheckDisposition::needs_review};
};

struct ShareCheckFileCoverage {
    std::string file_id;
    bool metadata_complete{};
    bool structure_complete{};
    bool text_complete{};
    bool ocr_complete{true};
    bool qr_analysis_complete{true};
    bool face_analysis_complete{true};
};

struct ShareCheckReport {
    std::vector<ShareCheckFinding> findings;
    std::vector<ShareCheckFileCoverage> file_coverage;
    std::size_t selected_file_count{};
    std::size_t finding_count{};
    bool inspection_complete{};
    // Always true: Share Check only creates a disclosure report and never edits the input files.
    bool source_data_mutated{};
    // True when every finding has an explicit user disposition; new findings start unreviewed.
    bool all_findings_reviewed{};
};

// Inspects explicitly supplied local metadata, extracted UTF-8 text and parser-derived structural
// signals. Image analysis is opt-in through a caller-provided local callback. Findings contain
// only categories, opaque caller IDs, occurrence counts, and optional byte offsets; they never
// contain matched values, file paths, OCR text, metadata values, or decoded QR payloads.
//
// This is not a native document parser or content extractor. The caller must supply all available
// surfaces and accurately set coverage flags. The core performs text checks for common addresses,
// emails, phone numbers, credentials and API keys; it cannot establish that extraction was complete.
[[nodiscard]] OperationResult<ShareCheckReport>
inspect_for_sharing(std::span<const ShareCheckFileView> files,
                    const ShareCheckImageAnalysisCallback& image_analysis = {},
                    const ShareCheckOptions& options = {}, std::stop_token cancellation = {});

// Applies a review disposition to the report only. No source content is modified. The optional
// source offset/text remains outside this function and should be displayed from the local source.
[[nodiscard]] bool set_share_check_disposition(ShareCheckReport& report, std::size_t finding_id,
                                               ShareCheckDisposition disposition) noexcept;

[[nodiscard]] std::string_view to_string(ShareCheckFindingCategory category) noexcept;
[[nodiscard]] std::string_view to_string(ShareCheckFindingSource source) noexcept;
[[nodiscard]] std::string_view to_string(ShareCheckDisposition disposition) noexcept;

} // namespace nudglet::diagnostics
