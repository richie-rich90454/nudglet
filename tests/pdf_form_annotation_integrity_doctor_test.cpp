// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_form_annotation_integrity_doctor.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstddef>
#include <iomanip>
#include <span>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationResult;
using nudglet::diagnostics::PdfFormDoctorFindingKind;
using nudglet::diagnostics::PdfFormDoctorOptions;
using nudglet::diagnostics::PdfFormDoctorReport;
using nudglet::diagnostics::PdfFormFieldValueStatus;
using nudglet::diagnostics::inspect_pdf_forms_and_annotations;

PdfFormDoctorReport report_of(const OperationResult<PdfFormDoctorReport>& result) {
    REQUIRE(std::holds_alternative<PdfFormDoctorReport>(result));
    return std::get<PdfFormDoctorReport>(result);
}

OperationError error_of(const OperationResult<PdfFormDoctorReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::string sample_pdf(std::string_view acroform =
                           "<< /Fields [4 0 R 5 0 R] /NeedAppearances true >>",
                       std::string_view annotation_array = "[6 0 R 7 0 R]") {
    std::string pdf = "%PDF-1.7\n";
    std::vector<std::size_t> offsets(8U, 0U);
    const auto append_object = [&pdf, &offsets](std::size_t number, std::string_view body) {
        offsets[number] = pdf.size();
        pdf += std::to_string(number) + " 0 obj\n";
        pdf += body;
        pdf += "\nendobj\n";
    };
    append_object(1U, "<< /Type /Catalog /Pages 2 0 R /AcroForm " + std::string(acroform) + " >>");
    append_object(2U, "<< /Type /Pages /Kids [3 0 R] /Count 1 >>");
    append_object(3U, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] /Annots " +
                            std::string(annotation_array) + " >>");
    append_object(4U, "<< /FT /Tx /T (Sensitive Field Name) /Ff 2 /Kids [6 0 R] >>");
    append_object(5U, "<< /FT /Tx /T (Sensitive Field Name) /V (private form value) >>");
    append_object(6U, "<< /Type /Annot /Subtype /Widget /Parent 4 0 R /Rect [0 0 30 10] /F 2 "
                       "/A << /S /JavaScript /JS (private action text) >> >>");
    append_object(7U, "<< /Type /Annot /Subtype /Link /Rect [30 0 80 10] /F 0 "
                       "/Dest [4 0 R /Fit] >>");

    const auto xref_offset = pdf.size();
    std::ostringstream xref;
    xref << "xref\n0 8\n0000000000 65535 f \n";
    for (std::size_t number = 1U; number < offsets.size(); ++number) {
        xref << std::setw(10) << std::setfill('0') << offsets[number] << " 00000 n \n";
    }
    pdf += xref.str();
    pdf += "trailer\n<< /Size 8 /Root 1 0 R >>\nstartxref\n";
    pdf += std::to_string(xref_offset) + "\n%%EOF\n";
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

bool has_kind(const PdfFormDoctorReport& report, PdfFormDoctorFindingKind kind) {
    return std::any_of(report.findings.begin(), report.findings.end(),
                       [kind](const auto& finding) { return finding.kind == kind; });
}

} // namespace

TEST_CASE("PDF form and annotation doctor inspects duplicate fields, missing values, widget appearances, and hidden annotations") {
    auto pdf = bytes_of(sample_pdf());
    const auto original = pdf;
    const auto report = report_of(inspect_pdf_forms_and_annotations(std::span<const std::byte>(pdf)));

    CHECK(pdf == original);
    CHECK(report.parsing_completed);
    CHECK(report.page_tree_complete);
    CHECK(report.form_tree_complete);
    CHECK(report.annotation_traversal_complete);
    CHECK(report.acroform_present);
    CHECK(report.need_appearances_enabled);
    CHECK(report.page_count == 1U);
    CHECK(report.field_count == 2U);
    CHECK(report.terminal_field_count == 2U);
    CHECK(report.duplicate_field_name_groups == 1U);
    CHECK(report.fields.size() == 2U);
    CHECK(report.fields[0].value_status == PdfFormFieldValueStatus::missing);
    CHECK(report.fields[0].required);
    CHECK(report.fields[0].widget_count == 1U);
    CHECK(report.fields[0].duplicate_name_group == report.fields[1].duplicate_name_group);
    CHECK(report.annotation_count == 2U);
    CHECK(report.widget_annotation_count == 1U);
    CHECK(report.hidden_annotation_count == 1U);
    CHECK(has_kind(report, PdfFormDoctorFindingKind::duplicate_field_name));
    CHECK(has_kind(report, PdfFormDoctorFindingKind::missing_field_value));
    CHECK(has_kind(report, PdfFormDoctorFindingKind::appearance_missing));
    CHECK(has_kind(report, PdfFormDoctorFindingKind::need_appearances_enabled));
    CHECK(has_kind(report, PdfFormDoctorFindingKind::hidden_annotation));
    CHECK(has_kind(report, PdfFormDoctorFindingKind::embedded_action));
    CHECK(has_kind(report, PdfFormDoctorFindingKind::link_destination_invalid));
    CHECK_FALSE(report.appearance_stream_semantics_validated);
    CHECK_FALSE(report.appearance_freshness_validated);
    CHECK_FALSE(report.action_execution_or_external_targets_checked);
}

