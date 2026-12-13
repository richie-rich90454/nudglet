// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/true_pdf_redaction.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <stop_token>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using nudglet::OperationError;
using nudglet::OperationResult;
using nudglet::diagnostics::TruePdfNormalizedRegion;
using nudglet::diagnostics::TruePdfRedactionCoverageState;
using nudglet::diagnostics::TruePdfRedactionOutputCoverage;
using nudglet::diagnostics::TruePdfRedactionOutputVerifier;
using nudglet::diagnostics::TruePdfRedactionRequest;
using nudglet::diagnostics::TruePdfRedactionReport;
using nudglet::diagnostics::TruePdfRedactionResidualFinding;
using nudglet::diagnostics::TruePdfRedactionSelection;
using nudglet::diagnostics::TruePdfRedactionSelectionCheck;
using nudglet::diagnostics::TruePdfRedactionSelectionKind;
using nudglet::diagnostics::TruePdfRedactionSourceFacts;
using nudglet::diagnostics::TruePdfRedactionSurface;
using nudglet::diagnostics::TruePdfRedactionSurfaceInventory;
using nudglet::diagnostics::TruePdfRedactionSurfacePresence;
using nudglet::diagnostics::TruePdfRedactionVerificationEvidence;
using nudglet::diagnostics::TruePdfRedactionWriter;
using nudglet::diagnostics::TruePdfRedactionWriterCapabilities;
using nudglet::diagnostics::redact_pdf_true;

namespace {

constexpr std::array<TruePdfRedactionSurface, 7U> kSurfaces{
    TruePdfRedactionSurface::rendered_page_appearance,
    TruePdfRedactionSurface::extracted_text,
    TruePdfRedactionSurface::hidden_text,
    TruePdfRedactionSurface::annotations,
    TruePdfRedactionSurface::metadata,
    TruePdfRedactionSurface::embedded_attachments,
    TruePdfRedactionSurface::content_streams};

struct Fixture {
    std::vector<std::byte> source{std::byte{0x25}, std::byte{0x50}, std::byte{0x44}, std::byte{0x46}};
    TruePdfRedactionSourceFacts facts;
    std::vector<TruePdfRedactionSelection> selections;

    Fixture() {
        facts.structurally_valid = true;
        facts.source_sha256_hex = std::string(64U, 'a');
        facts.page_count = 2U;
        facts.modification_permission_known = true;
        facts.modification_allowed = true;
        facts.surfaces = {
            {TruePdfRedactionSurface::rendered_page_appearance, TruePdfRedactionSurfacePresence::present, 2U},
            {TruePdfRedactionSurface::extracted_text, TruePdfRedactionSurfacePresence::present, 2U},
            {TruePdfRedactionSurface::hidden_text, TruePdfRedactionSurfacePresence::absent, 0U},
            {TruePdfRedactionSurface::annotations, TruePdfRedactionSurfacePresence::absent, 0U},
            {TruePdfRedactionSurface::metadata, TruePdfRedactionSurfacePresence::present, 1U},
            {TruePdfRedactionSurface::embedded_attachments, TruePdfRedactionSurfacePresence::absent, 0U},
            {TruePdfRedactionSurface::content_streams, TruePdfRedactionSurfacePresence::present, 3U},
        };
        selections.push_back({"selection-1", "source-item-1", TruePdfRedactionSelectionKind::text,
                              "private selected phrase", 1U, std::nullopt});
    }

