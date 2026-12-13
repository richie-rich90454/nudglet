// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/upload_doctor.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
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
using nudglet::diagnostics::UploadCorrectionAction;
using nudglet::diagnostics::UploadDoctorCorrectionCandidate;
using nudglet::diagnostics::UploadDoctorFacts;
using nudglet::diagnostics::UploadDoctorExtensionCopyPlan;
using nudglet::diagnostics::UploadDoctorInspectionOptions;
using nudglet::diagnostics::UploadDoctorIssueKind;
using nudglet::diagnostics::UploadDoctorOptions;
using nudglet::diagnostics::UploadDoctorProfile;
using nudglet::diagnostics::UploadDoctorReport;
using nudglet::diagnostics::UploadDoctorVerifierEvidence;
using nudglet::diagnostics::UploadEncryptionPolicy;
using nudglet::diagnostics::UploadFileSignature;
using nudglet::diagnostics::UploadObservationState;
using nudglet::diagnostics::UploadPageDimensionBounds;
using nudglet::diagnostics::UploadPageDimensions;
using nudglet::diagnostics::UploadStructuralValidity;
using nudglet::diagnostics::inspect_upload_requirements;
using nudglet::diagnostics::inspect_upload_file;
using nudglet::diagnostics::plan_upload_extension_copies;

UploadDoctorReport report_of(const OperationResult<UploadDoctorReport>& result) {
    REQUIRE(std::holds_alternative<UploadDoctorReport>(result));
    return std::get<UploadDoctorReport>(result);
}

const OperationError& error_of(const OperationResult<UploadDoctorReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

bool has_issue(const UploadDoctorReport& report, UploadDoctorIssueKind kind) {
    for (const auto& issue : report.issues) {
        if (issue.kind == kind) {
            return true;
        }
    }
    return false;
}

UploadDoctorProfile simple_pdf_profile() {
    UploadDoctorProfile profile;
    profile.profile_id = "portal-v1";
    profile.allowed_extensions = {".pdf"};
    profile.allowed_signatures = {UploadFileSignature::pdf};
    profile.minimum_file_size_bytes = 10U;
    profile.maximum_file_size_bytes = 1'000U;
    profile.allowed_pdf_versions = {"1.7", "2.0"};
    profile.encryption_policy = UploadEncryptionPolicy::require_unencrypted;
    profile.require_structurally_valid = true;
    return profile;
}

UploadDoctorFacts valid_pdf_facts(std::uint64_t size = 100U) {
    UploadDoctorFacts facts;
    facts.extension = {UploadObservationState::observed, ".PDF"};
    facts.signature = {UploadObservationState::observed, UploadFileSignature::pdf};
    facts.file_size_bytes = {UploadObservationState::observed, size};
    facts.pdf_version = {UploadObservationState::observed, "1.7"};
    facts.encrypted = {UploadObservationState::observed, false};
    facts.structural_validity = {UploadObservationState::observed, UploadStructuralValidity::valid};
    return facts;
}

std::string valid_digest() {
    return std::string(64U, 'a');
}

std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.reserve(text.size());
    for (const char character : text) {
        bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
    }
    return bytes;
}

std::string minimal_upload_pdf() {
    const std::array<std::string, 4U> objects{{
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << >> >>",
        "<< /Author (Private Name) /Title (Private Title) /Producer (Local Tool) >>"}};
    std::string pdf{"%PDF-1.7\n"};
    std::array<std::size_t, 5U> offsets{};
    for (std::size_t index = 0U; index < objects.size(); ++index) {
        const auto number = index + 1U;
        offsets[number] = pdf.size();
        pdf += std::to_string(number) + " 0 obj\n" + objects[index] + "\nendobj\n";
    }
    const auto xref_offset = pdf.size();
    std::ostringstream xref;
    xref << "xref\n0 5\n0000000000 65535 f \n";
    for (std::size_t number = 1U; number < offsets.size(); ++number) {
        xref << std::setw(10) << std::setfill('0') << offsets[number] << " 00000 n \n";
    }
    pdf += xref.str();
    pdf += "trailer\n<< /Size 5 /Root 1 0 R /Info 4 0 R >>\nstartxref\n";
    pdf += std::to_string(xref_offset) + "\n%%EOF\n";
    return pdf;
}

} // namespace

