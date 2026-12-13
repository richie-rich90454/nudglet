// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/true_pdf_redaction_qpdf_backend.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using namespace nudglet::diagnostics;

std::vector<std::byte> bytes_from(std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.reserve(text.size());
    for (const auto character : text) {
        bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
    }
    return bytes;
}

std::vector<std::byte> make_minimal_pdf() {
    std::string pdf{"%PDF-1.4\n"};
    std::array<std::size_t, 5U> offsets{};
    auto append_object = [&](std::size_t id, std::string_view body) {
        offsets[id] = pdf.size();
        pdf.append(std::to_string(id)).append(" 0 obj\n").append(body).append("\nendobj\n");
    };
    append_object(1U, "<< /Type /Catalog /Pages 2 0 R >>");
    append_object(2U, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    append_object(3U,
                  "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 72 72] "
                  "/Resources << >> /Contents 4 0 R >>");
    append_object(4U, "<< /Length 0 >>\nstream\n\nendstream");

    const auto xref_offset = pdf.size();
    pdf.append("xref\n0 5\n0000000000 65535 f \n");
    for (std::size_t id = 1U; id < offsets.size(); ++id) {
        std::ostringstream entry;
        entry << std::setw(10) << std::setfill('0') << offsets[id] << " 00000 n \n";
        pdf.append(entry.str());
    }
    pdf.append("trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n")
        .append(std::to_string(xref_offset)).append("\n%%EOF\n");
    return bytes_from(pdf);
}

std::vector<std::byte> make_surface_evidence_pdf() {
    std::string pdf{"%PDF-1.4\n"};
    std::array<std::size_t, 12U> offsets{};
    auto append_object = [&](std::size_t id, std::string_view body) {
        offsets[id] = pdf.size();
        pdf.append(std::to_string(id)).append(" 0 obj\n").append(body).append("\nendobj\n");
    };
    auto stream_body = [](std::string_view dictionary, std::string_view contents) {
        return std::string("<< /Length ").append(std::to_string(contents.size())).append(" ")
            .append(dictionary).append(" >>\nstream\n").append(contents).append("\nendstream");
    };
    append_object(1U, "<< /Type /Catalog /Pages 2 0 R /Metadata 5 0 R "
                      "/Names << /EmbeddedFiles 10 0 R >> >>");
    append_object(2U, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    append_object(3U, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 72 72] "
                      "/Resources << /XObject << >> >> /Contents 4 0 R /Annots [6 0 R] >>");
    append_object(4U, stream_body("", "BT 3 Tr (Hidden Secret) Tj ET\nBT 0 Tr (Visible Body) Tj ET"));
    append_object(5U, stream_body("/Type /Metadata /Subtype /XML",
                                  "<x:xmpmeta>Metadata XML Secret</x:xmpmeta>"));
    append_object(6U, "<< /Type /Annot /Subtype /Text /Contents (Annotation Secret) "
                      "/T (Reviewer) /Subj (Review note) >>");
    append_object(7U, "<< /Author (Metadata Secret) /Title (Local Evidence Fixture) >>");
    append_object(8U, "<< /Type /Filespec /F (notes.txt) /UF (notes.txt) "
                      "/EF << /F 9 0 R >> >>");
    append_object(9U, stream_body("/Type /EmbeddedFile /Subtype /text#2Fplain", "Attachment Secret text."));
    append_object(10U, "<< /Names [(notes.txt) 8 0 R] >>");
    append_object(11U, stream_body("", "BT (Unreferenced Secret) Tj ET"));

    const auto xref_offset = pdf.size();
    pdf.append("xref\n0 12\n0000000000 65535 f \n");
    for (std::size_t id = 1U; id < offsets.size(); ++id) {
        std::ostringstream entry;
        entry << std::setw(10) << std::setfill('0') << offsets[id] << " 00000 n \n";
        pdf.append(entry.str());
    }
    pdf.append("trailer\n<< /Size 12 /Root 1 0 R /Info 7 0 R >>\nstartxref\n")
        .append(std::to_string(xref_offset)).append("\n%%EOF\n");
    return bytes_from(pdf);
}

TruePdfRedactionQpdfBackendOptions test_options() {
    TruePdfRedactionQpdfBackendOptions options;
    options.private_temporary_root = std::filesystem::temp_directory_path();
    return options;
}

} // namespace

