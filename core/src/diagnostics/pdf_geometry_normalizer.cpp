// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_geometry_normalizer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

inline constexpr double kMaximumAffineOffset = 1.0e12;
inline constexpr double kMaximumScale = 1.0e9;

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] bool valid_digest(std::string_view digest) noexcept {
    return digest.empty() || (digest.size() == 64U &&
        std::all_of(digest.begin(), digest.end(), [](char character) {
            return (character >= '0' && character <= '9') ||
                   (character >= 'a' && character <= 'f') ||
                   (character >= 'A' && character <= 'F');
        }));
}

[[nodiscard]] char ascii_lower(char character) noexcept {
    return character >= 'A' && character <= 'F'
        ? static_cast<char>(character - 'A' + 'a')
        : character;
}

[[nodiscard]] bool same_digest(std::string_view left, std::string_view right) noexcept {
    return left.size() == right.size() &&
           std::equal(left.begin(), left.end(), right.begin(), [](char left_character, char right_character) {
               return ascii_lower(left_character) == ascii_lower(right_character);
           });
}

[[nodiscard]] bool valid_box(const PdfGeometryBox& box) noexcept {
    const auto valid_coordinate = [](double value) {
        return std::isfinite(value) &&
               std::abs(value) <= kPdfGeometryNormalizerMaximumCoordinate;
    };
    return valid_coordinate(box.left) && valid_coordinate(box.bottom) &&
           valid_coordinate(box.right) && valid_coordinate(box.top) &&
           box.right > box.left && box.top > box.bottom;
}

[[nodiscard]] double box_width(const PdfGeometryBox& box) noexcept {
    return box.right - box.left;
}

[[nodiscard]] double box_height(const PdfGeometryBox& box) noexcept {
    return box.top - box.bottom;
}

[[nodiscard]] bool contains(const PdfGeometryBox& outer, const PdfGeometryBox& inner,
                            double tolerance_user_units) noexcept {
    return inner.left >= outer.left - tolerance_user_units &&
           inner.bottom >= outer.bottom - tolerance_user_units &&
           inner.right <= outer.right + tolerance_user_units &&
           inner.top <= outer.top + tolerance_user_units;
}

[[nodiscard]] std::int32_t normalized_rotation(std::int32_t degrees) noexcept {
    auto normalized = degrees % 360;
    if (normalized < 0) normalized += 360;
    return normalized;
}

[[nodiscard]] bool valid_policy(PdfGeometryCanvasPolicy policy) noexcept {
    switch (policy) {
    case PdfGeometryCanvasPolicy::preserve_displayed_page_sizes:
    case PdfGeometryCanvasPolicy::common_canvas_from_largest_page:
    case PdfGeometryCanvasPolicy::explicit_canvas:
        return true;
    }
    return false;
}

[[nodiscard]] bool valid_options(const PdfGeometryNormalizationOptions& options) noexcept {
    if (options.maximum_pages == 0U ||
        options.maximum_pages > kPdfGeometryNormalizerMaximumPages ||
        options.maximum_findings > kPdfGeometryNormalizerMaximumFindings ||
        !std::isfinite(options.geometry_tolerance_points) ||
        options.geometry_tolerance_points < 0.0 || options.geometry_tolerance_points > 1.0 ||
        !std::isfinite(options.target_origin_x_points) ||
        !std::isfinite(options.target_origin_y_points) ||
        std::abs(options.target_origin_x_points) > kPdfGeometryNormalizerMaximumCoordinate ||
        std::abs(options.target_origin_y_points) > kPdfGeometryNormalizerMaximumCoordinate ||
        !valid_policy(options.canvas_policy)) return false;
    if (options.canvas_policy == PdfGeometryCanvasPolicy::explicit_canvas) {
        return std::isfinite(options.explicit_canvas_width_points) &&
               std::isfinite(options.explicit_canvas_height_points) &&
               options.explicit_canvas_width_points > 0.0 &&
               options.explicit_canvas_height_points > 0.0 &&
               options.explicit_canvas_width_points <= kPdfGeometryNormalizerMaximumTargetDimensionPoints &&
               options.explicit_canvas_height_points <= kPdfGeometryNormalizerMaximumTargetDimensionPoints &&
               options.target_origin_x_points + options.explicit_canvas_width_points <=
                   kPdfGeometryNormalizerMaximumCoordinate &&
               options.target_origin_y_points + options.explicit_canvas_height_points <=
                   kPdfGeometryNormalizerMaximumCoordinate;
    }
    return options.explicit_canvas_width_points == 0.0 &&
           options.explicit_canvas_height_points == 0.0;
}

