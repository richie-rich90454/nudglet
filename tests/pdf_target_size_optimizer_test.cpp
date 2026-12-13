// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_target_size_optimizer.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <stop_token>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::PdfImageCompressionOption;
using nudglet::diagnostics::PdfImageOptimizationAsset;
using nudglet::diagnostics::PdfOptimizationPageFacts;
using nudglet::diagnostics::PdfOptimizationWriterEvidence;
using nudglet::diagnostics::PdfTargetOptimizationInput;
using nudglet::diagnostics::PdfTargetOptimizationOutcome;
using nudglet::diagnostics::PdfTargetOptimizationReport;
using nudglet::diagnostics::PdfTargetOptimizerOptions;
using nudglet::diagnostics::PdfTargetSizeVerification;
using nudglet::diagnostics::PdfWriterVerificationStatus;
using nudglet::diagnostics::plan_pdf_target_size;
using nudglet::diagnostics::verify_pdf_target_size_output;

PdfTargetOptimizationReport report_of(const OperationResult<PdfTargetOptimizationReport>& result) {
    REQUIRE(std::holds_alternative<PdfTargetOptimizationReport>(result));
    return std::get<PdfTargetOptimizationReport>(result);
}

PdfTargetSizeVerification verification_of(const OperationResult<PdfTargetSizeVerification>& result) {
    REQUIRE(std::holds_alternative<PdfTargetSizeVerification>(result));
    return std::get<PdfTargetSizeVerification>(result);
}

