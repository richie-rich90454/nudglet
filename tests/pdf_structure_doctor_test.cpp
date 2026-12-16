// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_structure_doctor.h"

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
using nudglet::diagnostics::PdfStructureDoctorOptions;
using nudglet::diagnostics::PdfStructureDoctorReport;
using nudglet::diagnostics::PdfStructureFindingKind;
using nudglet::diagnostics::PdfStructureRepairStatus;
using nudglet::diagnostics::inspect_pdf_structure;

PdfStructureDoctorReport report_of(const OperationResult<PdfStructureDoctorReport>& result) {
    REQUIRE(std::holds_alternative<PdfStructureDoctorReport>(result));
    return std::get<PdfStructureDoctorReport>(result);
}

OperationError error_of(const OperationResult<PdfStructureDoctorReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::string minimal_pdf(std::string_view version = "1.4", bool stream_with_bad_length = false,
                        bool include_root = true) {
    std::string pdf = "%PDF-" + std::string(version) + "\n";
    std::vector<std::size_t> offsets(5U, 0U);
    const auto append_object = [&pdf, &offsets](std::size_t number, std::string_view body) {
        offsets[number] = pdf.size();
        pdf += std::to_string(number) + " 0 obj\n";
        pdf += body;
        pdf += "\nendobj\n";
    };

    append_object(1U, "<< /Type /Catalog /Pages 2 0 R >>");
    append_object(2U, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    if (stream_with_bad_length) {
        append_object(3U, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Resources << >> /Contents 4 0 R >>");
        append_object(4U, "<< /Length /notAnInteger >>\nstream\nBT ET\nendstream");
    } else {
        append_object(3U, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] /Resources << >> >>");
    }

    const std::size_t object_count = stream_with_bad_length ? 5U : 4U;
    const auto xref_offset = pdf.size();
    std::ostringstream xref;
    xref << "xref\n0 " << object_count << "\n0000000000 65535 f \n";
    for (std::size_t number = 1U; number < object_count; ++number) {
        xref << std::setw(10) << std::setfill('0') << offsets[number] << " 00000 n \n";
    }
    pdf += xref.str();
    pdf += "trailer\n<< /Size " + std::to_string(object_count);
    if (include_root) {
        pdf += " /Root 1 0 R";
    }
    pdf += " >>\nstartxref\n" + std::to_string(xref_offset) + "\n%%EOF\n";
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

bool has_kind(const PdfStructureDoctorReport& report, PdfStructureFindingKind kind) {
    return std::any_of(report.findings.begin(), report.findings.end(),
                       [kind](const auto& finding) { return finding.kind == kind; });
}

TEST_CASE("PDF structure doctor inspects qpdf objects and reports a clean PDF without rewriting it") {
    const auto pdf = bytes_of(minimal_pdf());
    const auto report = report_of(inspect_pdf_structure(std::span<const std::byte>(pdf)));

    CHECK(report.parsing_completed);
    CHECK(report.pdf_version == "1.4");
    CHECK(report.indexed_object_count == 3U);
    CHECK(report.enumerated_object_count == 3U);
    CHECK(report.trailer_checked);
    CHECK(report.references_checked);
    CHECK(report.object_streams_checked);
    CHECK(report.stream_length_fields_checked);
    CHECK(report.qpdf_structure_checks_complete);
    CHECK(report.findings.empty());
    CHECK(report.repair_candidate_pdf.empty());
    CHECK(report.repair_status == PdfStructureRepairStatus::not_requested);
}

TEST_CASE("PDF structure doctor returns only a bounded qpdf rewrite for a recoverable broken xref") {
    auto damaged_text = minimal_pdf();
    const auto startxref = damaged_text.rfind("startxref\n");
    REQUIRE(startxref != std::string::npos);
    const auto digits = startxref + std::string_view("startxref\n").size();
    const auto end_digits = damaged_text.find('\n', digits);
    REQUIRE(end_digits != std::string::npos);
    damaged_text.replace(digits, end_digits - digits, "1");
    auto damaged = bytes_of(damaged_text);
    const auto original = damaged;

    PdfStructureDoctorOptions options;
    options.prepare_repair_candidate = true;
    const auto report = report_of(inspect_pdf_structure(std::span<const std::byte>(damaged), options));

    CHECK(damaged == original);
    CHECK(report.parsing_completed);
    CHECK(has_kind(report, PdfStructureFindingKind::broken_xref));
    CHECK(report.repair_status == PdfStructureRepairStatus::candidate_ready);
    CHECK_FALSE(report.repair_candidate_pdf.empty());
    CHECK(report.repair_candidate_pdf.size() <= options.maximum_output_bytes);
}

TEST_CASE("PDF structure doctor withholds repair for a broken trailer or unsupported version") {
    SECTION("a trailer without a catalog root is unsupported") {
        const auto pdf = bytes_of(minimal_pdf("1.4", false, false));
        PdfStructureDoctorOptions options;
        options.prepare_repair_candidate = true;
        const auto report = report_of(inspect_pdf_structure(std::span<const std::byte>(pdf), options));

        CHECK(has_kind(report, PdfStructureFindingKind::broken_trailer));
        CHECK(report.repair_status == PdfStructureRepairStatus::unsupported);
        CHECK(report.repair_candidate_pdf.empty());
    }
    SECTION("a future version is reported and never rewritten") {
        const auto pdf = bytes_of(minimal_pdf("9.9"));
        PdfStructureDoctorOptions options;
        options.prepare_repair_candidate = true;
        const auto report = report_of(inspect_pdf_structure(std::span<const std::byte>(pdf), options));

        CHECK(report.unsupported_pdf_version);
        CHECK(has_kind(report, PdfStructureFindingKind::unsupported_version));
        CHECK(report.repair_status == PdfStructureRepairStatus::unsupported);
        CHECK(report.repair_candidate_pdf.empty());
    }
    SECTION("a dangling catalog page-tree reference is reported without repair") {
        auto malformed_text = minimal_pdf();
        const auto page_tree_reference = malformed_text.find("/Pages 2 0 R");
        REQUIRE(page_tree_reference != std::string::npos);
        malformed_text.replace(page_tree_reference, std::string_view("/Pages 2 0 R").size(), "/Pages 99 0 R");
        const auto pdf = bytes_of(malformed_text);
        PdfStructureDoctorOptions options;
        options.prepare_repair_candidate = true;
        const auto report = report_of(inspect_pdf_structure(std::span<const std::byte>(pdf), options));

        CHECK(has_kind(report, PdfStructureFindingKind::invalid_object_reference));
        CHECK(report.repair_status == PdfStructureRepairStatus::unsupported);
        CHECK(report.repair_candidate_pdf.empty());
    }
}

TEST_CASE("PDF structure doctor checks stream length fields and rejects malformed values") {
    const auto pdf = bytes_of(minimal_pdf("1.4", true));
    const auto report = report_of(inspect_pdf_structure(std::span<const std::byte>(pdf)));

    CHECK(report.parsing_completed);
    CHECK(report.stream_length_fields_checked);
    CHECK(report.stream_object_count == 1U);
    CHECK(has_kind(report, PdfStructureFindingKind::invalid_stream_length));
}

TEST_CASE("PDF structure doctor bounds input, repair output, and cancellation") {
    const auto valid_pdf = bytes_of(minimal_pdf());

    SECTION("oversized input is rejected before qpdf parsing") {
        PdfStructureDoctorOptions options;
        options.maximum_input_bytes = valid_pdf.size() - 1U;
        const auto error = error_of(inspect_pdf_structure(std::span<const std::byte>(valid_pdf), options));
        CHECK(error.code == OperationErrorCode::invalid_input);
    }
    SECTION("repair output stops at the configured pipeline bound") {
        auto damaged_text = minimal_pdf();
        const auto startxref = damaged_text.rfind("startxref\n");
        const auto digits = startxref + std::string_view("startxref\n").size();
        const auto end_digits = damaged_text.find('\n', digits);
        damaged_text.replace(digits, end_digits - digits, "1");
        const auto damaged = bytes_of(damaged_text);
        PdfStructureDoctorOptions options;
        options.prepare_repair_candidate = true;
        options.maximum_output_bytes = 32U;
        const auto report = report_of(inspect_pdf_structure(std::span<const std::byte>(damaged), options));

        CHECK(report.repair_status == PdfStructureRepairStatus::candidate_output_limit_exceeded);
        CHECK(report.repair_candidate_pdf.empty());
    }
    SECTION("pre-cancelled work exits without parsing") {
        std::stop_source cancellation;
        cancellation.request_stop();
        const auto error = error_of(inspect_pdf_structure(std::span<const std::byte>(valid_pdf), {},
                                                          cancellation.get_token()));
        CHECK(error.code == OperationErrorCode::cancelled);
    }
}

} // namespace