[[nodiscard]] std::optional<OperationError>
validate_page(const PdfGeometryPageFacts& page, std::size_t expected_page_number,
              double& displayed_width, double& displayed_height) {
    if (page.page_number != expected_page_number)
        return error(OperationErrorCode::invalid_input,
                     "PDF geometry page numbers must be one-based and consecutive.");
    if (!std::isfinite(page.user_unit) || page.user_unit <= 0.0 ||
        page.user_unit > kPdfGeometryNormalizerMaximumUserUnit ||
        page.rotation_degrees % 90 != 0 || !valid_box(page.media_box)) {
        return error(OperationErrorCode::invalid_input,
                     "A PDF page has invalid rotation, user unit, or MediaBox geometry.");
    }
    const auto validate_optional_inside_media = [&](const std::optional<PdfGeometryBox>& box) {
        return !box.has_value() ||
               (valid_box(*box) && contains(page.media_box, *box, 0.0));
    };
    if (!validate_optional_inside_media(page.crop_box) ||
        !validate_optional_inside_media(page.bleed_box) ||
        !validate_optional_inside_media(page.trim_box) ||
        !validate_optional_inside_media(page.art_box)) {
        return error(OperationErrorCode::invalid_input,
                     "A PDF page box is invalid or extends outside its MediaBox.");
    }
    const auto effective_crop = page.crop_box.value_or(page.media_box);
    const auto effective_bleed = page.bleed_box.value_or(effective_crop);
    if (page.trim_box.has_value() &&
        !contains(effective_bleed, *page.trim_box, 0.0)) {
        return error(OperationErrorCode::invalid_input,
                     "The TrimBox is outside the effective BleedBox.");
    }
    if (page.art_box.has_value() &&
        !contains(effective_crop, *page.art_box, 0.0)) {
        return error(OperationErrorCode::invalid_input,
                     "The ArtBox is outside the effective CropBox.");
    }

    const double media_width = box_width(page.media_box) * page.user_unit;
    const double media_height = box_height(page.media_box) * page.user_unit;
    if (!std::isfinite(media_width) || !std::isfinite(media_height) ||
        media_width <= 0.0 || media_height <= 0.0 ||
        media_width > kPdfGeometryNormalizerMaximumTargetDimensionPoints ||
        media_height > kPdfGeometryNormalizerMaximumTargetDimensionPoints) {
        return error(OperationErrorCode::invalid_input,
                     "A PDF page's physical dimensions exceed supported geometry limits.");
    }
    const auto rotation = normalized_rotation(page.rotation_degrees);
    const bool quarter_turn = rotation == 90 || rotation == 270;
    displayed_width = quarter_turn ? media_height : media_width;
    displayed_height = quarter_turn ? media_width : media_height;
    return std::nullopt;
}

