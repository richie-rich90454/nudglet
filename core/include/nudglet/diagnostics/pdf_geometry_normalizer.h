// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kPdfGeometryNormalizerMaximumPages = 10'000U;
inline constexpr std::size_t kPdfGeometryNormalizerMaximumFindings = 2'000U;
inline constexpr std::size_t kPdfGeometryNormalizerMaximumOutputBytes = 1U << 30U;
inline constexpr double kPdfGeometryNormalizerMaximumCoordinate = 1.0e9;
inline constexpr double kPdfGeometryNormalizerMaximumTargetDimensionPoints = 1.0e7;
inline constexpr double kPdfGeometryNormalizerMaximumUserUnit = 75'000.0;

struct PdfGeometryBox {
    double left{};
    double bottom{};
    double right{};
    double top{};
};

// Page boxes and coordinates use resolved PDF user space. Inherited page-tree boxes must be
// resolved by the caller. /UserUnit is applied by the planner and is normalized to 1 in its plan.
struct PdfGeometryPageFacts {
    std::size_t page_number{}; // One-based and consecutive.
    PdfGeometryBox media_box;
    std::optional<PdfGeometryBox> crop_box;
    std::optional<PdfGeometryBox> bleed_box;
    std::optional<PdfGeometryBox> trim_box;
    std::optional<PdfGeometryBox> art_box;
    std::int32_t rotation_degrees{}; // PDF clockwise /Rotate value, in multiples of 90.
    double user_unit{1.0};
};

struct PdfGeometryDocumentFacts {
    std::string source_sha256; // Optional caller-measured lowercase/uppercase SHA-256 hex digest.
    std::vector<PdfGeometryPageFacts> pages;
};

enum class PdfGeometryCanvasPolicy {
    preserve_displayed_page_sizes,
    common_canvas_from_largest_page,
    explicit_canvas
};

enum class PdfGeometryFindingKind {
    nonzero_page_origin,
    mixed_displayed_page_sizes,
    mixed_page_rotations,
    defaulted_page_box,
    transformation_required,
    content_not_written_by_core
};

enum class PdfGeometryFindingSeverity { information, warning };

struct PdfGeometryFinding {
    PdfGeometryFindingKind kind{PdfGeometryFindingKind::transformation_required};
    PdfGeometryFindingSeverity severity{PdfGeometryFindingSeverity::information};
    std::optional<std::size_t> page_number;
    std::string explanation;
};

struct PdfGeometryAffineTransform {
    // PDF matrix convention: x' = a*x + c*y + e; y' = b*x + d*y + f.
    double a{1.0};
    double b{};
    double c{};
    double d{1.0};
    double e{};
    double f{};
};

struct PdfGeometryPagePlan {
    std::size_t page_number{};
    PdfGeometryBox source_media_box;
    std::optional<PdfGeometryBox> source_crop_box;
    std::optional<PdfGeometryBox> source_bleed_box;
    std::optional<PdfGeometryBox> source_trim_box;
    std::optional<PdfGeometryBox> source_art_box;
    PdfGeometryBox output_media_box;
    std::optional<PdfGeometryBox> output_crop_box;
    std::optional<PdfGeometryBox> output_bleed_box;
    std::optional<PdfGeometryBox> output_trim_box;
    std::optional<PdfGeometryBox> output_art_box;
    std::int32_t raw_source_rotation_degrees{};
    std::int32_t source_rotation_degrees{};
    std::int32_t output_rotation_degrees{}; // Always zero in a plan.
    double source_user_unit{1.0};
    double output_user_unit{1.0}; // Output box coordinates are PDF points.
    double displayed_source_width_points{};
    double displayed_source_height_points{};
    double target_canvas_width_points{};
    double target_canvas_height_points{};
    double uniform_content_scale{1.0};
    PdfGeometryAffineTransform content_transform;
    bool origin_translation_required{};
    bool rotation_transform_required{};
    bool scale_transform_required{};
    bool page_size_changed{};
};

