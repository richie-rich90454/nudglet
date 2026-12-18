// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_submission_preflight.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <iomanip>
#include <span>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::PdfSubmissionFindingKind;
using nudglet::diagnostics::PdfSubmissionImagePlacementEvidence;
using nudglet::diagnostics::PdfSubmissionPreflightProfile;
using nudglet::diagnostics::PdfSubmissionPreflightReport;
using nudglet::diagnostics::PdfSubmissionReadiness;
using nudglet::diagnostics::inspect_pdf_submission;

PdfSubmissionPreflightReport report_of(const OperationResult<PdfSubmissionPreflightReport>& result) {
    REQUIRE(std::holds_alternative<PdfSubmissionPreflightReport>(result));
    return std::get<PdfSubmissionPreflightReport>(result);
}

OperationError error_of(const OperationResult<PdfSubmissionPreflightReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::string minimal_pdf(bool with_image = false, bool with_signature = false,
                        std::string_view info_dictionary = "<< /Title (Filing Copy) >>") {
    constexpr std::size_t object_count = 10U;
    std::vector<std::string> objects(object_count);
    objects[1] = with_signature
        ? "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [8 0 R] >> >>"
        : "<< /Type /Catalog /Pages 2 0 R >>";
    objects[2] = "<< /Type /Pages /Kids [3 0 R] /Count 1 >>";
    objects[3] = with_image
        ? "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /XObject << /Im0 4 0 R >> >> /Contents 5 0 R >>"
        : "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << >> >>";
    if (with_image) {
        const std::string image_data{"rgb"};
        objects[4] = "<< /Type /XObject /Subtype /Image /Width 300 /Height 600 /ColorSpace /DeviceRGB "
                     "/BitsPerComponent 8 /Length " + std::to_string(image_data.size()) +
                     " >>\nstream\n" + image_data + "\nendstream";
        const std::string content{"q 72 0 0 144 0 0 cm /Im0 Do Q"};
        objects[5] = "<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content +
                     "\nendstream";
    }
    objects[6] = std::string(info_dictionary);
    if (with_signature) {
        objects[8] = "<< /FT /Sig /T (approval) /V 9 0 R >>";
        objects[9] = "<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached "
                     "/ByteRange [0 10 20 10] /Contents <0000000000000000> >>";
    }

    std::string pdf{"%PDF-1.7\n"};
    std::vector<std::size_t> offsets(object_count, 0U);
    for (std::size_t number = 1U; number < object_count; ++number) {
        if (objects[number].empty()) continue;
        offsets[number] = pdf.size();
        pdf += std::to_string(number) + " 0 obj\n" + objects[number] + "\nendobj\n";
    }
    const auto xref_offset = pdf.size();
    std::ostringstream xref;
    xref << "xref\n0 " << object_count << "\n0000000000 65535 f \n";
    for (std::size_t number = 1U; number < object_count; ++number) {
        if (offsets[number] == 0U) {
            xref << "0000000000 00000 f \n";
        } else {
            xref << std::setw(10) << std::setfill('0') << offsets[number] << " 00000 n \n";
        }
    }
    pdf += xref.str();
    pdf += "trailer\n<< /Size " + std::to_string(object_count) + " /Root 1 0 R /Info 6 0 R >>\n";
    pdf += "startxref\n" + std::to_string(xref_offset) + "\n%%EOF\n";
    return pdf;
}

std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.reserve(text.size());
    for (const char character : text) {
        bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
    }
    return bytes;
}

bool has_kind(const PdfSubmissionPreflightReport& report, PdfSubmissionFindingKind kind) {
    return std::any_of(report.findings.begin(), report.findings.end(), [kind](const auto& finding) {
        return finding.kind == kind;
    });
}

TEST_CASE("PDF submission preflight evaluates page geometry, version, file size, and required Info properties") {
    auto pdf = bytes_of(minimal_pdf());
    PdfSubmissionPreflightProfile profile;
    profile.profile_id = "court_filing";
    profile.minimum_page_count = 1U;
    profile.maximum_page_count = 1U;
    profile.page_dimension_bounds = {612.0, 612.0, 792.0, 792.0};
    profile.allowed_pdf_versions = {"1.7"};
    profile.required_info_properties = {{"Title", std::string{"Filing Copy"}}};

    const auto report = report_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile));
    CHECK(report.parsing_completed);
    CHECK(report.page_tree_complete);
    CHECK(report.page_count == 1U);
    REQUIRE(report.pages.size() == 1U);
    CHECK(report.pages.front().width_points == 612.0);
    CHECK(report.pages.front().height_points == 792.0);
    CHECK(report.pdf_version == "1.7");
    CHECK(report.info_dictionary_inspected);
    CHECK_FALSE(has_kind(report, PdfSubmissionFindingKind::required_metadata_property_missing));
    CHECK(report.readiness == PdfSubmissionReadiness::ready);
}

