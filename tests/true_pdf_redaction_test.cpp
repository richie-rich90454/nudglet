// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/true_pdf_redaction.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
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

using nudglet::diagnostics::TruePdfOcrImagePage;
using nudglet::diagnostics::TruePdfOcrPageCallback;
using nudglet::diagnostics::TruePdfOcrTargetDiscovery;
using nudglet::diagnostics::TruePdfOcrTargetDiscoveryRequest;
using nudglet::diagnostics::TruePdfOcrTextRectangle;
using nudglet::diagnostics::discover_ocr_redaction_targets;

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

namespace {

constexpr std::uint32_t kOcrPageWidth = 100U;
constexpr std::uint32_t kOcrPageHeight = 200U;

struct OcrPageBuffer {
    std::vector<std::uint8_t> pixels =
        std::vector<std::uint8_t>(static_cast<std::size_t>(kOcrPageWidth) * kOcrPageHeight * 3U, 0U);
    [[nodiscard]] TruePdfOcrImagePage page(std::uint32_t page_number) const {
        return {page_number, kOcrPageWidth, kOcrPageHeight,
                static_cast<std::size_t>(kOcrPageWidth) * 3U, pixels};
    }
};

[[nodiscard]] TruePdfOcrPageCallback returning(
    std::vector<TruePdfOcrTextRectangle> rectangles) {
    return [rectangles = std::move(rectangles)](const TruePdfOcrImagePage&,
                                               std::stop_token)
               -> OperationResult<std::vector<TruePdfOcrTextRectangle>> { return rectangles; };
}

[[nodiscard]] OperationError ocr_error_of(const OperationResult<TruePdfOcrTargetDiscovery>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

[[nodiscard]] TruePdfOcrTargetDiscovery ocr_report_of(
    const OperationResult<TruePdfOcrTargetDiscovery>& result) {
    REQUIRE(std::holds_alternative<TruePdfOcrTargetDiscovery>(result));
    return std::get<TruePdfOcrTargetDiscovery>(result);
}

} // namespace

TEST_CASE("OCR target discovery maps matched text to deterministically merged regions") {
    const OcrPageBuffer buffer;
    const TruePdfOcrTargetDiscoveryRequest request{
        2U,
        {{"selection-1", "source-item-1", TruePdfRedactionSelectionKind::text, "SECRET CODE", 1U,
          std::nullopt}},
        {buffer.page(1U)}};
    const auto result = ocr_report_of(discover_ocr_redaction_targets(
        request,
        returning({{"prefix SECRET CODE suffix", 10.0, 20.0, 30.0, 10.0},
                   {"SECRET CODE", 12.0, 20.0, 8.0, 10.0},
                   {"unrelated", 50.0, 50.0, 10.0, 10.0},
                   {"more SECRET CODE", 10.0, 100.0, 40.0, 10.0}})));

    CHECK(result.rectangle_count == 4U);
    CHECK(result.matched_rectangle_count == 3U);
    REQUIRE(result.region_count == 2U);
    REQUIRE(result.region_selections.size() == 2U);
    REQUIRE(result.pages.size() == 1U);
    CHECK(result.pages.front().page_number == 1U);
    CHECK(result.pages.front().region_count == 2U);
    REQUIRE(result.matched_selection_ids.size() == 1U);
    CHECK(result.matched_selection_ids.front() == "selection-1");

    const auto& first = result.region_selections.front();
    CHECK(first.id == "ocr_p1_r0");
    CHECK(first.selector_evidence_id == "ocr_p1_r0_evidence");
    CHECK(first.kind == TruePdfRedactionSelectionKind::image_region);
    CHECK(first.selector_value == "ocr-image-region");
    REQUIRE(first.page_number.has_value());
    CHECK(*first.page_number == 1U);
    REQUIRE(first.region.has_value());
    CHECK(first.region->x == 0.1);
    CHECK(first.region->y == 0.1);
    CHECK(first.region->width == 0.3);
    CHECK(first.region->height == 0.05);

    const auto& second = result.region_selections.back();
    CHECK(second.id == "ocr_p1_r1");
    REQUIRE(second.region.has_value());
    CHECK(second.region->x == 0.1);
    CHECK(second.region->y == 0.5);
    CHECK(second.region->width == 0.4);
    CHECK(second.region->height == 0.05);

    for (const auto& selection : result.region_selections) {
        CHECK(selection.id.find("SECRET") == std::string::npos);
        CHECK(selection.selector_value.find("SECRET") == std::string::npos);
    }
}

TEST_CASE("OCR target discovery normalizes whitespace and honors page-scoped literals") {
    const OcrPageBuffer buffer;
    SECTION("whitespace runs are collapsed before matching") {
        const TruePdfOcrTargetDiscoveryRequest request{
            1U,
            {{"selection-1", "source-item-1", TruePdfRedactionSelectionKind::text, "SECRET  CODE", 1U,
              std::nullopt}},
            {buffer.page(1U)}};
        const auto result = ocr_report_of(discover_ocr_redaction_targets(
            request, returning({{"SECRET\n\tCODE", 5.0, 5.0, 10.0, 10.0}})));
        CHECK(result.region_count == 1U);
    }

    SECTION("a page-scoped literal is not matched on another page") {
        const TruePdfOcrTargetDiscoveryRequest request{
            2U,
            {{"selection-1", "source-item-1", TruePdfRedactionSelectionKind::text, "SECRET CODE", 2U,
              std::nullopt}},
            {buffer.page(1U), buffer.page(2U)}};
        const auto result = ocr_report_of(discover_ocr_redaction_targets(
            request, returning({{"SECRET CODE", 5.0, 5.0, 10.0, 10.0}})));
        REQUIRE(result.region_selections.size() == 1U);
        REQUIRE(result.region_selections.front().page_number.has_value());
        CHECK(*result.region_selections.front().page_number == 2U);
        REQUIRE(result.pages.size() == 2U);
        CHECK(result.pages[0U].region_count == 0U);
        CHECK(result.pages[1U].region_count == 1U);
    }

    SECTION("a literal without a page is matched on every OCR page") {
        const TruePdfOcrTargetDiscoveryRequest request{
            2U,
            {{"selection-1", "source-item-1", TruePdfRedactionSelectionKind::text, "SECRET CODE",
              std::nullopt, std::nullopt}},
            {buffer.page(1U), buffer.page(2U)}};
        const auto result = ocr_report_of(discover_ocr_redaction_targets(
            request, returning({{"SECRET CODE", 5.0, 5.0, 10.0, 10.0}})));
        CHECK(result.region_count == 2U);
        CHECK(result.region_selections[0U].id == "ocr_p1_r0");
        CHECK(result.region_selections[1U].id == "ocr_p2_r0");
    }
}

TEST_CASE("OCR target discovery reports an explicit unavailable error without a provider") {
    const OcrPageBuffer buffer;
    const TruePdfOcrTargetDiscoveryRequest request{1U, {}, {buffer.page(1U)}};
    const auto error = ocr_error_of(discover_ocr_redaction_targets(request, {}));
    CHECK(error.code == nudglet::OperationErrorCode::unsupported);
    CHECK(error.message.find("OCR") != std::string::npos);
    CHECK(error.message.find("unavailable") != std::string::npos);
}

TEST_CASE("OCR target discovery fails closed on partial or ambiguous OCR evidence") {
    const OcrPageBuffer buffer;
    const TruePdfOcrTargetDiscoveryRequest request{
        2U,
        {{"selection-1", "source-item-1", TruePdfRedactionSelectionKind::text, "SECRET CODE", 1U,
          std::nullopt}},
        {buffer.page(1U), buffer.page(2U)}};

    SECTION("one page succeeds and a later page fails") {
        std::size_t call = 0U;
        const TruePdfOcrPageCallback callback =
            [&call](const TruePdfOcrImagePage&, std::stop_token)
            -> OperationResult<std::vector<TruePdfOcrTextRectangle>> {
            if (call++ == 0U) return std::vector<TruePdfOcrTextRectangle>{{"SECRET CODE", 1.0, 1.0, 5.0, 5.0}};
            return OperationError{nudglet::OperationErrorCode::io_error, "private OCR text"};
        };
        const auto error = ocr_error_of(discover_ocr_redaction_targets(request, callback));
        CHECK(error.code == nudglet::OperationErrorCode::io_error);
        CHECK(error.message.find("private OCR text") == std::string::npos);
    }

    SECTION("a rectangle extends past the rendered page") {
        const auto error = ocr_error_of(discover_ocr_redaction_targets(
            request, returning({{"SECRET CODE", 90.0, 10.0, 20.0, 10.0}})));
        CHECK(error.code == nudglet::OperationErrorCode::invalid_input);
    }

    SECTION("a rectangle has non-finite geometry") {
        const auto error = ocr_error_of(discover_ocr_redaction_targets(
            request, returning({{"SECRET CODE", 1.0, 1.0,
                                 std::numeric_limits<double>::quiet_NaN(), 5.0}})));
        CHECK(error.code == nudglet::OperationErrorCode::invalid_input);
    }

    SECTION("duplicate page numbers are rejected") {
        const TruePdfOcrTargetDiscoveryRequest duplicate{
            2U, {}, {buffer.page(1U), buffer.page(1U)}};
        const auto error = ocr_error_of(
            discover_ocr_redaction_targets(duplicate, returning({})));
        CHECK(error.code == nudglet::OperationErrorCode::invalid_input);
    }

    SECTION("a malformed RGB24 buffer is rejected") {
        const std::vector<std::uint8_t> pixels(static_cast<std::size_t>(kOcrPageWidth) * kOcrPageHeight * 3U, 0U);
        const TruePdfOcrImagePage malformed{1U, kOcrPageWidth, kOcrPageHeight, 3U, pixels};
        const TruePdfOcrTargetDiscoveryRequest bad{1U, {}, {malformed}};
        const auto error = ocr_error_of(discover_ocr_redaction_targets(bad, returning({})));
        CHECK(error.code == nudglet::OperationErrorCode::invalid_input);
    }
}

TEST_CASE("OCR target discovery rejects oversized pages, rectangles, and target budgets") {
    const OcrPageBuffer buffer;

    SECTION("page pixels exceed the supported bound") {
        const TruePdfOcrImagePage oversized{1U, 5'000U, 5'000U, 15'000U, {}};
        const TruePdfOcrTargetDiscoveryRequest request{1U, {}, {oversized}};
        const auto error = ocr_error_of(discover_ocr_redaction_targets(request, returning({})));
        CHECK(error.code == nudglet::OperationErrorCode::invalid_input);
    }

    SECTION("one rectangle carries too much text") {
        const TruePdfOcrTargetDiscoveryRequest request{1U, {}, {buffer.page(1U)}};
        const std::string oversized(
            nudglet::diagnostics::kTruePdfRedactionMaximumOcrRectangleTextBytes + 1U, 'a');
        const auto error = ocr_error_of(
            discover_ocr_redaction_targets(request, returning({{oversized, 1.0, 1.0, 5.0, 5.0}})));
        CHECK(error.code == nudglet::OperationErrorCode::invalid_input);
    }

    SECTION("a page returns too many rectangles") {
        const TruePdfOcrTargetDiscoveryRequest request{1U, {}, {buffer.page(1U)}};
        std::vector<TruePdfOcrTextRectangle> rectangles;
        rectangles.reserve(nudglet::diagnostics::kTruePdfRedactionMaximumOcrRectanglesPerPage + 1U);
        for (std::size_t index = 0U;
             index <= nudglet::diagnostics::kTruePdfRedactionMaximumOcrRectanglesPerPage; ++index) {
            rectangles.push_back({"text", 1.0, 1.0, 1.0, 1.0});
        }
        const auto error = ocr_error_of(
            discover_ocr_redaction_targets(request, returning(std::move(rectangles))));
        CHECK(error.code == nudglet::OperationErrorCode::invalid_input);
    }

    SECTION("matched regions exceed the selection budget") {
        std::vector<std::uint8_t> pixels(1000U * 500U * 3U, 0U);
        const TruePdfOcrImagePage page{1U, 1000U, 500U, 3'000U, pixels};
        const TruePdfOcrTargetDiscoveryRequest request{
            1U,
            {{"selection-1", "source-item-1", TruePdfRedactionSelectionKind::text, "SECRET", 1U,
              std::nullopt}},
            {page}};
        std::vector<TruePdfOcrTextRectangle> rectangles;
        for (std::size_t index = 0U; index < 4'000U; ++index) {
            rectangles.push_back({"SECRET",
                                  static_cast<double>((index % 100U) * 10U),
                                  static_cast<double>((index / 100U) * 10U), 1.0, 1.0});
        }
        const auto error = ocr_error_of(
            discover_ocr_redaction_targets(request, returning(std::move(rectangles))));
        CHECK(error.code == nudglet::OperationErrorCode::invalid_input);
    }

    SECTION("too many rendered pages are submitted") {
        std::vector<TruePdfOcrImagePage> pages;
        pages.reserve(nudglet::diagnostics::kTruePdfRedactionMaximumOcrPages + 1U);
        for (std::size_t index = 0U;
             index <= nudglet::diagnostics::kTruePdfRedactionMaximumOcrPages; ++index) {
            pages.push_back(buffer.page(static_cast<std::uint32_t>(index + 1U)));
        }
        const TruePdfOcrTargetDiscoveryRequest request{
            nudglet::diagnostics::kTruePdfRedactionMaximumOcrPages + 1U, {}, std::move(pages)};
        const auto error = ocr_error_of(discover_ocr_redaction_targets(request, returning({})));
        CHECK(error.code == nudglet::OperationErrorCode::invalid_input);
    }
}

TEST_CASE("OCR target discovery honors prior cancellation and reports no text explicitly") {
    const OcrPageBuffer buffer;
    const TruePdfOcrTargetDiscoveryRequest request{
        1U,
        {{"selection-1", "source-item-1", TruePdfRedactionSelectionKind::text, "SECRET CODE", 1U,
          std::nullopt}},
        {buffer.page(1U)}};

    SECTION("an already requested stop returns cancelled") {
        std::stop_source stop;
        stop.request_stop();
        bool called = false;
        const TruePdfOcrPageCallback callback =
            [&called](const TruePdfOcrImagePage&, std::stop_token)
            -> OperationResult<std::vector<TruePdfOcrTextRectangle>> {
            called = true;
            return std::vector<TruePdfOcrTextRectangle>{};
        };
        const auto error = ocr_error_of(
            discover_ocr_redaction_targets(request, callback, stop.get_token()));
        CHECK(error.code == nudglet::OperationErrorCode::cancelled);
        CHECK_FALSE(called);
    }

    SECTION("recognized text without a match yields no regions") {
        const auto result = ocr_report_of(discover_ocr_redaction_targets(
            request, returning({{"nothing sensitive", 1.0, 1.0, 5.0, 5.0}})));
        CHECK(result.region_selections.empty());
        CHECK(result.matched_selection_ids.empty());
        CHECK(result.rectangle_count == 1U);
        CHECK(result.matched_rectangle_count == 0U);
    }
}

TEST_CASE("OCR-derived region targets must pass the rendered region verification") {
    const OcrPageBuffer buffer;
    const TruePdfOcrTargetDiscoveryRequest discovery_request{
        2U,
        {{"selection-1", "source-item-1", TruePdfRedactionSelectionKind::text, "SECRET CODE", 1U,
          std::nullopt}},
        {buffer.page(1U)}};
    const auto discovered = ocr_report_of(discover_ocr_redaction_targets(
        discovery_request, returning({{"SECRET CODE", 10.0, 20.0, 30.0, 10.0}})));
    REQUIRE(discovered.region_selections.size() == 1U);

    Fixture fixture;
    fixture.selections = discovered.region_selections;
    auto evidence = complete_evidence(fixture);
    evidence.selection_checks.clear();
    evidence.selection_checks.push_back(
        {fixture.selections.front().id, true, true, true, true, true, true});
    const auto report =
        report_of(redact_pdf_true(fixture.request(), writer_for(), verifier_for(std::move(evidence))));
    CHECK(report.all_selected_content_removed);

    evidence = complete_evidence(fixture);
    evidence.selection_checks.clear();
    evidence.selection_checks.push_back(
        {fixture.selections.front().id, true, true, true, true, false, false});
    const auto rejected =
        redact_pdf_true(fixture.request(), writer_for(), verifier_for(std::move(evidence)));
    CHECK(std::holds_alternative<OperationError>(rejected));
}
