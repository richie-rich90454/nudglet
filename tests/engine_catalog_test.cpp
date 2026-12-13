// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/engines/engine_catalog.h"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <string>
#include <variant>
#include <vector>

namespace {

using Json = nlohmann::json;

std::string valid_catalog() {
    return Json{{"format_version", 1U},
                {"engines", Json::array({Json{{"id", "local-ocr-eng"},
                                             {"kind", "tesseract"},
                                             {"display_name", "Local OCR Engine"},
                                             {"version", "5.5.0"},
                                             {"package_size_bytes", 17U},
                                             {"installed_size_bytes", 41U},
                                             {"license", Json{{"identifier", "Apache-2.0"},
                                                               {"display_name", "Apache License 2.0"}}},
                                             {"dependencies", Json::array()},
                                             {"supported_platforms", Json::array({"windows_x64", "linux_x64"})},
                                             {"capabilities", Json::array({"local_ocr"})},
                                             {"checksum", Json{{"algorithm", "sha256"},
                                                                {"hexadecimal_digest", std::string(64U, 'a')}}}}})}}.dump();
}

} // namespace

TEST_CASE("engine catalog decoding preserves unknown metadata and reads declared package data") {
    const auto decoded = nudglet::engines::decode_engine_catalog_json(valid_catalog());
    REQUIRE(std::holds_alternative<std::vector<nudglet::engines::EngineMetadata>>(decoded));
    const auto& entries = std::get<std::vector<nudglet::engines::EngineMetadata>>(decoded);
    REQUIRE(entries.size() == 1U);
    CHECK(entries.front().id == "local-ocr-eng");
    CHECK(entries.front().version == "5.5.0");
    REQUIRE(entries.front().dependencies.has_value());
    CHECK(entries.front().dependencies->empty());
    CHECK_FALSE(entries.front().description.has_value());
    CHECK_FALSE(entries.front().signature.has_value());
}

TEST_CASE("engine catalog decoding rejects unknown fields and unsupported versions") {
    auto unknown = Json::parse(valid_catalog());
    unknown["engines"][0]["automatic_download"] = true;
    auto decoded = nudglet::engines::decode_engine_catalog_json(unknown.dump());
    REQUIRE(std::holds_alternative<nudglet::engines::EngineManagerError>(decoded));

    auto unsupported = Json::parse(valid_catalog());
    unsupported["format_version"] = 2U;
    decoded = nudglet::engines::decode_engine_catalog_json(unsupported.dump());
    REQUIRE(std::holds_alternative<nudglet::engines::EngineManagerError>(decoded));
}

TEST_CASE("engine catalog decoding applies a top-level input size bound") {
    const std::string oversized(nudglet::engines::kEngineCatalogMaximumBytes + 1U, ' ');
    const auto decoded = nudglet::engines::decode_engine_catalog_json(oversized);
    REQUIRE(std::holds_alternative<nudglet::engines::EngineManagerError>(decoded));
}
