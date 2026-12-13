// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_target_size_optimizer_qpdf_backend.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using namespace nudglet::diagnostics;

constexpr std::string_view kSmallValidJpegBase64 =
    "/9j/4AAQSkZJRgABAgAAAQABAAD//gAQTGF2YzYyLjExLjEwMAD/2wBDAAgEBAQEBAUFBQUFBQYGBgYGBgYGBgYGBgYHBwcICAgHBwcGBgcHCAgICAkJCQgICAgJCQoKCgwMCwsODg4RERT/xABwAAEBAAAAAAAAAAAAAAAAAAAFBgEBAQEAAAAAAAAAAAAAAAAABgMAEAACAgEEAAUFAQAAAAAAAAAEAwIFARIGBxEhABMiFDEkQSMWFREAAQQBBAEFAQAAAAAAAAAAAgMBBAUGEhETBwAyIiEUFhX/wAARCAAQABADARIAAhIAAxIA/9oADAMBAAIRAxEAPwCZlUWvHvFdEUHYPDsbIIe0mVXlPTOCTpDlCKgyEUMhKApmkiMe8ZbJmNc4YjnzQ24u3t4cabbV/S1YMAaurqnN9YZ8YZCGDGi1n3asL9aQkulyz7cyzHVLT4qetsExG9mvMuKaBcKKiYOFkgnNjCOxNsMaQJx990AJlCTdUX1MJsz7eHOu+3L+uyUaOLgtnZGGo3URXk6uLc2JXhCqVdgDmDUWrS27bv8APmq7hfIouaR5yMUmwmLQxseVBNxXif35ZyrNfkcnd15PGihrbSwR0tCbDyLOpDLYk3rJ8wOtiyMtQy0ahRKRDSNFKMjQqigqsBIjOGSmS0hFJQhJMUVFAF3JybxXfO8R+Gt2A2NVXhiVaSh/9AAIEaEWBs+Ksj46lyGjEiKiXsH/AGrXl+Y5bqj3jInLdXuPka/sahFDbC5Vo0NUIUbl3WES9q4oT9Yo1eEpeEu/x5F9bZnlt6k6Vve2tsK3rexmLzz9jruOlSWaqgekd9BDqYRYt2ZvEmF9VYzRUJWtbn9RfmgDkpFhpxXIHN1WATJG2kuLk5Ew7h8uD7eWo6WBdz+wZ1g0iUrif5v84BTJjRan+yBhY/WhguMRvtiIurqRL3NrbYvnynU9rVW8jM4dzYQsYn5SNCX0LCQinLhPUASmnhknFVX5ky1+hLjFt/c3n//Z";

std::vector<std::byte> decode_base64(std::string_view encoded) {
    constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<std::byte> decoded;
    decoded.reserve(encoded.size() * 3U / 4U);
    std::uint32_t accumulator = 0U;
    unsigned bit_count = 0U;
    for (const char character : encoded) {
        if (character == '=') break;
        const auto value = alphabet.find(character);
        if (value == std::string_view::npos) continue;
        accumulator = ((accumulator << 6U) | static_cast<std::uint32_t>(value)) & 0x00ffffffU;
        bit_count += 6U;
        if (bit_count >= 8U) {
            bit_count -= 8U;
            decoded.push_back(static_cast<std::byte>((accumulator >> bit_count) & 0xffU));
        }
    }
    return decoded;
}

std::vector<std::byte> make_valid_jpeg_with_large_app_segment() {
    constexpr std::size_t kApplicationPayloadBytes = 32U * 1024U;
    const auto jpeg = decode_base64(kSmallValidJpegBase64);
    if (jpeg.size() < 4U || jpeg[0] != std::byte{0xff} || jpeg[1] != std::byte{0xd8}) return {};

    // A legal APP2 segment gives the source enough removable metadata to force actual DCT image
    // recompression while keeping the embedded pixel fixture small and deterministic.
    const std::size_t segment_length = kApplicationPayloadBytes + 2U;
    std::vector<std::byte> result;
    result.reserve(jpeg.size() + kApplicationPayloadBytes + 4U);
    result.insert(result.end(), {std::byte{0xff}, std::byte{0xd8}, std::byte{0xff}, std::byte{0xe2},
        static_cast<std::byte>((segment_length >> 8U) & 0xffU),
        static_cast<std::byte>(segment_length & 0xffU)});
    result.insert(result.end(), kApplicationPayloadBytes, std::byte{0x5a});
    result.insert(result.end(), jpeg.begin() + 2, jpeg.end());
    return result;
}

