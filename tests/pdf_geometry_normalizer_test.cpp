// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_geometry_normalizer.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::PdfGeometryBox;
using nudglet::diagnostics::PdfGeometryCanvasPolicy;
using nudglet::diagnostics::PdfGeometryDocumentFacts;
using nudglet::diagnostics::PdfGeometryNormalizationOptions;
using nudglet::diagnostics::PdfGeometryNormalizationReport;
using nudglet::diagnostics::PdfGeometryPageFacts;
using nudglet::diagnostics::PdfGeometryWriterEvidence;
using nudglet::diagnostics::PdfGeometryVerificationStatus;
using nudglet::diagnostics::kPdfGeometryNormalizerMaximumPages;
using nudglet::diagnostics::plan_pdf_geometry_normalization;
using nudglet::diagnostics::verify_pdf_geometry_normalization;

PdfGeometryPageFacts page(std::size_t number, PdfGeometryBox media, std::int32_t rotation = 0,
                          double user_unit = 1.0) {
    PdfGeometryPageFacts facts;
    facts.page_number = number;
    facts.media_box = media;
    facts.rotation_degrees = rotation;
    facts.user_unit = user_unit;
    return facts;
}

PdfGeometryDocumentFacts document_with(PdfGeometryPageFacts first) {
    PdfGeometryDocumentFacts document;
    document.source_sha256 = std::string(64U, 'a');
    document.pages.push_back(std::move(first));
    return document;
}

const PdfGeometryNormalizationReport& report_of(
    const nudglet::OperationResult<PdfGeometryNormalizationReport>& result) {
    REQUIRE(std::holds_alternative<PdfGeometryNormalizationReport>(result));
    return std::get<PdfGeometryNormalizationReport>(result);
}

const OperationError& error_of(
    const nudglet::OperationResult<PdfGeometryNormalizationReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

PdfGeometryWriterEvidence verified_writer_for(const PdfGeometryNormalizationReport& plan) {
    PdfGeometryWriterEvidence evidence;
    evidence.write_completed = true;
    evidence.exact_output_bytes_measured = true;
    evidence.output_pdf_bytes = 1234U;
    evidence.selected_plan_applied = true;
    evidence.output_reopened_and_inspected = true;
    evidence.vector_content_preserved = true;
    evidence.embedded_image_samples_preserved = true;
    evidence.output_sha256 = std::string(64U, 'b');
    for (const auto& planned : plan.pages) {
        PdfGeometryPageFacts output;
        output.page_number = planned.page_number;
        output.media_box = planned.output_media_box;
        output.crop_box = planned.output_crop_box;
        output.bleed_box = planned.output_bleed_box;
        output.trim_box = planned.output_trim_box;
        output.art_box = planned.output_art_box;
        output.rotation_degrees = planned.output_rotation_degrees;
        output.user_unit = planned.output_user_unit;
        evidence.output_pages.push_back(output);
    }
    return evidence;
}

} // namespace

TEST_CASE("PDF geometry planner normalizes origins and clockwise rotation with a uniform vector transform") {
    auto source = page(1U, PdfGeometryBox{10.0, 20.0, 210.0, 120.0}, 90, 1.25);
    source.crop_box = PdfGeometryBox{20.0, 30.0, 200.0, 110.0};
    source.bleed_box = PdfGeometryBox{15.0, 25.0, 205.0, 115.0};
    source.trim_box = PdfGeometryBox{22.0, 32.0, 198.0, 108.0};
    source.art_box = PdfGeometryBox{25.0, 35.0, 195.0, 105.0};

    const auto result = plan_pdf_geometry_normalization(document_with(source));
    const auto& report = report_of(result);
    REQUIRE(report.pages.size() == 1U);
    const auto& planned = report.pages.front();
    CHECK(planned.raw_source_rotation_degrees == 90);
    CHECK(planned.source_rotation_degrees == 90);
    CHECK(planned.output_rotation_degrees == 0);
    CHECK(planned.source_user_unit == 1.25);
    CHECK(planned.output_user_unit == 1.0);
    CHECK(planned.displayed_source_width_points == Catch::Approx(125.0));
    CHECK(planned.displayed_source_height_points == Catch::Approx(250.0));
    CHECK(planned.output_media_box.left == 0.0);
    CHECK(planned.output_media_box.bottom == 0.0);
    CHECK(planned.output_media_box.right == Catch::Approx(125.0));
    CHECK(planned.output_media_box.top == Catch::Approx(250.0));
    CHECK(planned.content_transform.a == 0.0);
    CHECK(planned.content_transform.b == Catch::Approx(-1.25));
    CHECK(planned.content_transform.c == Catch::Approx(1.25));
    CHECK(planned.content_transform.d == 0.0);
    CHECK(planned.origin_translation_required);
    CHECK(planned.rotation_transform_required);
    CHECK(planned.scale_transform_required);
    CHECK(report.vector_content_preserved_by_plan);
    CHECK_FALSE(report.embedded_image_samples_resampled_by_plan);
    CHECK_FALSE(report.pdf_output_written);
    CHECK_FALSE(report.pdf_change_confirmed);
    REQUIRE(planned.output_crop_box.has_value());
    CHECK(planned.output_crop_box->left >= planned.output_media_box.left);
    CHECK(planned.output_crop_box->right <= planned.output_media_box.right);
}

