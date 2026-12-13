// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/submission_package_validator.h"
#include "nudglet/diagnostics/submission_package_validator_qpdf_backend.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <iomanip>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::SubmissionDocumentFacts;
using nudglet::diagnostics::SubmissionFindingKind;
using nudglet::diagnostics::SubmissionFileRequirement;
using nudglet::diagnostics::SubmissionPackageOptions;
using nudglet::diagnostics::SubmissionPackageReport;
using nudglet::diagnostics::SubmissionPageSize;
using nudglet::diagnostics::validate_submission_package;
using nudglet::diagnostics::inspect_submission_pdf_with_qpdf;

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic_uint64_t sequence{};
        const auto base = std::filesystem::temp_directory_path();
        for (std::size_t attempt = 0U; attempt < 100U; ++attempt) {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = base / ("nudglet-submission-validator-" + std::to_string(stamp) + "-" +
                            std::to_string(sequence.fetch_add(1U)));
            std::error_code error;
            if (std::filesystem::create_directories(path_, error)) return;
        }
        throw std::filesystem::filesystem_error("Could not create a temporary package directory", path_,
                                                std::make_error_code(std::errc::file_exists));
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    [[nodiscard]] std::filesystem::path write(std::string_view relative, std::string_view contents) const {
        const auto file = path_ / std::filesystem::u8path(std::string(relative));
        std::filesystem::create_directories(file.parent_path());
        std::ofstream output(file, std::ios::binary);
        if (!output) {
            throw std::filesystem::filesystem_error("Could not write a temporary package file", file,
                                                    std::make_error_code(std::errc::io_error));
        }
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        if (!output) {
            throw std::filesystem::filesystem_error("Could not finish a temporary package file", file,
                                                    std::make_error_code(std::errc::io_error));
        }
        return file;
    }

    [[nodiscard]] std::string read(const std::filesystem::path& file) const {
        std::ifstream input(file, std::ios::binary);
        if (!input) {
            throw std::filesystem::filesystem_error("Could not read a temporary package file", file,
                                                    std::make_error_code(std::errc::io_error));
        }
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }

private:
    std::filesystem::path path_;
};

SubmissionPackageReport report_of(const OperationResult<SubmissionPackageReport>& result) {
    REQUIRE(std::holds_alternative<SubmissionPackageReport>(result));
    return std::get<SubmissionPackageReport>(result);
}

