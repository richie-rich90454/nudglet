// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/podofo_searchable_pdf_worker_protocol.h"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <string>
#include <variant>

namespace {

using Json = nlohmann::json;

Json valid_request() {
#if defined(_WIN32)
    const std::string input_path{"C:/documents/source.pdf"};
    const std::string output_path{"C:/documents/searchable.pdf"};
    const std::string font_path{"C:/fonts/searchable.ttf"};
#else
    const std::string input_path{"/documents/source.pdf"};
    const std::string output_path{"/documents/searchable.pdf"};
    const std::string font_path{"/fonts/searchable.ttf"};
#endif
    return Json{{"operation", "add_searchable_text"},
                {"input_path", input_path},
                {"output_path", output_path},
                {"font_path", font_path},
                {"maximum_output_bytes", 64U << 20U},
                {"pages", Json::array({
                    Json{{"page_index", 0U}, {"display_width_points", 612.0},
                         {"display_height_points", 792.0}, {"rotation_degrees", 0U},
                         {"state", "complete"},
                         {"blocks", Json::array({
                             Json{{"block_id", "page0-block0"}, {"text", "Searchable text"},
                                  {"x_points", 36.0}, {"y_points", 42.0}, {"width_points", 120.0},
                                  {"height_points", 12.0}, {"reading_order", 0U},
                                  {"confidence", 0.97}, {"language_tag", "en"}}
                         })}}
                })}};
}

} // namespace

TEST_CASE("PoDoFo searchable-PDF worker request decodes a bounded complete OCR page") {
    const auto decoded = nudglet::workers::decode_podofo_searchable_pdf_worker_request(valid_request().dump());
    REQUIRE(std::holds_alternative<nudglet::workers::PodofoSearchablePdfWorkerRequest>(decoded));
    const auto& request = std::get<nudglet::workers::PodofoSearchablePdfWorkerRequest>(decoded);
    CHECK(request.pages.size() == 1U);
    CHECK(request.pages.front().blocks.size() == 1U);
    CHECK(request.pages.front().blocks.front().text == "Searchable text");
    CHECK(request.maximum_output_bytes == (64U << 20U));
    const auto encoded = nudglet::workers::encode_podofo_searchable_pdf_worker_request(request);
    REQUIRE(std::holds_alternative<std::string>(encoded));
    const auto round_trip = nudglet::workers::decode_podofo_searchable_pdf_worker_request(
        std::get<std::string>(encoded));
    CHECK(std::holds_alternative<nudglet::workers::PodofoSearchablePdfWorkerRequest>(round_trip));
}

TEST_CASE("PoDoFo searchable-PDF worker rejects path, frame, and output-limit violations") {
    auto invalid_path = valid_request();
    invalid_path["output_path"] = "../existing.pdf";
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_podofo_searchable_pdf_worker_request(invalid_path.dump())));

    auto too_large_output = valid_request();
    too_large_output["maximum_output_bytes"] = (512U << 20U);
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_podofo_searchable_pdf_worker_request(too_large_output.dump())));

    auto extra_field = valid_request();
    extra_field["allow_overwrite"] = true;
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_podofo_searchable_pdf_worker_request(extra_field.dump())));

    auto repeated_page = valid_request();
    repeated_page["pages"][0]["page_index"] = 1U;
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_podofo_searchable_pdf_worker_request(repeated_page.dump())));
}

TEST_CASE("PoDoFo searchable-PDF worker fails closed for unsupported OCR states and geometry") {
    auto rotated = valid_request();
    rotated["pages"][0]["rotation_degrees"] = 90U;
    const auto rotated_result = nudglet::workers::decode_podofo_searchable_pdf_worker_request(rotated.dump());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(rotated_result));
    CHECK(std::get<nudglet::OperationError>(rotated_result).code == nudglet::OperationErrorCode::unsupported);

    auto out_of_page = valid_request();
    out_of_page["pages"][0]["blocks"][0]["x_points"] = 600.0;
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_podofo_searchable_pdf_worker_request(out_of_page.dump())));

    auto partial_page = valid_request();
    partial_page["pages"][0]["state"] = "partial";
    const auto partial_result = nudglet::workers::decode_podofo_searchable_pdf_worker_request(partial_page.dump());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(partial_result));
    CHECK(std::get<nudglet::OperationError>(partial_result).code == nudglet::OperationErrorCode::unsupported);

    auto invalid_utf8_payload = valid_request().dump();
    const auto text_key = invalid_utf8_payload.find("\"text\":");
    REQUIRE(text_key != std::string::npos);
    invalid_utf8_payload.insert(text_key + 7U, "\"\xC0\xAF");
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_podofo_searchable_pdf_worker_request(invalid_utf8_payload)));
}

TEST_CASE("PoDoFo searchable-PDF worker accepts only explicit empty no-text results") {
    auto no_text = valid_request();
    no_text["pages"][0]["state"] = "no_text";
    no_text["pages"][0]["blocks"] = Json::array();
    const auto accepted = nudglet::workers::decode_podofo_searchable_pdf_worker_request(no_text.dump());
    REQUIRE(std::holds_alternative<nudglet::workers::PodofoSearchablePdfWorkerRequest>(accepted));
    CHECK(std::get<nudglet::workers::PodofoSearchablePdfWorkerRequest>(accepted).pages.front().blocks.empty());

    no_text["pages"][0]["blocks"].push_back(valid_request()["pages"][0]["blocks"][0]);
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_podofo_searchable_pdf_worker_request(no_text.dump())));
}
