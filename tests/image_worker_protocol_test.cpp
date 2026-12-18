// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/image_worker_protocol.h"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <variant>

namespace {

using Json = nlohmann::json;
using namespace nudglet::workers;

std::string valid_decode_request() {
    return Json{{"protocol_version", kImageWorkerProtocolVersion},
                {"operation", "decode_rgb24"},
                {"image_path", "/images/sample.png"},
                {"maximum_input_bytes", 4U << 20U},
                {"maximum_pixels", 1'000'000U},
                {"maximum_dimension", 4'096U}}
        .dump();
}

std::string valid_encode_request() {
    return Json{{"protocol_version", kImageWorkerProtocolVersion},
                {"operation", "encode_png"},
                {"pixel_path", "/images/pixels.rgba"},
                {"output_path", "/images/result.png"},
                {"pixel_format", "rgba8"},
                {"width", 4U},
                {"height", 2U},
                {"row_stride", 16U},
                {"maximum_output_bytes", 4U << 20U}}
        .dump();
}

std::string valid_decoded_image() {
    return Json{{"protocol_version", kImageWorkerProtocolVersion},
                {"operation", "decode_rgb24"},
                {"width", 4U},
                {"height", 3U},
                {"row_stride", 12U},
                {"rgb24_bytes", 36U},
                {"alpha_opaque", true}}
        .dump();
}

std::string valid_encoded_image() {
    return Json{{"protocol_version", kImageWorkerProtocolVersion},
                {"operation", "encode_png"},
                {"width", 4U},
                {"height", 3U},
                {"output_bytes", 512U}}
        .dump();
}

bool decode_request_rejected(const Json& value) {
    return std::holds_alternative<nudglet::OperationError>(decode_image_worker_request(value.dump()));
}

bool encode_request_rejected(const Json& value) {
    return std::holds_alternative<nudglet::OperationError>(decode_image_worker_request(value.dump()));
}

bool decoded_image_rejected(const Json& value) {
    return std::holds_alternative<nudglet::OperationError>(decode_image_worker_decoded_image(value.dump()));
}

bool encoded_image_rejected(const Json& value) {
    return std::holds_alternative<nudglet::OperationError>(decode_image_worker_encoded_image(value.dump()));
}

} // namespace

TEST_CASE("Image worker decode request validates shape, version, operation, path, and limits") {
    const auto accepted = decode_image_worker_request(valid_decode_request());
    REQUIRE(std::holds_alternative<ImageWorkerRequest>(accepted));
    const auto& decoded_request = std::get<ImageWorkerRequest>(accepted);
    REQUIRE(std::holds_alternative<ImageWorkerDecodeRequest>(decoded_request));
    const auto& request = std::get<ImageWorkerDecodeRequest>(decoded_request);
    CHECK(request.image_path == "/images/sample.png");
    CHECK(request.maximum_input_bytes == (4U << 20U));
    CHECK(request.maximum_pixels == 1'000'000U);
    CHECK(request.maximum_dimension == 4'096U);

    SECTION("wrong protocol version") {
        auto value = Json::parse(valid_decode_request());
        value["protocol_version"] = 2U;
        CHECK(decode_request_rejected(value));
    }
    SECTION("unsupported operation") {
        auto value = Json::parse(valid_decode_request());
        value["operation"] = "encode_png";
        CHECK(decode_request_rejected(value));
    }
    SECTION("extra member") {
        auto value = Json::parse(valid_decode_request());
        value["output_path"] = "/images/result.png";
        CHECK(decode_request_rejected(value));
    }
    SECTION("missing path") {
        auto value = Json::parse(valid_decode_request());
        value.erase("image_path");
        CHECK(decode_request_rejected(value));
    }
    SECTION("empty path") {
        auto value = Json::parse(valid_decode_request());
        value["image_path"] = "";
        CHECK(decode_request_rejected(value));
    }
    SECTION("over-long path") {
        auto value = Json::parse(valid_decode_request());
        value["image_path"] = std::string(kImageWorkerMaximumPathBytes + 1U, 'a');
        CHECK(decode_request_rejected(value));
    }
    SECTION("NUL byte in path") {
        auto value = Json::parse(valid_decode_request());
        value["image_path"] = std::string("/images/sample\0.png", 18U);
        CHECK(decode_request_rejected(value));
    }
    SECTION("remote URL is never a local image path") {
        auto value = Json::parse(valid_decode_request());
        value["image_path"] = "https://example.org/sample.png";
        CHECK(decode_request_rejected(value));
    }
    SECTION("pseudo protocol is rejected") {
        auto value = Json::parse(valid_decode_request());
        value["image_path"] = "concat:/tmp/list.txt";
        CHECK(decode_request_rejected(value));
    }
    SECTION("zero input budget") {
        auto value = Json::parse(valid_decode_request());
        value["maximum_input_bytes"] = 0U;
        CHECK(decode_request_rejected(value));
    }
    SECTION("input budget above the hard cap") {
        auto value = Json::parse(valid_decode_request());
        value["maximum_input_bytes"] = kImageWorkerMaximumInputBytes + 1U;
        CHECK(decode_request_rejected(value));
    }
    SECTION("zero pixel budget") {
        auto value = Json::parse(valid_decode_request());
        value["maximum_pixels"] = 0U;
        CHECK(decode_request_rejected(value));
    }
    SECTION("pixel budget above the hard cap") {
        auto value = Json::parse(valid_decode_request());
        value["maximum_pixels"] = kImageWorkerMaximumPixels + 1U;
        CHECK(decode_request_rejected(value));
    }
    SECTION("dimension above the hard cap") {
        auto value = Json::parse(valid_decode_request());
        value["maximum_dimension"] = kImageWorkerMaximumDimension + 1U;
        CHECK(decode_request_rejected(value));
    }
}

TEST_CASE("Image worker encode request validates paths, format, dimensions, stride, and budgets") {
    const auto accepted = decode_image_worker_request(valid_encode_request());
    REQUIRE(std::holds_alternative<ImageWorkerRequest>(accepted));
    const auto& decoded_request = std::get<ImageWorkerRequest>(accepted);
    REQUIRE(std::holds_alternative<ImageWorkerEncodeRequest>(decoded_request));
    const auto& request = std::get<ImageWorkerEncodeRequest>(decoded_request);
    CHECK(request.pixel_path == "/images/pixels.rgba");
    CHECK(request.output_path == "/images/result.png");
    CHECK(request.pixel_format == ImageWorkerPixelFormat::rgba8);
    CHECK(request.width == 4U);
    CHECK(request.height == 2U);
    CHECK(request.row_stride == 16U);
    CHECK(request.maximum_output_bytes == (4U << 20U));

    SECTION("wrong protocol version") {
        auto value = Json::parse(valid_encode_request());
        value["protocol_version"] = 2U;
        CHECK(encode_request_rejected(value));
    }
    SECTION("unsupported operation") {
        auto value = Json::parse(valid_encode_request());
        value["operation"] = "decode_rgb24";
        CHECK(encode_request_rejected(value));
    }
    SECTION("extra member") {
        auto value = Json::parse(valid_encode_request());
        value["maximum_pixels"] = 1024U;
        CHECK(encode_request_rejected(value));
    }
    SECTION("identical input and output paths") {
        auto value = Json::parse(valid_encode_request());
        value["output_path"] = value["pixel_path"];
        CHECK(encode_request_rejected(value));
    }
    SECTION("remote output URL") {
        auto value = Json::parse(valid_encode_request());
        value["output_path"] = "ftp://example.org/result.png";
        CHECK(encode_request_rejected(value));
    }
    SECTION("unsupported pixel format") {
        auto value = Json::parse(valid_encode_request());
        value["pixel_format"] = "bgra8";
        CHECK(encode_request_rejected(value));
    }
    SECTION("zero width") {
        auto value = Json::parse(valid_encode_request());
        value["width"] = 0U;
        CHECK(encode_request_rejected(value));
    }
    SECTION("width above the dimension cap") {
        auto value = Json::parse(valid_encode_request());
        value["width"] = kImageWorkerMaximumDimension + 1U;
        CHECK(encode_request_rejected(value));
    }
    SECTION("pixel count above the cap") {
        auto value = Json::parse(valid_encode_request());
        value["width"] = 4'000U;
        value["height"] = 4'001U;
        value["row_stride"] = 16'000U;
        CHECK(encode_request_rejected(value));
    }
    SECTION("row stride smaller than one packed row") {
        auto value = Json::parse(valid_encode_request());
        value["row_stride"] = 15U;
        CHECK(encode_request_rejected(value));
    }
    SECTION("row stride above the pixel byte cap") {
        auto value = Json::parse(valid_encode_request());
        value["row_stride"] = kImageWorkerMaximumPixelBytes + 1U;
        CHECK(encode_request_rejected(value));
    }
    SECTION("total pixel buffer above the byte cap") {
        auto value = Json::parse(valid_encode_request());
        value["width"] = 1U;
        value["height"] = 2U;
        value["row_stride"] = kImageWorkerMaximumPixelBytes;
        CHECK(encode_request_rejected(value));
    }
    SECTION("zero output budget") {
        auto value = Json::parse(valid_encode_request());
        value["maximum_output_bytes"] = 0U;
        CHECK(encode_request_rejected(value));
    }
    SECTION("output budget above the hard cap") {
        auto value = Json::parse(valid_encode_request());
        value["maximum_output_bytes"] = kImageWorkerMaximumOutputBytes + 1U;
        CHECK(encode_request_rejected(value));
    }
}

TEST_CASE("Image worker requests reject duplicate members and malformed envelopes") {
    const auto duplicate_decode = std::string{
        R"json({"protocol_version":1,"operation":"decode_rgb24","image_path":"/a.png","image_path":"/b.png","maximum_input_bytes":1024,"maximum_pixels":1024,"maximum_dimension":1024})json"};
    CHECK(std::holds_alternative<nudglet::OperationError>(decode_image_worker_request(duplicate_decode)));
    const auto duplicate_encode = std::string{
        R"json({"protocol_version":1,"operation":"encode_png","pixel_path":"/a.raw","output_path":"/a.png","pixel_format":"rgba8","width":4,"height":2,"row_stride":16,"maximum_output_bytes":1024,"width":5})json"};
    CHECK(std::holds_alternative<nudglet::OperationError>(decode_image_worker_request(duplicate_encode)));
    CHECK(std::holds_alternative<nudglet::OperationError>(decode_image_worker_request("[]")));
    CHECK(std::holds_alternative<nudglet::OperationError>(decode_image_worker_request("")));
    CHECK(std::holds_alternative<nudglet::OperationError>(
        decode_image_worker_request(std::string(kImageWorkerMaximumRequestBytes + 1U, ' '))));
    CHECK(std::holds_alternative<nudglet::OperationError>(decode_image_worker_request("{}")));
}

TEST_CASE("Image worker decode report validates version, operation, and buffer facts") {
    const auto decoded = decode_image_worker_decoded_image(valid_decoded_image());
    REQUIRE(std::holds_alternative<ImageWorkerDecodedImage>(decoded));
    const auto& image = std::get<ImageWorkerDecodedImage>(decoded);
    CHECK(image.width == 4U);
    CHECK(image.height == 3U);
    CHECK(image.row_stride == 12U);
    CHECK(image.rgb24_bytes == 36U);
    CHECK(image.alpha_opaque);

    SECTION("wrong operation") {
        auto value = Json::parse(valid_decoded_image());
        value["operation"] = "encode_png";
        CHECK(decoded_image_rejected(value));
    }
    SECTION("stride does not match the width") {
        auto value = Json::parse(valid_decoded_image());
        value["row_stride"] = 13U;
        CHECK(decoded_image_rejected(value));
    }
    SECTION("byte count does not match the buffer") {
        auto value = Json::parse(valid_decoded_image());
        value["rgb24_bytes"] = 35U;
        CHECK(decoded_image_rejected(value));
    }
    SECTION("alpha fact is not a boolean") {
        auto value = Json::parse(valid_decoded_image());
        value["alpha_opaque"] = 1U;
        CHECK(decoded_image_rejected(value));
    }
    SECTION("zero dimensions") {
        auto value = Json::parse(valid_decoded_image());
        value["width"] = 0U;
        value["row_stride"] = 0U;
        value["rgb24_bytes"] = 0U;
        CHECK(decoded_image_rejected(value));
    }
    SECTION("dimension above the cap") {
        auto value = Json::parse(valid_decoded_image());
        value["height"] = kImageWorkerMaximumDimension + 1U;
        CHECK(decoded_image_rejected(value));
    }
    SECTION("wrong protocol version") {
        auto value = Json::parse(valid_decoded_image());
        value["protocol_version"] = 2U;
        CHECK(decoded_image_rejected(value));
    }
}

TEST_CASE("Image worker encode report validates version, dimensions, and output size") {
    const auto decoded = decode_image_worker_encoded_image(valid_encoded_image());
    REQUIRE(std::holds_alternative<ImageWorkerEncodedImage>(decoded));
    const auto& image = std::get<ImageWorkerEncodedImage>(decoded);
    CHECK(image.width == 4U);
    CHECK(image.height == 3U);
    CHECK(image.output_bytes == 512U);

    SECTION("wrong operation") {
        auto value = Json::parse(valid_encoded_image());
        value["operation"] = "decode_rgb24";
        CHECK(encoded_image_rejected(value));
    }
    SECTION("zero output size") {
        auto value = Json::parse(valid_encoded_image());
        value["output_bytes"] = 0U;
        CHECK(encoded_image_rejected(value));
    }
    SECTION("output size above the cap") {
        auto value = Json::parse(valid_encoded_image());
        value["output_bytes"] = kImageWorkerMaximumOutputBytes + 1U;
        CHECK(encoded_image_rejected(value));
    }
    SECTION("zero height") {
        auto value = Json::parse(valid_encoded_image());
        value["height"] = 0U;
        CHECK(encoded_image_rejected(value));
    }
    SECTION("wrong protocol version") {
        auto value = Json::parse(valid_encoded_image());
        value["protocol_version"] = 2U;
        CHECK(encoded_image_rejected(value));
    }
}

TEST_CASE("Image worker reports reject duplicate members and malformed envelopes") {
    const auto duplicate_decode = std::string{
        R"({"protocol_version":1,"operation":"decode_rgb24","width":4,"height":3,)"} +
        R"("row_stride":12,"rgb24_bytes":36,"alpha_opaque":true,"alpha_opaque":false})";
    CHECK(std::holds_alternative<nudglet::OperationError>(
        decode_image_worker_decoded_image(duplicate_decode)));
    CHECK(std::holds_alternative<nudglet::OperationError>(decode_image_worker_decoded_image("[]")));
    CHECK(std::holds_alternative<nudglet::OperationError>(decode_image_worker_decoded_image("")));
    CHECK(std::holds_alternative<nudglet::OperationError>(
        decode_image_worker_decoded_image(std::string(kImageWorkerMaximumReportBytes + 1U, ' '))));
    CHECK(std::holds_alternative<nudglet::OperationError>(decode_image_worker_encoded_image("null")));
}

TEST_CASE("Image worker pixel format names round-trip") {
    for (const auto format : {ImageWorkerPixelFormat::rgb24, ImageWorkerPixelFormat::rgba8}) {
        const auto decoded = image_pixel_format_from_string(to_string(format));
        REQUIRE(std::holds_alternative<ImageWorkerPixelFormat>(decoded));
        CHECK(std::get<ImageWorkerPixelFormat>(decoded) == format);
    }
    CHECK(std::holds_alternative<nudglet::OperationError>(image_pixel_format_from_string("bgra8")));
}
