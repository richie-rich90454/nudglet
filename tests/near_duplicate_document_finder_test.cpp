// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/near_duplicate_document_finder.h"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <stop_token>
#include <system_error>
#include <variant>
#include <vector>

namespace {

using nudglet::diagnostics::NearDuplicateDocumentFormat;
using nudglet::diagnostics::NearDuplicateDocumentOptions;
using nudglet::diagnostics::NearDuplicateDocumentReport;
using nudglet::diagnostics::NearDuplicateExtractionStatus;
using nudglet::diagnostics::find_near_duplicate_documents;

class TemporaryDirectory final {
  public:
    TemporaryDirectory() {
        static std::atomic_uint64_t next_id{};
        const auto base = std::filesystem::temp_directory_path();
        for (std::size_t attempt = 0U; attempt < 100U; ++attempt) {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = base / ("nudglet-near-duplicate-" + std::to_string(stamp) + "-" +
                            std::to_string(next_id.fetch_add(1U)));
            std::error_code error;
            if (std::filesystem::create_directories(path_, error)) {
                return;
            }
        }
        throw std::filesystem::filesystem_error("Could not create a temporary test directory", path_,
                                                std::make_error_code(std::errc::file_exists));
    }

    ~TemporaryDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  private:
    std::filesystem::path path_;
};

void write_file(const std::filesystem::path& path, std::string_view contents) {
    std::ofstream output(path, std::ios::binary);
    if (!output) {
        throw std::filesystem::filesystem_error("Could not create a temporary test file", path,
                                                std::make_error_code(std::errc::io_error));
    }
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    if (!output) {
        throw std::filesystem::filesystem_error("Could not write a temporary test file", path,
                                                std::make_error_code(std::errc::io_error));
    }
}

void write_utf16le_file(const std::filesystem::path& path, std::string_view ascii_contents) {
    std::ofstream output(path, std::ios::binary);
    if (!output) {
        throw std::filesystem::filesystem_error("Could not create a temporary UTF-16 test file", path,
                                                std::make_error_code(std::errc::io_error));
    }
    output.put(static_cast<char>(0xff));
    output.put(static_cast<char>(0xfe));
    for (const unsigned char character : ascii_contents) {
        output.put(static_cast<char>(character));
        output.put('\0');
    }
    if (!output) {
        throw std::filesystem::filesystem_error("Could not write a temporary UTF-16 test file", path,
                                                std::make_error_code(std::errc::io_error));
    }
}

[[nodiscard]] std::vector<std::filesystem::path> document_paths(const std::filesystem::path& first,
                                                                 const std::filesystem::path& second) {
    return {first, second};
}

} // namespace

TEST_CASE("near-duplicate finder normalizes Unicode case and formatting before fingerprinting") {
    TemporaryDirectory directory;
    const auto first = directory.path() / "first.txt";
    const auto second = directory.path() / "second.md";
    write_file(first, "\xef\xbc\xa1lpha beta gamma delta epsilon zeta.\nA useful document.");
    write_file(second, "ALPHA, beta gamma delta epsilon zeta A useful document");
    const auto paths = document_paths(first, second);

    auto result = find_near_duplicate_documents(paths);

    REQUIRE(std::holds_alternative<NearDuplicateDocumentReport>(result));
    const auto& report = std::get<NearDuplicateDocumentReport>(result);
    REQUIRE(report.documents.size() == 2U);
    CHECK(report.documents[0].format == NearDuplicateDocumentFormat::plain_text);
    CHECK(report.documents[0].status == NearDuplicateExtractionStatus::extracted);
    REQUIRE(report.similar_pairs.size() == 1U);
    CHECK(report.similar_pairs[0].similarity == 1.0);
    REQUIRE(report.groups.size() == 1U);
    CHECK(report.groups[0].document_indexes == std::vector<std::size_t>{0U, 1U});
}