TEST_CASE("PDF form and annotation doctor marks XFA and unsupported name-tree destinations as unknown") {
    const std::string acroform = "<< /Fields [4 0 R 5 0 R] /XFA (opaque XFA payload) >>";
    auto pdf = bytes_of(sample_pdf(acroform, "[6 0 R 7 0 R]"));
    auto report = report_of(inspect_pdf_forms_and_annotations(std::span<const std::byte>(pdf)));
    CHECK(report.xfa_present);
    CHECK_FALSE(report.form_tree_complete);
    CHECK(has_kind(report, PdfFormDoctorFindingKind::xfa_form_unsupported));

    auto named_link_pdf = sample_pdf("<< /Fields [] >>", "[7 0 R]");
    const auto destination_start = named_link_pdf.find("/Dest [4 0 R /Fit]");
    REQUIRE(destination_start != std::string::npos);
    named_link_pdf.replace(destination_start, std::string("/Dest [4 0 R /Fit]").size(), "/Dest (destination-name)");
    pdf = bytes_of(named_link_pdf);
    report = report_of(inspect_pdf_forms_and_annotations(std::span<const std::byte>(pdf)));
    CHECK(has_kind(report, PdfFormDoctorFindingKind::link_destination_unresolved));
    CHECK_FALSE(report.action_execution_or_external_targets_checked);
}

TEST_CASE("PDF form and annotation doctor bounds traversal and honors cancellation") {
    auto pdf = bytes_of(sample_pdf());
    PdfFormDoctorOptions options;
    options.maximum_input_bytes = 1U;
    auto result = inspect_pdf_forms_and_annotations(std::span<const std::byte>(pdf), options);
    CHECK(std::holds_alternative<OperationError>(result));
    CHECK(error_of(result).code == nudglet::OperationErrorCode::invalid_input);

    std::stop_source stop_source;
    stop_source.request_stop();
    options = {};
    result = inspect_pdf_forms_and_annotations(std::span<const std::byte>(pdf), options, stop_source.get_token());
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(error_of(result).code == nudglet::OperationErrorCode::cancelled);
}

TEST_CASE("PDF form and annotation doctor reports incomplete field coverage when lowered traversal limits are reached") {
    auto pdf = bytes_of(sample_pdf());
    PdfFormDoctorOptions options;
    options.maximum_tree_nodes = 1U;
    const auto report = report_of(inspect_pdf_forms_and_annotations(std::span<const std::byte>(pdf), options));

    CHECK_FALSE(report.form_tree_complete);
    CHECK(report.field_records_truncated);
    CHECK(has_kind(report, PdfFormDoctorFindingKind::field_tree_incomplete) ||
          has_kind(report, PdfFormDoctorFindingKind::traversal_limit));
}

TEST_CASE("PDF form and annotation doctor treats unsupported field types as unknown values") {
    auto pdf_text = sample_pdf();
    const auto type_position = pdf_text.find("/FT /Tx /T (Sensitive Field Name) /V");
    REQUIRE(type_position != std::string::npos);
    pdf_text.replace(type_position, std::string("/FT /Tx /T (Sensitive Field Name) /V").size(),
                     "/FT /Bogus /T (Sensitive Field Name) /V");
    const auto pdf = bytes_of(pdf_text);
    const auto report = report_of(inspect_pdf_forms_and_annotations(std::span<const std::byte>(pdf)));

    REQUIRE(report.fields.size() == 2U);
    CHECK(report.fields[1].field_type == "unknown");
    CHECK(report.fields[1].value_status == PdfFormFieldValueStatus::unknown);
    CHECK_FALSE(report.form_tree_complete);
}

TEST_CASE("PDF form and annotation doctor does not disclose field values, names, or action payloads") {
    auto pdf = bytes_of(sample_pdf());
    const auto report = report_of(inspect_pdf_forms_and_annotations(std::span<const std::byte>(pdf)));
    for (const auto& finding : report.findings) {
        CHECK(finding.message.find("Sensitive Field Name") == std::string::npos);
        CHECK(finding.message.find("private form value") == std::string::npos);
        CHECK(finding.message.find("private action text") == std::string::npos);
    }
    for (const auto& field : report.fields) {
        CHECK(field.field_type == "Tx");
        CHECK(field.duplicate_name_group.empty() || field.duplicate_name_group.starts_with("duplicate-"));
    }
}
