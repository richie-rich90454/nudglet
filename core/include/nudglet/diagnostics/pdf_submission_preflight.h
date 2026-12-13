// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kPdfSubmissionPreflightMaximumInputBytes = 32U * 1024U * 1024U;
inline constexpr std::size_t kPdfSubmissionPreflightMaximumPages = 10'000U;
inline constexpr std::size_t kPdfSubmissionPreflightMaximumTreeNodes = 100'000U;
inline constexpr std::size_t kPdfSubmissionPreflightMaximumImages = 20'000U;
inline constexpr std::size_t kPdfSubmissionPreflightMaximumImagePlacements = 40'000U;
inline constexpr std::size_t kPdfSubmissionPreflightMaximumFindings = 512U;
inline constexpr std::size_t kPdfSubmissionPreflightMaximumProfileEntries = 128U;
inline constexpr std::size_t kPdfSubmissionPreflightMaximumMetadataBytes = 16U * 1024U;
inline constexpr std::size_t kPdfSubmissionPreflightMaximumMessageBytes = 512U;
inline constexpr std::size_t kPdfSubmissionPreflightMaximumResourcePathBytes = 256U;
inline constexpr double kPdfSubmissionPreflightMaximumPageDimensionPoints = 14'400.0;
inline constexpr double kPdfSubmissionPreflightMaximumDpi = 100'000.0;

enum class PdfSubmissionOrientation { portrait, landscape, square };
enum class PdfSubmissionColorSpace {
    device_gray,
    device_rgb,
    device_cmyk,
    icc_based,
    indexed,
    separation,
    device_n,
    pattern,
    stencil_mask,
    unknown
};
enum class PdfSubmissionSignaturePolicy {
    unrestricted,
    require_signature,
    require_structurally_valid_signature,
    forbid_signature
};
enum class PdfSubmissionReadiness { ready, not_ready, incomplete };
enum class PdfSubmissionFindingSeverity { information, warning, error };
enum class PdfSubmissionFindingKind {
    file_size_below_minimum,
    file_size_above_maximum,
    page_count_below_minimum,
    page_count_above_maximum,
    page_dimensions_out_of_range,
    orientation_not_allowed,
    pdf_version_not_allowed,
    required_font_embedding_missing,
    font_embedding_evidence_incomplete,
    image_resolution_below_minimum,
    image_resolution_evidence_unavailable,
    image_color_space_not_allowed,
    image_color_space_unknown,
    required_metadata_property_missing,
    required_metadata_value_mismatch,
    xmp_metadata_missing,
    signature_required_but_missing,
    signature_forbidden,
    signature_byte_range_malformed,
    signature_cryptographic_validity_unchecked,
    required_pdfa_conformance_unavailable,
    parser_recovery_warning,
    page_tree_incomplete,
    image_resource_traversal_incomplete,
    metadata_inspection_incomplete,
    parser_error,
    traversal_limit
};

struct PdfSubmissionDimensionBounds {
    double minimum_width_points{};
    double maximum_width_points{};
    double minimum_height_points{};
    double maximum_height_points{};
};

struct PdfSubmissionRequiredProperty {
    // PDF Info dictionary property name, without its leading slash (for example, "Title").
    std::string name;
    // If set, the property must be a PDF text string with this exact decoded byte value.
    std::optional<std::string> expected_text_value;
};

struct PdfSubmissionPreflightProfile {
    std::string profile_id;
    std::optional<std::uint64_t> minimum_file_size_bytes;
    std::optional<std::uint64_t> maximum_file_size_bytes;
    std::optional<std::uint32_t> minimum_page_count;
    std::optional<std::uint32_t> maximum_page_count;
    std::optional<PdfSubmissionDimensionBounds> page_dimension_bounds;
    std::vector<PdfSubmissionOrientation> allowed_orientations;
    std::vector<std::string> allowed_pdf_versions;
    bool require_embedded_fonts{};
    std::optional<double> minimum_image_dpi;
    std::vector<PdfSubmissionColorSpace> allowed_image_color_spaces;
    std::vector<PdfSubmissionRequiredProperty> required_info_properties;
    bool require_xmp_metadata{};
    PdfSubmissionSignaturePolicy signature_policy{PdfSubmissionSignaturePolicy::unrestricted};
    // A requested PDF/A level is always reported as unverified: this component does not include
    // a PDF/A conformance validator and must not imply standards conformance from metadata alone.
    std::optional<std::string> required_pdfa_conformance;
};

struct PdfSubmissionImagePlacementEvidence {
    std::int32_t image_object_number{};
    std::int32_t image_generation{};
    std::size_t page_number{}; // 1-based.
    // Caller-supplied minimum displayed size across every occurrence of this image on this page.
    double minimum_display_width_points{};
    double minimum_display_height_points{};
    std::size_t occurrence_count{};
    bool all_occurrences_accounted_for{};
    std::string evidence_source_id;
};