TEST_CASE("Upload Doctor local inspection recognizes bounded common file signatures") {
    struct SignatureCase {
        std::string bytes;
        std::string extension;
        std::string expected_extension;
        UploadFileSignature signature;
    };
    const std::array cases{
        SignatureCase{std::string("\xff\xd8\xff\xd9", 4U), "JPG", "jpg", UploadFileSignature::jpeg},
        SignatureCase{std::string("\x89PNG\x0d\x0a\x1a\x0a", 8U), "png", "png", UploadFileSignature::png},
        SignatureCase{std::string("II\x2a\x00", 4U), "tif", "tif", UploadFileSignature::tiff},
        SignatureCase{std::string("PK\x03\x04\x00\x00", 6U), "docx", "docx",
                      UploadFileSignature::office_zip},
        SignatureCase{"first line\nsecond line", "TXT", "txt", UploadFileSignature::plain_text},
    };
    for (const auto& test_case : cases) {
        const auto bytes = bytes_of(test_case.bytes);
        const auto result = inspect_upload_file(bytes, test_case.extension);
        REQUIRE(std::holds_alternative<UploadDoctorFacts>(result));
        const auto& facts = std::get<UploadDoctorFacts>(result);
        REQUIRE(facts.signature.state == UploadObservationState::observed);
        CHECK(facts.signature.value == test_case.signature);
        CHECK(facts.extension.state == UploadObservationState::observed);
        CHECK(facts.extension.value == test_case.expected_extension);
        CHECK(facts.file_size_bytes.value == bytes.size());
        CHECK(facts.page_count.state == UploadObservationState::unavailable);
        CHECK(facts.structural_validity.state == UploadObservationState::unavailable);
    }
}

TEST_CASE("Upload Doctor local PDF inspection returns bounded parser facts without metadata values") {
    const auto pdf = minimal_upload_pdf();
    const auto bytes = bytes_of(pdf);
    const auto result = inspect_upload_file(bytes, ".PDF");
    REQUIRE(std::holds_alternative<UploadDoctorFacts>(result));
    const auto& facts = std::get<UploadDoctorFacts>(result);
    CHECK(facts.extension.value == "pdf");
    CHECK(facts.signature.value == UploadFileSignature::pdf);
    CHECK(facts.pdf_version.value == "1.7");
    CHECK(facts.page_count.state == UploadObservationState::observed);
    CHECK(facts.page_count.value == 1U);
    REQUIRE(facts.page_dimensions.value);
    REQUIRE(facts.page_dimensions.value->size() == 1U);
    CHECK(facts.page_dimensions.value->front().width_points == 612.0);
    CHECK(facts.page_dimensions.value->front().height_points == 792.0);
    CHECK(facts.encrypted.value == false);
    CHECK(facts.digital_signature_count.value == 0U);
    CHECK(facts.invalid_digital_signature_count.state == UploadObservationState::partial);
    CHECK(facts.invalid_digital_signature_count.value == 0U);
    CHECK(facts.metadata_field_count.value == 3U);
    CHECK(facts.sensitive_metadata_field_count.value == 2U);
    CHECK(facts.structural_validity.value == UploadStructuralValidity::valid);
}

