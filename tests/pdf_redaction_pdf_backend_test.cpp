// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_redaction_pdf_backend.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace nudglet;
using namespace nudglet::diagnostics;
using namespace nudglet::workers;

[[nodiscard]] PdfRedactionPdfBackendProvider provider_for(
    std::vector<PdfiumPageText> pages, std::uint32_t inspected_page_count = 2U,
    std::size_t inspected_input_bytes = 75U) {
    PdfRedactionPdfBackendProvider provider;
    provider.inspect = [inspected_page_count, inspected_input_bytes](const std::filesystem::path&,
                                                                     std::string, std::stop_token) {
        PdfiumDocumentInfo info;
        info.page_count = inspected_page_count;
        info.input_bytes = inspected_input_bytes;
        for (std::uint32_t index = 0U; index < inspected_page_count; ++index) {
            info.pages.push_back({index, 612.0, 792.0});
        }
        return OperationResult<PdfiumDocumentInfo>{std::move(info)};
    };
    provider.extract_page_text = [pages = std::move(pages)](const std::filesystem::path&,
                                                            std::uint32_t page_index, std::string,
                                                            std::stop_token) {
        if (page_index >= pages.size()) {
            return OperationResult<PdfiumPageText>{OperationError{
                OperationErrorCode::not_found, "Fixture page not found."}};
        }
        return OperationResult<PdfiumPageText>{pages[page_index]};
    };
    return provider;
}

[[nodiscard]] PdfiumPageText page(std::uint32_t index, std::string text,
                                  std::uint32_t page_count = 2U, std::size_t input_bytes = 75U,
                                  bool truncated = false) {
    return {index, page_count, text.size(), std::move(text), truncated, input_bytes};
}

[[nodiscard]] std::string make_pdf_with_hidden_text() {
    std::string pdf{"%PDF-1.4\n"};
    std::array<std::size_t, 7U> offsets{};
    auto append_object = [&](std::size_t id, std::string_view body) {
        offsets[id] = pdf.size();
        pdf.append(std::to_string(id)).append(" 0 obj\n").append(body).append("\nendobj\n");
    };
    const std::string contents{"BT 3 Tr (Hidden Backend Secret) Tj ET"};
    const std::string stream = "<< /Length " + std::to_string(contents.size()) + " >>\nstream\n" +
                               contents + "\nendstream";
    append_object(1U, "<< /Type /Catalog /Pages 2 0 R >>");
    append_object(2U, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    append_object(3U, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 72 72] "
                      "/Resources << >> /Contents 4 0 R /Annots [5 0 R] >>");
    append_object(4U, stream);
    append_object(5U, "<< /Type /Annot /Subtype /Text /Contents (Review annotation) >>");
    append_object(6U, "<< /Author (Local metadata) >>");
    const auto xref_offset = pdf.size();
    pdf.append("xref\n0 7\n0000000000 65535 f \n");
    for (std::size_t id = 1U; id < offsets.size(); ++id) {
        std::ostringstream entry;
        entry << std::setw(10) << std::setfill('0') << offsets[id] << " 00000 n \n";
        pdf.append(entry.str());
    }
    pdf.append("trailer\n<< /Size 7 /Root 1 0 R /Info 6 0 R >>\nstartxref\n")
        .append(std::to_string(xref_offset)).append("\n%%EOF\n");
    return pdf;
}

[[nodiscard]] std::string make_pdf(const std::vector<std::string>& objects, std::size_t root_object) {
    std::string pdf{"%PDF-1.4\n"};
    std::vector<std::size_t> offsets(objects.size() + 1U, 0U);
    for (std::size_t index = 0U; index < objects.size(); ++index) {
        offsets[index + 1U] = pdf.size();
        pdf.append(std::to_string(index + 1U)).append(" 0 obj\n")
            .append(objects[index]).append("\nendobj\n");
    }
    const auto xref_offset = pdf.size();
    pdf.append("xref\n0 ").append(std::to_string(objects.size() + 1U))
        .append("\n0000000000 65535 f \n");
    for (std::size_t id = 1U; id <= objects.size(); ++id) {
        std::ostringstream entry;
        entry << std::setw(10) << std::setfill('0') << offsets[id] << " 00000 n \n";
        pdf.append(entry.str());
    }
    pdf.append("trailer\n<< /Size ").append(std::to_string(objects.size() + 1U))
        .append(" /Root ").append(std::to_string(root_object)).append(" 0 R >>\nstartxref\n")
        .append(std::to_string(xref_offset)).append("\n%%EOF\n");
    return pdf;
}

