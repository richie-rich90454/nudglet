// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/tesseract_ocr_worker_protocol.h"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <variant>
#include <vector>

namespace {

using Json = nlohmann::json;

std::string valid_result() {
    return Json{{"protocol_version", nudglet::workers::kTesseractOcrWorkerProtocolVersion},
                {"width", 640U}, {"height", 480U}, {"status", "complete"},
                {"blocks", Json::array({Json{{"text", "Local OCR"}, {"left", 12U}, {"top", 20U},
                                           {"right", 110U}, {"bottom", 36U}, {"order", 0U},
                                           {"confidence", 0.92}, {"language", "eng"}}})}}
        .dump();
}

} // namespace

TEST_CASE("Tesseract worker result validates version, page bounds, reading order, and language") {
    const auto decoded = nudglet::workers::decode_tesseract_ocr_worker_result(valid_result(), 640U, 480U,
                                                                               {"eng"});
    REQUIRE(std::holds_alternative<nudglet::workers::TesseractOcrWorkerResult>(decoded));
    const auto& result = std::get<nudglet::workers::TesseractOcrWorkerResult>(decoded);
    CHECK(result.width_pixels == 640U);
    CHECK(result.height_pixels == 480U);
    CHECK_FALSE(result.no_text);
    REQUIRE(result.blocks.size() == 1U);
    CHECK(result.blocks.front().text == "Local OCR");
    CHECK(result.blocks.front().right_pixels == 110U);
    CHECK(result.blocks.front().reading_order == 0U);
    CHECK(result.blocks.front().language_tag == "eng");
}

TEST_CASE("Tesseract worker result rejects unsupported or inconsistent evidence") {
    const auto wrong_dimensions = nudglet::workers::decode_tesseract_ocr_worker_result(
        valid_result(), 641U, 480U, {"eng"});
    CHECK(std::holds_alternative<nudglet::OperationError>(wrong_dimensions));

    auto bad_coordinate = Json::parse(valid_result());
    bad_coordinate["blocks"][0]["right"] = 641U;
    const auto outside_page = nudglet::workers::decode_tesseract_ocr_worker_result(
        bad_coordinate.dump(), 640U, 480U, {"eng"});
    CHECK(std::holds_alternative<nudglet::OperationError>(outside_page));

    auto wrong_language = Json::parse(valid_result());
    wrong_language["blocks"][0]["language"] = "fra";
    const auto unselected_language = nudglet::workers::decode_tesseract_ocr_worker_result(
        wrong_language.dump(), 640U, 480U, {"eng"});
    CHECK(std::holds_alternative<nudglet::OperationError>(unselected_language));

    auto missing_text = Json::parse(valid_result());
    missing_text["blocks"][0]["text"] = "\u0001";
    const auto control_text = nudglet::workers::decode_tesseract_ocr_worker_result(
        missing_text.dump(), 640U, 480U, {"eng"});
    CHECK(std::holds_alternative<nudglet::OperationError>(control_text));

    auto wrong_version = Json::parse(valid_result());
    wrong_version["protocol_version"] = 2U;
    const auto unsupported_version = nudglet::workers::decode_tesseract_ocr_worker_result(
        wrong_version.dump(), 640U, 480U, {"eng"});
    CHECK(std::holds_alternative<nudglet::OperationError>(unsupported_version));
}

TEST_CASE("Tesseract worker explicitly represents a page with no recognized text") {
    const auto payload = Json{{"protocol_version", nudglet::workers::kTesseractOcrWorkerProtocolVersion},
                              {"width", 200U}, {"height", 100U}, {"status", "no_text"},
                              {"blocks", Json::array()}}.dump();
    const auto decoded = nudglet::workers::decode_tesseract_ocr_worker_result(payload, 200U, 100U, {"eng"});
    REQUIRE(std::holds_alternative<nudglet::workers::TesseractOcrWorkerResult>(decoded));
    CHECK(std::get<nudglet::workers::TesseractOcrWorkerResult>(decoded).no_text);

    auto inconsistent = Json::parse(payload);
    inconsistent["blocks"].push_back(Json{{"text", "unexpected"}});
    const auto bad_state = nudglet::workers::decode_tesseract_ocr_worker_result(inconsistent.dump(), 200U, 100U,
                                                                                 {"eng"});
    CHECK(std::holds_alternative<nudglet::OperationError>(bad_state));
}

TEST_CASE("Tesseract language availability is local, versioned, bounded, and canonical") {
    const auto payload = Json{{"protocol_version", nudglet::workers::kTesseractOcrWorkerProtocolVersion},
                              {"tessdata_directory_available", true}, {"tesseract_version", "5.5.0"},
                              {"installed_languages", Json::array({"deu", "eng"})}}.dump();
    const auto decoded = nudglet::workers::decode_tesseract_ocr_worker_availability(payload);
    REQUIRE(std::holds_alternative<nudglet::workers::TesseractOcrWorkerAvailability>(decoded));
    const auto& availability = std::get<nudglet::workers::TesseractOcrWorkerAvailability>(decoded);
    CHECK(availability.tessdata_directory_available);
    CHECK(availability.tesseract_version == "5.5.0");
    REQUIRE(availability.installed_languages.size() == 2U);
    CHECK(availability.installed_languages[0] == "deu");

    auto unsorted = Json::parse(payload);
    unsorted["installed_languages"] = Json::array({"eng", "deu"});
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_tesseract_ocr_worker_availability(unsorted.dump())));

    auto missing_directory_with_language = Json::parse(payload);
    missing_directory_with_language["tessdata_directory_available"] = false;
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_tesseract_ocr_worker_availability(missing_directory_with_language.dump())));
}