[[nodiscard]] PdfGeometryBox transform_box(const PdfGeometryBox& box,
                                           const PdfGeometryAffineTransform& matrix) noexcept {
    const std::array<std::array<double, 2U>, 4U> corners{{
        {{box.left, box.bottom}}, {{box.left, box.top}},
        {{box.right, box.bottom}}, {{box.right, box.top}}}};
    double left = std::numeric_limits<double>::infinity();
    double bottom = std::numeric_limits<double>::infinity();
    double right = -std::numeric_limits<double>::infinity();
    double top = -std::numeric_limits<double>::infinity();
    for (const auto& corner : corners) {
        const double x = matrix.a * corner[0] + matrix.c * corner[1] + matrix.e;
        const double y = matrix.b * corner[0] + matrix.d * corner[1] + matrix.f;
        left = std::min(left, x);
        bottom = std::min(bottom, y);
        right = std::max(right, x);
        top = std::max(top, y);
    }
    return PdfGeometryBox{left, bottom, right, top};
}

[[nodiscard]] std::optional<PdfGeometryBox>
transform_optional_box(const std::optional<PdfGeometryBox>& box,
                       const PdfGeometryAffineTransform& matrix) noexcept {
    if (!box.has_value()) return std::nullopt;
    return transform_box(*box, matrix);
}

[[nodiscard]] bool near(double left, double right, double tolerance) noexcept {
    return std::abs(left - right) <= tolerance;
}

[[nodiscard]] bool equal_box(const PdfGeometryBox& actual, const PdfGeometryBox& expected,
                             double tolerance) noexcept {
    return valid_box(actual) && near(actual.left, expected.left, tolerance) &&
           near(actual.bottom, expected.bottom, tolerance) &&
           near(actual.right, expected.right, tolerance) &&
           near(actual.top, expected.top, tolerance);
}

[[nodiscard]] bool equal_optional_box(const std::optional<PdfGeometryBox>& actual,
                                      const std::optional<PdfGeometryBox>& expected,
                                      double tolerance) noexcept {
    if (actual.has_value() != expected.has_value()) return false;
    return !actual.has_value() || equal_box(*actual, *expected, tolerance);
}

[[nodiscard]] bool same_page_geometry(const PdfGeometryPageFacts& actual,
                                      const PdfGeometryPagePlan& expected,
                                      double tolerance) noexcept {
    return actual.page_number == expected.page_number && actual.rotation_degrees == 0 &&
           near(actual.user_unit, 1.0, 1.0e-9) &&
           equal_box(actual.media_box, expected.output_media_box, tolerance) &&
           equal_optional_box(actual.crop_box, expected.output_crop_box, tolerance) &&
           equal_optional_box(actual.bleed_box, expected.output_bleed_box, tolerance) &&
           equal_optional_box(actual.trim_box, expected.output_trim_box, tolerance) &&
           equal_optional_box(actual.art_box, expected.output_art_box, tolerance);
}

