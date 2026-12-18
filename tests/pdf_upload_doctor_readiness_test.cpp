// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/upload_doctor.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::UploadDoctorExtensionCopyPlan;
using nudglet::diagnostics::UploadDoctorFacts;
using nudglet::diagnostics::UploadDoctorOptions;
using nudglet::diagnostics::UploadDoctorProfile;
using nudglet::diagnostics::UploadDoctorReport;
using nudglet::diagnostics::UploadEncryptionPolicy;
using nudglet::diagnostics::UploadFileSignature;
using nudglet::diagnostics::UploadObservationState;
using nudglet::diagnostics::UploadStructuralValidity;
using nudglet::diagnostics::inspect_upload_requirements;
using nudglet::diagnostics::plan_upload_extension_copies;

UploadDoctorReport report_of(const OperationResult<UploadDoctorReport>& result) {
    REQUIRE(std::holds_alternative<UploadDoctorReport>(result));
    return std::get<UploadDoctorReport>(result);
}

UploadDoctorExtensionCopyPlan plan_of(const OperationResult<UploadDoctorExtensionCopyPlan>& result) {
    REQUIRE(std::holds_alternative<UploadDoctorExtensionCopyPlan>(result));
    return std::get<UploadDoctorExtensionCopyPlan>(result);
}

const OperationError& error_of(const OperationResult<UploadDoctorExtensionCopyPlan>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::vector<std::byte> bytes_of(std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.reserve(text.size());
    for (const char character : text) {
        bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
    }
    return bytes;
}

UploadDoctorProfile text_profile() {
    UploadDoctorProfile profile;
    profile.profile_id = "text-portal";
    profile.allowed_extensions = {".txt", ".md"};
    profile.allowed_signatures = {UploadFileSignature::plain_text};
    return profile;
}

} // namespace

TEST_CASE("Upload Doctor readiness exposes per-fact coverage and withholds compliance when evidence is incomplete") {
    UploadDoctorProfile profile;
    profile.profile_id = "portal-v1";
    profile.allowed_extensions = {".pdf"};
    profile.allowed_signatures = {UploadFileSignature::pdf};
    profile.minimum_file_size_bytes = 10U;
    profile.maximum_file_size_bytes = 1'000U;
    profile.allowed_pdf_versions = {"1.7"};
    profile.encryption_policy = UploadEncryptionPolicy::require_unencrypted;
    profile.require_structurally_valid = true;

    UploadDoctorFacts facts;
    facts.extension = {UploadObservationState::observed, std::string{".pdf"}};
    facts.signature = {UploadObservationState::observed, UploadFileSignature::pdf};
    facts.file_size_bytes = {UploadObservationState::observed, std::uint64_t{100U}};
    facts.pdf_version = {UploadObservationState::observed, std::string{"1.7"}};
    facts.encrypted = {UploadObservationState::unavailable, std::nullopt};
    facts.structural_validity = {UploadObservationState::partial, UploadStructuralValidity::valid};

    const auto report = report_of(inspect_upload_requirements(profile, facts));
    CHECK_FALSE(report.profile_checks_complete);
    CHECK_FALSE(report.profile_compliant);
    CHECK_FALSE(report.source_data_mutated);
    REQUIRE(report.fact_availability.size() == 14U);
    CHECK(report.fact_availability[6U].fact == nudglet::diagnostics::UploadDoctorFactKind::encryption);
    CHECK(report.fact_availability[6U].state == UploadObservationState::unavailable);
    CHECK(report.fact_availability[13U].state == UploadObservationState::partial);

    facts.encrypted = {UploadObservationState::observed, false};
    facts.structural_validity = {UploadObservationState::observed, UploadStructuralValidity::valid};
    const auto complete = report_of(inspect_upload_requirements(profile, facts));
    CHECK(complete.profile_checks_complete);
    CHECK(complete.profile_compliant);
}

TEST_CASE("Upload Doctor offers extension copies only for independently verified profile-compliant pairs") {
    const auto source = bytes_of("private content\n");
    const auto before = source;
    const auto profile = text_profile();

    const auto plan = plan_of(plan_upload_extension_copies(profile, source, ".png"));
    REQUIRE(plan.proposals.size() == 2U);
    CHECK(plan.proposals[0U].output_extension == "txt");
    CHECK(plan.proposals[1U].output_extension == "md");
    for (const auto& proposal : plan.proposals) {
        CHECK(proposal.profile_compliant);
        CHECK(proposal.output_bytes == source.size());
        CHECK(proposal.output_sha256_hex.size() == 64U);
        CHECK(proposal.verifier_id == "upload-doctor-local-byte-inspector");
        CHECK(proposal.extension_choice_is_ambiguous);
    }
    CHECK(plan.notice.find("ambiguous") != std::string::npos);
    CHECK(source == before);

    // No proposal is offered when a configured requirement cannot be independently checked.
    auto unverified_profile = profile;
    unverified_profile.minimum_page_count = 1U;
    const auto unverified = plan_of(plan_upload_extension_copies(unverified_profile, source, ".png"));
    CHECK(unverified.proposals.empty());
    CHECK(unverified.notice.find("complete compliance") != std::string::npos);
    CHECK(source == before);
}

TEST_CASE("Upload Doctor extension-copy gating rejects mismatched, already-correct, malformed, and over-ambiguous choices") {
    const auto source = bytes_of("private content\n");
    const auto profile = text_profile();

    SECTION("a signature the profile forbids blocks every proposal") {
        auto forbidden = profile;
        forbidden.allowed_signatures = {UploadFileSignature::pdf};
        const auto plan = plan_of(plan_upload_extension_copies(forbidden, source, ".png"));
        CHECK(plan.proposals.empty());
        CHECK(plan.notice.find("not allowed") != std::string::npos);
    }
    SECTION("no supported extension pair with the detected signature") {
        auto unsupported = profile;
        unsupported.allowed_extensions = {".pdf"};
        const auto plan = plan_of(plan_upload_extension_copies(unsupported, source, ".png"));
        CHECK(plan.proposals.empty());
        CHECK(plan.notice.find("supported pair") != std::string::npos);
    }
    SECTION("the current extension already matches the signature") {
        const auto plan = plan_of(plan_upload_extension_copies(profile, source, ".txt"));
        CHECK(plan.proposals.empty());
        CHECK(plan.notice.find("No extension copy is needed") != std::string::npos);
    }
    SECTION("a malformed selected extension is disclosed instead of guessed") {
        const auto plan = plan_of(plan_upload_extension_copies(profile, source, "bad.ext"));
        CHECK(plan.proposals.empty());
        CHECK(plan.notice.find("malformed") != std::string::npos);
    }
    SECTION("an unshowable ambiguity set is withheld completely") {
        UploadDoctorOptions options;
        options.maximum_proposals = 1U;
        const auto plan = plan_of(plan_upload_extension_copies(profile, source, ".png", {}, options));
        CHECK(plan.proposals.empty());
        CHECK(plan.notice.find("ambiguity set") != std::string::npos);
    }
}

TEST_CASE("Upload Doctor extension-copy planning bounds input and observes pre-cancellation") {
    const auto profile = text_profile();
    const std::vector<std::byte> empty;
    const auto empty_result = plan_upload_extension_copies(profile, empty, ".png");
    REQUIRE(std::holds_alternative<OperationError>(empty_result));
    CHECK(error_of(empty_result).code == OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto source = bytes_of("private content\n");
    const auto cancelled = plan_upload_extension_copies(profile, source, ".png", {}, {},
                                                       cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    CHECK(error_of(cancelled).code == OperationErrorCode::cancelled);
}