TEST_CASE("PDF geometry planner handles negative rotations, mixed page sizes, and common canvas fitting") {
    PdfGeometryDocumentFacts document = document_with(
        page(1U, PdfGeometryBox{0.0, 0.0, 200.0, 100.0}, -90));
    document.pages.push_back(page(2U, PdfGeometryBox{0.0, 0.0, 150.0, 200.0}, 0));
    PdfGeometryNormalizationOptions options;
    options.canvas_policy = PdfGeometryCanvasPolicy::common_canvas_from_largest_page;

    const auto result = plan_pdf_geometry_normalization(document, options);
    const auto& report = report_of(result);
    CHECK(report.mixed_displayed_page_sizes);
    CHECK(report.mixed_page_rotations);
    REQUIRE(report.pages.size() == 2U);
    CHECK(report.pages[0].raw_source_rotation_degrees == -90);
    CHECK(report.pages[0].source_rotation_degrees == 270);
    CHECK(report.pages[0].target_canvas_width_points == 150.0);
    CHECK(report.pages[0].target_canvas_height_points == 200.0);
    CHECK(report.pages[1].target_canvas_width_points == 150.0);
    CHECK(report.pages[1].target_canvas_height_points == 200.0);
    CHECK(report.pages[1].uniform_content_scale == 1.0);
}

TEST_CASE("PDF geometry planner fits an explicit canvas without unintended upscaling") {
    PdfGeometryNormalizationOptions options;
    options.canvas_policy = PdfGeometryCanvasPolicy::explicit_canvas;
    options.explicit_canvas_width_points = 200.0;
    options.explicit_canvas_height_points = 300.0;
    options.target_origin_x_points = 5.0;
    options.target_origin_y_points = 7.0;
    const auto result = plan_pdf_geometry_normalization(
        document_with(page(1U, PdfGeometryBox{10.0, 20.0, 110.0, 220.0})), options);
    const auto& planned = report_of(result).pages.front();
    CHECK(planned.uniform_content_scale == 1.0);
    CHECK(planned.output_media_box.left == 5.0);
    CHECK(planned.output_media_box.bottom == 7.0);
    CHECK(planned.output_media_box.right == 205.0);
    CHECK(planned.output_media_box.top == 307.0);
    CHECK(planned.content_transform.e == Catch::Approx(45.0));
    CHECK(planned.content_transform.f == Catch::Approx(37.0));
    CHECK(planned.scale_transform_required == false);
}