TEST_CASE("True PDF redaction qpdf preflight inventories every required surface") {
    const auto source = make_minimal_pdf();
    const auto result = inspect_true_pdf_redaction_pdf(source, test_options());

    REQUIRE(std::holds_alternative<TruePdfRedactionPdfInspection>(result));
    const auto& inspection = std::get<TruePdfRedactionPdfInspection>(result);
    REQUIRE(inspection.source_facts.structurally_valid);
    REQUIRE(inspection.source_facts.page_count == 1U);
    REQUIRE(inspection.page_count == 1U);
    REQUIRE(inspection.source_facts.source_sha256_hex.size() == 64U);
    REQUIRE(inspection.qpdf_warnings_free);
    REQUIRE(inspection.source_facts.surfaces.size() == kTruePdfRedactionMaximumSurfaces);
    REQUIRE(inspection.source_facts.surfaces[0U].surface == TruePdfRedactionSurface::rendered_page_appearance);
    REQUIRE(inspection.source_facts.surfaces[0U].presence == TruePdfRedactionSurfacePresence::present);
    REQUIRE(inspection.source_facts.surfaces[1U].surface == TruePdfRedactionSurface::extracted_text);
    REQUIRE(inspection.source_facts.surfaces[2U].surface == TruePdfRedactionSurface::hidden_text);
    REQUIRE(inspection.source_facts.surfaces[3U].surface == TruePdfRedactionSurface::annotations);
    REQUIRE(inspection.source_facts.surfaces[4U].surface == TruePdfRedactionSurface::metadata);
    REQUIRE(inspection.source_facts.surfaces[5U].surface == TruePdfRedactionSurface::embedded_attachments);
    REQUIRE(inspection.source_facts.surfaces[6U].surface == TruePdfRedactionSurface::content_streams);
}

TEST_CASE("True PDF redaction qpdf preflight fails closed on malformed input") {
    const auto source = bytes_from("not a PDF");
    const auto result = inspect_true_pdf_redaction_pdf(source, test_options());

    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
}

TEST_CASE("True PDF redaction qpdf preflight honors cancellation before parsing") {
    const auto source = make_minimal_pdf();
    std::stop_source cancellation;
    cancellation.request_stop();
    const auto result = inspect_true_pdf_redaction_pdf(source, test_options(), cancellation.get_token());

    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    REQUIRE(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::cancelled);
}

TEST_CASE("True PDF redaction qpdf preflight rejects invalid parser bounds") {
    const auto source = make_minimal_pdf();
    auto options = test_options();
    options.maximum_objects = 0U;
    const auto result = inspect_true_pdf_redaction_pdf(source, options);

    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    REQUIRE(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::invalid_input);
}

TEST_CASE("PDF qpdf evidence inspection separates hidden text and extracts searchable document surfaces") {
    const auto source = make_surface_evidence_pdf();
    const auto result = inspect_true_pdf_redaction_evidence(source, {}, 128U, 1U << 20U);

    REQUIRE(std::holds_alternative<TruePdfRedactionSurfaceEvidence>(result));
    const auto& inspection = std::get<TruePdfRedactionSurfaceEvidence>(result);
    REQUIRE(inspection.page_count == 1U);
    CHECK(inspection.source_bytes == source.size());
    CHECK(inspection.qpdf_warnings_free);
    const auto contains = [&](PdfRedactionSurface surface, std::string_view text) {
        return std::any_of(inspection.evidence.begin(), inspection.evidence.end(), [&](const auto& evidence) {
            return evidence.surface == surface && evidence.content.find(text) != std::string::npos;
        });
    };
    CHECK(contains(PdfRedactionSurface::hidden_text, "Hidden Secret"));
    CHECK_FALSE(contains(PdfRedactionSurface::hidden_text, "Visible Body"));
    CHECK(contains(PdfRedactionSurface::metadata, "Metadata Secret"));
    CHECK(contains(PdfRedactionSurface::annotations, "Annotation Secret"));
    CHECK(contains(PdfRedactionSurface::embedded_attachments, "Attachment Secret"));
    CHECK(contains(PdfRedactionSurface::content_streams, "Visible Body"));
    CHECK(contains(PdfRedactionSurface::content_streams, "Unreferenced Secret"));
    CHECK(std::none_of(inspection.limitations.begin(), inspection.limitations.end(),
                       [](const auto& limitation) { return limitation.find("target value") != std::string::npos; }));

    const auto coverage_for = [&](PdfRedactionSurface surface) -> const PdfSurfaceCoverage* {
        const auto found = std::find_if(inspection.coverage.begin(), inspection.coverage.end(),
            [surface](const auto& coverage) { return coverage.surface == surface; });
        return found == inspection.coverage.end() ? nullptr : &*found;
    };
    const auto* metadata = coverage_for(PdfRedactionSurface::metadata);
    REQUIRE(metadata != nullptr);
    CHECK(metadata->state == PdfCoverageState::complete);
    CHECK(metadata->expected_units == metadata->examined_units);
    const auto* annotations = coverage_for(PdfRedactionSurface::annotations);
    REQUIRE(annotations != nullptr);
    CHECK(annotations->state == PdfCoverageState::complete);
    CHECK(annotations->expected_units == 1U);
    const auto* attachments = coverage_for(PdfRedactionSurface::embedded_attachments);
    REQUIRE(attachments != nullptr);
    CHECK(attachments->state == PdfCoverageState::complete);
    CHECK(attachments->expected_units == 1U);
    const auto* hidden = coverage_for(PdfRedactionSurface::hidden_text);
    REQUIRE(hidden != nullptr);
    CHECK(hidden->state == PdfCoverageState::partial);
    CHECK(hidden->expected_units == 1U);
    CHECK(hidden->examined_units == 1U);
    const auto* content = coverage_for(PdfRedactionSurface::content_streams);
    REQUIRE(content != nullptr);
    CHECK(content->state == PdfCoverageState::partial);
    CHECK(content->expected_units == 2U);
    CHECK(content->examined_units == 2U);
}

