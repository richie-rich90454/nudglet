// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/tesseract_ocr_worker_client.h"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace {

nudglet::workers::TesseractOcrWorkerClient make_client() {
    nudglet::workers::TesseractOcrWorkerClientOptions options;
    options.executable = std::filesystem::absolute("nudglet-worker-ocr").lexically_normal();
    return nudglet::workers::TesseractOcrWorkerClient(std::move(options));
}

} // namespace

TEST_CASE("Tesseract worker client requires explicit local tessdata paths") {
    auto client = make_client();
    const auto result = client.list_installed_languages(std::filesystem::path{"relative/tessdata"}, "request-1");
    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::invalid_input);
}

TEST_CASE("Tesseract worker client rejects malformed page geometry before launching the helper") {
    auto client = make_client();
    const auto result = client.recognize_rgb24_page(
        {}, 0U, 100U, 0U, 300U, std::filesystem::absolute("tessdata").lexically_normal(),
        nudglet::diagnostics::SearchablePdfPageGeometry{612.0, 792.0, 0U}, {"eng"}, "request-1");
    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::invalid_input);
}

TEST_CASE("Tesseract worker client rejects unselected, duplicate, and malformed languages") {
    auto client = make_client();
    const auto tessdata = std::filesystem::absolute("tessdata").lexically_normal();
    const auto image = std::filesystem::absolute("page.rgb").lexically_normal();
    const auto geometry = nudglet::diagnostics::SearchablePdfPageGeometry{612.0, 792.0, 0U};
    const auto duplicate = client.recognize_rgb24_page(image, 100U, 100U, 300U, 300U, tessdata,
                                                       geometry, {"eng", "eng"}, "request-1");
    REQUIRE(std::holds_alternative<nudglet::OperationError>(duplicate));
    CHECK(std::get<nudglet::OperationError>(duplicate).code == nudglet::OperationErrorCode::invalid_input);

    const auto malformed = client.recognize_rgb24_page(image, 100U, 100U, 300U, 300U, tessdata,
                                                       geometry, {"eng+fra"}, "request-1");
    REQUIRE(std::holds_alternative<nudglet::OperationError>(malformed));
    CHECK(std::get<nudglet::OperationError>(malformed).code == nudglet::OperationErrorCode::invalid_input);
}