TEST_CASE("PDF and image OCR use only explicitly configured local engines") {
    TemporaryDirectory directory;
    const auto pdf = directory.path() / "scan.pdf";
    const auto image = directory.path() / "scan.png";
    write_file(pdf, "%PDF-1.7\n%%EOF\n");
    const std::array<unsigned char, 8U> png_signature{0x89U, 'P', 'N', 'G', 0x0dU, 0x0aU, 0x1aU, 0x0aU};
    {
        std::ofstream output(image, std::ios::binary);
        for (const unsigned char value : png_signature) {
            output.put(static_cast<char>(value));
        }
    }
    const std::array<std::filesystem::path, 1U> image_path{image};
    std::size_t ocr_calls = 0U;
    NearDuplicateDocumentOptions disabled;
    disabled.local_ocr_extractor = [&](std::span<const std::byte>, std::size_t, std::stop_token) {
        ++ocr_calls;
        return nudglet::OperationResult<std::string>{std::string{"recognized local document words"}};
    };

    auto disabled_result = find_near_duplicate_documents(image_path, disabled);

    REQUIRE(std::holds_alternative<NearDuplicateDocumentReport>(disabled_result));
    CHECK(std::get<NearDuplicateDocumentReport>(disabled_result).documents[0].status ==
          NearDuplicateExtractionStatus::engine_unavailable);
    CHECK(ocr_calls == 0U);

    NearDuplicateDocumentOptions enabled = disabled;
    enabled.enable_local_ocr = true;
    auto enabled_result = find_near_duplicate_documents(image_path, enabled);

    REQUIRE(std::holds_alternative<NearDuplicateDocumentReport>(enabled_result));
    const auto& enabled_report = std::get<NearDuplicateDocumentReport>(enabled_result);
    CHECK(enabled_report.documents[0].status == NearDuplicateExtractionStatus::extracted);
    CHECK(enabled_report.documents[0].ocr_used);
    CHECK(enabled_report.documents_using_ocr == 1U);
    CHECK(ocr_calls == 1U);

    const std::array<std::filesystem::path, 1U> pdf_path{pdf};
    auto pdf_result = find_near_duplicate_documents(pdf_path);
    REQUIRE(std::holds_alternative<NearDuplicateDocumentReport>(pdf_result));
    CHECK(std::get<NearDuplicateDocumentReport>(pdf_result).documents[0].status ==
          NearDuplicateExtractionStatus::engine_unavailable);
}

TEST_CASE("near-duplicate finder uses OCR only after empty PDF text and preserves unavailable coverage") {
    TemporaryDirectory directory;
    const auto pdf = directory.path() / "scanned.pdf";
    write_file(pdf, "%PDF-1.7\n%%EOF\n");
    const std::array<std::filesystem::path, 1U> paths{pdf};
    std::size_t pdf_calls = 0U;
    std::size_t ocr_calls = 0U;
    NearDuplicateDocumentOptions options;
    options.pdf_text_extractor = [&](std::span<const std::byte>, std::size_t, std::stop_token) {
        ++pdf_calls;
        return nudglet::OperationResult<std::string>{std::string{}};
    };
    options.enable_local_ocr = true;
    options.local_ocr_extractor = [&](std::span<const std::byte>, std::size_t, std::stop_token) {
        ++ocr_calls;
        return nudglet::OperationResult<std::string>{
            std::string{"Recognized scanned report text for local near duplicate fingerprinting"}};
    };

    const auto result = find_near_duplicate_documents(paths, options);

    REQUIRE(std::holds_alternative<NearDuplicateDocumentReport>(result));
    const auto& report = std::get<NearDuplicateDocumentReport>(result);
    REQUIRE(report.documents.size() == 1U);
    CHECK(report.documents[0].status == NearDuplicateExtractionStatus::extracted);
    CHECK(report.documents[0].extraction_method == "configured_local_pdf_ocr");
    CHECK(report.documents[0].ocr_used);
    CHECK(report.documents_using_ocr == 1U);
    CHECK(pdf_calls == 1U);
    CHECK(ocr_calls == 1U);

    options.local_ocr_extractor = [](std::span<const std::byte>, std::size_t, std::stop_token) {
        return nudglet::OperationResult<std::string>{nudglet::OperationError{
            nudglet::OperationErrorCode::not_found, "A private worker path must not be surfaced."}};
    };
    const auto unavailable = find_near_duplicate_documents(paths, options);
    REQUIRE(std::holds_alternative<NearDuplicateDocumentReport>(unavailable));
    const auto& unavailable_report = std::get<NearDuplicateDocumentReport>(unavailable);
    REQUIRE(unavailable_report.documents.size() == 1U);
    CHECK(unavailable_report.documents[0].status == NearDuplicateExtractionStatus::engine_unavailable);
    CHECK(unavailable_report.documents[0].message.find("private worker path") == std::string::npos);
}