struct PdfGeometryNormalizationOptions {
    std::size_t maximum_pages{kPdfGeometryNormalizerMaximumPages};
    std::size_t maximum_findings{kPdfGeometryNormalizerMaximumFindings};
    double geometry_tolerance_points{0.01}; // Box nesting itself is always strict.
    PdfGeometryCanvasPolicy canvas_policy{PdfGeometryCanvasPolicy::preserve_displayed_page_sizes};
    double explicit_canvas_width_points{};
    double explicit_canvas_height_points{};
    double target_origin_x_points{};
    double target_origin_y_points{};
    bool allow_upscaling{};
};

struct PdfGeometryNormalizationReport {
    std::uint32_t schema_version{1U};
    std::string source_sha256;
    PdfGeometryCanvasPolicy canvas_policy{PdfGeometryCanvasPolicy::preserve_displayed_page_sizes};
    std::size_t page_count{};
    bool mixed_displayed_page_sizes{};
    bool mixed_page_rotations{};
    bool vector_content_preserved_by_plan{true};
    bool embedded_image_samples_resampled_by_plan{};
    bool pdf_output_written{}; // Always false: this core only analyzes and plans geometry.
    bool pdf_change_confirmed{}; // Always false until separate writer evidence is verified.
    bool findings_truncated{};
    std::vector<PdfGeometryPagePlan> pages;
    std::vector<PdfGeometryFinding> findings;
    std::vector<std::string> unsupported_coverage;
};

enum class PdfGeometryVerificationStatus {
    writer_evidence_incomplete,
    output_geometry_mismatch,
    geometry_verified_preservation_unconfirmed,
    output_geometry_and_preservation_verified
};

struct PdfGeometryWriterEvidence {
    bool write_completed{};
    bool exact_output_bytes_measured{};
    std::optional<std::size_t> output_pdf_bytes;
    bool selected_plan_applied{};
    bool output_reopened_and_inspected{};
    bool vector_content_preserved{}; // Caller attestation from writer/provider inspection.
    bool embedded_image_samples_preserved{}; // Caller attestation; no raster comparison is performed here.
    std::string output_sha256; // Optional caller-measured digest of the exact written bytes.
    // Caller-reopened page facts are checked against every planned output box, rotation and unit.
    std::vector<PdfGeometryPageFacts> output_pages;
};

struct PdfGeometryNormalizationVerification {
    PdfGeometryVerificationStatus status{PdfGeometryVerificationStatus::writer_evidence_incomplete};
    bool writer_evidence_complete{};
    bool output_geometry_verified{};
    bool vector_content_preservation_confirmed{};
    bool embedded_image_samples_preservation_confirmed{};
    bool normalized_output_verified{};
    bool pdf_change_confirmed{}; // True only when verified source/output SHA-256 digests differ.
    std::optional<std::size_t> exact_output_pdf_bytes;
};

// Accepts caller-resolved page geometry facts. It validates box containment, identifies mixed
// dimensions/origins/rotations, and creates matrix-based plans. It does not parse, render, or write
// PDF bytes; content and embedded image samples are never rasterized by this operation.
[[nodiscard]] OperationResult<PdfGeometryNormalizationReport>
plan_pdf_geometry_normalization(const PdfGeometryDocumentFacts& document,
                                const PdfGeometryNormalizationOptions& options = {},
                                std::stop_token cancellation = {});

// Verifies explicit post-write evidence and caller-reopened output page facts. No output is claimed
// as normalized or changed unless the writer completed, geometry matches the plan, and preservation
// attestations are present. A changed-file claim additionally requires differing SHA-256 digests.
[[nodiscard]] OperationResult<PdfGeometryNormalizationVerification>
verify_pdf_geometry_normalization(const PdfGeometryNormalizationReport& plan,
                                  const PdfGeometryWriterEvidence& writer_evidence,
                                  double geometry_tolerance_points = 0.01,
                                  std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(PdfGeometryCanvasPolicy policy) noexcept;
[[nodiscard]] std::string_view to_string(PdfGeometryFindingKind kind) noexcept;
[[nodiscard]] std::string_view to_string(PdfGeometryFindingSeverity severity) noexcept;
[[nodiscard]] std::string_view to_string(PdfGeometryVerificationStatus status) noexcept;

} // namespace nudglet::diagnostics
