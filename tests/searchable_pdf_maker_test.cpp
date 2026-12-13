// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/searchable_pdf_maker.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::SearchablePdfMakerOptions;
using nudglet::diagnostics::SearchablePdfMakerReport;
using nudglet::diagnostics::SearchablePdfMakerRequest;
using nudglet::diagnostics::SearchablePdfOcrBlock;
using nudglet::diagnostics::SearchablePdfOcrPage;
using nudglet::diagnostics::SearchablePdfOcrPageState;
using nudglet::diagnostics::SearchablePdfOutputVerifier;
using nudglet::diagnostics::SearchablePdfPageGeometry;
using nudglet::diagnostics::SearchablePdfVerificationEvidence;
using nudglet::diagnostics::SearchablePdfWriter;
using nudglet::diagnostics::make_searchable_pdf;

constexpr std::array<std::byte, 12U> kSourceBytes{
    std::byte{0x25}, std::byte{0x50}, std::byte{0x44}, std::byte{0x46}, std::byte{0x2D}, std::byte{0x31},
    std::byte{0x2E}, std::byte{0x37}, std::byte{0x0A}, std::byte{0x25}, std::byte{0x0A}, std::byte{0x00}};

SearchablePdfMakerReport report_of(const OperationResult<SearchablePdfMakerReport>& result) {
    REQUIRE(std::holds_alternative<SearchablePdfMakerReport>(result));
    return std::get<SearchablePdfMakerReport>(result);
}

const OperationError& error_of(const OperationResult<SearchablePdfMakerReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

SearchablePdfMakerRequest valid_request() {
    SearchablePdfMakerRequest request;
    request.source_pdf_bytes = kSourceBytes;
    request.source_page_geometry = {{612.0, 792.0, 0U}, {792.0, 612.0, 90U}};
    request.selected_languages = {"en-US"};
    SearchablePdfOcrPage text_page;
    text_page.state = SearchablePdfOcrPageState::complete;
    text_page.blocks = {
        {"block-second", "Second line", 72.0, 120.0, 120.0, 16.0, 2U, 0.93, "en-us"},
        {"block-first", "First line", 72.0, 90.0, 100.0, 16.0, 1U, 0.99, "en-US"},
    };
    SearchablePdfOcrPage blank_page;
    blank_page.state = SearchablePdfOcrPageState::no_text;
    request.ocr_pages = {std::move(text_page), std::move(blank_page)};
    return request;
}

SearchablePdfWriter local_writer() {
    return {"writer-local",
            [](std::span<const std::byte> source, std::span<const SearchablePdfOcrPage> pages,
               const SearchablePdfMakerOptions&, std::stop_token) -> OperationResult<std::vector<std::byte>> {
                if (source.size() != kSourceBytes.size() || pages.size() != 2U || pages[0U].blocks.size() != 2U ||
                    pages[0U].blocks[0U].block_id != "block-first" ||
                    pages[0U].blocks[1U].block_id != "block-second") {
                    return OperationError{OperationErrorCode::invalid_input, "private writer details"};
                }
                return std::vector<std::byte>{std::byte{0x25}, std::byte{0x50}, std::byte{0x44}, std::byte{0x46},
                                              std::byte{0x2D}, std::byte{0x4F}, std::byte{0x43}, std::byte{0x52}};
            }};
}

SearchablePdfOutputVerifier local_verifier(bool same_visuals = true, bool independent = true,
                                          bool searchable_text_matches = true) {
    return {"verifier-local",
            [same_visuals, independent, searchable_text_matches](std::span<const std::byte> source, std::span<const std::byte> output,
                                        std::span<const SearchablePdfPageGeometry> geometry,
                                        std::span<const SearchablePdfOcrPage> pages,
                                        std::stop_token) -> OperationResult<SearchablePdfVerificationEvidence> {
                if (source.empty() || output.empty()) {
                    return OperationError{OperationErrorCode::invalid_input, "private verifier details"};
                }
                SearchablePdfVerificationEvidence evidence;
                evidence.verifier_id = "verifier-local";
                evidence.independent_of_writer = independent;
                evidence.source_sha256_hex = std::string(64U, 'a');
                evidence.output_sha256_hex = std::string(64U, 'b');
                evidence.source_pdf_structurally_valid = true;
                evidence.output_pdf_structurally_valid = true;
                evidence.searchable_layer_structure_valid = true;
                evidence.same_visual_rendering_method_and_settings = true;
                evidence.source_page_count = static_cast<std::uint32_t>(geometry.size());
                evidence.output_page_count = static_cast<std::uint32_t>(geometry.size());
                evidence.source_page_geometry.assign(geometry.begin(), geometry.end());
                evidence.output_page_geometry.assign(geometry.begin(), geometry.end());
                evidence.source_visual_sha256_by_page.assign(geometry.size(), std::string(64U, 'c'));
                evidence.output_visual_sha256_by_page.assign(
                    geometry.size(), std::string(64U, same_visuals ? 'c' : 'd'));
                for (const auto& page : pages) {
                    std::vector<std::string> block_ids;
                    for (const auto& block : page.blocks) {
                        block_ids.push_back(block.block_id);
                    }
                    if (!searchable_text_matches && evidence.searchable_block_ids_by_page.empty()) {
                        block_ids.clear();
                    }
                    evidence.searchable_block_ids_by_page.push_back(std::move(block_ids));
                }
                return evidence;
            }};
}

} // namespace