struct TempDirectory {
    std::filesystem::path path;
    ~TempDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

TempDirectory make_temp_directory() {
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    auto path = std::filesystem::temp_directory_path() /
        ("nudglet-page-sharp-" + std::to_string(tick));
    std::filesystem::create_directory(path);
    return {std::move(path)};
}

std::vector<std::byte> make_pdf(bool add_annotation = false) {
    std::vector<std::string> objects;
    objects.emplace_back("<< /Type /Catalog /Pages 2 0 R >>");
    objects.emplace_back("<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 612 792] >>");
    std::string page = "<< /Type /Page /Parent 2 0 R /Contents 4 0 R "
                       "/Resources << /XObject << /Im1 5 0 R >> >>";
    if (add_annotation) page.append(" /Annots [6 0 R]");
    page.append(" >>");
    objects.push_back(std::move(page));
    const std::string content = "q /Im1 Do Q\n";
    objects.push_back("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" +
                      content + "endstream");
    std::string image = "<< /Type /XObject /Subtype /Image /Width 2 /Height 2 "
                        "/ColorSpace /DeviceRGB /BitsPerComponent 8 /Length 12 >>\nstream\n";
    image.append("abcdefghijkl", 12U);
    image.append("\nendstream");
    objects.push_back(std::move(image));
    if (add_annotation) {
        objects.emplace_back("<< /Type /Annot /Subtype /Text /Rect [0 0 10 10] /Contents (note) >>");
    }
    // Make a structural rewrite materially useful even if the PDF has no compressible image data.
    for (std::size_t index = 0U; index < 96U; ++index) {
        objects.push_back("<< /Type /Unused /Label (unreachable-object-" + std::to_string(index) +
                          ") /Padding (repeated repeated repeated repeated repeated repeated repeated repeated) >>");
    }

    std::string pdf = "%PDF-1.7\n";
    std::vector<std::size_t> offsets(objects.size() + 1U);
    for (std::size_t index = 0U; index < objects.size(); ++index) {
        const auto object_number = index + 1U;
        offsets[object_number] = pdf.size();
        pdf.append(std::to_string(object_number)).append(" 0 obj\n")
            .append(objects[index]).append("\nendobj\n");
    }
    const auto xref_offset = pdf.size();
    pdf.append("xref\n0 ").append(std::to_string(objects.size() + 1U))
        .append("\n0000000000 65535 f \n");
    for (std::size_t index = 1U; index < offsets.size(); ++index) {
        std::ostringstream row;
        row << std::setw(10) << std::setfill('0') << offsets[index] << " 00000 n \n";
        pdf.append(row.str());
    }
    pdf.append("trailer\n<< /Size ").append(std::to_string(objects.size() + 1U))
        .append(" /Root 1 0 R >>\nstartxref\n").append(std::to_string(xref_offset)).append("\n%%EOF\n");
    std::vector<std::byte> result;
    result.reserve(pdf.size());
    for (const auto character : pdf) result.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
    return result;
}

std::vector<std::byte> make_pdf_with_jpeg(const std::vector<std::byte>& jpeg) {
    std::vector<std::string> objects;
    objects.emplace_back("<< /Type /Catalog /Pages 2 0 R >>");
    objects.emplace_back("<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 612 792] >>");
    objects.emplace_back("<< /Type /Page /Parent 2 0 R /Contents 4 0 R "
                         "/Resources << /XObject << /Im1 5 0 R >> >> >>");
    const std::string content = "q /Im1 Do Q\n";
    objects.push_back("<< /Length " + std::to_string(content.size()) + " >>\nstream\n" +
                      content + "endstream");
    std::string image = "<< /Type /XObject /Subtype /Image /Width 16 /Height 16 "
                        "/ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode /Length " +
                        std::to_string(jpeg.size()) + " >>\nstream\n";
    image.append(reinterpret_cast<const char*>(jpeg.data()), jpeg.size());
    image.append("\nendstream");
    objects.push_back(std::move(image));

    std::string pdf = "%PDF-1.7\n";
    std::vector<std::size_t> offsets(objects.size() + 1U);
    for (std::size_t index = 0U; index < objects.size(); ++index) {
        const auto object_number = index + 1U;
        offsets[object_number] = pdf.size();
        pdf.append(std::to_string(object_number)).append(" 0 obj\n")
            .append(objects[index]).append("\nendobj\n");
    }
    const auto xref_offset = pdf.size();
    pdf.append("xref\n0 ").append(std::to_string(objects.size() + 1U))
        .append("\n0000000000 65535 f \n");
    for (std::size_t index = 1U; index < offsets.size(); ++index) {
        std::ostringstream row;
        row << std::setw(10) << std::setfill('0') << offsets[index] << " 00000 n \n";
        pdf.append(row.str());
    }
    pdf.append("trailer\n<< /Size ").append(std::to_string(objects.size() + 1U))
        .append(" /Root 1 0 R >>\nstartxref\n").append(std::to_string(xref_offset)).append("\n%%EOF\n");
    std::vector<std::byte> result;
    result.reserve(pdf.size());
    for (const auto character : pdf) result.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
    return result;
}

void write_bytes(const std::filesystem::path& path, const std::vector<std::byte>& bytes) {
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

std::vector<std::byte> read_bytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    const std::string bytes{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    std::vector<std::byte> result;
    result.reserve(bytes.size());
    for (const auto character : bytes) result.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
    return result;
}

} // namespace

TEST_CASE("Keep This Page Sharp inspects local page geometry and actual image resources") {
    const auto directory = make_temp_directory();
    const auto source = directory.path / "source.pdf";
    write_bytes(source, make_pdf());

    const auto result = inspect_pdf_target_size_file(source);
    REQUIRE(std::holds_alternative<PdfTargetQpdfInspection>(result));
    const auto& report = std::get<PdfTargetQpdfInspection>(result);
    REQUIRE(report.qpdf_warnings_free);
    REQUIRE(report.copy_writer_supported);
    REQUIRE(report.pages.size() == 1U);
    CHECK((report.pages.front().media_box == std::array<double, 4U>{0.0, 0.0, 612.0, 792.0}));
    REQUIRE(report.images.size() == 1U);
    CHECK(report.images.front().encoded_bytes == 12U);
    CHECK(report.images.front().width == 2U);
    CHECK(report.images.front().height == 2U);
    CHECK(report.images.front().pixel_count == 4U);
    CHECK(report.images.front().page_numbers == std::vector<std::size_t>{1U});
    CHECK_FALSE(report.images.front().image_samples_are_decoded);
}

TEST_CASE("Keep This Page Sharp writes a smaller verified copy and preserves protected-page streams") {
    const auto directory = make_temp_directory();
    const auto source = directory.path / "source.pdf";
    const auto output = directory.path / "compact.pdf";
    const auto original = make_pdf();
    write_bytes(source, original);

    const auto result = create_pdf_target_size_compact_copy(source, output, {1U});
    REQUIRE(std::holds_alternative<PdfTargetQpdfCopyResult>(result));
    const auto& evidence = std::get<PdfTargetQpdfCopyResult>(result);
    CHECK(evidence.source_unchanged);
    CHECK(evidence.output_readback_matches);
    CHECK(evidence.qpdf_reopen_verified);
    CHECK(evidence.page_geometry_preserved);
    CHECK(evidence.image_resources_preserved);
    CHECK(evidence.all_reachable_streams_preserved);
    CHECK(evidence.protected_page_count == 1U);
    CHECK(evidence.exact_output_pdf_bytes < evidence.source_pdf_bytes);
    CHECK(read_bytes(source) == original);
    CHECK(read_bytes(output).size() == evidence.exact_output_pdf_bytes);

    const auto existing = read_bytes(output);
    const auto repeated = create_pdf_target_size_compact_copy(source, output, {});
    CHECK(std::holds_alternative<nudglet::OperationError>(repeated));
    CHECK(read_bytes(output) == existing);
}

TEST_CASE("Keep This Page Sharp refuses page appearances outside the writer's preservation coverage") {
    const auto directory = make_temp_directory();
    const auto source = directory.path / "annotated.pdf";
    const auto output = directory.path / "must-not-exist.pdf";
    write_bytes(source, make_pdf(true));

    const auto inspection = inspect_pdf_target_size_file(source);
    REQUIRE(std::holds_alternative<PdfTargetQpdfInspection>(inspection));
    CHECK_FALSE(std::get<PdfTargetQpdfInspection>(inspection).copy_writer_supported);
    const auto result = create_pdf_target_size_compact_copy(source, output, {});
    CHECK(std::holds_alternative<nudglet::OperationError>(result));
    CHECK_FALSE(std::filesystem::exists(output));
}

TEST_CASE("Keep This Page Sharp publishes only an independently verified target-sized PDF") {
    const auto directory = make_temp_directory();
    const auto source = directory.path / "source.pdf";
    const auto output = directory.path / "optimized.pdf";
    const auto original = make_pdf();
    write_bytes(source, original);

    PdfTargetQpdfOptimizationOptions options;
    options.target_bytes = kPdfTargetOptimizerQpdfMaximumOutputBytes;
    options.protected_page_numbers = {1U};
    const auto result = optimize_pdf_target_size_file(source, output, options);
    REQUIRE(std::holds_alternative<PdfTargetQpdfOptimizationResult>(result));
    const auto& report = std::get<PdfTargetQpdfOptimizationResult>(result);
    CHECK(report.target_met);
    CHECK(report.output_created);
    CHECK(report.exact_target_size_verified);
    CHECK(report.source_unchanged);
    CHECK_FALSE(report.source_sha256.empty());
    CHECK_FALSE(report.output_sha256.empty());
    CHECK(report.output_readback_matches);
    CHECK(report.qpdf_reopen_verified);
    CHECK(report.page_geometry_preserved);
    CHECK(report.protected_pages_preserved);
    CHECK(report.protected_images_preserved);
    CHECK(report.vector_content_preserved);
    CHECK(report.font_content_preserved);
    CHECK(report.all_non_candidate_streams_preserved);
    CHECK(report.protected_page_count == 1U);
    REQUIRE(report.exact_output_pdf_bytes.has_value());
    CHECK(*report.exact_output_pdf_bytes <= options.target_bytes);
    CHECK(read_bytes(source) == original);
    CHECK(read_bytes(output).size() == *report.exact_output_pdf_bytes);
}

TEST_CASE("Keep This Page Sharp recompresses a valid JPEG and reports verified affected pages") {
    const auto directory = make_temp_directory();
    const auto source = directory.path / "jpeg-source.pdf";
    const auto output = directory.path / "jpeg-optimized.pdf";
    const auto jpeg = make_valid_jpeg_with_large_app_segment();
    REQUIRE(jpeg.size() > 32U * 1024U);
    const auto original = make_pdf_with_jpeg(jpeg);
    write_bytes(source, original);

    const auto inspection = inspect_pdf_target_size_file(source);
    REQUIRE(std::holds_alternative<PdfTargetQpdfInspection>(inspection));
    REQUIRE(std::get<PdfTargetQpdfInspection>(inspection).images.size() == 1U);
    CHECK(std::get<PdfTargetQpdfInspection>(inspection).images.front().recompression_supported);
    CHECK(std::get<PdfTargetQpdfInspection>(inspection).images.front().pixel_count == 256U);

    PdfTargetQpdfOptimizationOptions options;
    options.target_bytes = original.size() - 4U * 1024U;
    const auto result = optimize_pdf_target_size_file(source, output, options);
    REQUIRE(std::holds_alternative<PdfTargetQpdfOptimizationResult>(result));
    const auto& report = std::get<PdfTargetQpdfOptimizationResult>(result);
    CHECK(report.target_met);
    CHECK(report.output_created);
    CHECK(report.exact_target_size_verified);
    CHECK(report.source_unchanged);
    CHECK(report.output_readback_matches);
    CHECK(report.qpdf_reopen_verified);
    CHECK(report.page_geometry_preserved);
    CHECK(report.all_non_candidate_streams_preserved);
    REQUIRE(report.exact_output_pdf_bytes.has_value());
    CHECK(*report.exact_output_pdf_bytes <= options.target_bytes);
    REQUIRE(report.image_changes.size() == 1U);
    CHECK(report.image_changes.front().original_encoded_bytes > report.image_changes.front().output_encoded_bytes);
    CHECK(report.image_changes.front().page_numbers == std::vector<std::size_t>{1U});
    CHECK(report.affected_page_numbers == std::vector<std::size_t>{1U});
    CHECK(read_bytes(source) == original);
    CHECK(read_bytes(output).size() == *report.exact_output_pdf_bytes);

    const auto output_inspection = inspect_pdf_target_size_file(output);
    REQUIRE(std::holds_alternative<PdfTargetQpdfInspection>(output_inspection));
    REQUIRE(std::get<PdfTargetQpdfInspection>(output_inspection).images.size() == 1U);
    CHECK(std::get<PdfTargetQpdfInspection>(output_inspection).images.front().encoded_bytes ==
          report.image_changes.front().output_encoded_bytes);
}

TEST_CASE("Keep This Page Sharp applies an explicitly selected supported JPEG candidate exactly") {
    const auto directory = make_temp_directory();
    const auto source = directory.path / "selected-quality-source.pdf";
    const auto output = directory.path / "selected-quality-output.pdf";
    const auto jpeg = make_valid_jpeg_with_large_app_segment();
    const auto original = make_pdf_with_jpeg(jpeg);
    write_bytes(source, original);

    const auto inspection = inspect_pdf_target_size_file(source);
    REQUIRE(std::holds_alternative<PdfTargetQpdfInspection>(inspection));
    REQUIRE(std::get<PdfTargetQpdfInspection>(inspection).images.size() == 1U);
    const auto image_id = std::get<PdfTargetQpdfInspection>(inspection).images.front().object_id;
    PdfTargetQpdfOptimizationOptions options;
    options.target_bytes = original.size() - 4U * 1024U;
    options.image_quality_selections.push_back({image_id, 60U});

    const auto result = optimize_pdf_target_size_file(source, output, options);
    REQUIRE(std::holds_alternative<PdfTargetQpdfOptimizationResult>(result));
    const auto& report = std::get<PdfTargetQpdfOptimizationResult>(result);
    REQUIRE(report.target_met);
    REQUIRE(report.output_created);
    REQUIRE(report.requested_image_quality_selections.size() == 1U);
    CHECK(report.requested_image_quality_selections.front().image_object_id == image_id);
    CHECK(report.requested_image_quality_selections.front().jpeg_quality == 60U);
    REQUIRE(report.image_changes.size() == 1U);
    CHECK(report.image_changes.front().object_id == image_id);
    CHECK(report.image_changes.front().jpeg_quality == 60U);
    CHECK(report.image_changes.front().user_selected_quality);
    CHECK(report.image_changes.front().normalized_quality_loss ==
          pdf_target_jpeg_quality_setting_loss_proxy(60U));
    CHECK(report.vector_content_preserved);
    CHECK(report.font_content_preserved);
    CHECK(report.all_non_candidate_streams_preserved);
    REQUIRE(report.exact_output_pdf_bytes.has_value());
    CHECK(read_bytes(source) == original);
    CHECK(read_bytes(output).size() == *report.exact_output_pdf_bytes);
}

TEST_CASE("Keep This Page Sharp never substitutes for an explicit image quality when the target is missed") {
    const auto directory = make_temp_directory();
    const auto source = directory.path / "missed-selected-quality-source.pdf";
    const auto output = directory.path / "must-not-exist.pdf";
    const auto jpeg = make_valid_jpeg_with_large_app_segment();
    const auto original = make_pdf_with_jpeg(jpeg);
    write_bytes(source, original);
    const auto inspection = inspect_pdf_target_size_file(source);
    REQUIRE(std::holds_alternative<PdfTargetQpdfInspection>(inspection));
    REQUIRE(std::get<PdfTargetQpdfInspection>(inspection).images.size() == 1U);

    PdfTargetQpdfOptimizationOptions options;
    options.target_bytes = 1U;
    const auto image_id = std::get<PdfTargetQpdfInspection>(inspection).images.front().object_id;
    options.image_quality_selections.push_back({image_id, 90U});
    const auto result = optimize_pdf_target_size_file(source, output, options);
    REQUIRE(std::holds_alternative<PdfTargetQpdfOptimizationResult>(result));
    const auto& report = std::get<PdfTargetQpdfOptimizationResult>(result);
    CHECK_FALSE(report.target_met);
    CHECK_FALSE(report.output_created);
    REQUIRE(report.requested_image_quality_selections.size() == 1U);
    CHECK(report.requested_image_quality_selections.front().jpeg_quality == 90U);
    CHECK_FALSE(std::filesystem::exists(output));
    CHECK(read_bytes(source) == original);
}

TEST_CASE("Keep This Page Sharp maps bounded JPEG settings to an explicit non-perceptual proxy") {
    CHECK(pdf_target_jpeg_quality_setting_loss_proxy(20U) == 1.0);
    CHECK(pdf_target_jpeg_quality_setting_loss_proxy(95U) == 0.0);
    CHECK(pdf_target_jpeg_quality_setting_loss_proxy(70U) <
          pdf_target_jpeg_quality_setting_loss_proxy(60U));
    CHECK(std::isnan(pdf_target_jpeg_quality_setting_loss_proxy(19U)));
    CHECK(std::isnan(pdf_target_jpeg_quality_setting_loss_proxy(96U)));
}

TEST_CASE("Keep This Page Sharp rejects a selected candidate on protected content") {
    const auto directory = make_temp_directory();
    const auto source = directory.path / "protected-quality-source.pdf";
    const auto output = directory.path / "must-not-exist.pdf";
    const auto original = make_pdf_with_jpeg(make_valid_jpeg_with_large_app_segment());
    write_bytes(source, original);
    const auto inspection = inspect_pdf_target_size_file(source);
    REQUIRE(std::holds_alternative<PdfTargetQpdfInspection>(inspection));
    REQUIRE(std::get<PdfTargetQpdfInspection>(inspection).images.size() == 1U);
    const auto image_id = std::get<PdfTargetQpdfInspection>(inspection).images.front().object_id;

    PdfTargetQpdfOptimizationOptions options;
    options.target_bytes = original.size();
    options.protected_page_numbers = {1U};
    options.image_quality_selections.push_back({image_id, 60U});
    const auto result = optimize_pdf_target_size_file(source, output, options);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::invalid_input);
    CHECK_FALSE(std::filesystem::exists(output));
    CHECK(read_bytes(source) == original);
}