TEST_CASE("PDF geometry planner rejects invalid boxes, rotations, dimensions, and page counts") {
    SECTION("CropBox escapes MediaBox") {
        auto source = page(1U, PdfGeometryBox{0.0, 0.0, 100.0, 100.0});
        source.crop_box = PdfGeometryBox{0.0, 0.0, 101.0, 100.0};
        const auto result = plan_pdf_geometry_normalization(document_with(source));
        REQUIRE(std::holds_alternative<OperationError>(result));
        CHECK(error_of(result).code == OperationErrorCode::invalid_input);
    }
    SECTION("TrimBox escapes effective BleedBox") {
        auto source = page(1U, PdfGeometryBox{0.0, 0.0, 100.0, 100.0});
        source.crop_box = PdfGeometryBox{10.0, 10.0, 90.0, 90.0};
        source.trim_box = PdfGeometryBox{5.0, 20.0, 85.0, 80.0};
        const auto result = plan_pdf_geometry_normalization(document_with(source));
        REQUIRE(std::holds_alternative<OperationError>(result));
        CHECK(error_of(result).code == OperationErrorCode::invalid_input);
    }
    SECTION("ArtBox escapes CropBox") {
        auto source = page(1U, PdfGeometryBox{0.0, 0.0, 100.0, 100.0});
        source.crop_box = PdfGeometryBox{10.0, 10.0, 90.0, 90.0};
        source.art_box = PdfGeometryBox{5.0, 20.0, 80.0, 80.0};
        const auto result = plan_pdf_geometry_normalization(document_with(source));
        REQUIRE(std::holds_alternative<OperationError>(result));
        CHECK(error_of(result).code == OperationErrorCode::invalid_input);
    }
    SECTION("Rotation is not a quarter turn") {
        const auto result = plan_pdf_geometry_normalization(
            document_with(page(1U, PdfGeometryBox{0.0, 0.0, 100.0, 100.0}, 45)));
        REQUIRE(std::holds_alternative<OperationError>(result));
        CHECK(error_of(result).code == OperationErrorCode::invalid_input);
    }
    SECTION("More than the configured page bound") {
        PdfGeometryDocumentFacts document = document_with(
            page(1U, PdfGeometryBox{0.0, 0.0, 10.0, 10.0}));
        document.pages.push_back(page(2U, PdfGeometryBox{0.0, 0.0, 10.0, 10.0}));
        PdfGeometryNormalizationOptions options;
        options.maximum_pages = 1U;
        const auto result = plan_pdf_geometry_normalization(document, options);
        REQUIRE(std::holds_alternative<OperationError>(result));
        CHECK(error_of(result).code == OperationErrorCode::invalid_input);
    }
    SECTION("Output canvas exceeds coordinate bounds") {
        PdfGeometryNormalizationOptions options;
        options.target_origin_x_points = 999'999'999.0;
        const auto result = plan_pdf_geometry_normalization(
            document_with(page(1U, PdfGeometryBox{0.0, 0.0, 2.0, 2.0})), options);
        REQUIRE(std::holds_alternative<OperationError>(result));
        CHECK(error_of(result).code == OperationErrorCode::invalid_input);
    }
    CHECK(kPdfGeometryNormalizerMaximumPages == 10'000U);
}

TEST_CASE("PDF geometry planner bounds inspection findings and validates page sequence, user units, and options") {
    SECTION("findings stop at the configured bound and are disclosed as truncated") {
        PdfGeometryNormalizationOptions options;
        options.maximum_findings = 1U;
        const auto result = plan_pdf_geometry_normalization(
            document_with(page(1U, PdfGeometryBox{10.0, 20.0, 210.0, 120.0})), options);
        const auto& report = report_of(result);
        CHECK(report.findings.size() == 1U);
        CHECK(report.findings_truncated);
        CHECK_FALSE(report.unsupported_coverage.empty());
        bool has_writer_limit = false;
        for (const auto& limitation : report.unsupported_coverage) {
            if (limitation.find("not parsed or written") != std::string::npos) has_writer_limit = true;
        }
        CHECK(has_writer_limit);
    }
    SECTION("page numbers must be one-based and consecutive") {
        const auto result = plan_pdf_geometry_normalization(
            document_with(page(2U, PdfGeometryBox{0.0, 0.0, 100.0, 100.0})));
        REQUIRE(std::holds_alternative<OperationError>(result));
        CHECK(error_of(result).code == OperationErrorCode::invalid_input);
    }
    SECTION("UserUnit above the supported bound is rejected") {
        const auto result = plan_pdf_geometry_normalization(
            document_with(page(1U, PdfGeometryBox{0.0, 0.0, 100.0, 100.0}, 0, 75'001.0)));
        REQUIRE(std::holds_alternative<OperationError>(result));
        CHECK(error_of(result).code == OperationErrorCode::invalid_input);
    }
    SECTION("a zero page limit is rejected") {
        PdfGeometryNormalizationOptions options;
        options.maximum_pages = 0U;
        const auto result = plan_pdf_geometry_normalization(
            document_with(page(1U, PdfGeometryBox{0.0, 0.0, 100.0, 100.0})), options);
        REQUIRE(std::holds_alternative<OperationError>(result));
        CHECK(error_of(result).code == OperationErrorCode::invalid_input);
    }
    SECTION("an explicit canvas policy requires explicit dimensions") {
        PdfGeometryNormalizationOptions options;
        options.canvas_policy = PdfGeometryCanvasPolicy::explicit_canvas;
        const auto result = plan_pdf_geometry_normalization(
            document_with(page(1U, PdfGeometryBox{0.0, 0.0, 100.0, 100.0})), options);
        REQUIRE(std::holds_alternative<OperationError>(result));
        CHECK(error_of(result).code == OperationErrorCode::invalid_input);
    }
}

TEST_CASE("PDF geometry planning observes cancellation before and during page processing") {
    const auto input = document_with(page(1U, PdfGeometryBox{0.0, 0.0, 10.0, 10.0}));
    std::stop_source stop;
    stop.request_stop();
    const auto result = plan_pdf_geometry_normalization(input, {}, stop.get_token());
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(error_of(result).code == OperationErrorCode::cancelled);
}

TEST_CASE("PDF geometry verification requires writer evidence and checks reopened output geometry") {
    const auto plan_result = plan_pdf_geometry_normalization(
        document_with(page(1U, PdfGeometryBox{5.0, 7.0, 105.0, 207.0}, 180)));
    const auto& plan = report_of(plan_result);

    SECTION("Incomplete writer evidence cannot confirm output") {
        PdfGeometryWriterEvidence evidence;
        const auto result = verify_pdf_geometry_normalization(plan, evidence);
        REQUIRE(std::holds_alternative<nudglet::diagnostics::PdfGeometryNormalizationVerification>(result));
        const auto& verification = std::get<nudglet::diagnostics::PdfGeometryNormalizationVerification>(result);
        CHECK(verification.status == PdfGeometryVerificationStatus::writer_evidence_incomplete);
        CHECK_FALSE(verification.pdf_change_confirmed);
    }
    SECTION("Complete writer evidence confirms geometry, vector/image preservation, and changed bytes") {
        const auto evidence = verified_writer_for(plan);
        const auto result = verify_pdf_geometry_normalization(plan, evidence);
        REQUIRE(std::holds_alternative<nudglet::diagnostics::PdfGeometryNormalizationVerification>(result));
        const auto& verification = std::get<nudglet::diagnostics::PdfGeometryNormalizationVerification>(result);
        CHECK(verification.status == PdfGeometryVerificationStatus::output_geometry_and_preservation_verified);
        CHECK(verification.output_geometry_verified);
        CHECK(verification.vector_content_preservation_confirmed);
        CHECK(verification.embedded_image_samples_preservation_confirmed);
        CHECK(verification.normalized_output_verified);
        CHECK(verification.pdf_change_confirmed);
        CHECK(verification.exact_output_pdf_bytes == 1234U);
    }
    SECTION("A geometry mismatch is reported and blocks a changed-file claim") {
        auto evidence = verified_writer_for(plan);
        evidence.output_pages.front().media_box.right += 1.0;
        const auto result = verify_pdf_geometry_normalization(plan, evidence);
        REQUIRE(std::holds_alternative<nudglet::diagnostics::PdfGeometryNormalizationVerification>(result));
        const auto& verification = std::get<nudglet::diagnostics::PdfGeometryNormalizationVerification>(result);
        CHECK(verification.status == PdfGeometryVerificationStatus::output_geometry_mismatch);
        CHECK_FALSE(verification.output_geometry_verified);
        CHECK_FALSE(verification.pdf_change_confirmed);
    }
    SECTION("Equivalent hexadecimal digest casing does not claim a changed PDF") {
        auto case_only = plan;
        case_only.source_sha256 = std::string(64U, 'A');
        auto evidence = verified_writer_for(case_only);
        evidence.output_sha256 = std::string(64U, 'a');
        const auto result = verify_pdf_geometry_normalization(case_only, evidence);
        REQUIRE(std::holds_alternative<nudglet::diagnostics::PdfGeometryNormalizationVerification>(result));
        CHECK_FALSE(std::get<nudglet::diagnostics::PdfGeometryNormalizationVerification>(result).pdf_change_confirmed);
    }
    SECTION("Wrong page count is a geometry mismatch") {
        auto evidence = verified_writer_for(plan);
        evidence.output_pages.clear();
        const auto result = verify_pdf_geometry_normalization(plan, evidence);
        REQUIRE(std::holds_alternative<nudglet::diagnostics::PdfGeometryNormalizationVerification>(result));
        CHECK(std::get<nudglet::diagnostics::PdfGeometryNormalizationVerification>(result).status ==
              PdfGeometryVerificationStatus::output_geometry_mismatch);
    }
    SECTION("Geometry alone does not confirm preservation or a changed output") {
        auto evidence = verified_writer_for(plan);
        evidence.vector_content_preserved = false;
        const auto result = verify_pdf_geometry_normalization(plan, evidence);
        REQUIRE(std::holds_alternative<nudglet::diagnostics::PdfGeometryNormalizationVerification>(result));
        const auto& verification = std::get<nudglet::diagnostics::PdfGeometryNormalizationVerification>(result);
        CHECK(verification.status == PdfGeometryVerificationStatus::geometry_verified_preservation_unconfirmed);
        CHECK(verification.output_geometry_verified);
        CHECK_FALSE(verification.normalized_output_verified);
        CHECK_FALSE(verification.pdf_change_confirmed);
    }
    SECTION("Verification observes cancellation") {
        const auto evidence = verified_writer_for(plan);
        std::stop_source stop;
        stop.request_stop();
        const auto result = verify_pdf_geometry_normalization(plan, evidence, 0.01, stop.get_token());
        REQUIRE(std::holds_alternative<OperationError>(result));
        CHECK(std::get<OperationError>(result).code == OperationErrorCode::cancelled);
    }
}