[[nodiscard]] bool valid_plan_page(const PdfGeometryPagePlan& page,
                                   std::size_t expected_page_number,
                                   double tolerance_points) noexcept {
    const auto valid_target = [](double value) {
        return std::isfinite(value) && value > 0.0 &&
               value <= kPdfGeometryNormalizerMaximumTargetDimensionPoints;
    };
    const auto valid_output_box = [&](const std::optional<PdfGeometryBox>& box) {
        return !box.has_value() ||
               (valid_box(*box) && contains(page.output_media_box, *box, tolerance_points));
    };
    const auto effective_crop = page.output_crop_box.value_or(page.output_media_box);
    const auto effective_bleed = page.output_bleed_box.value_or(effective_crop);
    const auto& matrix = page.content_transform;
    return page.page_number == expected_page_number &&
           valid_box(page.source_media_box) &&
           valid_box(page.output_media_box) &&
           near(box_width(page.output_media_box), page.target_canvas_width_points, 1.0e-8) &&
           near(box_height(page.output_media_box), page.target_canvas_height_points, 1.0e-8) &&
           valid_target(page.target_canvas_width_points) && valid_target(page.target_canvas_height_points) &&
           valid_output_box(page.output_crop_box) && valid_output_box(page.output_bleed_box) &&
           valid_output_box(page.output_trim_box) && valid_output_box(page.output_art_box) &&
           (!page.output_trim_box.has_value() || contains(effective_bleed, *page.output_trim_box, tolerance_points)) &&
           (!page.output_art_box.has_value() || contains(effective_crop, *page.output_art_box, tolerance_points)) &&
           page.raw_source_rotation_degrees % 90 == 0 &&
           normalized_rotation(page.raw_source_rotation_degrees) == page.source_rotation_degrees &&
           page.source_rotation_degrees >= 0 && page.source_rotation_degrees < 360 &&
           page.source_rotation_degrees % 90 == 0 && page.output_rotation_degrees == 0 &&
           std::isfinite(page.source_user_unit) && page.source_user_unit > 0.0 &&
           page.source_user_unit <= kPdfGeometryNormalizerMaximumUserUnit &&
           near(page.output_user_unit, 1.0, 1.0e-9) &&
           valid_target(page.displayed_source_width_points) &&
           valid_target(page.displayed_source_height_points) &&
           std::isfinite(page.uniform_content_scale) && page.uniform_content_scale > 0.0 &&
           page.uniform_content_scale <= kMaximumScale &&
           std::isfinite(matrix.a) && std::isfinite(matrix.b) &&
           std::isfinite(matrix.c) && std::isfinite(matrix.d) &&
           std::isfinite(matrix.e) && std::isfinite(matrix.f) &&
           std::abs(matrix.e) <= kMaximumAffineOffset && std::abs(matrix.f) <= kMaximumAffineOffset;
}

void add_finding(PdfGeometryNormalizationReport& report,
                 const PdfGeometryNormalizationOptions& options,
                 PdfGeometryFindingKind kind, PdfGeometryFindingSeverity severity,
                 std::string explanation, std::optional<std::size_t> page_number = std::nullopt) {
    if (report.findings.size() >= options.maximum_findings) {
        report.findings_truncated = true;
        return;
    }
    report.findings.push_back({kind, severity, page_number, std::move(explanation)});
}

} // namespace