TEST_CASE("Upload Doctor local inspection rejects oversized input and honors pre-cancellation") {
    const auto bytes = bytes_of("text");
    UploadDoctorInspectionOptions options;
    options.maximum_input_bytes = 3U;
    const auto oversized = inspect_upload_file(bytes, "txt", options);
    REQUIRE(std::holds_alternative<OperationError>(oversized));
    CHECK(std::get<OperationError>(oversized).code == OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = inspect_upload_file(bytes, "txt", {}, cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    CHECK(std::get<OperationError>(cancelled).code == OperationErrorCode::cancelled);
}

TEST_CASE("Upload Doctor proposes every independently verified supported extension copy for selected bytes") {
    auto profile = UploadDoctorProfile{};
    profile.profile_id = "text-portal";
    profile.allowed_extensions = {".txt", ".md"};
    profile.allowed_signatures = {UploadFileSignature::plain_text};
    const auto source = bytes_of("private content\n");
    const auto before = source;
    const auto result = plan_upload_extension_copies(profile, source, ".png");
    REQUIRE(std::holds_alternative<UploadDoctorExtensionCopyPlan>(result));
    const auto& plan = std::get<UploadDoctorExtensionCopyPlan>(result);
    REQUIRE(plan.proposals.size() == 2U);
    CHECK(plan.proposals[0].output_extension == "txt");
    CHECK(plan.proposals[1].output_extension == "md");
    for (const auto& proposal : plan.proposals) {
        CHECK(proposal.profile_compliant);
        CHECK(proposal.extension_choice_is_ambiguous);
        CHECK(proposal.output_bytes == source.size());
        CHECK(proposal.output_sha256_hex.size() == 64U);
        CHECK(proposal.verifier_id == "upload-doctor-local-byte-inspector");
    }
    CHECK(plan.notice.find("ambiguous") != std::string::npos);
    CHECK(source == before);

    const auto missing_extension = plan_upload_extension_copies(profile, source, "");
    REQUIRE(std::holds_alternative<UploadDoctorExtensionCopyPlan>(missing_extension));
    CHECK(std::get<UploadDoctorExtensionCopyPlan>(missing_extension).proposals.size() == 2U);
}

TEST_CASE("Upload Doctor withholds unsupported, disallowed, incomplete, or over-ambiguous extension copies") {
    const auto source = bytes_of("private content\n");
    UploadDoctorProfile profile;
    profile.profile_id = "text-portal";
    profile.allowed_extensions = {".docx"};
    profile.allowed_signatures = {UploadFileSignature::plain_text};
    auto result = plan_upload_extension_copies(profile, source, ".png");
    REQUIRE(std::holds_alternative<UploadDoctorExtensionCopyPlan>(result));
    CHECK(std::get<UploadDoctorExtensionCopyPlan>(result).proposals.empty());
    CHECK(std::get<UploadDoctorExtensionCopyPlan>(result).notice.find("supported pair") != std::string::npos);

    profile.allowed_extensions = {".txt", ".md"};
    profile.allowed_signatures = {UploadFileSignature::pdf};
    result = plan_upload_extension_copies(profile, source, ".png");
    REQUIRE(std::holds_alternative<UploadDoctorExtensionCopyPlan>(result));
    CHECK(std::get<UploadDoctorExtensionCopyPlan>(result).proposals.empty());
    CHECK(std::get<UploadDoctorExtensionCopyPlan>(result).notice.find("not allowed") != std::string::npos);

    profile.allowed_signatures = {UploadFileSignature::plain_text};
    profile.minimum_file_size_bytes = static_cast<std::uint64_t>(source.size() + 1U);
    result = plan_upload_extension_copies(profile, source, ".png");
    REQUIRE(std::holds_alternative<UploadDoctorExtensionCopyPlan>(result));
    CHECK(std::get<UploadDoctorExtensionCopyPlan>(result).proposals.empty());
    CHECK(std::get<UploadDoctorExtensionCopyPlan>(result).notice.find("complete compliance") != std::string::npos);

    profile.minimum_file_size_bytes.reset();
    UploadDoctorOptions options;
    options.maximum_proposals = 1U;
    result = plan_upload_extension_copies(profile, source, ".png", {}, options);
    REQUIRE(std::holds_alternative<UploadDoctorExtensionCopyPlan>(result));
    CHECK(std::get<UploadDoctorExtensionCopyPlan>(result).proposals.empty());
    CHECK(std::get<UploadDoctorExtensionCopyPlan>(result).notice.find("ambiguity set") != std::string::npos);
}

TEST_CASE("Upload Doctor evaluates a user profile against bounded caller facts") {
    auto profile = simple_pdf_profile();
    auto facts = valid_pdf_facts(1'200U);
    facts.page_count = {UploadObservationState::observed, 2U};
    facts.page_dimensions = {UploadObservationState::observed,
                             std::vector<UploadPageDimensions>{{612.0, 792.0}, {900.0, 1'000.0}}};
    profile.maximum_page_count = 1U;
    profile.page_dimension_bounds = UploadPageDimensionBounds{100.0, 800.0, 100.0, 900.0};
    facts.unembedded_font_count = {UploadObservationState::observed, 3U};
    profile.maximum_unembedded_fonts = 1U;
    facts.unmapped_font_count = {UploadObservationState::observed, 0U};
    profile.maximum_unmapped_fonts = 0U;
    facts.digital_signature_count = {UploadObservationState::observed, 1U};
    facts.invalid_digital_signature_count = {UploadObservationState::observed, 0U};
    profile.minimum_digital_signatures = 1U;
    profile.require_all_signatures_valid = true;
    facts.metadata_field_count = {UploadObservationState::observed, 4U};
    profile.maximum_metadata_fields = 3U;
    facts.sensitive_metadata_field_count = {UploadObservationState::observed, 2U};
    profile.maximum_sensitive_metadata_fields = 0U;

    const auto& report = report_of(inspect_upload_requirements(profile, facts));
    CHECK(report.profile_checks_complete);
    CHECK_FALSE(report.profile_compliant);
    CHECK(report.source_data_mutated == false);
    CHECK(has_issue(report, UploadDoctorIssueKind::file_size_above_maximum));
    CHECK(has_issue(report, UploadDoctorIssueKind::page_count_above_maximum));
    CHECK(has_issue(report, UploadDoctorIssueKind::page_dimensions_out_of_range));
    CHECK(has_issue(report, UploadDoctorIssueKind::too_many_unembedded_fonts));
    CHECK(has_issue(report, UploadDoctorIssueKind::too_many_metadata_fields));
    CHECK(has_issue(report, UploadDoctorIssueKind::sensitive_metadata_present));
    const auto dimensions_issue = std::find_if(report.issues.begin(), report.issues.end(), [](const auto& issue) {
        return issue.kind == UploadDoctorIssueKind::page_dimensions_out_of_range;
    });
    REQUIRE(dimensions_issue != report.issues.end());
    CHECK(dimensions_issue->first_page_index == 1U);
    CHECK(dimensions_issue->occurrence_count == 1U);
}

TEST_CASE("Upload Doctor accepts case-insensitive extensions but detects extension and signature mismatches") {
    auto profile = simple_pdf_profile();
    auto facts = valid_pdf_facts();
    facts.extension.value = "JPG";
    facts.signature.value = UploadFileSignature::png;

    const auto& report = report_of(inspect_upload_requirements(profile, facts));
    CHECK(has_issue(report, UploadDoctorIssueKind::extension_not_allowed));
    CHECK(has_issue(report, UploadDoctorIssueKind::extension_signature_mismatch));
    CHECK_FALSE(report.profile_compliant);
}

TEST_CASE("Upload Doctor reports unavailable required evidence without treating it as compliance") {
    auto profile = simple_pdf_profile();
    auto facts = valid_pdf_facts();
    facts.encrypted = {UploadObservationState::unavailable, std::nullopt};
    facts.structural_validity = {UploadObservationState::partial, UploadStructuralValidity::valid};
    facts.pdf_version = {UploadObservationState::failed, std::nullopt};

    const auto& report = report_of(inspect_upload_requirements(profile, facts));
    CHECK_FALSE(report.profile_checks_complete);
    CHECK_FALSE(report.profile_compliant);
    CHECK(has_issue(report, UploadDoctorIssueKind::required_fact_unavailable));
    CHECK(report.fact_availability.size() == 14U);
    CHECK(report.fact_availability[5U].state == UploadObservationState::failed);
    CHECK(report.fact_availability[6U].state == UploadObservationState::unavailable);
}

TEST_CASE("Upload Doctor rejects malformed profiles, inconsistent evidence, and unsupported bounds") {
    auto profile = simple_pdf_profile();
    auto facts = valid_pdf_facts();
    profile.minimum_file_size_bytes = 200U;
    profile.maximum_file_size_bytes = 100U;
    const auto invalid_profile = inspect_upload_requirements(profile, facts);
    REQUIRE(std::holds_alternative<OperationError>(invalid_profile));
    CHECK(error_of(invalid_profile).code == OperationErrorCode::invalid_input);

    profile = simple_pdf_profile();
    facts.digital_signature_count = {UploadObservationState::observed, 0U};
    facts.invalid_digital_signature_count = {UploadObservationState::observed, 1U};
    const auto inconsistent_counts = inspect_upload_requirements(profile, facts);
    REQUIRE(std::holds_alternative<OperationError>(inconsistent_counts));
    CHECK(error_of(inconsistent_counts).code == OperationErrorCode::invalid_input);

    facts = valid_pdf_facts();
    facts.page_count = {UploadObservationState::observed, 1U};
    facts.page_dimensions = {UploadObservationState::observed, std::vector<UploadPageDimensions>{}};
    const auto incomplete_dimensions = inspect_upload_requirements(profile, facts);
    REQUIRE(std::holds_alternative<OperationError>(incomplete_dimensions));
    CHECK(error_of(incomplete_dimensions).code == OperationErrorCode::invalid_input);

    UploadDoctorOptions options;
    options.maximum_proposal_bytes = 0U;
    const auto invalid_options = inspect_upload_requirements(simple_pdf_profile(), valid_pdf_facts(), {}, {}, options);
    REQUIRE(std::holds_alternative<OperationError>(invalid_options));

    options = {};
    options.maximum_evidence_bytes = 1U;
    const auto oversized_evidence = inspect_upload_requirements(simple_pdf_profile(), valid_pdf_facts(), {}, {}, options);
    REQUIRE(std::holds_alternative<OperationError>(oversized_evidence));
}

TEST_CASE("Upload Doctor marks unknown signatures and partial page dimensions conservatively") {
    auto profile = simple_pdf_profile();
    profile.page_dimension_bounds = UploadPageDimensionBounds{100.0, 1'000.0, 100.0, 1'000.0};
    auto facts = valid_pdf_facts();
    facts.signature = {UploadObservationState::observed, UploadFileSignature::unknown};
    facts.page_count = {UploadObservationState::observed, 3U};
    facts.page_dimensions = {UploadObservationState::partial,
                             std::vector<UploadPageDimensions>{{900.0, 900.0}}};

    const auto& report = report_of(inspect_upload_requirements(profile, facts));
    CHECK_FALSE(report.profile_checks_complete);
    CHECK(has_issue(report, UploadDoctorIssueKind::unknown_file_signature));
    CHECK(has_issue(report, UploadDoctorIssueKind::required_fact_unavailable));
}

TEST_CASE("Upload Doctor exposes only corrected copies independently verified against the full profile") {
    auto profile = simple_pdf_profile();
    auto facts = valid_pdf_facts();
    const std::array<std::byte, 16U> bytes{std::byte{0x25}, std::byte{0x50}, std::byte{0x44}};
    const std::array candidates{UploadDoctorCorrectionCandidate{"proposal-1", "converter-A",
                                                                 UploadCorrectionAction::repair_structure, bytes}};
    const auto verifier = [](std::span<const std::byte> exact_bytes,
                             std::stop_token) -> OperationResult<UploadDoctorVerifierEvidence> {
        auto verified_facts = valid_pdf_facts(exact_bytes.size());
        return UploadDoctorVerifierEvidence{"independent-checker", true, valid_digest(),
                                            std::move(verified_facts)};
    };

    const auto& verified = report_of(inspect_upload_requirements(profile, facts, candidates, verifier));
    REQUIRE(verified.verified_correction_proposals.size() == 1U);
    CHECK(verified.verified_correction_proposals.front().proposal_id == "proposal-1");
    CHECK(verified.verified_correction_proposals.front().output_bytes == bytes.size());
    CHECK(verified.verified_correction_proposals.front().profile_compliant);
    CHECK(verified.unverified_correction_proposal_count == 0U);
    CHECK_FALSE(verified.source_data_mutated);

    const auto no_verifier = report_of(inspect_upload_requirements(profile, facts, candidates));
    CHECK(no_verifier.verified_correction_proposals.empty());
    CHECK(no_verifier.unverified_correction_proposal_count == 1U);
    CHECK(has_issue(no_verifier, UploadDoctorIssueKind::corrected_copy_not_verified));

    const auto dishonest_verifier = [](std::span<const std::byte> exact_bytes,
                                       std::stop_token) -> OperationResult<UploadDoctorVerifierEvidence> {
        auto verified_facts = valid_pdf_facts(exact_bytes.size());
        return UploadDoctorVerifierEvidence{"converter-A", true, "not-a-sha256", std::move(verified_facts)};
    };
    const auto rejected = report_of(inspect_upload_requirements(profile, facts, candidates, dishonest_verifier));
    CHECK(rejected.verified_correction_proposals.empty());
    CHECK(rejected.unverified_correction_proposal_count == 1U);

    const auto noncompliant_verifier = [](std::span<const std::byte> exact_bytes,
                                          std::stop_token) -> OperationResult<UploadDoctorVerifierEvidence> {
        auto verified_facts = valid_pdf_facts(exact_bytes.size());
        verified_facts.pdf_version = {UploadObservationState::observed, "1.4"};
        return UploadDoctorVerifierEvidence{"independent-checker", true, valid_digest(),
                                            std::move(verified_facts)};
    };
    const auto wrong_profile = report_of(inspect_upload_requirements(profile, facts, candidates, noncompliant_verifier));
    CHECK(wrong_profile.verified_correction_proposals.empty());
    CHECK(wrong_profile.unverified_correction_proposal_count == 1U);
    CHECK(has_issue(wrong_profile, UploadDoctorIssueKind::corrected_copy_does_not_meet_profile));
}

TEST_CASE("Upload Doctor enforces proposal and issue limits and honors cancellation") {
    auto profile = simple_pdf_profile();
    auto facts = valid_pdf_facts(5'000U);
    facts.page_count = {UploadObservationState::observed, 4U};
    profile.maximum_page_count = 1U;
    UploadDoctorOptions options;
    options.maximum_issues = 1U;

    const auto& truncated = report_of(inspect_upload_requirements(profile, facts, {}, {}, options));
    CHECK(truncated.issues.size() == 1U);
    CHECK(truncated.issues_truncated);
    CHECK_FALSE(truncated.profile_compliant);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto stopped = inspect_upload_requirements(profile, facts, {}, {}, {}, cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(stopped));
    CHECK(error_of(stopped).code == OperationErrorCode::cancelled);
}