TEST_CASE("PDF submission preflight marks caller-supplied image DPI evidence and enforces the minimum") {
    const auto pdf = bytes_of(minimal_pdf(true));
    PdfSubmissionPreflightProfile profile;
    profile.profile_id = "print_ready";
    profile.minimum_image_dpi = 250.0;
    profile.allowed_image_color_spaces = {nudglet::diagnostics::PdfSubmissionColorSpace::device_rgb};
    const PdfSubmissionImagePlacementEvidence placement{
        4, 0, 1U, 72.0, 144.0, 1U, true, "local_content_stream_parser"};

    const auto report = report_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile,
                                                        std::span<const PdfSubmissionImagePlacementEvidence>(&placement, 1U)));
    REQUIRE(report.images.size() == 1U);
    CHECK(report.images.front().pixel_width == 300U);
    CHECK(report.images.front().pixel_height == 600U);
    CHECK(report.images.front().color_space == nudglet::diagnostics::PdfSubmissionColorSpace::device_rgb);
    CHECK(report.images.front().placement_evidence_complete);
    CHECK(report.images.front().minimum_effective_dpi_x == 300.0);
    CHECK(report.images.front().minimum_effective_dpi_y == 300.0);
    CHECK_FALSE(has_kind(report, PdfSubmissionFindingKind::image_resolution_below_minimum));
    CHECK(report.readiness == PdfSubmissionReadiness::ready);

    auto low_resolution = placement;
    low_resolution.minimum_display_width_points = 144.0;
    low_resolution.minimum_display_height_points = 288.0;
    const auto low_report = report_of(inspect_pdf_submission(
        std::span<const std::byte>(pdf), profile,
        std::span<const PdfSubmissionImagePlacementEvidence>(&low_resolution, 1U)));
    CHECK(has_kind(low_report, PdfSubmissionFindingKind::image_resolution_below_minimum));
    CHECK(low_report.readiness == PdfSubmissionReadiness::not_ready);
}

TEST_CASE("PDF submission preflight does not infer image DPI from pixel dimensions alone") {
    const auto pdf = bytes_of(minimal_pdf(true));
    PdfSubmissionPreflightProfile profile;
    profile.profile_id = "minimum_resolution";
    profile.minimum_image_dpi = 300.0;

    const auto report = report_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile));
    CHECK(has_kind(report, PdfSubmissionFindingKind::image_resolution_evidence_unavailable));
    CHECK(report.readiness == PdfSubmissionReadiness::incomplete);
}

TEST_CASE("PDF submission preflight checks signature field structure but never claims cryptographic validation") {
    const auto pdf = bytes_of(minimal_pdf(false, true));
    PdfSubmissionPreflightProfile profile;
    profile.profile_id = "signed_filing";
    profile.signature_policy = nudglet::diagnostics::PdfSubmissionSignaturePolicy::require_structurally_valid_signature;

    const auto report = report_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile));
    CHECK(report.signature_structure_inspected);
    CHECK(report.signature_field_count == 1U);
    CHECK(report.signed_signature_count == 1U);
    CHECK(report.structurally_valid_signature_count == 1U);
    CHECK_FALSE(report.signature_cryptographic_validation_performed);
    CHECK(has_kind(report, PdfSubmissionFindingKind::signature_cryptographic_validity_unchecked));
    CHECK(report.readiness == PdfSubmissionReadiness::incomplete);
}

TEST_CASE("PDF submission preflight reports missing required metadata and unvalidated PDF/A claims") {
    const auto pdf = bytes_of(minimal_pdf(false, false, "<< /Author (Applicant) >>"));
    PdfSubmissionPreflightProfile profile;
    profile.profile_id = "archival_filing";
    profile.required_info_properties = {{"Title", std::nullopt}};
    profile.required_pdfa_conformance = "PDF/A-2b";

    const auto report = report_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile));
    CHECK(has_kind(report, PdfSubmissionFindingKind::required_metadata_property_missing));
    CHECK(has_kind(report, PdfSubmissionFindingKind::required_pdfa_conformance_unavailable));
    CHECK_FALSE(report.pdfa_conformance_validated);
    CHECK(report.readiness == PdfSubmissionReadiness::not_ready);
}

TEST_CASE("PDF submission preflight bounds profiles and input and observes cancellation") {
    const auto pdf = bytes_of(minimal_pdf());
    PdfSubmissionPreflightProfile profile;
    profile.profile_id = "bounded";

    SECTION("malformed profile is rejected") {
        profile.minimum_image_dpi = 0.0;
        const auto error = error_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile));
        CHECK(error.code == OperationErrorCode::invalid_input);
    }
    SECTION("input size cannot exceed configured bound") {
        nudglet::diagnostics::PdfSubmissionPreflightOptions options;
        options.maximum_input_bytes = pdf.size() - 1U;
        const auto error = error_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile, {}, options));
        CHECK(error.code == OperationErrorCode::invalid_input);
    }
    SECTION("pre-cancelled work exits before qpdf parsing") {
        std::stop_source cancellation;
        cancellation.request_stop();
        const auto error = error_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile, {}, {},
                                                           cancellation.get_token()));
        CHECK(error.code == OperationErrorCode::cancelled);
    }
}