TEST_CASE("PDF qpdf evidence declares complete text-stream coverage when all streams are page-linked") {
    const auto source = make_minimal_pdf();
    const auto result = inspect_true_pdf_redaction_evidence(source, test_options(), 128U, 1U << 20U);

    REQUIRE(std::holds_alternative<TruePdfRedactionSurfaceEvidence>(result));
    const auto& inspection = std::get<TruePdfRedactionSurfaceEvidence>(result);
    const auto coverage_for = [&](PdfRedactionSurface surface) -> const PdfSurfaceCoverage* {
        const auto found = std::find_if(inspection.coverage.begin(), inspection.coverage.end(),
            [surface](const auto& coverage) { return coverage.surface == surface; });
        return found == inspection.coverage.end() ? nullptr : &*found;
    };
    const auto* hidden = coverage_for(PdfRedactionSurface::hidden_text);
    REQUIRE(hidden != nullptr);
    CHECK(hidden->state == PdfCoverageState::complete);
    const auto* content = coverage_for(PdfRedactionSurface::content_streams);
    REQUIRE(content != nullptr);
    CHECK(content->state == PdfCoverageState::complete);
}

TEST_CASE("PDF qpdf evidence inspection keeps binary attachments inconclusive") {
    auto source = make_surface_evidence_pdf();
    const std::string fixture(reinterpret_cast<const char*>(source.data()), source.size());
    std::string replaced = fixture;
    const auto marker = replaced.find("Attachment Secret text.");
    REQUIRE(marker != std::string::npos);
    replaced.replace(marker, std::string("Attachment Secret text.").size(),
                     std::string(std::string("Attachment Secret text.").size(), '\x01'));
    const auto binary_source = bytes_from(replaced);

    const auto result = inspect_true_pdf_redaction_evidence(binary_source, test_options(), 128U, 1U << 20U);
    REQUIRE(std::holds_alternative<TruePdfRedactionSurfaceEvidence>(result));
    const auto& inspection = std::get<TruePdfRedactionSurfaceEvidence>(result);
    const auto found = std::find_if(inspection.coverage.begin(), inspection.coverage.end(), [](const auto& coverage) {
        return coverage.surface == PdfRedactionSurface::embedded_attachments;
    });
    REQUIRE(found != inspection.coverage.end());
    CHECK(found->state == PdfCoverageState::partial);
}

TEST_CASE("PDF qpdf evidence inspection honors cancellation and evidence bounds") {
    const auto source = make_surface_evidence_pdf();
    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled_result = inspect_true_pdf_redaction_evidence(
        source, test_options(), 8U, 1U << 16U, cancellation.get_token());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(cancelled_result));
    CHECK(std::get<nudglet::OperationError>(cancelled_result).code == nudglet::OperationErrorCode::cancelled);

    const auto bounded_result = inspect_true_pdf_redaction_evidence(source, test_options(), 1U, 64U);
    REQUIRE(std::holds_alternative<TruePdfRedactionSurfaceEvidence>(bounded_result));
    const auto& bounded = std::get<TruePdfRedactionSurfaceEvidence>(bounded_result);
    CHECK(bounded.evidence.size() <= 1U);
    CHECK(std::all_of(bounded.evidence.begin(), bounded.evidence.end(), [](const auto& evidence) {
        return evidence.content.size() <= kPdfRedactionVerifierMaximumEvidenceRecordBytes;
    }));
    CHECK(std::any_of(bounded.coverage.begin(), bounded.coverage.end(), [](const auto& coverage) {
        return coverage.state == PdfCoverageState::partial;
    }));
}