enum class AttachmentFixture { standard, duplicate_keys, malformed_names };

[[nodiscard]] std::string make_pdf_with_attachments(AttachmentFixture fixture = AttachmentFixture::standard) {
    std::vector<std::string> objects{
        "<< /Type /Catalog /Pages 2 0 R /Names << /EmbeddedFiles 5 0 R >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 72 72] /Resources << >> /Annots [8 0 R] >>",
        "<< /Type /EmbeddedFile /Filter /FlateDecode /Length 0 /Params << /Size 4096 >> >>\nstream\n\nendstream",
    };
    switch (fixture) {
    case AttachmentFixture::duplicate_keys:
        objects.push_back("<< /Names [(payload.bin) 6 0 R (payload.bin) 6 0 R] >>");
        break;
    case AttachmentFixture::malformed_names:
        objects.push_back("<< /Names [(only-a-key)] >>");
        break;
    case AttachmentFixture::standard:
        objects.push_back("<< /Names [(payload.bin) 6 0 R] >>");
        break;
    }
    objects.push_back("<< /Type /Filespec /F (payload.bin) /UF (payload.bin) /EF << /F 4 0 R >> >>");
    objects.push_back("<< /Type /EmbeddedFile /Filter [/ASCIIHexDecode /FlateDecode] /Length 0 >>\nstream\n\nendstream");
    objects.push_back("<< /Type /Annot /Subtype /FileAttachment /FS 9 0 R /Contents (note) >>");
    objects.push_back("<< /Type /Filespec /F (notes.txt) /EF << /F 7 0 R >> >>");
    return make_pdf(objects, 1U);
}

struct TemporaryPdf {
    std::filesystem::path path;
    TemporaryPdf() = default;
    explicit TemporaryPdf(std::filesystem::path value) : path(std::move(value)) {}
    TemporaryPdf(const TemporaryPdf&) = delete;
    TemporaryPdf& operator=(const TemporaryPdf&) = delete;
    TemporaryPdf(TemporaryPdf&& other) noexcept : path(std::move(other.path)) { other.path.clear(); }
    TemporaryPdf& operator=(TemporaryPdf&&) = delete;
    ~TemporaryPdf() {
        if (path.empty()) return;
        std::error_code ignored;
        static_cast<void>(std::filesystem::remove(path, ignored));
    }
};