OperationResult<PdfGeometryNormalizationReport>
plan_pdf_geometry_normalization(const PdfGeometryDocumentFacts& document,
                                const PdfGeometryNormalizationOptions& options,
                                std::stop_token cancellation) {
    if (!valid_options(options) || document.pages.empty() ||
        document.pages.size() > options.maximum_pages || !valid_digest(document.source_sha256)) {
        return error(OperationErrorCode::invalid_input,
                     "PDF geometry facts or normalization options exceed supported limits.");
    }
    if (cancellation.stop_requested())
        return error(OperationErrorCode::cancelled, "PDF geometry planning was cancelled.");

    std::vector<double> displayed_widths(document.pages.size());
    std::vector<double> displayed_heights(document.pages.size());
    for (std::size_t index = 0U; index < document.pages.size(); ++index) {
        if (cancellation.stop_requested())
            return error(OperationErrorCode::cancelled, "PDF geometry planning was cancelled.");
        if (auto invalid = validate_page(document.pages[index], index + 1U,
                                         displayed_widths[index], displayed_heights[index]);
            invalid.has_value()) return *invalid;
    }

    double common_width = 0.0;
    double common_height = 0.0;
    if (options.canvas_policy == PdfGeometryCanvasPolicy::common_canvas_from_largest_page) {
        common_width = *std::max_element(displayed_widths.begin(), displayed_widths.end());
        common_height = *std::max_element(displayed_heights.begin(), displayed_heights.end());
    }

    PdfGeometryNormalizationReport report;
    report.source_sha256 = document.source_sha256;
    report.canvas_policy = options.canvas_policy;
    report.page_count = document.pages.size();
    report.pages.reserve(document.pages.size());
    bool first_page_size_set = false;
    double reference_width = 0.0;
    double reference_height = 0.0;
    std::optional<std::int32_t> first_rotation;

    for (std::size_t index = 0U; index < document.pages.size(); ++index) {
        if (cancellation.stop_requested())
            return error(OperationErrorCode::cancelled, "PDF geometry planning was cancelled.");
        const auto& source = document.pages[index];
        const auto rotation = normalized_rotation(source.rotation_degrees);
        const double displayed_width = displayed_widths[index];
        const double displayed_height = displayed_heights[index];
        if (!first_page_size_set) {
            reference_width = displayed_width;
            reference_height = displayed_height;
            first_page_size_set = true;
        } else if (!near(displayed_width, reference_width, options.geometry_tolerance_points) ||
                   !near(displayed_height, reference_height, options.geometry_tolerance_points)) {
            report.mixed_displayed_page_sizes = true;
        }
        if (!first_rotation.has_value()) first_rotation = rotation;
        else if (rotation != *first_rotation) report.mixed_page_rotations = true;

        double target_width = displayed_width;
        double target_height = displayed_height;
        switch (options.canvas_policy) {
        case PdfGeometryCanvasPolicy::preserve_displayed_page_sizes:
            break;
        case PdfGeometryCanvasPolicy::common_canvas_from_largest_page:
            target_width = common_width;
            target_height = common_height;
            break;
        case PdfGeometryCanvasPolicy::explicit_canvas:
            target_width = options.explicit_canvas_width_points;
            target_height = options.explicit_canvas_height_points;
            break;
        }
        if (!std::isfinite(options.target_origin_x_points + target_width) ||
            !std::isfinite(options.target_origin_y_points + target_height) ||
            options.target_origin_x_points + target_width > kPdfGeometryNormalizerMaximumCoordinate ||
            options.target_origin_y_points + target_height > kPdfGeometryNormalizerMaximumCoordinate) {
            return error(OperationErrorCode::invalid_input,
                         "The selected output canvas extends beyond the supported coordinate range.");
        }
        double scale = std::min(target_width / displayed_width, target_height / displayed_height);
        if (!options.allow_upscaling && scale > 1.0) scale = 1.0;
        if (!std::isfinite(scale) || scale <= 0.0 || scale > kMaximumScale)
            return error(OperationErrorCode::invalid_input,
                         "A page cannot fit the requested canvas within supported scale limits.");
        const double scaled_width = displayed_width * scale;
        const double scaled_height = displayed_height * scale;
        const double pad_x = (target_width - scaled_width) / 2.0;
        const double pad_y = (target_height - scaled_height) / 2.0;
        const double factor = scale * source.user_unit;
        if (!std::isfinite(factor) || factor <= 0.0)
            return error(OperationErrorCode::invalid_input,
                         "A page's scale and user unit cannot be represented safely.");

        PdfGeometryAffineTransform matrix;
        switch (rotation) {
        case 0:
            matrix = PdfGeometryAffineTransform{
                factor, 0.0, 0.0, factor,
                options.target_origin_x_points + pad_x - factor * source.media_box.left,
                options.target_origin_y_points + pad_y - factor * source.media_box.bottom};
            break;
        case 90:
            matrix = PdfGeometryAffineTransform{
                0.0, -factor, factor, 0.0,
                options.target_origin_x_points + pad_x - factor * source.media_box.bottom,
                options.target_origin_y_points + pad_y + factor * source.media_box.right};
            break;
        case 180:
            matrix = PdfGeometryAffineTransform{
                -factor, 0.0, 0.0, -factor,
                options.target_origin_x_points + pad_x + factor * source.media_box.right,
                options.target_origin_y_points + pad_y + factor * source.media_box.top};
            break;
        case 270:
            matrix = PdfGeometryAffineTransform{
                0.0, factor, -factor, 0.0,
                options.target_origin_x_points + pad_x + factor * source.media_box.top,
                options.target_origin_y_points + pad_y - factor * source.media_box.left};
            break;
        default:
            return error(OperationErrorCode::internal_error,
                         "A normalized page rotation was outside the supported quarter turns.");
        }
        if (!std::isfinite(matrix.a) || !std::isfinite(matrix.b) ||
            !std::isfinite(matrix.c) || !std::isfinite(matrix.d) ||
            !std::isfinite(matrix.e) || !std::isfinite(matrix.f) ||
            std::abs(matrix.e) > kMaximumAffineOffset || std::abs(matrix.f) > kMaximumAffineOffset) {
            return error(OperationErrorCode::invalid_input,
                         "A page transform exceeds the supported coordinate range.");
        }

        PdfGeometryPagePlan page_plan;
        page_plan.page_number = source.page_number;
        page_plan.source_media_box = source.media_box;
        page_plan.source_crop_box = source.crop_box;
        page_plan.source_bleed_box = source.bleed_box;
        page_plan.source_trim_box = source.trim_box;
        page_plan.source_art_box = source.art_box;
        page_plan.output_media_box = PdfGeometryBox{
            options.target_origin_x_points, options.target_origin_y_points,
            options.target_origin_x_points + target_width,
            options.target_origin_y_points + target_height};
        page_plan.output_crop_box = transform_optional_box(source.crop_box, matrix);
        page_plan.output_bleed_box = transform_optional_box(source.bleed_box, matrix);
        page_plan.output_trim_box = transform_optional_box(source.trim_box, matrix);
        page_plan.output_art_box = transform_optional_box(source.art_box, matrix);
        page_plan.raw_source_rotation_degrees = source.rotation_degrees;
        page_plan.source_rotation_degrees = rotation;
        page_plan.source_user_unit = source.user_unit;
        page_plan.displayed_source_width_points = displayed_width;
        page_plan.displayed_source_height_points = displayed_height;
        page_plan.target_canvas_width_points = target_width;
        page_plan.target_canvas_height_points = target_height;
        page_plan.uniform_content_scale = scale;
        page_plan.content_transform = matrix;
        page_plan.origin_translation_required =
            !near(source.media_box.left * source.user_unit, 0.0, options.geometry_tolerance_points) ||
            !near(source.media_box.bottom * source.user_unit, 0.0, options.geometry_tolerance_points) ||
            !near(matrix.e, 0.0, options.geometry_tolerance_points) ||
            !near(matrix.f, 0.0, options.geometry_tolerance_points);
        page_plan.rotation_transform_required = rotation != 0;
        page_plan.scale_transform_required = !near(scale, 1.0, 1.0e-12) ||
                                             !near(source.user_unit, 1.0, 1.0e-12);
        page_plan.page_size_changed =
            !near(displayed_width, target_width, options.geometry_tolerance_points) ||
            !near(displayed_height, target_height, options.geometry_tolerance_points);
        if (!valid_plan_page(page_plan, index + 1U, options.geometry_tolerance_points)) {
            return error(OperationErrorCode::invalid_input,
                         "A planned output box exceeds the target canvas or geometry limits.");
        }
        report.pages.push_back(std::move(page_plan));

        if (!near(source.media_box.left, 0.0, options.geometry_tolerance_points) ||
            !near(source.media_box.bottom, 0.0, options.geometry_tolerance_points)) {
            add_finding(report, options, PdfGeometryFindingKind::nonzero_page_origin,
                        PdfGeometryFindingSeverity::information,
                        "The MediaBox origin is non-zero; the plan translates page content to the selected output origin.",
                        source.page_number);
        }
        if (!source.crop_box.has_value() || !source.bleed_box.has_value() ||
            !source.trim_box.has_value() || !source.art_box.has_value()) {
            add_finding(report, options, PdfGeometryFindingKind::defaulted_page_box,
                        PdfGeometryFindingSeverity::information,
                        "One or more optional page boxes are unspecified and retain their PDF-defined defaults.",
                        source.page_number);
        }
        const auto& planned_page = report.pages.back();
        if (planned_page.rotation_transform_required || planned_page.scale_transform_required ||
            planned_page.origin_translation_required || planned_page.page_size_changed) {
            add_finding(report, options, PdfGeometryFindingKind::transformation_required,
                        PdfGeometryFindingSeverity::information,
                        "The plan applies a uniform affine coordinate transform; it does not resample page content.",
                        source.page_number);
        }
    }
    if (report.mixed_displayed_page_sizes) {
        add_finding(report, options, PdfGeometryFindingKind::mixed_displayed_page_sizes,
                    PdfGeometryFindingSeverity::warning,
                    "Pages have mixed displayed MediaBox dimensions.");
    }
    if (report.mixed_page_rotations) {
        add_finding(report, options, PdfGeometryFindingKind::mixed_page_rotations,
                    PdfGeometryFindingSeverity::information,
                    "Pages use mixed source rotations; the plan removes /Rotate and applies equivalent page transforms.");
    }
    add_finding(report, options, PdfGeometryFindingKind::content_not_written_by_core,
                PdfGeometryFindingSeverity::information,
                "This operation returns geometry facts and a plan only; no PDF writer is invoked and no changed PDF is claimed.");
    report.unsupported_coverage = {
        "PDF bytes are not parsed or written; page facts must be supplied by a caller-configured PDF provider.",
        "The plan assumes the caller resolved inherited page-tree boxes and reports geometry in PDF user space.",
        "Encryption, malformed object repair, annotations, form widgets, and tagged-content semantics are not inspected.",
        "A writer must separately confirm output page boxes, vector preservation, and unchanged embedded image samples.",
        "A changed-file claim requires caller-measured source and output SHA-256 digests that differ."};
    return report;
}