    [[nodiscard]] TruePdfRedactionRequest request() const {
        return {source, facts, selections};
    }
};

TruePdfRedactionWriter writer_for(const std::vector<std::byte>& output = {std::byte{0x52}, std::byte{0x45},
                                                                           std::byte{0x44}}) {
    TruePdfRedactionWriter writer;
    writer.capabilities.writer_id = "local-writer";
    writer.capabilities.configured_for_local_only = true;
    writer.capabilities.performs_secure_content_removal = true;
    writer.capabilities.removes_selected_objects_from_reachability = true;
    writer.capabilities.rebuilds_affected_content_streams = true;
    writer.capabilities.supported_selection_kinds = {TruePdfRedactionSelectionKind::text,
                                                       TruePdfRedactionSelectionKind::image_region,
                                                       TruePdfRedactionSelectionKind::annotation,
                                                       TruePdfRedactionSelectionKind::metadata_field,
                                                       TruePdfRedactionSelectionKind::embedded_attachment,
                                                       TruePdfRedactionSelectionKind::hidden_content};
    writer.capabilities.supported_surfaces.assign(kSurfaces.begin(), kSurfaces.end());
    writer.write = [output](std::span<const std::byte>, std::span<const TruePdfRedactionSelection>,
                            const auto&, std::stop_token) -> OperationResult<std::vector<std::byte>> {
        return output;
    };
    return writer;
}

TruePdfRedactionVerificationEvidence complete_evidence(const Fixture& fixture) {
    TruePdfRedactionVerificationEvidence evidence;
    evidence.verifier_id = "independent-verifier";
    evidence.independent_of_writer = true;
    evidence.source_sha256_hex = fixture.facts.source_sha256_hex;
    evidence.output_sha256_hex = std::string(64U, 'b');
    evidence.source_pdf_structurally_valid = true;
    evidence.output_pdf_structurally_valid = true;
    evidence.source_page_count = fixture.facts.page_count;
    evidence.output_page_count = fixture.facts.page_count;
    evidence.source_encrypted = fixture.facts.encrypted;
    evidence.source_decryption_authorized = fixture.facts.decryption_authorized;
    evidence.source_modification_permission_known = fixture.facts.modification_permission_known;
    evidence.source_modification_allowed = fixture.facts.modification_allowed;
    evidence.source_digital_signature_count = fixture.facts.digital_signature_count;
    evidence.output_digital_signature_count = 0U;
    for (const auto surface : kSurfaces) {
        const std::size_t units = surface == TruePdfRedactionSurface::rendered_page_appearance ||
                                          surface == TruePdfRedactionSurface::extracted_text ||
                                          surface == TruePdfRedactionSurface::hidden_text
                                      ? fixture.facts.page_count
                                      : 0U;
        evidence.output_coverage.push_back(
            {surface, TruePdfRedactionCoverageState::complete, units, units});
    }
    evidence.selection_checks.push_back(
        {"selection-1", true, true, true, true, false, false});
    return evidence;
}

TruePdfRedactionOutputVerifier verifier_for(TruePdfRedactionVerificationEvidence evidence) {
    TruePdfRedactionOutputVerifier verifier;
    verifier.verifier_id = evidence.verifier_id;
    verifier.verify = [evidence = std::move(evidence)](std::span<const std::byte>, std::span<const std::byte>,
                                                       const auto&, std::span<const TruePdfRedactionSelection>,
                                                       std::stop_token) -> OperationResult<TruePdfRedactionVerificationEvidence> {
        return evidence;
    };
    return verifier;
}

TruePdfRedactionReport report_of(const OperationResult<TruePdfRedactionReport>& result) {
    REQUIRE(std::holds_alternative<TruePdfRedactionReport>(result));
    return std::get<TruePdfRedactionReport>(result);
}

OperationError error_of(const OperationResult<TruePdfRedactionReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

} // namespace

TEST_CASE("True PDF redaction returns bytes only after independent complete evidence") {
    const Fixture fixture;
    const auto request = fixture.request();
    const auto writer = writer_for();
    const auto verifier = verifier_for(complete_evidence(fixture));

    const auto report = report_of(redact_pdf_true(request, writer, verifier));
    const std::vector<std::byte> expected_output{std::byte{0x52}, std::byte{0x45}, std::byte{0x44}};
    CHECK(report.redacted_pdf_bytes == expected_output);
    CHECK(report.writer_id == "local-writer");
    CHECK(report.verifier_id == "independent-verifier");
    CHECK(report.verified_surface_count == 7U);
    CHECK(report.all_declared_surfaces_complete);
    CHECK(report.zero_residual_findings);
    CHECK(report.all_selected_content_removed);
    CHECK_FALSE(report.source_data_mutated);
    CHECK(report.limitations.find("no PDF parser") != std::string::npos);
}

TEST_CASE("True PDF redaction fails closed on incomplete, unsupported, or residual evidence") {
    const Fixture fixture;
    const auto request = fixture.request();
    const auto writer = writer_for();

    SECTION("a surface is unsupported") {
        auto evidence = complete_evidence(fixture);
        evidence.output_coverage[2U].state = TruePdfRedactionCoverageState::unsupported;
        const auto result = redact_pdf_true(request, writer, verifier_for(std::move(evidence)));
        CHECK(std::holds_alternative<OperationError>(result));
    }

    SECTION("coverage omits one surface") {
        auto evidence = complete_evidence(fixture);
        evidence.output_coverage.pop_back();
        const auto result = redact_pdf_true(request, writer, verifier_for(std::move(evidence)));
        CHECK(std::holds_alternative<OperationError>(result));
    }

    SECTION("a residual is found") {
        auto evidence = complete_evidence(fixture);
        evidence.residual_findings.push_back(
            {TruePdfRedactionSurface::hidden_text, std::string("selection-1")});
        const auto result = redact_pdf_true(request, writer, verifier_for(std::move(evidence)));
        CHECK(std::holds_alternative<OperationError>(result));
    }

    SECTION("the selection is not proven absent") {
        auto evidence = complete_evidence(fixture);
        evidence.selection_checks.front().absent_from_output = false;
        const auto result = redact_pdf_true(request, writer, verifier_for(std::move(evidence)));
        CHECK(std::holds_alternative<OperationError>(result));
    }
}

TEST_CASE("True PDF redaction requires permission evidence and signature invalidation acknowledgement") {
    SECTION("unknown permission blocks before writer invocation") {
        Fixture fixture;
        fixture.facts.modification_permission_known = false;
        auto request = fixture.request();
        bool writer_called = false;
        auto writer = writer_for();
        writer.write = [&writer_called](std::span<const std::byte>,
                                       std::span<const TruePdfRedactionSelection>, const auto&,
                                       std::stop_token) -> OperationResult<std::vector<std::byte>> {
            writer_called = true;
            return std::vector<std::byte>{std::byte{1}};
        };
        const auto result = redact_pdf_true(request, writer,
                                            verifier_for(complete_evidence(fixture)));
        CHECK(std::holds_alternative<OperationError>(result));
        CHECK_FALSE(writer_called);
    }

    SECTION("signed source requires acknowledgement and cannot retain signatures") {
        Fixture fixture;
        fixture.facts.digital_signature_count = 1U;
        auto request = fixture.request();
        auto evidence = complete_evidence(fixture);
        evidence.source_digital_signature_count = 1U;
        const auto writer = writer_for();
        const auto verifier = verifier_for(evidence);

        const auto rejected = redact_pdf_true(request, writer, verifier);
        CHECK(std::holds_alternative<OperationError>(rejected));

        nudglet::diagnostics::TruePdfRedactionOptions options;
        options.acknowledge_signature_invalidation = true;
        const auto report = report_of(redact_pdf_true(request, writer, verifier, options));
        CHECK(report.invalidated_source_signature_count == 1U);
        CHECK(report.output_signature_count == 0U);

        evidence.output_digital_signature_count = 1U;
        const auto signed_output = redact_pdf_true(request, writer, verifier_for(std::move(evidence)), options);
        CHECK(std::holds_alternative<OperationError>(signed_output));
    }
}

TEST_CASE("True PDF redaction validates bounded image selections and checks rendered sanitization") {
    Fixture fixture;
    fixture.selections.front() = {"image-1", "source-image-1", TruePdfRedactionSelectionKind::image_region,
                                  "selected-image-region", 2U,
                                  TruePdfNormalizedRegion{0.1, 0.2, 0.3, 0.4}};
    auto request = fixture.request();
    auto evidence = complete_evidence(fixture);
    evidence.selection_checks.front() = {"image-1", true, true, true, true, true, true};
    const auto report = report_of(redact_pdf_true(request, writer_for(), verifier_for(std::move(evidence))));
    CHECK(report.all_selected_content_removed);

    evidence = complete_evidence(fixture);
    evidence.selection_checks.front() = {"image-1", true, true, true, true, false, false};
    const auto rejected = redact_pdf_true(request, writer_for(), verifier_for(std::move(evidence)));
    CHECK(std::holds_alternative<OperationError>(rejected));
}

TEST_CASE("True PDF redaction does not expose callback error messages") {
    const Fixture fixture;
    auto writer = writer_for();
    writer.write = [](std::span<const std::byte>, std::span<const TruePdfRedactionSelection>, const auto&,
                      std::stop_token) -> OperationResult<std::vector<std::byte>> {
        return OperationError{nudglet::OperationErrorCode::io_error, "private selected phrase in local path"};
    };
    const auto result = redact_pdf_true(fixture.request(), writer,
                                        verifier_for(complete_evidence(fixture)));
    const auto error = error_of(result);
    CHECK(error.message.find("private selected phrase") == std::string::npos);
}