[[nodiscard]] TemporaryPdf write_pdf_fixture(const std::string& bytes) {
    const auto path = std::filesystem::absolute(
        std::filesystem::temp_directory_path() /
        ("nudglet-attachment-fixture-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".pdf")).lexically_normal();
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    REQUIRE(output.good());
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(output.good());
    return TemporaryPdf{path};
}

} // namespace

TEST_CASE("PDF redaction file backend keeps qpdf surfaces incomplete when no source snapshot is available") {
    auto provider = provider_for({page(0U, "Public heading"), page(1U, "Account Secret appears here")});
    const std::filesystem::path input = std::filesystem::absolute("local-redaction-fixture.pdf").lexically_normal();
    const std::vector<PdfRedactionTarget> targets{{"account", "Account Secret"}};

    const auto result = verify_pdf_file_redaction_evidence(input, "doc-local-1", targets, {}, &provider);
    const auto* backend_report = std::get_if<PdfRedactionPdfBackendReport>(&result);
    REQUIRE(backend_report != nullptr);
    CHECK(backend_report->page_count == 2U);
    CHECK(backend_report->source_bytes == 75U);
    CHECK(backend_report->page_count_cross_checked);
    CHECK(backend_report->input_size_cross_checked);
    CHECK(backend_report->verification.status == PdfRedactionVerificationStatus::sensitive_content_found);
    REQUIRE(backend_report->verification.findings.size() == 1U);
    CHECK(backend_report->verification.findings.front().target_id == "account");
    CHECK(backend_report->verification.findings.front().page_number == 2U);
    CHECK(backend_report->verification.scope_notice.find("does not prove") != std::string::npos);
    CHECK(std::none_of(backend_report->verification.findings.begin(), backend_report->verification.findings.end(),
                       [](const auto& finding) { return finding.target_id == "Account Secret"; }));
    CHECK(std::any_of(backend_report->verification.coverage_gaps.begin(),
                      backend_report->verification.coverage_gaps.end(), [](const auto& gap) {
                          return gap.surface == PdfRedactionSurface::hidden_text;
                      }));
    CHECK(std::any_of(backend_report->verification.coverage_gaps.begin(),
                      backend_report->verification.coverage_gaps.end(), [](const auto& gap) {
                          return gap.surface == PdfRedactionSurface::rendered_page_ocr;
                      }));
    CHECK(std::any_of(backend_report->limitations.begin(), backend_report->limitations.end(),
                      [](const std::string& limitation) {
                          return limitation.find("qpdf evidence is unavailable") != std::string::npos;
                      }));
    CHECK(backend_report->verification.attachments.scan_state == PdfAttachmentScanState::partial);
    CHECK(std::any_of(backend_report->verification.coverage_gaps.begin(),
                      backend_report->verification.coverage_gaps.end(), [](const auto& gap) {
                          return gap.surface == PdfRedactionSurface::embedded_attachments &&
                                 gap.reason == PdfRedactionCoverageGapReason::attachment_inventory_incomplete;
                      }));
}

TEST_CASE("PDF redaction file backend keeps page-count and input-size mismatches inconclusive") {
    auto provider = provider_for({page(0U, "ordinary text", 3U, 76U), page(1U, "Account Secret", 2U, 75U)});
    const std::filesystem::path input = std::filesystem::absolute("mismatched-redaction-fixture.pdf").lexically_normal();
    const std::vector<PdfRedactionTarget> targets{{"account", "Account Secret"}};

    const auto result = verify_pdf_file_redaction_evidence(input, "doc-local-2", targets, {}, &provider);
    const auto* backend_report = std::get_if<PdfRedactionPdfBackendReport>(&result);
    REQUIRE(backend_report != nullptr);
    CHECK_FALSE(backend_report->page_count_cross_checked);
    CHECK_FALSE(backend_report->input_size_cross_checked);
    CHECK_FALSE(backend_report->verification.coverage_complete);
    CHECK(backend_report->verification.status == PdfRedactionVerificationStatus::sensitive_content_found);
    CHECK(std::any_of(backend_report->verification.coverage_gaps.begin(),
                      backend_report->verification.coverage_gaps.end(), [](const auto& gap) {
                          return gap.surface == PdfRedactionSurface::extracted_text;
                      }));
}

TEST_CASE("PDF redaction file backend marks truncated page extraction incomplete") {
    auto provider = provider_for({page(0U, "partial sensitive fragment", 2U, 75U, true),
                                  page(1U, "ordinary text")});
    const std::filesystem::path input = std::filesystem::absolute("truncated-redaction-fixture.pdf").lexically_normal();
    const std::vector<PdfRedactionTarget> targets{{"missing", "Not present"}};

    const auto result = verify_pdf_file_redaction_evidence(input, "doc-local-3", targets, {}, &provider);
    const auto* backend_report = std::get_if<PdfRedactionPdfBackendReport>(&result);
    REQUIRE(backend_report != nullptr);
    CHECK_FALSE(backend_report->verification.coverage_complete);
    CHECK(backend_report->verification.status == PdfRedactionVerificationStatus::incomplete_evidence);
    CHECK(std::any_of(backend_report->limitations.begin(), backend_report->limitations.end(),
                      [](const std::string& limitation) {
                          return limitation.find("truncated") != std::string::npos;
                      }));
}

TEST_CASE("PDF redaction backend merges bounded qpdf hidden-text findings with PDFium evidence") {
    const auto pdf = make_pdf_with_hidden_text();
    const auto input = std::filesystem::absolute(
        std::filesystem::temp_directory_path() /
        ("nudglet-redaction-qpdf-integration-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + ".pdf")).lexically_normal();
    struct FixtureCleanup {
        std::filesystem::path path;
        ~FixtureCleanup() { std::error_code ignored; static_cast<void>(std::filesystem::remove(path, ignored)); }
    } cleanup{input};
    {
        std::ofstream output(input, std::ios::binary | std::ios::trunc);
        REQUIRE(output.good());
        output.write(pdf.data(), static_cast<std::streamsize>(pdf.size()));
        REQUIRE(output.good());
    }

    auto provider = provider_for({page(0U, "ordinary extracted text", 1U, pdf.size())}, 1U, pdf.size());
    const auto result = verify_pdf_file_redaction_evidence(
        input, "qpdf-integration", {{"hidden", "Hidden Backend Secret"}}, {}, &provider);
    const auto* backend_report = std::get_if<PdfRedactionPdfBackendReport>(&result);
    REQUIRE(backend_report != nullptr);
    CHECK(backend_report->verification.status == PdfRedactionVerificationStatus::sensitive_content_found);
    CHECK(std::any_of(backend_report->verification.findings.begin(), backend_report->verification.findings.end(),
                      [](const auto& finding) {
                          return finding.target_id == "hidden" &&
                                 finding.surface == PdfRedactionSurface::hidden_text &&
                                 finding.page_number == 1U;
                      }));
}

TEST_CASE("PDF redaction file backend inventories embedded attachments without names or payloads") {
    const auto pdf = make_pdf_with_attachments();
    auto fixture = write_pdf_fixture(pdf);
    auto provider = provider_for({page(0U, "ordinary extracted text", 1U, pdf.size())}, 1U, pdf.size());

    const auto result = verify_pdf_file_redaction_evidence(
        fixture.path, "attachment-inventory", {{"secret", "payload.bin"}}, {}, &provider);
    const auto* backend_report = std::get_if<PdfRedactionPdfBackendReport>(&result);
    REQUIRE(backend_report != nullptr);
    const auto& attachments = backend_report->verification.attachments;
    CHECK(attachments.scan_state == PdfAttachmentScanState::complete);
    CHECK(attachments.attachment_count == 2U);
    REQUIRE(attachments.entries.size() == 2U);
    CHECK(attachments.entries[0U].source == PdfEmbeddedAttachmentSource::name_tree);
    CHECK(attachments.entries[0U].stream_payload_present);
    REQUIRE(attachments.entries[0U].declared_size.has_value());
    CHECK(*attachments.entries[0U].declared_size == 4096U);
    REQUIRE(attachments.entries[0U].filter_names.size() == 1U);
    CHECK(attachments.entries[0U].filter_names.front() == "/FlateDecode");
    CHECK(attachments.entries[1U].source == PdfEmbeddedAttachmentSource::file_attachment_annotation);
    REQUIRE(attachments.entries[1U].filter_names.size() == 2U);
    CHECK(attachments.entries[1U].filter_names[0U] == "/ASCIIHexDecode");
    CHECK(attachments.entries[1U].filter_names[1U] == "/FlateDecode");
    CHECK(attachments.name_matched_pairs == 1U);
    REQUIRE(attachments.entries[0U].matched_target_ids.size() == 1U);
    CHECK(attachments.entries[0U].matched_target_ids.front() == "secret");
    CHECK(attachments.entries[1U].matched_target_ids.empty());
    CHECK(std::any_of(backend_report->verification.coverage_gaps.begin(),
                      backend_report->verification.coverage_gaps.end(), [](const auto& gap) {
                          return gap.surface == PdfRedactionSurface::embedded_attachments &&
                                 gap.reason == PdfRedactionCoverageGapReason::attachment_payload_not_scanned;
                      }));
}

TEST_CASE("PDF redaction file backend keeps duplicate or malformed attachment trees incomplete") {
    for (const auto fixture_kind : {AttachmentFixture::duplicate_keys, AttachmentFixture::malformed_names}) {
        const auto pdf = make_pdf_with_attachments(fixture_kind);
        auto fixture = write_pdf_fixture(pdf);
        auto provider = provider_for({page(0U, "ordinary extracted text", 1U, pdf.size())}, 1U, pdf.size());
        const auto result = verify_pdf_file_redaction_evidence(
            fixture.path, "attachment-malformed", {{"secret", "unrelated-literal"}}, {}, &provider);
        const auto* backend_report = std::get_if<PdfRedactionPdfBackendReport>(&result);
        REQUIRE(backend_report != nullptr);
        const auto& attachments = backend_report->verification.attachments;
        CHECK(attachments.scan_state == PdfAttachmentScanState::partial);
        if (fixture_kind == AttachmentFixture::duplicate_keys) {
            CHECK(attachments.duplicate_name_keys);
        } else {
            CHECK(attachments.malformed_tree);
        }
        CHECK(std::any_of(backend_report->verification.coverage_gaps.begin(),
                          backend_report->verification.coverage_gaps.end(), [](const auto& gap) {
                              return gap.surface == PdfRedactionSurface::embedded_attachments &&
                                     gap.reason == PdfRedactionCoverageGapReason::attachment_inventory_incomplete;
                          }));
    }
}
