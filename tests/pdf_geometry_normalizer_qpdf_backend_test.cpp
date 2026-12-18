// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_geometry_normalizer_qpdf_backend.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>
#include <utility>

namespace {

using namespace nudglet::diagnostics;

struct PdfFixtureOptions {
    std::string catalog{"<< /Type /Catalog /Pages 2 0 R >>"};
    std::string pages{"<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 612 792] >>"};
    std::string page_extra;
    std::string content{"0 0 m 72 72 l S\n"};
    bool add_annotation{};
    bool add_image{};
};

std::vector<std::byte> bytes_from(std::string_view text) {
    std::vector<std::byte> result;
    result.reserve(text.size());
    for (const auto character : text) {
        result.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
    }
    return result;
}

std::vector<std::byte> make_pdf(const PdfFixtureOptions& options = {}) {
    std::string pdf{"%PDF-1.7\n"};
    const std::size_t object_count = 4U + (options.add_annotation ? 1U : 0U) + (options.add_image ? 1U : 0U);
    std::vector<std::size_t> offsets(object_count + 1U);
    const auto append_object = [&](std::size_t id, std::string_view body) {
        offsets[id] = pdf.size();
        pdf.append(std::to_string(id)).append(" 0 obj\n").append(body).append("\nendobj\n");
    };

    append_object(1U, options.catalog);
    append_object(2U, options.pages);
    std::string page{"<< /Type /Page /Parent 2 0 R /Contents 4 0 R "};
    if (options.add_image) page.append("/Resources << /XObject << /Im1 5 0 R >> >> ");
    else page.append("/Resources << >> ");
    if (options.add_annotation) page.append("/Annots [5 0 R] ");
    if (options.add_image && options.add_annotation) {
        page.replace(page.find("/Im1 5 0 R"), std::string("/Im1 5 0 R").size(), "/Im1 6 0 R");
    }
    page.append(options.page_extra).append(" >>");
    append_object(3U, page);
    append_object(4U, std::string("<< /Length ").append(std::to_string(options.content.size()))
                  .append(" >>\nstream\n").append(options.content).append("\nendstream"));
    if (options.add_annotation) {
        append_object(5U, "<< /Type /Annot /Subtype /Text /Rect [0 0 20 20] /Contents (note) >>");
    }
    if (options.add_image) {
        const std::size_t image_id = options.add_annotation ? 6U : 5U;
        offsets[image_id] = pdf.size();
        pdf.append(std::to_string(image_id)).append(" 0 obj\n")
            .append("<< /Type /XObject /Subtype /Image /Width 1 /Height 1 /ColorSpace /DeviceGray ")
            .append("/BitsPerComponent 8 /Length 1 >>\nstream\n");
        pdf.push_back(static_cast<char>(0x7f));
        pdf.append("\nendstream\nendobj\n");
    }

    const auto xref_offset = pdf.size();
    pdf.append("xref\n0 ").append(std::to_string(object_count + 1U)).append("\n0000000000 65535 f \n");
    for (std::size_t id = 1U; id < offsets.size(); ++id) {
        std::ostringstream entry;
        entry << std::setw(10) << std::setfill('0') << offsets[id] << " 00000 n \n";
        pdf.append(entry.str());
    }
    pdf.append("trailer\n<< /Size ").append(std::to_string(object_count + 1U))
        .append(" /Root 1 0 R >>\nstartxref\n").append(std::to_string(xref_offset)).append("\n%%EOF\n");
    return bytes_from(pdf);
}

struct ScopedTempDirectory {
    std::filesystem::path path;
    ~ScopedTempDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

ScopedTempDirectory make_temp_directory() {
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    auto path = std::filesystem::temp_directory_path() /
        ("nudglet-pdf-geometry-" + std::to_string(suffix));
    std::filesystem::create_directory(path);
    return {std::move(path)};
}

bool is_error(const auto& result, nudglet::OperationErrorCode code) {
    const auto* error = std::get_if<nudglet::OperationError>(&result);
    return error != nullptr && error->code == code;
}

} // namespace

TEST_CASE("qpdf inspection resolves page-tree boxes and reports real local geometry") {
    PdfFixtureOptions fixture;
    fixture.pages = "<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [10 20 110 220] "
                    "/CropBox [15 25 105 215] /Rotate 90 >>";
    fixture.page_extra = "/UserUnit 2";
    const auto result = inspect_pdf_geometry_pdf(make_pdf(fixture));

    REQUIRE(std::holds_alternative<PdfGeometryQpdfInspection>(result));
    const auto& inspection = std::get<PdfGeometryQpdfInspection>(result);
    REQUIRE(inspection.qpdf_warnings_free);
    REQUIRE(inspection.object_count >= 4U);
    REQUIRE(inspection.document_facts.source_sha256.size() == 64U);
    REQUIRE(inspection.document_facts.pages.size() == 1U);
    const auto& page = inspection.document_facts.pages.front();
    CHECK(page.page_number == 1U);
    CHECK(page.media_box.left == 10.0);
    CHECK(page.media_box.bottom == 20.0);
    REQUIRE(page.crop_box.has_value());
    CHECK(page.crop_box->left == 15.0);
    CHECK(page.crop_box->bottom == 25.0);
    REQUIRE(page.bleed_box.has_value());
    CHECK(page.bleed_box->left == 15.0);
    REQUIRE(page.trim_box.has_value());
    CHECK(page.trim_box->right == 105.0);
    REQUIRE(page.art_box.has_value());
    CHECK(page.art_box->top == 215.0);
    CHECK(page.rotation_degrees == 90);
    CHECK(page.user_unit == 2.0);
}

TEST_CASE("qpdf geometry writer preserves vector and image streams while normalizing rotation and user unit") {
    PdfFixtureOptions fixture;
    fixture.pages = "<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [10 20 110 220] "
                    "/CropBox [10 20 110 220] /Rotate 90 >>";
    fixture.page_extra = "/UserUnit 2";
    fixture.content = "q 72 0 0 72 0 0 cm /Im1 Do Q\n";
    fixture.add_image = true;
    const auto result = normalize_pdf_geometry_pdf(make_pdf(fixture));

    REQUIRE(std::holds_alternative<PdfGeometryQpdfNormalizationResult>(result));
    const auto& normalized = std::get<PdfGeometryQpdfNormalizationResult>(result);
    CHECK_FALSE(normalized.output_pdf_bytes.empty());
    CHECK(normalized.output_sha256.size() == 64U);
    CHECK(normalized.verification.writer_evidence_complete);
    CHECK(normalized.verification.output_geometry_verified);
    CHECK(normalized.verification.vector_content_preservation_confirmed);
    CHECK(normalized.verification.embedded_image_samples_preservation_confirmed);
    CHECK(normalized.verification.normalized_output_verified);
    CHECK(normalized.verification.pdf_change_confirmed);

    const auto reopened = inspect_pdf_geometry_pdf(normalized.output_pdf_bytes);
    REQUIRE(std::holds_alternative<PdfGeometryQpdfInspection>(reopened));
    const auto& output_page = std::get<PdfGeometryQpdfInspection>(reopened).document_facts.pages.front();
    CHECK(output_page.rotation_degrees == 0);
    CHECK(output_page.user_unit == 1.0);
    CHECK(output_page.media_box.left == 0.0);
    CHECK(output_page.media_box.bottom == 0.0);
    CHECK(output_page.media_box.right == 400.0);
    CHECK(output_page.media_box.top == 200.0);
}

TEST_CASE("qpdf geometry writer refuses page-relative structures it cannot safely update") {
    PdfFixtureOptions annotated;
    annotated.add_annotation = true;
    CHECK(is_error(normalize_pdf_geometry_pdf(make_pdf(annotated)), nudglet::OperationErrorCode::unsupported));

    PdfFixtureOptions named_destination;
    named_destination.catalog = "<< /Type /Catalog /Pages 2 0 R /OpenAction [3 0 R /XYZ 0 0 null] >>";
    CHECK(is_error(inspect_pdf_geometry_pdf(make_pdf(named_destination)), nudglet::OperationErrorCode::unsupported));
}

TEST_CASE("qpdf geometry file workflow never overwrites the source and stops before publishing when cancelled") {
    auto directory = make_temp_directory();
    const auto source_path = directory.path / "source.pdf";
    const auto source = make_pdf();
    {
        std::ofstream file(source_path, std::ios::binary);
        REQUIRE(file.good());
        file.write(reinterpret_cast<const char*>(source.data()), static_cast<std::streamsize>(source.size()));
        REQUIRE(file.good());
    }
    const auto original = source;

    // The destination is the source itself: publication is refused and the source stays intact.
    const auto same_path = normalize_pdf_geometry_file(source_path, source_path);
    CHECK(is_error(same_path, nudglet::OperationErrorCode::io_error));

    const auto rerun = inspect_pdf_geometry_file(source_path);
    REQUIRE(std::holds_alternative<PdfGeometryQpdfInspection>(rerun));
    std::ifstream preserved(source_path, std::ios::binary);
    const std::string preserved_text{std::istreambuf_iterator<char>(preserved),
                                     std::istreambuf_iterator<char>()};
    REQUIRE(preserved_text.size() == original.size());
    bool unchanged = true;
    for (std::size_t index = 0U; index < original.size(); ++index) {
        if (original[index] != static_cast<std::byte>(static_cast<unsigned char>(preserved_text[index]))) {
            unchanged = false;
            break;
        }
    }
    CHECK(unchanged);

    // A pre-cancelled request returns cancelled and creates no destination.
    const auto output_path = directory.path / "must-not-exist.pdf";
    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = normalize_pdf_geometry_file(source_path, output_path, {}, {},
                                                       cancellation.get_token());
    CHECK(is_error(cancelled, nudglet::OperationErrorCode::cancelled));
    CHECK_FALSE(std::filesystem::exists(output_path));
}

TEST_CASE("qpdf geometry inspection rejects oversized and pre-cancelled input") {
    const auto source = make_pdf();
    PdfGeometryQpdfBackendOptions bounded;
    bounded.maximum_input_bytes = source.size() - 1U;
    CHECK(is_error(inspect_pdf_geometry_pdf(source, bounded), nudglet::OperationErrorCode::invalid_input));

    std::stop_source stop;
    stop.request_stop();
    CHECK(is_error(normalize_pdf_geometry_pdf(source, {}, {}, stop.get_token()), nudglet::OperationErrorCode::cancelled));
}

TEST_CASE("qpdf geometry file workflow atomically saves a verified new copy without overwriting") {
    auto directory = make_temp_directory();
    const auto source_path = directory.path / "source.pdf";
    const auto output_path = directory.path / "normalized.pdf";
    const auto source = make_pdf();
    {
        std::ofstream file(source_path, std::ios::binary);
        REQUIRE(file.good());
        file.write(reinterpret_cast<const char*>(source.data()), static_cast<std::streamsize>(source.size()));
        REQUIRE(file.good());
    }

    const auto inspected = inspect_pdf_geometry_file(source_path);
    REQUIRE(std::holds_alternative<PdfGeometryQpdfInspection>(inspected));
    CHECK(std::get<PdfGeometryQpdfInspection>(inspected).document_facts.pages.size() == 1U);

    const auto saved = normalize_pdf_geometry_file(source_path, output_path);
    REQUIRE(std::holds_alternative<PdfGeometryQpdfSavedCopy>(saved));
    const auto& evidence = std::get<PdfGeometryQpdfSavedCopy>(saved);
    CHECK(evidence.exact_readback_verified);
    CHECK(evidence.exact_output_bytes > source.size());
    CHECK(evidence.output_sha256.size() == 64U);
    CHECK(std::filesystem::is_regular_file(output_path));

    const std::string existing{"preserve me"};
    {
        std::ofstream file(output_path, std::ios::binary | std::ios::trunc);
        file.write(existing.data(), static_cast<std::streamsize>(existing.size()));
    }
    CHECK(is_error(normalize_pdf_geometry_file(source_path, output_path), nudglet::OperationErrorCode::io_error));
    std::ifstream preserved_file(output_path, std::ios::binary);
    const std::string preserved((std::istreambuf_iterator<char>(preserved_file)),
                                std::istreambuf_iterator<char>());
    CHECK(preserved == existing);
}