TEST_CASE("Searchable PDF Maker preserves page visuals and requires complete searchable text evidence") {
    const auto request = valid_request();
    const auto writer = local_writer();
    const auto verifier = local_verifier();
    const auto& report = report_of(make_searchable_pdf(request, writer, verifier));

    CHECK(report.source_bytes == kSourceBytes.size());
    CHECK(report.output_bytes == report.searchable_pdf_bytes.size());
    CHECK(report.page_count == 2U);
    CHECK(report.text_block_count == 2U);
    CHECK(report.no_text_page_count == 1U);
    CHECK(report.selected_languages == std::vector<std::string>{"en-us"});
    REQUIRE(report.minimum_confidence.has_value());
    CHECK(*report.minimum_confidence == 0.93);
    REQUIRE(report.mean_confidence.has_value());
    CHECK(*report.mean_confidence == Catch::Approx(0.96));
    CHECK(report.searchable_layer_verified);
    CHECK(report.original_visual_content_preserved);
    CHECK_FALSE(report.source_data_mutated);
    CHECK(report.output_sha256_hex == std::string(64U, 'b'));
}

TEST_CASE("Searchable PDF Maker fails closed for partial, unavailable, and absent page OCR") {
    auto request = valid_request();
    request.ocr_pages[0U].state = SearchablePdfOcrPageState::partial;
    const auto partial = make_searchable_pdf(request, local_writer(), local_verifier());
    REQUIRE(std::holds_alternative<OperationError>(partial));
    CHECK(error_of(partial).code == OperationErrorCode::invalid_input);

    request = valid_request();
    request.ocr_pages.pop_back();
    const auto missing_page = make_searchable_pdf(request, local_writer(), local_verifier());
    REQUIRE(std::holds_alternative<OperationError>(missing_page));
    CHECK(error_of(missing_page).code == OperationErrorCode::invalid_input);

    request = valid_request();
    request.ocr_pages[1U].state = SearchablePdfOcrPageState::failed;
    const auto failed_page = make_searchable_pdf(request, local_writer(), local_verifier());
    REQUIRE(std::holds_alternative<OperationError>(failed_page));
    CHECK(error_of(failed_page).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Searchable PDF Maker validates language, confidence, text encoding, and layout evidence") {
    auto request = valid_request();
    request.ocr_pages[0U].blocks[0U].language_tag = "fr";
    auto language_mismatch = make_searchable_pdf(request, local_writer(), local_verifier());
    REQUIRE(std::holds_alternative<OperationError>(language_mismatch));
    CHECK(error_of(language_mismatch).code == OperationErrorCode::invalid_input);

    request = valid_request();
    request.ocr_pages[0U].blocks[0U].confidence = 0.2;
    SearchablePdfMakerOptions options;
    options.minimum_block_confidence = 0.5;
    auto low_confidence = make_searchable_pdf(request, local_writer(), local_verifier(), options);
    REQUIRE(std::holds_alternative<OperationError>(low_confidence));
    CHECK(error_of(low_confidence).code == OperationErrorCode::invalid_input);

    request = valid_request();
    request.ocr_pages[0U].blocks[0U].text = std::string("broken ") + static_cast<char>(0xFF);
    auto invalid_utf8 = make_searchable_pdf(request, local_writer(), local_verifier());
    REQUIRE(std::holds_alternative<OperationError>(invalid_utf8));
    CHECK(error_of(invalid_utf8).code == OperationErrorCode::invalid_input);

    request = valid_request();
    request.ocr_pages[0U].blocks[0U].x_points = 600.0;
    auto outside_page = make_searchable_pdf(request, local_writer(), local_verifier());
    REQUIRE(std::holds_alternative<OperationError>(outside_page));
    CHECK(error_of(outside_page).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Searchable PDF Maker withholds output if independent visual or searchable-layer checks fail") {
    const auto request = valid_request();
    const auto changed_visuals = make_searchable_pdf(request, local_writer(), local_verifier(false));
    REQUIRE(std::holds_alternative<OperationError>(changed_visuals));
    CHECK(error_of(changed_visuals).code == OperationErrorCode::unsupported);

    const auto dependent = make_searchable_pdf(request, local_writer(), local_verifier(true, false));
    REQUIRE(std::holds_alternative<OperationError>(dependent));
    CHECK(error_of(dependent).code == OperationErrorCode::unsupported);

    const auto missing_text_coverage = make_searchable_pdf(request, local_writer(),
                                                           local_verifier(true, true, false));
    REQUIRE(std::holds_alternative<OperationError>(missing_text_coverage));
    CHECK(error_of(missing_text_coverage).code == OperationErrorCode::unsupported);

    const auto wrong_writer_attestation = SearchablePdfOutputVerifier{
        "writer-local",
        [](std::span<const std::byte>, std::span<const std::byte>,
           std::span<const SearchablePdfPageGeometry>, std::span<const SearchablePdfOcrPage>,
           std::stop_token) -> OperationResult<SearchablePdfVerificationEvidence> {
            return SearchablePdfVerificationEvidence{};
        }};
    const auto same_id = make_searchable_pdf(request, local_writer(), wrong_writer_attestation);
    REQUIRE(std::holds_alternative<OperationError>(same_id));
    CHECK(error_of(same_id).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Searchable PDF Maker bounds output and rejects missing writer or independent verifier") {
    const auto request = valid_request();
    auto small_output = local_writer();
    SearchablePdfMakerOptions options;
    options.maximum_output_bytes = 4U;
    const auto too_large = make_searchable_pdf(request, small_output, local_verifier(), options);
    REQUIRE(std::holds_alternative<OperationError>(too_large));
    CHECK(error_of(too_large).code == OperationErrorCode::io_error);

    const SearchablePdfWriter no_writer{"writer-local", {}};
    const auto missing = make_searchable_pdf(request, no_writer, local_verifier());
    REQUIRE(std::holds_alternative<OperationError>(missing));
    CHECK(error_of(missing).code == OperationErrorCode::unsupported);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto stopped = make_searchable_pdf(request, local_writer(), local_verifier(), {},
                                             cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(stopped));
    CHECK(error_of(stopped).code == OperationErrorCode::cancelled);
}

