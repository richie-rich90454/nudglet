// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/share_check.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string>
#include <variant>
#include <vector>
#include <utility>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::ShareCheckDisposition;
using nudglet::diagnostics::ShareCheckFinding;
using nudglet::diagnostics::ShareCheckFindingCategory;
using nudglet::diagnostics::ShareCheckFileView;
using nudglet::diagnostics::ShareCheckImageAnalysis;
using nudglet::diagnostics::ShareCheckMetadataField;
using nudglet::diagnostics::ShareCheckRasterView;
using nudglet::diagnostics::ShareCheckStructuralSignals;
using nudglet::diagnostics::ShareCheckTextSource;
using nudglet::diagnostics::ShareCheckTextSurface;
using nudglet::diagnostics::inspect_for_sharing;
using nudglet::diagnostics::set_share_check_disposition;

nudglet::diagnostics::ShareCheckReport report_of(
    const OperationResult<nudglet::diagnostics::ShareCheckReport>& result) {
    REQUIRE(std::holds_alternative<nudglet::diagnostics::ShareCheckReport>(result));
    return std::get<nudglet::diagnostics::ShareCheckReport>(result);
}

OperationError error_of(const OperationResult<nudglet::diagnostics::ShareCheckReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::size_t count_category(const std::vector<ShareCheckFinding>& findings,
                           ShareCheckFindingCategory category) {
    std::size_t count = 0U;
    for (const auto& finding : findings) {
        if (finding.category == category) count += finding.occurrence_count;
    }
    return count;
}

TEST_CASE("Share Check reports sensitive text and structural categories without copying values") {
    const std::string text =
        "123 Example Road, Sample City\n"
        "Contact alice@example.test or +1 (415) 555-0132\n"
        "api_key=sk-proj-0123456789abcdefghijklmnop password=correct-horse-battery";
    const std::array<ShareCheckTextSurface, 1U> surfaces{{
        {"body_0", ShareCheckTextSource::document_text, text},
    }};
    const std::array<ShareCheckMetadataField, 2U> metadata{{
        {"meta_0", "GPSLatitude", "37.7749", false},
        {"meta_1", "UserComment", "Private note", true},
    }};
    ShareCheckStructuralSignals structure;
    structure.hidden_text_present = true;
    structure.embedded_attachment_count = 2U;
    structure.metadata_inspection_complete = true;
    structure.structure_inspection_complete = true;
    structure.text_extraction_complete = true;
    const std::array<ShareCheckFileView, 1U> files{{
        {"document_0", metadata, surfaces, {}, structure},
    }};

    auto report = report_of(inspect_for_sharing(files));
    CHECK(report.selected_file_count == 1U);
    CHECK(report.inspection_complete);
    CHECK_FALSE(report.source_data_mutated);
    CHECK(count_category(report.findings, ShareCheckFindingCategory::street_address) == 1U);
    CHECK(count_category(report.findings, ShareCheckFindingCategory::email_address) == 1U);
    CHECK(count_category(report.findings, ShareCheckFindingCategory::telephone_number) == 1U);
    CHECK(count_category(report.findings, ShareCheckFindingCategory::api_key) == 1U);
    CHECK(count_category(report.findings, ShareCheckFindingCategory::credential) == 1U);
    CHECK(count_category(report.findings, ShareCheckFindingCategory::gps_metadata) == 1U);
    CHECK(count_category(report.findings, ShareCheckFindingCategory::comment) >= 1U);
    CHECK(count_category(report.findings, ShareCheckFindingCategory::hidden_metadata) == 1U);
    CHECK(count_category(report.findings, ShareCheckFindingCategory::hidden_text) == 1U);
    CHECK(count_category(report.findings, ShareCheckFindingCategory::embedded_attachment) == 2U);
    CHECK(report.findings.size() == report.finding_count);
    REQUIRE_FALSE(report.findings.empty());
    CHECK(report.findings.front().disposition == ShareCheckDisposition::needs_review);
    CHECK(report.findings.front().first_byte_offset.has_value());
    CHECK(report.findings.front().first_byte_length.has_value());

    for (const auto& finding : report.findings) {
        CHECK(finding.file_id != "alice@example.test");
        CHECK(finding.source_id != "GPSLatitude");
        CHECK(finding.source_id != "body_0");
    }
    CHECK(set_share_check_disposition(report, report.findings.front().finding_id,
                                      ShareCheckDisposition::approved_for_disclosure));
    CHECK_FALSE(report.all_findings_reviewed);
    for (auto& finding : report.findings) {
        CHECK(set_share_check_disposition(report, finding.finding_id,
                                          ShareCheckDisposition::exclude_before_sharing));
    }
    CHECK(report.all_findings_reviewed);
    CHECK_FALSE(set_share_check_disposition(report, 0U, ShareCheckDisposition::false_positive));
}

TEST_CASE("Share Check delegates optional raster analysis locally and scans OCR without retaining text") {
    std::vector<std::uint8_t> pixels(8U * 8U * 3U, 128U);
    const ShareCheckRasterView image{"page_image", pixels, 8U, 8U, 24U};
    ShareCheckStructuralSignals structure;
    structure.metadata_inspection_complete = true;
    structure.structure_inspection_complete = true;
    structure.text_extraction_complete = true;
    const std::array<ShareCheckFileView, 1U> files{{
        {"scan_1", {}, {}, std::span<const ShareCheckRasterView>(&image, 1U), structure},
    }};
    const std::string ocr_email = "OCR contact: secret.person@example.test";
    const auto analyzer = [&ocr_email](const ShareCheckRasterView& view, std::stop_token) {
        CHECK(view.rgb24.size() == 8U * 8U * 3U);
        CHECK(view.rgb24[0U] == 128U);
        ShareCheckImageAnalysis analysis;
        analysis.ocr_text_blocks.push_back(ocr_email);
        analysis.qr_code_count = 1U;
        analysis.face_count = 1U;
        analysis.ocr_complete = true;
        analysis.qr_analysis_complete = true;
        analysis.face_analysis_complete = true;
        return OperationResult<ShareCheckImageAnalysis>{std::move(analysis)};
    };

    const auto report = report_of(inspect_for_sharing(files, analyzer));
    CHECK(report.inspection_complete);
    CHECK_FALSE(report.source_data_mutated);
    CHECK(count_category(report.findings, ShareCheckFindingCategory::email_address) == 1U);
    CHECK(count_category(report.findings, ShareCheckFindingCategory::qr_code) == 1U);
    CHECK(count_category(report.findings, ShareCheckFindingCategory::face) == 1U);
    CHECK(std::none_of(report.findings.begin(), report.findings.end(), [&ocr_email](const auto& finding) {
        return finding.file_id.find(ocr_email) != std::string::npos || finding.source_id.find(ocr_email) != std::string::npos;
    }));
    REQUIRE(report.file_coverage.size() == 1U);
    CHECK(report.file_coverage[0U].ocr_complete);
    CHECK(report.file_coverage[0U].qr_analysis_complete);
    CHECK(report.file_coverage[0U].face_analysis_complete);
}

TEST_CASE("Share Check marks omitted extraction and unavailable image analysis as incomplete") {
    const std::vector<std::uint8_t> pixels(4U * 4U * 3U, 0U);
    const ShareCheckRasterView image{"img_0", pixels, 4U, 4U, 12U};
    ShareCheckStructuralSignals structure;
    structure.metadata_inspection_complete = true;
    structure.structure_inspection_complete = false;
    structure.text_extraction_complete = false;
    const std::array<ShareCheckFileView, 1U> files{{
        {"file_0", {}, {}, std::span<const ShareCheckRasterView>(&image, 1U), structure},
    }};

    const auto report = report_of(inspect_for_sharing(files));
    CHECK_FALSE(report.inspection_complete);
    REQUIRE(report.file_coverage.size() == 1U);
    CHECK_FALSE(report.file_coverage[0U].structure_complete);
    CHECK_FALSE(report.file_coverage[0U].text_complete);
    CHECK_FALSE(report.file_coverage[0U].ocr_complete);
    CHECK_FALSE(report.file_coverage[0U].qr_analysis_complete);
    CHECK_FALSE(report.file_coverage[0U].face_analysis_complete);
}

TEST_CASE("Share Check rejects unsafe IDs, oversized input, and invalid limits") {
    const std::string text = "safe";
    const std::array<ShareCheckTextSurface, 1U> surfaces{{
        {"../private.txt", ShareCheckTextSource::document_text, text},
    }};
    ShareCheckStructuralSignals structure;
    const std::array<ShareCheckFileView, 1U> unsafe_id_files{{
        {"file_0", {}, surfaces, {}, structure},
    }};
    CHECK(error_of(inspect_for_sharing(unsafe_id_files)).code == OperationErrorCode::invalid_input);

    const std::array<ShareCheckFileView, 0U> no_files{};
    CHECK(error_of(inspect_for_sharing(no_files)).code == OperationErrorCode::invalid_input);
    const std::array<ShareCheckTextSurface, 1U> valid_surface{{
        {"body_0", ShareCheckTextSource::document_text, text},
    }};
    const std::array<ShareCheckFileView, 1U> valid_files{{
        {"file_0", {}, valid_surface, {}, structure},
    }};
    nudglet::diagnostics::ShareCheckOptions options;
    options.maximum_text_bytes = 0U;
    CHECK(error_of(inspect_for_sharing(valid_files, {}, options)).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Share Check honors cancellation before inspecting caller data") {
    ShareCheckStructuralSignals structure;
    const std::array<ShareCheckFileView, 1U> files{{
        {"file_0", {}, {}, {}, structure},
    }};
    std::stop_source cancellation;
    cancellation.request_stop();
    CHECK(error_of(inspect_for_sharing(files, {}, {}, cancellation.get_token())).code ==
          OperationErrorCode::cancelled);
}

} // namespace