OperationResult<PdfGeometryNormalizationVerification>
verify_pdf_geometry_normalization(const PdfGeometryNormalizationReport& plan,
                                  const PdfGeometryWriterEvidence& writer_evidence,
                                  double geometry_tolerance_points,
                                  std::stop_token cancellation) {
    if (plan.schema_version != 1U || plan.pages.empty() ||
        plan.pages.size() > kPdfGeometryNormalizerMaximumPages ||
        plan.page_count != plan.pages.size() || plan.pdf_output_written ||
        plan.pdf_change_confirmed || !valid_digest(plan.source_sha256) ||
        !std::isfinite(geometry_tolerance_points) || geometry_tolerance_points < 0.0 ||
        geometry_tolerance_points > 1.0) {
        return error(OperationErrorCode::invalid_input, "The geometry plan or verification tolerance is invalid.");
    }
    if (cancellation.stop_requested())
        return error(OperationErrorCode::cancelled, "PDF geometry verification was cancelled.");
    for (std::size_t index = 0U; index < plan.pages.size(); ++index) {
        if (cancellation.stop_requested())
            return error(OperationErrorCode::cancelled, "PDF geometry verification was cancelled.");
        if (!valid_plan_page(plan.pages[index], index + 1U, geometry_tolerance_points))
            return error(OperationErrorCode::invalid_input, "The geometry plan contains invalid page output facts.");
    }
    if (!writer_evidence.output_sha256.empty() && !valid_digest(writer_evidence.output_sha256))
        return error(OperationErrorCode::invalid_input, "The writer supplied a malformed output SHA-256 digest.");
    PdfGeometryNormalizationVerification verification;
    if (writer_evidence.write_completed && writer_evidence.exact_output_bytes_measured &&
        writer_evidence.output_pdf_bytes.has_value() && *writer_evidence.output_pdf_bytes > 0U &&
        *writer_evidence.output_pdf_bytes <= kPdfGeometryNormalizerMaximumOutputBytes) {
        verification.exact_output_pdf_bytes = writer_evidence.output_pdf_bytes;
    }
    const bool writer_complete = writer_evidence.write_completed &&
        writer_evidence.exact_output_bytes_measured && verification.exact_output_pdf_bytes.has_value() &&
        writer_evidence.selected_plan_applied && writer_evidence.output_reopened_and_inspected;
    if (!writer_complete) return verification;
    verification.writer_evidence_complete = true;
    if (writer_evidence.output_pages.size() != plan.pages.size()) {
        verification.status = PdfGeometryVerificationStatus::output_geometry_mismatch;
        return verification;
    }

    for (std::size_t index = 0U; index < plan.pages.size(); ++index) {
        if (cancellation.stop_requested())
            return error(OperationErrorCode::cancelled, "PDF geometry verification was cancelled.");
        if (!same_page_geometry(writer_evidence.output_pages[index], plan.pages[index],
                                geometry_tolerance_points)) {
            verification.status = PdfGeometryVerificationStatus::output_geometry_mismatch;
            return verification;
        }
    }
    verification.output_geometry_verified = true;
    verification.vector_content_preservation_confirmed = writer_evidence.vector_content_preserved;
    verification.embedded_image_samples_preservation_confirmed =
        writer_evidence.embedded_image_samples_preserved;
    verification.normalized_output_verified = writer_evidence.vector_content_preserved &&
        writer_evidence.embedded_image_samples_preserved;
    verification.pdf_change_confirmed = verification.normalized_output_verified &&
        valid_digest(writer_evidence.output_sha256) && !plan.source_sha256.empty() &&
        !writer_evidence.output_sha256.empty() &&
        !same_digest(plan.source_sha256, writer_evidence.output_sha256);
    verification.status = verification.normalized_output_verified
        ? PdfGeometryVerificationStatus::output_geometry_and_preservation_verified
        : PdfGeometryVerificationStatus::geometry_verified_preservation_unconfirmed;
    return verification;
}

