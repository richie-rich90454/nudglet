// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_font_glyph_auditor.h"

#include <catch2/catch_test_macros.hpp>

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
using nudglet::diagnostics::PdfFontAuditorOptions;
using nudglet::diagnostics::PdfFontAuditorReport;
using nudglet::diagnostics::PdfFontGlyphCoverageStatus;
using nudglet::diagnostics::PdfFontPageText;
using nudglet::diagnostics::PdfFontProgramStatus;
using nudglet::diagnostics::PdfFontSubstitutionRisk;
using nudglet::diagnostics::PdfFontTextExtractionStatus;
using nudglet::diagnostics::PdfFontTextProvider;
using nudglet::diagnostics::PdfFontUnicodeMapStatus;
using nudglet::diagnostics::inspect_pdf_fonts;

PdfFontAuditorReport report_of(const OperationResult<PdfFontAuditorReport>& result) {
    REQUIRE(std::holds_alternative<PdfFontAuditorReport>(result));
    return std::get<PdfFontAuditorReport>(result);
}

OperationError error_of(const OperationResult<PdfFontAuditorReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::string stream_object(std::string_view dictionary, std::string_view data) {
    return "<< " + std::string(dictionary) + " /Length " + std::to_string(data.size()) +
           " >>\nstream\n" + std::string(data) + "\nendstream";
}

std::string pdf_of(const std::vector<std::string>& objects) {
    std::string pdf = "%PDF-1.7\n";
    std::vector<std::size_t> offsets(objects.size() + 1U, 0U);
    for (std::size_t index = 0U; index < objects.size(); ++index) {
        const std::size_t object_number = index + 1U;
        offsets[object_number] = pdf.size();
        pdf += std::to_string(object_number) + " 0 obj\n" + objects[index] + "\nendobj\n";
    }
    const std::size_t xref_offset = pdf.size();
    std::ostringstream xref;
    xref << "xref\n0 " << objects.size() + 1U << "\n0000000000 65535 f \n";
    for (std::size_t object_number = 1U; object_number <= objects.size(); ++object_number) {
        xref << std::setw(10) << std::setfill('0') << offsets[object_number] << " 00000 n \n";
    }
    pdf += xref.str();
    pdf += "trailer\n<< /Size " + std::to_string(objects.size() + 1U) + " /Root 1 0 R >>\n";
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

std::vector<std::byte> nested_font_pdf() {
    const std::vector<std::string> objects{
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /Resources 4 0 R >>",
        "<< /Font 5 0 R /XObject 8 0 R >>",
        "<< /F1 6 0 R >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /ABCDEF+Demo-Regular /Encoding /WinAnsiEncoding "
        "/FontDescriptor 7 0 R /ToUnicode 10 0 R >>",
        "<< /Type /FontDescriptor /FontName /ABCDEF+Demo-Regular /FontFile2 9 0 R >>",
        "<< /Fm 11 0 R >>",
        stream_object("", "font-program"),
        stream_object("", "cmap-stream"),
        stream_object("/Type /XObject /Subtype /Form /BBox [0 0 10 10] /Resources 12 0 R", ""),
        "<< /Font 13 0 R >>",
        "<< /F2 14 0 R >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>"};
    return bytes_of(pdf_of(objects));
}

std::vector<std::byte> single_font_pdf(std::string_view font_dictionary) {
    return bytes_of(pdf_of({
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /Resources 4 0 R >>",
        "<< /Font 5 0 R >>",
        "<< /F1 6 0 R >>",
        std::string(font_dictionary)}));
}

std::vector<std::byte> two_font_pdf() {
    return bytes_of(pdf_of({
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /Resources 4 0 R >>",
        "<< /Font << /F1 5 0 R /F2 6 0 R >> >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"}));
}

std::vector<std::byte> two_page_pdf() {
    return bytes_of(pdf_of({
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>",
        "<< /Type /Page /Parent 2 0 R /Resources 5 0 R >>",
        "<< /Type /Page /Parent 2 0 R /Resources 5 0 R >>",
        "<< /Font << /F1 6 0 R >> >>",
        "<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>"}));
}

PdfFontTextProvider provider_returning(std::string text) {
    PdfFontTextProvider provider;
    provider.extract_page_text = [text = std::move(text)](std::uint32_t, std::stop_token) {
        return OperationResult<PdfFontPageText>(PdfFontPageText{text, false});
    };
    return provider;
}

TEST_CASE("PDF font auditor reports embedded and subset-prefix evidence without claiming glyph coverage") {
    const auto pdf = nested_font_pdf();
    const auto report = report_of(inspect_pdf_fonts(std::span<const std::byte>(pdf)));

    REQUIRE(report.parsing_completed);
    REQUIRE(report.page_tree_complete);
    REQUIRE(report.resource_traversal_complete);
    CHECK(report.page_count == 1U);
    REQUIRE(report.font_uses.size() == 2U);
    CHECK(report.font_resource_uses == 2U);

    const auto& embedded = report.font_uses[0];
    CHECK(embedded.resource_name == "/F1");
    CHECK(embedded.base_font_name == "/ABCDEF+Demo-Regular");
    CHECK(embedded.subtype == "/Type1");
    CHECK(embedded.encoding_name == "/WinAnsiEncoding");
    CHECK(embedded.subset_prefix_declared);
    CHECK(embedded.program_status == PdfFontProgramStatus::embedded_program_found);
    CHECK(embedded.unicode_map_status == PdfFontUnicodeMapStatus::stream_present);
    CHECK(embedded.glyph_coverage == PdfFontGlyphCoverageStatus::not_evaluated);
    CHECK(embedded.text_extraction == PdfFontTextExtractionStatus::unavailable);
    CHECK(embedded.resource_path == "/F1");

    const auto& form_font = report.font_uses[1];
    CHECK(form_font.resource_name == "/F2");
    CHECK(form_font.resource_path == "/Fm/F2");
    CHECK(form_font.standard_base14_font);
    CHECK(form_font.program_status == PdfFontProgramStatus::no_embedded_program_reference);
    CHECK(form_font.substitution_risk == PdfFontSubstitutionRisk::not_indicated_by_embedding_evidence);
    CHECK(form_font.unicode_map_status == PdfFontUnicodeMapStatus::absent);
    CHECK(report.font_uses_with_embedded_programs == 1U);
    CHECK(report.font_uses_without_embedded_program_references == 1U);
    CHECK_FALSE(report.text_extraction_available);
    CHECK_FALSE(report.text_extraction_complete);
    CHECK(report.page_text_evidence.empty());
    CHECK_FALSE(report.character_extraction_performed);
    CHECK_FALSE(report.unsupported_glyph_detection_performed);
    CHECK_FALSE(report.unicode_map_contents_validated);
}

TEST_CASE("PDF font auditor labels missing descriptor evidence and absent Unicode maps") {
    const auto pdf = single_font_pdf("<< /Type /Font /Subtype /Type1 /BaseFont /ExampleSans >>");
    const auto report = report_of(inspect_pdf_fonts(std::span<const std::byte>(pdf)));

    REQUIRE(report.font_uses.size() == 1U);
    CHECK(report.font_uses[0].program_status == PdfFontProgramStatus::unknown);
    CHECK(report.font_uses[0].substitution_risk == PdfFontSubstitutionRisk::unknown);
    CHECK(report.font_uses[0].unicode_map_status == PdfFontUnicodeMapStatus::absent);
    CHECK(report.font_uses_with_unknown_embedding_status == 1U);
}

TEST_CASE("PDF font auditor reports an absent font program when a valid descriptor has no program stream") {
    const auto pdf = bytes_of(pdf_of({
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /Resources 4 0 R >>",
        "<< /Font 5 0 R >>",
        "<< /F1 6 0 R >>",
        "<< /Type /Font /Subtype /TrueType /BaseFont /ExampleSans /FontDescriptor 7 0 R >>",
        "<< /Type /FontDescriptor /FontName /ExampleSans /Flags 32 >>"}));
    const auto report = report_of(inspect_pdf_fonts(std::span<const std::byte>(pdf)));

    REQUIRE(report.font_uses.size() == 1U);
    CHECK(report.font_uses[0].program_status == PdfFontProgramStatus::no_embedded_program_reference);
    CHECK(report.font_uses[0].substitution_risk == PdfFontSubstitutionRisk::elevated_due_to_missing_program);
    CHECK(report.font_uses_with_embedded_programs == 0U);
    CHECK(report.font_uses_without_embedded_program_references == 1U);
}

TEST_CASE("PDF font auditor stops page enumeration at its configured page limit") {
    const auto pdf = bytes_of(pdf_of({
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 >>",
        "<< /Type /Page /Parent 2 0 R >>",
        "<< /Type /Page /Parent 2 0 R >>"}));
    PdfFontAuditorOptions options;
    options.maximum_pages = 1U;
    const auto report = report_of(inspect_pdf_fonts(std::span<const std::byte>(pdf), options));

    CHECK(report.page_count == 1U);
    CHECK_FALSE(report.page_tree_complete);
}

TEST_CASE("PDF font auditor rejects invalid bounds and observes an already requested stop") {
    const auto pdf = single_font_pdf("<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>");
    PdfFontAuditorOptions invalid_options;
    invalid_options.maximum_form_depth = nudglet::diagnostics::kPdfFontAuditorMaximumFormDepth + 1U;
    const auto invalid = inspect_pdf_fonts(std::span<const std::byte>(pdf), invalid_options);
    CHECK(error_of(invalid).code == OperationErrorCode::invalid_input);

    PdfFontAuditorOptions invalid_text_options;
    invalid_text_options.maximum_text_bytes = 0U;
    const auto invalid_text = inspect_pdf_fonts(std::span<const std::byte>(pdf), invalid_text_options);
    CHECK(error_of(invalid_text).code == OperationErrorCode::invalid_input);

    std::stop_source stop;
    stop.request_stop();
    const auto stopped = inspect_pdf_fonts(std::span<const std::byte>(pdf), {}, stop.get_token());
    CHECK(error_of(stopped).code == OperationErrorCode::cancelled);
}

TEST_CASE("PDF font auditor attributes sole-font page text and never retains it") {
    const auto pdf = single_font_pdf("<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>");
    auto provider = provider_returning("Hello, world");
    PdfFontAuditorOptions options;
    options.text_provider = &provider;

    const auto report = report_of(inspect_pdf_fonts(std::span<const std::byte>(pdf), options));

    CHECK(report.text_extraction_available);
    CHECK(report.text_extraction_complete);
    CHECK(report.character_extraction_performed);
    CHECK(report.text_pages_attempted == 1U);
    CHECK(report.text_pages_with_extractable_text == 1U);
    CHECK(report.text_pages_without_extractable_text == 0U);
    CHECK(report.extracted_character_count == 12U);
    CHECK(report.unusable_code_point_count == 0U);
    REQUIRE(report.page_text_evidence.size() == 1U);
    CHECK(report.page_text_evidence[0].font_resource_uses == 1U);
    CHECK(report.page_text_evidence[0].text_obtained);
    REQUIRE(report.font_uses.size() == 1U);
    CHECK(report.font_uses[0].text_extraction ==
          PdfFontTextExtractionStatus::extractable_text_attributed_by_page_exclusivity);
    CHECK(report.font_uses[0].attributed_extracted_characters == 12U);
    CHECK(report.font_uses_with_attributed_text == 1U);
    for (const auto& finding : report.findings) {
        CHECK(finding.message.find("Hello") == std::string::npos);
    }
}

TEST_CASE("PDF font auditor leaves shared page text unattributed across font resources") {
    const auto pdf = two_font_pdf();
    auto provider = provider_returning("Hi");
    PdfFontAuditorOptions options;
    options.text_provider = &provider;

    const auto report = report_of(inspect_pdf_fonts(std::span<const std::byte>(pdf), options));

    REQUIRE(report.font_uses.size() == 2U);
    for (const auto& use : report.font_uses) {
        CHECK(use.text_extraction == PdfFontTextExtractionStatus::text_present_but_unattributed);
        CHECK(use.attributed_extracted_characters == 0U);
    }
    CHECK(report.font_uses_with_unattributed_text == 2U);
    CHECK(report.font_uses_with_attributed_text == 0U);
    CHECK(report.extracted_character_count == 2U);
}

TEST_CASE("PDF font auditor reports pages with no extractable text as evidence, not glyph proof") {
    const auto pdf = single_font_pdf("<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>");
    auto provider = provider_returning("");
    PdfFontAuditorOptions options;
    options.text_provider = &provider;

    const auto report = report_of(inspect_pdf_fonts(std::span<const std::byte>(pdf), options));

    REQUIRE(report.font_uses.size() == 1U);
    CHECK(report.font_uses[0].text_extraction ==
          PdfFontTextExtractionStatus::no_extractable_text_observed);
    CHECK(report.text_pages_without_extractable_text == 1U);
    CHECK(report.font_uses_without_extractable_text == 1U);
    CHECK(report.extracted_character_count == 0U);
}

TEST_CASE("PDF font auditor counts replacement, NUL, and invalid UTF-8 without storing text") {
    const auto pdf = single_font_pdf("<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>");
    std::string text;
    text.push_back('A');
    text.append("\xEF\xBF\xBD", 3); // U+FFFD replacement character.
    text.push_back('\0');
    text.push_back(static_cast<char>(0xFF)); // Invalid UTF-8 lead byte.
    text.push_back('B');
    auto provider = provider_returning(std::move(text));
    PdfFontAuditorOptions options;
    options.text_provider = &provider;

    const auto report = report_of(inspect_pdf_fonts(std::span<const std::byte>(pdf), options));

    CHECK(report.extracted_character_count == 4U);
    CHECK(report.unusable_code_point_count == 3U);
    bool unusable_finding = false;
    for (const auto& finding : report.findings) {
        if (finding.kind == nudglet::diagnostics::PdfFontAuditorFindingKind::unusable_unicode_mapping_observed) {
            unusable_finding = true;
        }
    }
    CHECK(unusable_finding);
}

TEST_CASE("PDF font auditor records provider failure per page and keeps the report usable") {
    const auto pdf = single_font_pdf("<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>");
    PdfFontTextProvider provider;
    provider.extract_page_text = [](std::uint32_t, std::stop_token) -> OperationResult<PdfFontPageText> {
        return OperationError{OperationErrorCode::io_error, "The worker is unavailable."};
    };
    PdfFontAuditorOptions options;
    options.text_provider = &provider;

    const auto report = report_of(inspect_pdf_fonts(std::span<const std::byte>(pdf), options));

    CHECK(report.text_pages_failed == 1U);
    CHECK_FALSE(report.text_extraction_complete);
    REQUIRE(report.font_uses.size() == 1U);
    CHECK(report.font_uses[0].text_extraction == PdfFontTextExtractionStatus::provider_failed);
    CHECK(report.font_uses_with_failed_text_extraction == 1U);
    CHECK(report.parsing_completed);
}

TEST_CASE("PDF font auditor bounds page text and reports skipped pages") {
    const auto pdf = two_page_pdf();
    auto provider = provider_returning("abcdef");
    PdfFontAuditorOptions options;
    options.text_provider = &provider;
    options.maximum_text_bytes = 3U;

    const auto report = report_of(inspect_pdf_fonts(std::span<const std::byte>(pdf), options));

    CHECK(report.text_pages_attempted == 1U);
    CHECK(report.text_pages_skipped_due_to_limit == 1U);
    CHECK(report.text_evidence_truncated);
    CHECK_FALSE(report.text_extraction_complete);
    CHECK(report.extracted_character_count == 3U);
    REQUIRE(report.page_text_evidence.size() == 1U);
    CHECK(report.page_text_evidence[0].text_truncated);
}

TEST_CASE("PDF font auditor returns cancelled when a provider requests cancellation") {
    const auto pdf = single_font_pdf("<< /Type /Font /Subtype /Type1 /BaseFont /Courier >>");
    std::stop_source stop;
    PdfFontTextProvider provider;
    provider.extract_page_text = [&stop](std::uint32_t, std::stop_token) {
        stop.request_stop();
        return PdfFontPageText{};
    };
    PdfFontAuditorOptions options;
    options.text_provider = &provider;

    const auto result = inspect_pdf_fonts(std::span<const std::byte>(pdf), options, stop.get_token());
    CHECK(error_of(result).code == OperationErrorCode::cancelled);
}

} // namespace
