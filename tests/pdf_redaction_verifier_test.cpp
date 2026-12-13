// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_redaction_verifier.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <stop_token>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::PdfCoverageState;
using nudglet::diagnostics::PdfEvidenceRepresentation;
using nudglet::diagnostics::PdfRedactionCoverageGapReason;
using nudglet::diagnostics::PdfRedactionEvidence;
using nudglet::diagnostics::PdfRedactionSurface;
using nudglet::diagnostics::PdfRedactionTarget;
using nudglet::diagnostics::PdfRedactionVerificationReport;
using nudglet::diagnostics::PdfRedactionVerificationStatus;
using nudglet::diagnostics::PdfRedactionVerifierInput;
using nudglet::diagnostics::PdfRedactionVerifierOptions;
using nudglet::diagnostics::PdfSensitiveMatchMode;
using nudglet::diagnostics::PdfSurfaceCoverage;
using nudglet::diagnostics::verify_pdf_redaction_evidence;

PdfRedactionVerificationReport report_of(const OperationResult<PdfRedactionVerificationReport>& result) {
    REQUIRE(std::holds_alternative<PdfRedactionVerificationReport>(result));
    return std::get<PdfRedactionVerificationReport>(result);
}

OperationError error_of(const OperationResult<PdfRedactionVerificationReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

PdfRedactionVerifierInput complete_input() {
    PdfRedactionVerifierInput input;
    input.document = {"sample-pdf", 2U};
    input.targets.push_back({"case-1", "Account Secret", PdfSensitiveMatchMode::exact_bytes});
    const PdfRedactionSurface page_surfaces[]{PdfRedactionSurface::extracted_text,
                                               PdfRedactionSurface::hidden_text,
                                               PdfRedactionSurface::rendered_page_ocr};
    for (const auto surface : page_surfaces) {
        input.coverage.push_back({surface, PdfCoverageState::complete, 2U, 2U});
    }
    input.coverage.push_back({PdfRedactionSurface::metadata, PdfCoverageState::complete, 1U, 1U});
    input.coverage.push_back({PdfRedactionSurface::annotations, PdfCoverageState::complete, 0U, 0U});
    input.coverage.push_back({PdfRedactionSurface::embedded_attachments, PdfCoverageState::complete, 0U, 0U});
    input.coverage.push_back({PdfRedactionSurface::content_streams, PdfCoverageState::complete, 4U, 4U});
    return input;
}

TEST_CASE("PDF redaction verifier reports only a scoped no-match result with complete declared coverage") {
    auto input = complete_input();
    input.evidence = {
        {PdfRedactionSurface::extracted_text, PdfEvidenceRepresentation::extracted_text, 1U, "public text"},
        {PdfRedactionSurface::hidden_text, PdfEvidenceRepresentation::decoded_pdf_string, 2U, "hidden safe text"},
        {PdfRedactionSurface::rendered_page_ocr, PdfEvidenceRepresentation::ocr_text, 1U, "visible safe text"},
        {PdfRedactionSurface::metadata, PdfEvidenceRepresentation::decoded_pdf_string, {}, "Title: Draft"},
        {PdfRedactionSurface::content_streams, PdfEvidenceRepresentation::decoded_pdf_string, 2U, "draw operators"},
    };

    const auto report = report_of(verify_pdf_redaction_evidence(input));
    CHECK(report.status == PdfRedactionVerificationStatus::no_match_in_declared_complete_evidence);
    CHECK(report.coverage_complete);
    CHECK(report.coverage_gaps.empty());
    CHECK(report.matched_target_record_pairs == 0U);
    CHECK(report.findings.empty());
    CHECK(report.evidence_record_count == input.evidence.size());
    CHECK(report.scope_notice.find("does not prove") != std::string::npos);
}

TEST_CASE("PDF redaction verifier finds residual sensitive text in hidden layers and withholds its value") {
    auto input = complete_input();
    input.evidence = {
        {PdfRedactionSurface::hidden_text, PdfEvidenceRepresentation::decoded_pdf_string, 2U,
         "Account Secret appears twice: Account Secret"},
    };

    const auto report = report_of(verify_pdf_redaction_evidence(input));
    REQUIRE(report.status == PdfRedactionVerificationStatus::sensitive_content_found);
    CHECK(report.coverage_complete);
    CHECK(report.matched_target_record_pairs == 1U);
    CHECK(report.total_occurrences == 2U);
    REQUIRE(report.findings.size() == 1U);
    CHECK(report.findings.front().target_id == "case-1");
    CHECK(report.findings.front().surface == PdfRedactionSurface::hidden_text);
    CHECK(report.findings.front().page_number == 2U);
    CHECK(report.findings.front().evidence_record_index == 0U);
    CHECK(report.findings.front().occurrence_count == 2U);
    CHECK(report.scope_notice.find("Account Secret") == std::string::npos);
}

TEST_CASE("PDF redaction verifier searches visible, OCR, metadata, annotation, attachment, and stream evidence") {
    auto input = complete_input();
    input.coverage[3U] = {PdfRedactionSurface::metadata, PdfCoverageState::complete, 1U, 1U};
    input.coverage[4U] = {PdfRedactionSurface::annotations, PdfCoverageState::complete, 1U, 1U};
    input.coverage[5U] = {PdfRedactionSurface::embedded_attachments, PdfCoverageState::complete, 1U, 1U};
    input.coverage[6U] = {PdfRedactionSurface::content_streams, PdfCoverageState::complete, 1U, 1U};
    input.evidence = {
        {PdfRedactionSurface::extracted_text, PdfEvidenceRepresentation::extracted_text, 1U, "Account Secret"},
        {PdfRedactionSurface::hidden_text, PdfEvidenceRepresentation::decoded_pdf_string, 2U, "Account Secret"},
        {PdfRedactionSurface::rendered_page_ocr, PdfEvidenceRepresentation::ocr_text, 1U, "Account Secret"},
        {PdfRedactionSurface::metadata, PdfEvidenceRepresentation::decoded_pdf_string, {}, "Account Secret"},
        {PdfRedactionSurface::annotations, PdfEvidenceRepresentation::decoded_pdf_string, {}, "Account Secret"},
        {PdfRedactionSurface::embedded_attachments, PdfEvidenceRepresentation::extracted_text, {}, "Account Secret"},
        {PdfRedactionSurface::content_streams, PdfEvidenceRepresentation::decoded_pdf_string, {}, "Account Secret"},
    };

    const auto report = report_of(verify_pdf_redaction_evidence(input));
    CHECK(report.status == PdfRedactionVerificationStatus::sensitive_content_found);
    CHECK(report.matched_target_record_pairs == 7U);
    CHECK(report.total_occurrences == 7U);
    CHECK(report.findings.size() == 7U);
    for (const auto surface : {PdfRedactionSurface::extracted_text, PdfRedactionSurface::hidden_text,
                               PdfRedactionSurface::rendered_page_ocr, PdfRedactionSurface::metadata,
                               PdfRedactionSurface::annotations, PdfRedactionSurface::embedded_attachments,
                               PdfRedactionSurface::content_streams}) {
        CHECK(std::any_of(report.findings.begin(), report.findings.end(), [surface](const auto& finding) {
            return finding.surface == surface;
        }));
    }
}

TEST_CASE("PDF redaction verifier fails closed for absent, partial, or page-count-mismatched coverage") {
    auto input = complete_input();
    input.coverage.erase(std::remove_if(input.coverage.begin(), input.coverage.end(), [](const auto& coverage) {
                             return coverage.surface == PdfRedactionSurface::content_streams;
                         }),
                         input.coverage.end());
    for (auto& coverage : input.coverage) {
        if (coverage.surface == PdfRedactionSurface::rendered_page_ocr) {
            coverage.state = PdfCoverageState::partial;
            coverage.examined_units = 1U;
        }
    }

    const auto report = report_of(verify_pdf_redaction_evidence(input));
    CHECK(report.status == PdfRedactionVerificationStatus::incomplete_evidence);
    CHECK_FALSE(report.coverage_complete);
    CHECK(std::any_of(report.coverage_gaps.begin(), report.coverage_gaps.end(), [](const auto& gap) {
        return gap.surface == PdfRedactionSurface::content_streams &&
               gap.reason == PdfRedactionCoverageGapReason::coverage_not_reported;
    }));
    CHECK(std::any_of(report.coverage_gaps.begin(), report.coverage_gaps.end(), [](const auto& gap) {
        return gap.surface == PdfRedactionSurface::rendered_page_ocr &&
               gap.reason == PdfRedactionCoverageGapReason::coverage_not_complete;
    }));
    CHECK(std::any_of(report.coverage_gaps.begin(), report.coverage_gaps.end(), [](const auto& gap) {
        return gap.surface == PdfRedactionSurface::rendered_page_ocr &&
               gap.reason == PdfRedactionCoverageGapReason::page_coverage_mismatch;
    }));
}

TEST_CASE("PDF redaction verifier requires a page count before complete page-surface coverage can be claimed") {
    auto input = complete_input();
    input.document.page_count.reset();

    const auto report = report_of(verify_pdf_redaction_evidence(input));
    CHECK(report.status == PdfRedactionVerificationStatus::incomplete_evidence);
    CHECK_FALSE(report.coverage_complete);
    CHECK(std::count_if(report.coverage_gaps.begin(), report.coverage_gaps.end(), [](const auto& gap) {
        return gap.reason == PdfRedactionCoverageGapReason::page_coverage_mismatch;
    }) == 3);
}

TEST_CASE("PDF redaction verifier marks opaque attachment and stream data as incomplete evidence") {
    auto input = complete_input();
    input.evidence = {
        {PdfRedactionSurface::embedded_attachments, PdfEvidenceRepresentation::opaque_binary, {}, "opaque"},
        {PdfRedactionSurface::content_streams, PdfEvidenceRepresentation::opaque_binary, {}, "compressed"},
    };
    input.coverage[5U] = {PdfRedactionSurface::embedded_attachments, PdfCoverageState::complete, 1U, 1U};
    input.coverage[6U] = {PdfRedactionSurface::content_streams, PdfCoverageState::complete, 2U, 2U};

    const auto report = report_of(verify_pdf_redaction_evidence(input));
    CHECK(report.status == PdfRedactionVerificationStatus::incomplete_evidence);
    CHECK_FALSE(report.coverage_complete);
    CHECK(std::any_of(report.coverage_gaps.begin(), report.coverage_gaps.end(), [](const auto& gap) {
        return gap.reason == PdfRedactionCoverageGapReason::opaque_evidence_present;
    }));
}

TEST_CASE("PDF redaction verifier matches ASCII case and collapsed line-break whitespace when requested") {
    auto input = complete_input();
    input.targets[0].match_mode = PdfSensitiveMatchMode::ascii_case_and_whitespace_insensitive;
    input.evidence = {
        {PdfRedactionSurface::rendered_page_ocr, PdfEvidenceRepresentation::ocr_text, 1U,
         "ACCOUNT  \r\n secret"},
    };

    const auto report = report_of(verify_pdf_redaction_evidence(input));
    CHECK(report.status == PdfRedactionVerificationStatus::sensitive_content_found);
    CHECK(report.total_occurrences == 1U);
    CHECK(report.findings.front().surface == PdfRedactionSurface::rendered_page_ocr);
}

TEST_CASE("PDF redaction verifier bounds findings while retaining a positive residual-content result") {
    auto input = complete_input();
    input.evidence = {
        {PdfRedactionSurface::extracted_text, PdfEvidenceRepresentation::extracted_text, 1U, "Account Secret"},
        {PdfRedactionSurface::hidden_text, PdfEvidenceRepresentation::decoded_pdf_string, 2U, "Account Secret"},
        {PdfRedactionSurface::metadata, PdfEvidenceRepresentation::decoded_pdf_string, {}, "Account Secret"},
    };
    PdfRedactionVerifierOptions options;
    options.maximum_findings = 1U;

    const auto report = report_of(verify_pdf_redaction_evidence(input, options));
    CHECK(report.status == PdfRedactionVerificationStatus::sensitive_content_found);
    CHECK(report.matched_target_record_pairs == 3U);
    CHECK(report.findings.size() == 1U);
    CHECK(report.findings_truncated);
}

TEST_CASE("PDF redaction verifier rejects malformed evidence and observes cancellation") {
    auto input = complete_input();
    input.coverage.push_back(input.coverage.front());
    CHECK(error_of(verify_pdf_redaction_evidence(input)).code == OperationErrorCode::invalid_input);

    input = complete_input();
    input.targets.front().value = "   \t";
    CHECK(error_of(verify_pdf_redaction_evidence(input)).code == OperationErrorCode::invalid_input);

    input = complete_input();
    input.evidence.push_back({PdfRedactionSurface::extracted_text, PdfEvidenceRepresentation::extracted_text,
                              3U, "out of range"});
    CHECK(error_of(verify_pdf_redaction_evidence(input)).code == OperationErrorCode::invalid_input);

    input = complete_input();
    std::stop_source stop_source;
    stop_source.request_stop();
    CHECK(error_of(verify_pdf_redaction_evidence(input, {}, stop_source.get_token())).code ==
          OperationErrorCode::cancelled);
}

} // namespace