std::string_view to_string(PdfGeometryCanvasPolicy policy) noexcept {
    switch (policy) {
    case PdfGeometryCanvasPolicy::preserve_displayed_page_sizes: return "preserve_displayed_page_sizes";
    case PdfGeometryCanvasPolicy::common_canvas_from_largest_page: return "common_canvas_from_largest_page";
    case PdfGeometryCanvasPolicy::explicit_canvas: return "explicit_canvas";
    }
    return "unknown";
}

std::string_view to_string(PdfGeometryFindingKind kind) noexcept {
    switch (kind) {
    case PdfGeometryFindingKind::nonzero_page_origin: return "nonzero_page_origin";
    case PdfGeometryFindingKind::mixed_displayed_page_sizes: return "mixed_displayed_page_sizes";
    case PdfGeometryFindingKind::mixed_page_rotations: return "mixed_page_rotations";
    case PdfGeometryFindingKind::defaulted_page_box: return "defaulted_page_box";
    case PdfGeometryFindingKind::transformation_required: return "transformation_required";
    case PdfGeometryFindingKind::content_not_written_by_core: return "content_not_written_by_core";
    }
    return "unknown";
}

std::string_view to_string(PdfGeometryFindingSeverity severity) noexcept {
    switch (severity) {
    case PdfGeometryFindingSeverity::information: return "information";
    case PdfGeometryFindingSeverity::warning: return "warning";
    }
    return "unknown";
}

std::string_view to_string(PdfGeometryVerificationStatus status) noexcept {
    switch (status) {
    case PdfGeometryVerificationStatus::writer_evidence_incomplete: return "writer_evidence_incomplete";
    case PdfGeometryVerificationStatus::output_geometry_mismatch: return "output_geometry_mismatch";
    case PdfGeometryVerificationStatus::geometry_verified_preservation_unconfirmed:
        return "geometry_verified_preservation_unconfirmed";
    case PdfGeometryVerificationStatus::output_geometry_and_preservation_verified:
        return "output_geometry_and_preservation_verified";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