TEST_CASE("PDF submission preflight enforces orientation, metadata values, page bounds, and signature policy") {
    const auto pdf = bytes_of(minimal_pdf());

    SECTION("disallowed page orientation") {
        PdfSubmissionPreflightProfile profile;
        profile.profile_id = "landscape_only";
        profile.allowed_orientations = {nudglet::diagnostics::PdfSubmissionOrientation::landscape};
        const auto report = report_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile));
        CHECK(has_kind(report, PdfSubmissionFindingKind::orientation_not_allowed));
        CHECK(report.readiness == PdfSubmissionReadiness::not_ready);
    }
    SECTION("required metadata value mismatch") {
        PdfSubmissionPreflightProfile profile;
        profile.profile_id = "title_check";
        profile.required_info_properties = {{"Title", std::string{"Different Title"}}};
        const auto report = report_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile));
        CHECK(has_kind(report, PdfSubmissionFindingKind::required_metadata_value_mismatch));
        CHECK(report.readiness == PdfSubmissionReadiness::not_ready);
    }
    SECTION("page count below the profile minimum") {
        PdfSubmissionPreflightProfile profile;
        profile.profile_id = "two_pages";
        profile.minimum_page_count = 2U;
        const auto report = report_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile));
        CHECK(has_kind(report, PdfSubmissionFindingKind::page_count_below_minimum));
    }
    SECTION("signed PDFs are flagged when signatures are forbidden") {
        const auto signed_pdf = bytes_of(minimal_pdf(false, true));
        PdfSubmissionPreflightProfile profile;
        profile.profile_id = "unsigned_only";
        profile.signature_policy = nudglet::diagnostics::PdfSubmissionSignaturePolicy::forbid_signature;
        const auto report = report_of(inspect_pdf_submission(std::span<const std::byte>(signed_pdf), profile));
        CHECK(has_kind(report, PdfSubmissionFindingKind::signature_forbidden));
    }
    SECTION("a required signature is reported missing without implying cryptographic validity") {
        PdfSubmissionPreflightProfile profile;
        profile.profile_id = "signed_required";
        profile.signature_policy = nudglet::diagnostics::PdfSubmissionSignaturePolicy::require_signature;
        const auto report = report_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile));
        CHECK(has_kind(report, PdfSubmissionFindingKind::signature_required_but_missing));
        CHECK_FALSE(report.signature_cryptographic_validation_performed);
    }
}

TEST_CASE("PDF submission preflight reports incomplete readiness when findings are truncated") {
    const auto pdf = bytes_of(minimal_pdf(true));
    PdfSubmissionPreflightProfile profile;
    profile.profile_id = "truncated";
    profile.minimum_image_dpi = 300.0;
    profile.required_pdfa_conformance = "PDF/A-2b";
    nudglet::diagnostics::PdfSubmissionPreflightOptions options;
    options.maximum_findings = 1U;

    const auto report = report_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile, {}, options));
    CHECK(report.findings_truncated);
    CHECK(report.readiness == PdfSubmissionReadiness::incomplete);
    CHECK_FALSE(report.pdfa_conformance_validated);
}

TEST_CASE("PDF submission preflight rejects duplicate or contradictory profile entries") {
    const auto pdf = bytes_of(minimal_pdf());

    SECTION("duplicate orientations") {
        PdfSubmissionPreflightProfile profile;
        profile.profile_id = "duplicate_orientation";
        profile.allowed_orientations = {nudglet::diagnostics::PdfSubmissionOrientation::portrait,
                                        nudglet::diagnostics::PdfSubmissionOrientation::portrait};
        const auto error = error_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile));
        CHECK(error.code == OperationErrorCode::invalid_input);
    }
    SECTION("duplicate required properties") {
        PdfSubmissionPreflightProfile profile;
        profile.profile_id = "duplicate_property";
        profile.required_info_properties = {{"Title", std::nullopt}, {"Title", std::nullopt}};
        const auto error = error_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile));
        CHECK(error.code == OperationErrorCode::invalid_input);
    }
    SECTION("minimum pages exceed maximum pages") {
        PdfSubmissionPreflightProfile profile;
        profile.profile_id = "contradictory_pages";
        profile.minimum_page_count = 5U;
        profile.maximum_page_count = 2U;
        const auto error = error_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile));
        CHECK(error.code == OperationErrorCode::invalid_input);
    }
    SECTION("non-positive minimum image DPI") {
        PdfSubmissionPreflightProfile profile;
        profile.profile_id = "bad_dpi";
        profile.minimum_image_dpi = 0.0;
        const auto error = error_of(inspect_pdf_submission(std::span<const std::byte>(pdf), profile));
        CHECK(error.code == OperationErrorCode::invalid_input);
    }
}

} // namespace