struct PdfSubmissionPreflightOptions {
    std::size_t maximum_input_bytes{kPdfSubmissionPreflightMaximumInputBytes};
    std::size_t maximum_pages{kPdfSubmissionPreflightMaximumPages};
    std::size_t maximum_tree_nodes{kPdfSubmissionPreflightMaximumTreeNodes};
    std::size_t maximum_images{kPdfSubmissionPreflightMaximumImages};
    std::size_t maximum_image_placements{kPdfSubmissionPreflightMaximumImagePlacements};
    std::size_t maximum_findings{kPdfSubmissionPreflightMaximumFindings};
};

struct PdfSubmissionPageRecord {
    std::size_t page_number{}; // 1-based.
    double width_points{};
    double height_points{};
    int rotation_degrees{};
    PdfSubmissionOrientation orientation{PdfSubmissionOrientation::square};
};

struct PdfSubmissionImageRecord {
    std::size_t page_number{}; // 1-based resource association; one row per image resource per page.
    std::int32_t object_number{};
    std::int32_t generation{};
    std::string resource_path;
    std::uint32_t pixel_width{};
    std::uint32_t pixel_height{};
    PdfSubmissionColorSpace color_space{PdfSubmissionColorSpace::unknown};
    std::optional<double> minimum_effective_dpi_x;
    std::optional<double> minimum_effective_dpi_y;
    std::size_t occurrence_count{};
    bool placement_evidence_complete{};
    std::string placement_evidence_source_id;
};

struct PdfSubmissionPreflightFinding {
    PdfSubmissionFindingKind kind{PdfSubmissionFindingKind::parser_error};
    PdfSubmissionFindingSeverity severity{PdfSubmissionFindingSeverity::warning};
    std::string message;
    std::size_t page_number{}; // zero means document-wide.
    std::string subject;
};

struct PdfSubmissionPreflightReport {
    std::string profile_id;
    std::size_t input_bytes{};
    std::size_t page_count{};
    std::string pdf_version;
    std::size_t embedded_font_use_count{};
    std::size_t font_use_count{};
    std::size_t image_count{};
    std::size_t signature_field_count{};
    std::size_t signed_signature_count{};
    std::size_t structurally_valid_signature_count{};
    std::vector<std::string> info_property_names;
    std::vector<PdfSubmissionPageRecord> pages;
    std::vector<PdfSubmissionImageRecord> images;
    std::vector<PdfSubmissionPreflightFinding> findings;
    std::size_t qpdf_warning_count{};
    bool parsing_completed{};
    bool page_tree_complete{};
    bool image_resource_traversal_complete{};
    bool font_embedding_evidence_complete{};
    bool info_dictionary_inspected{};
    bool xmp_metadata_present{};
    bool signature_structure_inspected{};
    bool signature_cryptographic_validation_performed{};
    bool pdfa_conformance_validated{};
    bool findings_truncated{};
    bool messages_truncated{};
    PdfSubmissionReadiness readiness{PdfSubmissionReadiness::incomplete};
};

// Read-only qpdf inspection of page geometry, image XObject dimensions/color spaces, Info/XMP
// metadata, and the structure of signature fields. Font embedding observations are taken from
// the separate bounded PDF font auditor. Effective image DPI requires caller-provided evidence
// covering every appearance of each image on a page; qpdf resource dictionaries alone do not
// disclose the image-to-page transformation matrices. Such supplied evidence is clearly marked
// and is not independently validated here. Signature ByteRange shape is checked, but signature
// cryptography, certificate trust, revocation, timestamp validity, and PDF/A conformance are not.
// This API never modifies the input bytes. Cancellation is observed between qpdf operations; an
// active qpdf parse call cannot be interrupted.
[[nodiscard]] OperationResult<PdfSubmissionPreflightReport>
inspect_pdf_submission(std::span<const std::byte> pdf_bytes,
                       const PdfSubmissionPreflightProfile& profile,
                       std::span<const PdfSubmissionImagePlacementEvidence> image_placements = {},
                       const PdfSubmissionPreflightOptions& options = {},
                       std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(PdfSubmissionOrientation value) noexcept;
[[nodiscard]] std::string_view to_string(PdfSubmissionColorSpace value) noexcept;
[[nodiscard]] std::string_view to_string(PdfSubmissionReadiness value) noexcept;
[[nodiscard]] std::string_view to_string(PdfSubmissionFindingSeverity value) noexcept;
[[nodiscard]] std::string_view to_string(PdfSubmissionFindingKind value) noexcept;

} // namespace nudglet::diagnostics