TEST_CASE("combined local PDF evidence reports OCR coverage without repeating whole-document OCR") {
    TemporaryDirectory directory;
    const auto pdf = directory.path() / "mixed.pdf";
    write_file(pdf, "%PDF-1.7\n%%EOF\n");
    const std::array<std::filesystem::path, 1U> paths{pdf};
    std::size_t combined_calls = 0U;
    std::size_t whole_document_ocr_calls = 0U;
    NearDuplicateDocumentOptions options;
    options.enable_local_ocr = true;
    options.pdf_text_extractor = [](std::span<const std::byte>, std::size_t, std::stop_token) {
        return nudglet::OperationResult<std::string>{std::string{"embedded fallback should not run"}};
    };
    options.local_ocr_extractor = [&](std::span<const std::byte>, std::size_t, std::stop_token) {
        ++whole_document_ocr_calls;
        return nudglet::OperationResult<std::string>{std::string{"whole document OCR must not run"}};
    };
    options.pdf_document_extractor = [&](std::span<const std::byte>, std::size_t, std::stop_token) {
        ++combined_calls;
        return nudglet::OperationResult<nudglet::diagnostics::NearDuplicateLocalDocumentExtraction>{
            nudglet::diagnostics::NearDuplicateLocalDocumentExtraction{
                "Embedded text from searchable pages\nRecognized text from scanned pages", true}};
    };

    const auto result = find_near_duplicate_documents(paths, options);

    REQUIRE(std::holds_alternative<NearDuplicateDocumentReport>(result));
    const auto& report = std::get<NearDuplicateDocumentReport>(result);
    REQUIRE(report.documents.size() == 1U);
    CHECK(report.documents[0].status == NearDuplicateExtractionStatus::extracted);
    CHECK(report.documents[0].extraction_method == "configured_local_pdf_text_and_ocr");
    CHECK(report.documents[0].ocr_used);
    CHECK(report.documents_using_ocr == 1U);
    CHECK(combined_calls == 1U);
    CHECK(whole_document_ocr_calls == 0U);
}

TEST_CASE("near-duplicate finder reports unsupported types without guessing their contents") {
    TemporaryDirectory directory;
    const auto unknown = directory.path() / "document.doc";
    write_file(unknown, "This is not parsed as a supported legacy word processor file.");
    const std::array<std::filesystem::path, 1U> paths{unknown};

    auto result = find_near_duplicate_documents(paths);

    REQUIRE(std::holds_alternative<NearDuplicateDocumentReport>(result));
    const auto& document = std::get<NearDuplicateDocumentReport>(result).documents[0];
    CHECK(document.status == NearDuplicateExtractionStatus::unsupported_format);
    CHECK(document.extracted_text_bytes == 0U);
}

TEST_CASE("near-duplicate finder compares UTF-16 text with XML text after local extraction") {
    TemporaryDirectory directory;
    const auto utf16 = directory.path() / "utf16.txt";
    const auto xml = directory.path() / "document.xml";
    constexpr std::string_view content =
        "Alpha beta gamma delta epsilon zeta eta theta iota kappa lambda mu";
    write_utf16le_file(utf16, content);
    write_file(xml, "<?xml version=\"1.0\"?><document><p>Alpha beta gamma delta epsilon zeta eta theta iota kappa lambda mu</p></document>");
    const std::array<std::filesystem::path, 2U> paths{utf16, xml};

    const auto result = find_near_duplicate_documents(paths);

    REQUIRE(std::holds_alternative<NearDuplicateDocumentReport>(result));
    const auto& report = std::get<NearDuplicateDocumentReport>(result);
    REQUIRE(report.documents.size() == 2U);
    CHECK(report.documents[0].status == NearDuplicateExtractionStatus::extracted);
    CHECK(report.documents[1].status == NearDuplicateExtractionStatus::extracted);
    CHECK(report.documents[0].format == NearDuplicateDocumentFormat::plain_text);
    CHECK(report.documents[1].format == NearDuplicateDocumentFormat::xml);
    REQUIRE(report.similar_pairs.size() == 1U);
    CHECK(report.similar_pairs[0].similarity == 1.0);
}