OperationError error_of(const OperationResult<SubmissionPackageReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

bool has_kind(const SubmissionPackageReport& report, SubmissionFindingKind kind) {
    return std::any_of(report.findings.begin(), report.findings.end(),
                       [kind](const auto& finding) { return finding.kind == kind; });
}

std::string make_single_page_pdf() {
    const std::vector<std::string> objects{
        "<< /Type /Catalog /Pages 2 0 R >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] >>"};
    std::ostringstream pdf;
    pdf << "%PDF-1.7\n";
    std::vector<std::size_t> offsets(objects.size() + 1U);
    for (std::size_t index = 0U; index < objects.size(); ++index) {
        offsets[index + 1U] = static_cast<std::size_t>(pdf.tellp());
        pdf << index + 1U << " 0 obj\n" << objects[index] << "\nendobj\n";
    }
    const auto xref_offset = static_cast<std::size_t>(pdf.tellp());
    pdf << "xref\n0 " << objects.size() + 1U << "\n0000000000 65535 f \n";
    for (std::size_t index = 1U; index < offsets.size(); ++index) {
        pdf << std::setw(10) << std::setfill('0') << offsets[index] << " 00000 n \n";
    }
    pdf << "trailer\n<< /Size " << objects.size() + 1U << " /Root 1 0 R >>\nstartxref\n"
        << xref_offset << "\n%%EOF\n";
    return pdf.str();
}

std::string make_pdf_with_submission_evidence(std::string attachment_contents = make_single_page_pdf()) {
    const std::vector<std::string> objects{
        "<< /Type /Catalog /Pages 2 0 R /Names << /EmbeddedFiles 6 0 R >> "
        "/AcroForm << /Fields [4 0 R] >> /AF [7 0 R] >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595.28 841.89] >>",
        "<< /FT /Sig /T (Author) /V 5 0 R >>",
        "<< /Type /Sig /Filter /Adobe.PPKLite /SubFilter /adbe.pkcs7.detached "
        "/ByteRange [0 0 0 0] /Contents <00> >>",
        "<< /Names [(appendix.pdf) 7 0 R] >>",
        "<< /Type /Filespec /F (appendix.pdf) /UF (appendix.pdf) /EF << /F 8 0 R >> >>",
        "<< /Type /EmbeddedFile /Length " + std::to_string(attachment_contents.size()) +
            " >> stream\n" + attachment_contents + "\nendstream"};
    std::ostringstream pdf;
    pdf << "%PDF-1.7\n";
    std::vector<std::size_t> offsets(objects.size() + 1U);
    for (std::size_t index = 0U; index < objects.size(); ++index) {
        offsets[index + 1U] = static_cast<std::size_t>(pdf.tellp());
        pdf << index + 1U << " 0 obj\n" << objects[index] << "\nendobj\n";
    }
    const auto xref_offset = static_cast<std::size_t>(pdf.tellp());
    pdf << "xref\n0 " << objects.size() + 1U << "\n0000000000 65535 f \n";
    for (std::size_t index = 1U; index < offsets.size(); ++index) {
        pdf << std::setw(10) << std::setfill('0') << offsets[index] << " 00000 n \n";
    }
    pdf << "trailer\n<< /Size " << objects.size() + 1U << " /Root 1 0 R >>\nstartxref\n"
        << xref_offset << "\n%%EOF\n";
    return pdf.str();
}

TEST_CASE("Submission Package Validator checks required paths and reports unlisted files") {
    TemporaryDirectory temporary;
    temporary.write("Abstract.txt", "approved text");
    const auto extra = temporary.write("notes.txt", "extra material");

    SubmissionPackageOptions options;
    options.requirements.push_back(SubmissionFileRequirement{.relative_path = "Abstract.txt"});
    options.report_unlisted_files = true;
    const auto report = report_of(validate_submission_package(temporary.path(), options));

    CHECK(report.ready);
    CHECK(report.files_scanned == 2U);
    CHECK(report.entries_scanned == 2U);
    CHECK(has_kind(report, SubmissionFindingKind::unexpected_file));
    CHECK(temporary.read(temporary.path() / "Abstract.txt") == "approved text");
    CHECK(temporary.read(extra) == "extra material");
}

TEST_CASE("Submission Package Validator reports spelling, size, and content-type differences") {
    TemporaryDirectory temporary;
    temporary.write("abstract.pdf", "plain text payload");

    SubmissionPackageOptions options;
    SubmissionFileRequirement requirement;
    requirement.relative_path = "Abstract.pdf";
    requirement.maximum_size_bytes = 2U;
    requirement.expected_extensions = {".pdf"};
    requirement.expected_format_name = "PDF document";
    requirement.declared_mime_type = "application/pdf";
    options.requirements.push_back(std::move(requirement));
    const auto report = report_of(validate_submission_package(temporary.path(), options));

    CHECK_FALSE(report.ready);
    CHECK(has_kind(report, SubmissionFindingKind::incorrect_name));
    CHECK(has_kind(report, SubmissionFindingKind::file_too_large));
    CHECK((has_kind(report, SubmissionFindingKind::format_mismatch) ||
           has_kind(report, SubmissionFindingKind::format_check_unavailable)));
    CHECK((has_kind(report, SubmissionFindingKind::mime_mismatch) ||
           has_kind(report, SubmissionFindingKind::format_check_unavailable)));
}

TEST_CASE("Submission Package Validator passes document requirements to the configured inspector") {
    TemporaryDirectory temporary;
    const auto document = temporary.write("paper.pdf", "opaque PDF fixture bytes");
    const auto expected_file_size = std::filesystem::file_size(document);
    SubmissionPackageOptions options;
    SubmissionFileRequirement requirement;
    requirement.relative_path = "paper.pdf";
    requirement.require_unencrypted = true;
    requirement.required_page_size = SubmissionPageSize{612.0, 792.0};
    requirement.minimum_signatures = 2U;
    requirement.required_attachment_names = {"appendix.pdf"};
    options.requirements.push_back(requirement);

    bool inspector_called = false;
    options.document_inspector = [&](const std::filesystem::path& path,
                                    const nudglet::diagnostics::SubmissionDocumentInspectionLimits& limits,
                                    std::stop_token) -> OperationResult<SubmissionDocumentFacts> {
        inspector_called = true;
        CHECK(path.filename() == document.filename());
        CHECK(limits.maximum_file_bytes == expected_file_size);
        SubmissionDocumentFacts facts;
        facts.encrypted = true;
        facts.page_sizes_available = true;
        facts.page_sizes.push_back(SubmissionPageSize{595.0, 842.0});
        facts.signature_count = 1U;
        facts.attachment_names_available = true;
        SubmissionDocumentFacts::AttachmentContent attachment_content;
        attachment_content.name = "appendix.pdf";
        attachment_content.decoded_size_bytes = 12U;
        attachment_content.content_available = true;
        attachment_content.pdf_structure_valid = true;
        attachment_content.encrypted = false;
        attachment_content.page_count = 1U;
        facts.attachment_content.push_back(std::move(attachment_content));
        return facts;
    };

    const auto report = report_of(validate_submission_package(temporary.path(), options));
    CHECK(inspector_called);
    CHECK_FALSE(report.ready);
    CHECK(has_kind(report, SubmissionFindingKind::password_protected));
    CHECK(has_kind(report, SubmissionFindingKind::page_size_mismatch));
    CHECK(has_kind(report, SubmissionFindingKind::signature_missing));
    CHECK(has_kind(report, SubmissionFindingKind::attachment_missing));
}

TEST_CASE("Submission Package Validator reports when requested PDF facts need a password") {
    TemporaryDirectory temporary;
    temporary.write("paper.pdf", "opaque PDF fixture bytes");
    SubmissionPackageOptions options;
    SubmissionFileRequirement requirement;
    requirement.relative_path = "paper.pdf";
    requirement.required_page_size = SubmissionPageSize{612.0, 792.0};
    options.requirements.push_back(std::move(requirement));
    options.document_inspector = [](const std::filesystem::path&,
                                    const nudglet::diagnostics::SubmissionDocumentInspectionLimits&,
                                    std::stop_token) -> OperationResult<SubmissionDocumentFacts> {
        SubmissionDocumentFacts facts;
        facts.encrypted = true;
        facts.password_required = true;
        return facts;
    };

    const auto report = report_of(validate_submission_package(temporary.path(), options));
    CHECK_FALSE(report.ready);
    CHECK(has_kind(report, SubmissionFindingKind::password_required));
    CHECK(has_kind(report, SubmissionFindingKind::page_size_unavailable));
}

TEST_CASE("Submission Package Validator gathers bounded PDF structure evidence by default") {
    TemporaryDirectory temporary;
    const auto pdf_text = make_pdf_with_submission_evidence();
    const auto document = temporary.write("paper.pdf", pdf_text);

    nudglet::diagnostics::SubmissionDocumentInspectionLimits limits;
    limits.maximum_file_bytes = pdf_text.size();
    limits.maximum_pages = 10U;
    limits.maximum_attachments = 10U;
    limits.maximum_attachment_name_bytes = 128U;
    const auto inspection = inspect_submission_pdf_with_qpdf(document, limits);
    REQUIRE(std::holds_alternative<SubmissionDocumentFacts>(inspection));
    const auto& facts = std::get<SubmissionDocumentFacts>(inspection);
    REQUIRE(facts.encrypted.has_value());
    CHECK_FALSE(*facts.encrypted);
    CHECK_FALSE(facts.password_required);
    REQUIRE(facts.page_sizes_available);
    REQUIRE(facts.page_sizes.size() == 1U);
    CHECK(facts.page_sizes[0].width_points == Catch::Approx(595.28));
    CHECK(facts.page_sizes[0].height_points == Catch::Approx(841.89));
    REQUIRE(facts.signature_count.has_value());
    CHECK(*facts.signature_count == 1U);
    REQUIRE(facts.attachment_names_available);
    REQUIRE(facts.attachment_names.size() == 1U);
    CHECK(facts.attachment_names[0] == "appendix.pdf");
    REQUIRE(facts.attachment_content.size() == 1U);
    CHECK(facts.attachment_content[0].name == "appendix.pdf");
    CHECK(facts.attachment_content[0].content_available);
    REQUIRE(facts.attachment_content[0].pdf_structure_valid.has_value());
    CHECK(*facts.attachment_content[0].pdf_structure_valid);
    CHECK(facts.attachment_content[0].encrypted == false);
    REQUIRE(facts.attachment_content[0].page_count.has_value());
    CHECK(*facts.attachment_content[0].page_count == 1U);

    SubmissionPackageOptions options;
    SubmissionFileRequirement requirement;
    requirement.relative_path = "paper.pdf";
    requirement.expected_extensions = {".pdf"};
    requirement.require_unencrypted = true;
    requirement.required_page_size = SubmissionPageSize{595.28, 841.89};
    requirement.minimum_signatures = 1U;
    requirement.required_attachment_names = {"appendix.pdf"};
    options.requirements.push_back(std::move(requirement));
    const auto report = report_of(validate_submission_package(temporary.path(), options));
    CHECK(report.ready);
    CHECK(report.findings.empty());
}

TEST_CASE("Submission PDF password provider is deferred and qpdf password input is bounded") {
    TemporaryDirectory temporary;
    const auto pdf_text = make_single_page_pdf();
    const auto document = temporary.write("paper.pdf", pdf_text);
    SubmissionPackageOptions options;
    SubmissionFileRequirement requirement;
    requirement.relative_path = "paper.pdf";
    requirement.required_page_size = SubmissionPageSize{612.0, 792.0};
    options.requirements.push_back(std::move(requirement));
    bool password_provider_called = false;
    options.document_password_provider = [&](const std::filesystem::path&, std::stop_token) {
        password_provider_called = true;
        return std::optional<std::string>{"secret"};
    };

    const auto report = report_of(validate_submission_package(temporary.path(), options));
    CHECK(report.ready);
    CHECK_FALSE(password_provider_called);

    nudglet::diagnostics::SubmissionDocumentInspectionLimits limits;
    limits.maximum_file_bytes = pdf_text.size();
    const auto oversized = inspect_submission_pdf_with_qpdf(
        document, limits, {}, std::string(nudglet::diagnostics::kSubmissionValidatorMaximumPasswordBytes + 1U, 'x'));
    REQUIRE(std::holds_alternative<OperationError>(oversized));
    CHECK(std::get<OperationError>(oversized).code == OperationErrorCode::invalid_input);

    std::string embedded_nul{"x\0y", 3U};
    const auto nul_password = inspect_submission_pdf_with_qpdf(document, limits, {}, embedded_nul);
    REQUIRE(std::holds_alternative<OperationError>(nul_password));
    CHECK(std::get<OperationError>(nul_password).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Submission Package Validator checks the bytes of required embedded PDF attachments") {
    TemporaryDirectory temporary;
    const auto document = temporary.write("paper.pdf", make_pdf_with_submission_evidence("this is not a PDF"));
    SubmissionPackageOptions options;
    SubmissionFileRequirement requirement;
    requirement.relative_path = "paper.pdf";
    requirement.required_attachment_names = {"appendix.pdf"};
    options.requirements.push_back(std::move(requirement));

    const auto report = report_of(validate_submission_package(temporary.path(), options));
    CHECK_FALSE(report.ready);
    CHECK(has_kind(report, SubmissionFindingKind::attachment_content_invalid));
}

TEST_CASE("Submission Package Validator does not accept PDF attachment names without content evidence") {
    TemporaryDirectory temporary;
    temporary.write("paper.pdf", "opaque PDF fixture bytes");
    SubmissionPackageOptions options;
    SubmissionFileRequirement requirement;
    requirement.relative_path = "paper.pdf";
    requirement.required_attachment_names = {"appendix.pdf"};
    options.requirements.push_back(std::move(requirement));
    options.document_inspector = [](const std::filesystem::path&,
                                    const nudglet::diagnostics::SubmissionDocumentInspectionLimits&,
                                    std::stop_token) -> OperationResult<SubmissionDocumentFacts> {
        SubmissionDocumentFacts facts;
        facts.attachment_names_available = true;
        facts.attachment_names.push_back("appendix.pdf");
        return facts;
    };

    const auto report = report_of(validate_submission_package(temporary.path(), options));
    CHECK_FALSE(report.ready);
    CHECK(has_kind(report, SubmissionFindingKind::attachment_content_unavailable));
}

TEST_CASE("Submission Package Validator bounds decoded embedded PDF content") {
    TemporaryDirectory temporary;
    const auto pdf_text = make_pdf_with_submission_evidence();
    const auto document = temporary.write("paper.pdf", pdf_text);
    nudglet::diagnostics::SubmissionDocumentInspectionLimits limits;
    limits.maximum_file_bytes = pdf_text.size();
    limits.maximum_pages = 10U;
    limits.maximum_attachments = 10U;
    limits.maximum_attachment_name_bytes = 128U;
    limits.maximum_attachment_content_bytes = 16U;
    limits.maximum_total_attachment_content_bytes = 16U;

    const auto inspection = inspect_submission_pdf_with_qpdf(document, limits);
    REQUIRE(std::holds_alternative<SubmissionDocumentFacts>(inspection));
    const auto& facts = std::get<SubmissionDocumentFacts>(inspection);
    REQUIRE(facts.attachment_content.size() == 1U);
    CHECK_FALSE(facts.attachment_content[0].content_available);
    CHECK_FALSE(facts.attachment_content[0].pdf_structure_valid.has_value());
}

TEST_CASE("Submission Package Validator reports incomplete qpdf evidence without inventing facts") {
    TemporaryDirectory temporary;
    const auto document = temporary.write("paper.pdf", "not a valid PDF document");
    nudglet::diagnostics::SubmissionDocumentInspectionLimits limits;
    limits.maximum_file_bytes = 1024U;
    limits.maximum_pages = 10U;
    limits.maximum_attachments = 10U;
    limits.maximum_attachment_name_bytes = 128U;

    const auto inspection = inspect_submission_pdf_with_qpdf(document, limits);
    CHECK(std::holds_alternative<OperationError>(inspection));

    SubmissionPackageOptions options;
    SubmissionFileRequirement requirement;
    requirement.relative_path = "paper.pdf";
    requirement.require_unencrypted = true;
    requirement.required_page_size = SubmissionPageSize{612.0, 792.0};
    options.requirements.push_back(std::move(requirement));
    const auto report = report_of(validate_submission_package(temporary.path(), options));
    CHECK_FALSE(report.ready);
    CHECK(has_kind(report, SubmissionFindingKind::document_preflight_unavailable));
}

TEST_CASE("Submission Package Validator does not treat unavailable document inspection as ready") {
    TemporaryDirectory temporary;
    temporary.write("paper.pdf", "opaque PDF fixture bytes");
    SubmissionPackageOptions options;
    SubmissionFileRequirement requirement;
    requirement.relative_path = "paper.pdf";
    requirement.require_unencrypted = true;
    options.requirements.push_back(requirement);

    const auto report = report_of(validate_submission_package(temporary.path(), options));
    CHECK_FALSE(report.ready);
    CHECK(has_kind(report, SubmissionFindingKind::document_preflight_unavailable));
}

TEST_CASE("Submission Package Validator marks bounded scans incomplete and honors cancellation") {
    TemporaryDirectory temporary;
    temporary.write("one.txt", "one");
    temporary.write("two.txt", "two");
    SubmissionPackageOptions options;
    options.requirements.push_back(SubmissionFileRequirement{.relative_path = "one.txt"});
    options.maximum_entries = 1U;

    const auto report = report_of(validate_submission_package(temporary.path(), options));
    CHECK(report.scan_truncated);
    CHECK_FALSE(report.ready);
    CHECK(has_kind(report, SubmissionFindingKind::scan_limit_reached));

    std::stop_source cancelled;
    cancelled.request_stop();
    const auto result = validate_submission_package(temporary.path(), options, cancelled.get_token());
    CHECK(std::holds_alternative<OperationError>(result));
    CHECK(error_of(result).code == OperationErrorCode::cancelled);
}

TEST_CASE("Submission Package Validator rejects duplicate and case-colliding checklist paths") {
    TemporaryDirectory temporary;
    temporary.write("one.txt", "one");
    SubmissionPackageOptions options;
    options.requirements.push_back(SubmissionFileRequirement{.relative_path = "one.txt"});
    options.requirements.push_back(SubmissionFileRequirement{.relative_path = "ONE.TXT"});

    const auto result = validate_submission_package(temporary.path(), options);
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(error_of(result).code == OperationErrorCode::invalid_input);
}

} // namespace