TEST_CASE("Keep This Page Sharp rejects choices made against a stale source inspection") {
    const auto directory = make_temp_directory();
    const auto source = directory.path / "changed-source.pdf";
    const auto output = directory.path / "must-not-exist.pdf";
    write_bytes(source, make_pdf());
    PdfTargetQpdfOptimizationOptions options;
    options.target_bytes = kPdfTargetOptimizerQpdfMaximumOutputBytes;
    options.expected_source_sha256 = std::string(64U, '0');

    const auto result = optimize_pdf_target_size_file(source, output, options);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::io_error);
    CHECK(std::get<nudglet::OperationError>(result).message.find("changed after inspection") != std::string::npos);
    CHECK_FALSE(std::filesystem::exists(output));
}

TEST_CASE("Keep This Page Sharp reports a missed target without creating an output") {
    const auto directory = make_temp_directory();
    const auto source = directory.path / "source.pdf";
    const auto output = directory.path / "must-not-exist.pdf";
    const auto original = make_pdf();
    write_bytes(source, original);

    const auto inspection = inspect_pdf_target_size_file(source);
    REQUIRE(std::holds_alternative<PdfTargetQpdfInspection>(inspection));
    REQUIRE(std::get<PdfTargetQpdfInspection>(inspection).images.size() == 1U);
    PdfTargetQpdfOptimizationOptions options;
    options.target_bytes = 1U;
    options.protected_image_object_ids = {
        std::get<PdfTargetQpdfInspection>(inspection).images.front().object_id};

    const auto result = optimize_pdf_target_size_file(source, output, options);
    REQUIRE(std::holds_alternative<PdfTargetQpdfOptimizationResult>(result));
    const auto& report = std::get<PdfTargetQpdfOptimizationResult>(result);
    CHECK_FALSE(report.target_met);
    CHECK_FALSE(report.output_created);
    CHECK_FALSE(report.exact_target_size_verified);
    CHECK(report.source_unchanged);
    CHECK(report.protected_image_count == 1U);
    CHECK(report.image_changes.empty());
    CHECK_FALSE(std::filesystem::exists(output));
    CHECK(read_bytes(source) == original);
}

TEST_CASE("Keep This Page Sharp observes cancellation before it opens a local source") {
    std::stop_source cancellation;
    cancellation.request_stop();
    const auto result = inspect_pdf_target_size_file("not-opened.pdf", {}, cancellation.get_token());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::cancelled);
}
