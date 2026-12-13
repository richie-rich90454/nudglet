// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/archive_worker_protocol.h"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <variant>

namespace {

using Json = nlohmann::json;

std::string valid_listing() {
    return Json{{"protocol_version", nudglet::workers::kArchiveWorkerProtocolVersion},
                {"format_name", "ZIP 2.0 (deflate)"},
                {"entry_count", 2U},
                {"total_declared_bytes", 2048U},
                {"entries", Json::array({Json{{"path", "docs"}, {"kind", "directory"}, {"size", 0U}},
                                         Json{{"path", "docs/readme.txt"}, {"kind", "regular_file"},
                                              {"size", 2048U}}})}}
        .dump();
}

} // namespace

TEST_CASE("Archive worker listing validates version, canonical paths, and bounded sizes") {
    const auto decoded = nudglet::workers::decode_archive_worker_listing(valid_listing());
    REQUIRE(std::holds_alternative<nudglet::workers::ArchiveWorkerListing>(decoded));
    const auto& listing = std::get<nudglet::workers::ArchiveWorkerListing>(decoded);
    CHECK(listing.format_name == "ZIP 2.0 (deflate)");
    CHECK(listing.total_declared_bytes == 2048U);
    REQUIRE(listing.entries.size() == 2U);
    CHECK(listing.entries[0].path == "docs");
    CHECK(listing.entries[0].kind == nudglet::workers::ArchiveWorkerEntryKind::directory);
    CHECK(listing.entries[1].path == "docs/readme.txt");
    CHECK(listing.entries[1].declared_size == 2048U);
}

TEST_CASE("Archive worker listing rejects traversal, absolute, drive, and non-canonical paths") {
    const auto rejects = [](const std::string& path) {
        auto value = Json::parse(valid_listing());
        value["entries"][1]["path"] = path;
        return std::holds_alternative<nudglet::OperationError>(
            nudglet::workers::decode_archive_worker_listing(value.dump()));
    };
    CHECK(rejects("../escape.txt"));
    CHECK(rejects("docs/../../escape.txt"));
    CHECK(rejects("/absolute.txt"));
    CHECK(rejects("C:/drive.txt"));
    CHECK(rejects("docs//double.txt"));
    CHECK(rejects("docs/./current.txt"));
    CHECK(rejects("docs/trailing/"));
    CHECK(rejects("docs/con.txt"));
    CHECK(rejects("docs/name."));
    CHECK(rejects(std::string(nudglet::workers::kArchiveWorkerMaximumEntryPathBytes + 1U, 'a')));
    CHECK(rejects("docs/ctrl\u0001byte"));
}

TEST_CASE("Archive worker listing rejects inconsistent aggregates and unknown kinds") {
    SECTION("entry count does not match the array") {
        auto value = Json::parse(valid_listing());
        value["entry_count"] = 3U;
        CHECK(std::holds_alternative<nudglet::OperationError>(
            nudglet::workers::decode_archive_worker_listing(value.dump())));
    }
    SECTION("total does not match the summed entries") {
        auto value = Json::parse(valid_listing());
        value["total_declared_bytes"] = 1U;
        CHECK(std::holds_alternative<nudglet::OperationError>(
            nudglet::workers::decode_archive_worker_listing(value.dump())));
    }
    SECTION("one entry exceeds the per-entry cap") {
        auto value = Json::parse(valid_listing());
        value["entries"][1]["size"] = nudglet::workers::kArchiveWorkerMaximumEntryBytes + 1U;
        value["total_declared_bytes"] = nudglet::workers::kArchiveWorkerMaximumEntryBytes + 1U;
        CHECK(std::holds_alternative<nudglet::OperationError>(
            nudglet::workers::decode_archive_worker_listing(value.dump())));
    }
    SECTION("summed entries exceed the total cap") {
        auto value = Json::parse(valid_listing());
        const auto each = nudglet::workers::kArchiveWorkerMaximumEntryBytes;
        value["entries"] = Json::array(
            {Json{{"path", "a"}, {"kind", "regular_file"}, {"size", each}},
             Json{{"path", "b"}, {"kind", "regular_file"}, {"size", each}},
             Json{{"path", "c"}, {"kind", "regular_file"}, {"size", each}}});
        value["entry_count"] = 3U;
        value["total_declared_bytes"] = nudglet::workers::kArchiveWorkerMaximumTotalBytes;
        CHECK(std::holds_alternative<nudglet::OperationError>(
            nudglet::workers::decode_archive_worker_listing(value.dump())));
    }
    SECTION("unknown entry kind") {
        auto value = Json::parse(valid_listing());
        value["entries"][0]["kind"] = "device_node";
        CHECK(std::holds_alternative<nudglet::OperationError>(
            nudglet::workers::decode_archive_worker_listing(value.dump())));
    }
}

TEST_CASE("Archive worker listing rejects duplicate members and malformed envelopes") {
    const auto duplicate = std::string{
        R"({"protocol_version":1,"format_name":"ZIP","format_name":"TAR","entry_count":0,)"} +
        R"("total_declared_bytes":0,"entries":[]})";
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_archive_worker_listing(duplicate)));

    auto wrong_version = Json::parse(valid_listing());
    wrong_version["protocol_version"] = 2U;
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_archive_worker_listing(wrong_version.dump())));

    auto empty_format = Json::parse(valid_listing());
    empty_format["format_name"] = "";
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_archive_worker_listing(empty_format.dump())));

    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_archive_worker_listing("[]")));
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_archive_worker_listing("")));
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_archive_worker_listing(
            std::string(nudglet::workers::kArchiveWorkerMaximumReportBytes + 1U, ' '))));
}

TEST_CASE("Archive worker listing represents an empty archive") {
    const auto payload = Json{{"protocol_version", nudglet::workers::kArchiveWorkerProtocolVersion},
                              {"format_name", "POSIX ustar"},
                              {"entry_count", 0U},
                              {"total_declared_bytes", 0U},
                              {"entries", Json::array()}}
                             .dump();
    const auto decoded = nudglet::workers::decode_archive_worker_listing(payload);
    REQUIRE(std::holds_alternative<nudglet::workers::ArchiveWorkerListing>(decoded));
    CHECK(std::get<nudglet::workers::ArchiveWorkerListing>(decoded).entries.empty());
}