TEST_CASE("near-duplicate finder applies pair-comparison and result-pair limits explicitly") {
    TemporaryDirectory directory;
    const auto first = directory.path() / "first.txt";
    const auto second = directory.path() / "second.txt";
    const auto third = directory.path() / "third.txt";
    constexpr std::string_view content =
        "A sufficiently long shared document contains many words for stable similarity scoring";
    write_file(first, content);
    write_file(second, content);
    write_file(third, content);
    const std::array<std::filesystem::path, 3U> paths{first, second, third};

    NearDuplicateDocumentOptions pair_limited;
    pair_limited.maximum_pair_comparisons = 1U;
    const auto pair_result = find_near_duplicate_documents(paths, pair_limited);
    REQUIRE(std::holds_alternative<NearDuplicateDocumentReport>(pair_result));
    const auto& pair_report = std::get<NearDuplicateDocumentReport>(pair_result);
    CHECK(pair_report.pair_comparisons == 1U);
    CHECK(pair_report.pair_comparisons_truncated);
    REQUIRE(pair_report.similar_pairs.size() == 1U);

    NearDuplicateDocumentOptions result_limited;
    result_limited.maximum_result_pairs = 1U;
    const auto result = find_near_duplicate_documents(paths, result_limited);
    REQUIRE(std::holds_alternative<NearDuplicateDocumentReport>(result));
    const auto& report = std::get<NearDuplicateDocumentReport>(result);
    CHECK(report.pair_comparisons == 3U);
    CHECK(report.result_pairs_truncated);
    REQUIRE(report.similar_pairs.size() == 1U);
}

TEST_CASE("near-duplicate finder validates batch limits and honors cancellation") {
    TemporaryDirectory directory;
    const auto first = directory.path() / "first.txt";
    const auto second = directory.path() / "second.txt";
    write_file(first, "A document with enough words to produce a searchable fingerprint");
    write_file(second, "A document with enough words to produce a searchable fingerprint");
    const std::array<std::filesystem::path, 2U> paths{first, second};

    NearDuplicateDocumentOptions limited;
    limited.maximum_documents = 1U;
    const auto limit_result = find_near_duplicate_documents(paths, limited);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(limit_result));
    CHECK(std::get<nudglet::OperationError>(limit_result).code == nudglet::OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = find_near_duplicate_documents(paths, {}, cancellation.get_token());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(cancelled));
    CHECK(std::get<nudglet::OperationError>(cancelled).code == nudglet::OperationErrorCode::cancelled);
}

TEST_CASE("PDF extraction only calls a supplied local PDF text engine") {
    TemporaryDirectory directory;
    const auto pdf = directory.path() / "local.pdf";
    write_file(pdf, "%PDF-1.7\n%%EOF\n");
    const std::array<std::filesystem::path, 1U> paths{pdf};
    std::size_t calls = 0U;

    NearDuplicateDocumentOptions options;
    options.pdf_text_extractor = [&](std::span<const std::byte> bytes, std::size_t maximum_output,
                                     std::stop_token cancellation) {
        ++calls;
        CHECK(!bytes.empty());
        CHECK(maximum_output == options.maximum_extracted_text_bytes_per_document);
        CHECK(!cancellation.stop_requested());
        return nudglet::OperationResult<std::string>{
            std::string{"This locally extracted PDF text contains enough document words for a fingerprint"}};
    };

    const auto result = find_near_duplicate_documents(paths, options);

    REQUIRE(std::holds_alternative<NearDuplicateDocumentReport>(result));
    const auto& report = std::get<NearDuplicateDocumentReport>(result);
    REQUIRE(report.documents.size() == 1U);
    CHECK(report.documents[0].status == NearDuplicateExtractionStatus::extracted);
    CHECK(report.documents[0].extraction_method == "configured_local_pdf_text_engine");
    CHECK(calls == 1U);
}