OperationError error_of(const OperationResult<PdfTargetOptimizationReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

OperationError error_of(const OperationResult<PdfTargetSizeVerification>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

PdfImageCompressionOption option(std::string id, std::size_t bytes, double loss, bool changes) {
    return {std::move(id), bytes, loss, changes};
}

PdfTargetOptimizationInput sample_input(std::size_t target = 820U) {
    PdfTargetOptimizationInput input;
    input.source_pdf_bytes = 1'020U;
    input.target_bytes = target;
    input.shared_fixed_bytes = 20U;

    PdfOptimizationPageFacts first_page;
    first_page.page_number = 1U;
    first_page.original_bytes = 500U;
    first_page.fixed_non_image_bytes = 100U;
    first_page.vector_content_bytes = 40U;
    first_page.font_bytes = 20U;
    first_page.images.push_back({"photo-a", 400U, 100U, false,
                                 {option("source", 400U, 0.0, false),
                                  option("balanced", 260U, 0.1, true),
                                  option("compact", 180U, 0.3, true)}});
    input.pages.push_back(std::move(first_page));

    PdfOptimizationPageFacts second_page;
    second_page.page_number = 2U;
    second_page.original_bytes = 300U;
    second_page.fixed_non_image_bytes = 220U;
    second_page.vector_content_bytes = 100U;
    second_page.font_bytes = 60U;
    second_page.images.push_back({"protected-logo", 80U, 64U, true, {}});
    input.pages.push_back(std::move(second_page));

    PdfOptimizationPageFacts third_page;
    third_page.page_number = 3U;
    third_page.original_bytes = 200U;
    third_page.protected_page = true;
    third_page.fixed_non_image_bytes = 100U;
    third_page.vector_content_bytes = 30U;
    third_page.font_bytes = 20U;
    third_page.images.push_back({"protected-page-image", 100U, 100U, false, {}});
    input.pages.push_back(std::move(third_page));
    return input;
}

PdfTargetOptimizationInput tied_candidates_input() {
    PdfTargetOptimizationInput input;
    input.source_pdf_bytes = 720U;
    input.target_bytes = 620U;
    input.shared_fixed_bytes = 20U;
    PdfOptimizationPageFacts page;
    page.page_number = 1U;
    page.original_bytes = 700U;
    page.fixed_non_image_bytes = 100U;
    page.images.push_back({"asset-b", 300U, 100U, false,
                           {option("source", 300U, 0.0, false), option("small", 200U, 0.1, true)}});
    page.images.push_back({"asset-a", 300U, 100U, false,
                           {option("source", 300U, 0.0, false), option("small", 200U, 0.1, true)}});
    input.pages.push_back(std::move(page));
    return input;
}

TEST_CASE("PDF target planner protects selected pages and images and never claims an unwritten change") {
    const auto input = sample_input();
    const auto report = report_of(plan_pdf_target_size(input));

    CHECK(report.outcome == PdfTargetOptimizationOutcome::target_feasible);
    CHECK(report.source_pdf_bytes == input.source_pdf_bytes);
    CHECK(report.estimated_output_bytes <= input.target_bytes);
    CHECK(report.changed_image_count == 1U);
    CHECK(report.vector_content_preserved_by_plan);
    CHECK(report.font_content_preserved_by_plan);
    CHECK_FALSE(report.whole_document_rasterization_suggested);
    CHECK_FALSE(report.writer_evidence_supplied);
    CHECK_FALSE(report.pdf_change_confirmed);
    CHECK_FALSE(report.compression_confirmed);

    REQUIRE(report.image_selections.size() == 3U);
    const auto logo = std::find_if(report.image_selections.begin(), report.image_selections.end(),
                                   [](const auto& selection) { return selection.asset_id == "protected-logo"; });
    REQUIRE(logo != report.image_selections.end());
    CHECK(logo->protected_image);
    CHECK_FALSE(logo->changes_content);
    CHECK(logo->planned_bytes == logo->original_bytes);

    const auto page_image = std::find_if(report.image_selections.begin(), report.image_selections.end(),
                                         [](const auto& selection) {
                                             return selection.asset_id == "protected-page-image";
                                         });
    REQUIRE(page_image != report.image_selections.end());
    CHECK(page_image->protected_image);
    CHECK_FALSE(page_image->changes_content);
    CHECK(page_image->planned_bytes == page_image->original_bytes);
    REQUIRE(report.pages.size() == 3U);
    CHECK(report.pages[2U].protected_page);
    CHECK(report.pages[2U].planned_bytes == report.pages[2U].original_bytes);
}

TEST_CASE("PDF target planner reports the minimum attainable size when the requested target is infeasible") {
    const auto input = sample_input(700U);
    const auto report = report_of(plan_pdf_target_size(input));

    CHECK(report.outcome == PdfTargetOptimizationOutcome::target_infeasible);
    CHECK(report.minimum_achievable_bytes == 800U);
    CHECK(report.estimated_output_bytes == report.minimum_achievable_bytes);
    CHECK(report.estimated_output_bytes > input.target_bytes);
}

TEST_CASE("PDF target planner uses stable identifier tie-breaking for equal quality and savings") {
    const auto input = tied_candidates_input();
    const auto first = report_of(plan_pdf_target_size(input));
    const auto second = report_of(plan_pdf_target_size(input));

    REQUIRE(first.image_selections.size() == 2U);
    REQUIRE(second.image_selections.size() == first.image_selections.size());
    CHECK(first.estimated_output_bytes == 620U);
    CHECK(first.image_selections[0U].asset_id == "asset-a");
    CHECK(first.image_selections[0U].option_id == "small");
    CHECK(first.image_selections[1U].asset_id == "asset-b");
    CHECK(first.image_selections[1U].option_id == "source");
    for (std::size_t index = 0U; index < first.image_selections.size(); ++index) {
        CHECK(first.image_selections[index].asset_id == second.image_selections[index].asset_id);
        CHECK(first.image_selections[index].option_id == second.image_selections[index].option_id);
        CHECK(first.image_selections[index].planned_bytes == second.image_selections[index].planned_bytes);
    }
}

TEST_CASE("PDF target planner rejects invalid candidate facts and inconsistent source accounting") {
    SECTION("changed candidates must be smaller") {
        auto input = sample_input();
        input.pages[0U].images[0U].options[1U].output_bytes = 400U;
        const auto error = error_of(plan_pdf_target_size(input));
        CHECK(error.code == OperationErrorCode::invalid_input);
    }
    SECTION("each mutable image needs exactly one unchanged source option") {
        auto input = sample_input();
        input.pages[0U].images[0U].options.erase(input.pages[0U].images[0U].options.begin());
        const auto error = error_of(plan_pdf_target_size(input));
        CHECK(error.code == OperationErrorCode::invalid_input);
    }
    SECTION("protected images cannot have recompression candidates") {
        auto input = sample_input();
        input.pages[1U].images[0U].options.push_back(option("changed", 40U, 0.5, true));
        const auto error = error_of(plan_pdf_target_size(input));
        CHECK(error.code == OperationErrorCode::invalid_input);
    }
    SECTION("quality measurements must be finite and normalized") {
        auto input = sample_input();
        input.pages[0U].images[0U].options[1U].quality_loss = std::numeric_limits<double>::quiet_NaN();
        const auto error = error_of(plan_pdf_target_size(input));
        CHECK(error.code == OperationErrorCode::invalid_input);
    }
    SECTION("page bytes must reconcile with fixed page facts and image streams") {
        auto input = sample_input();
        ++input.pages[0U].original_bytes;
        const auto error = error_of(plan_pdf_target_size(input));
        CHECK(error.code == OperationErrorCode::invalid_input);
    }
    SECTION("asset identifiers must be unique") {
        auto input = sample_input();
        input.pages[1U].images[0U].asset_id = input.pages[0U].images[0U].asset_id;
        const auto error = error_of(plan_pdf_target_size(input));
        CHECK(error.code == OperationErrorCode::invalid_input);
    }
}

TEST_CASE("PDF target verifier checks the writer's exact byte count and requires preservation evidence") {
    const auto input = sample_input();
    const auto plan = report_of(plan_pdf_target_size(input));

    SECTION("complete writer attestations can confirm a measured target-sized output") {
        PdfOptimizationWriterEvidence evidence;
        evidence.write_completed = true;
        evidence.exact_final_byte_count_measured = true;
        evidence.final_pdf_bytes = 815U;
        evidence.selected_plan_applied = true;
        evidence.protected_pages_preserved = true;
        evidence.protected_images_preserved = true;
        evidence.vector_content_preserved = true;
        evidence.font_content_preserved = true;
        const auto verification = verification_of(verify_pdf_target_size_output(input, plan, evidence));

        CHECK(verification.status == PdfWriterVerificationStatus::target_met_preserved);
        CHECK(verification.writer_evidence_complete);
        CHECK(verification.exact_final_pdf_bytes == 815U);
        CHECK(verification.estimated_size_matches_exact_size == false);
        CHECK(verification.target_met == true);
        CHECK(verification.pdf_change_confirmed);
        CHECK(verification.compression_confirmed);
    }

    SECTION("without writer evidence no exact size or compression claim is made") {
        const auto verification = verification_of(
            verify_pdf_target_size_output(input, plan, PdfOptimizationWriterEvidence{}));

        CHECK(verification.status == PdfWriterVerificationStatus::writer_evidence_incomplete);
        CHECK_FALSE(verification.writer_evidence_complete);
        CHECK_FALSE(verification.exact_final_pdf_bytes.has_value());
        CHECK_FALSE(verification.target_met.has_value());
        CHECK_FALSE(verification.pdf_change_confirmed);
        CHECK_FALSE(verification.compression_confirmed);
    }

    SECTION("an exact measurement above target is reported as a miss") {
        PdfOptimizationWriterEvidence evidence;
        evidence.write_completed = true;
        evidence.exact_final_byte_count_measured = true;
        evidence.final_pdf_bytes = input.target_bytes + 1U;
        evidence.selected_plan_applied = true;
        evidence.protected_pages_preserved = true;
        evidence.protected_images_preserved = true;
        evidence.vector_content_preserved = true;
        evidence.font_content_preserved = true;
        const auto verification = verification_of(verify_pdf_target_size_output(input, plan, evidence));

        CHECK(verification.status == PdfWriterVerificationStatus::target_missed);
        CHECK(verification.target_met == false);
        CHECK_FALSE(verification.pdf_change_confirmed);
        CHECK_FALSE(verification.compression_confirmed);
    }

    SECTION("evidence cannot be attached to a modified plan") {
        auto altered_plan = plan;
        altered_plan.estimated_output_bytes -= 1U;
        PdfOptimizationWriterEvidence evidence;
        evidence.write_completed = true;
        evidence.exact_final_byte_count_measured = true;
        evidence.final_pdf_bytes = 800U;
        const auto error = error_of(verify_pdf_target_size_output(input, altered_plan, evidence));
        CHECK(error.code == OperationErrorCode::invalid_input);
    }
}

TEST_CASE("PDF target planning and verification honor cancellation") {
    const auto input = sample_input();
    std::stop_source source;
    source.request_stop();

    const auto planning_error = error_of(plan_pdf_target_size(input, PdfTargetOptimizerOptions{}, source.get_token()));
    CHECK(planning_error.code == OperationErrorCode::cancelled);

    const auto plan = report_of(plan_pdf_target_size(input));
    PdfOptimizationWriterEvidence evidence;
    const auto verification_error = error_of(
        verify_pdf_target_size_output(input, plan, evidence, PdfTargetOptimizerOptions{}, source.get_token()));
    CHECK(verification_error.code == OperationErrorCode::cancelled);
}

} // namespace
