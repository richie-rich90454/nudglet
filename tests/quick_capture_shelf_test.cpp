// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workflows/quick_capture_shelf.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <string>
#include <variant>

namespace {

using namespace std::chrono_literals;
using nudglet::OperationError;
using nudglet::workflows::QuickCaptureShelf;
using nudglet::workflows::QuickShelfAddRequest;
using nudglet::workflows::QuickShelfItemKind;
using nudglet::workflows::add_quick_shelf_item;
using nudglet::workflows::prune_quick_shelf;
using nudglet::workflows::remove_quick_shelf_item;
using nudglet::workflows::retain_quick_shelf_item;

TEST_CASE("quick shelf keeps temporary text and file references with bounded retention") {
    QuickCaptureShelf shelf;
    const auto now = std::chrono::system_clock::time_point{} + 100s;
    const auto text = add_quick_shelf_item(shelf,
        QuickShelfAddRequest{QuickShelfItemKind::text, "Note", "text/plain", std::string("local note"), 5s, false}, now);
    REQUIRE(std::holds_alternative<std::string>(text));
    const auto file = add_quick_shelf_item(shelf,
        QuickShelfAddRequest{QuickShelfItemKind::file, "Report", "application/pdf", std::filesystem::path("report.pdf"), 20s, false}, now);
    REQUIRE(std::holds_alternative<std::string>(file));
    REQUIRE(shelf.items.size() == 2U);
    REQUIRE(shelf.items[0].expires_at == now + 5s);
    REQUIRE(shelf.items[0].explicitly_retained == false);
    REQUIRE(std::holds_alternative<std::filesystem::path>(shelf.items[1].payload));

    const auto retained = retain_quick_shelf_item(shelf, std::get<std::string>(file), 30s, now + 1s);
    REQUIRE(std::get<bool>(retained));
    REQUIRE(shelf.items[1].explicitly_retained);
    REQUIRE(shelf.items[1].expires_at == now + 31s);

    const auto pruned = prune_quick_shelf(shelf, now + 6s);
    REQUIRE(pruned.removed_count == 1U);
    REQUIRE(pruned.remaining_count == 1U);
}

TEST_CASE("quick shelf removes items and rejects excessive retention and content") {
    QuickCaptureShelf shelf;
    const auto now = std::chrono::system_clock::time_point{} + 200s;
    const auto invalid_retention = add_quick_shelf_item(shelf,
        QuickShelfAddRequest{QuickShelfItemKind::url, "URL", "text/uri-list", std::string("https://example.test"),
                             nudglet::workflows::kQuickShelfMaximumRetention + 1s, false}, now);
    REQUIRE(std::holds_alternative<OperationError>(invalid_retention));
    const auto invalid_payload = add_quick_shelf_item(shelf,
        QuickShelfAddRequest{QuickShelfItemKind::file, "File", "application/octet-stream", std::string("not a path"), 1h, false}, now);
    REQUIRE(std::holds_alternative<OperationError>(invalid_payload));

    const auto added = add_quick_shelf_item(shelf,
        QuickShelfAddRequest{QuickShelfItemKind::operation_result, "Result", "text/plain", std::string("done"), 1h, false}, now);
    REQUIRE(std::holds_alternative<std::string>(added));
    const auto removed = remove_quick_shelf_item(shelf, std::get<std::string>(added));
    REQUIRE(std::get<bool>(removed));
    REQUIRE(shelf.items.empty());
}

TEST_CASE("quick shelf validates URL captures and keeps their normalized value") {
    QuickCaptureShelf shelf;
    const auto now = std::chrono::system_clock::time_point{} + 300s;
    const auto valid = add_quick_shelf_item(
        shelf, QuickShelfAddRequest{QuickShelfItemKind::url, "Example", "text/uri-list",
                                    std::string("HTTPS://Example.test:443/a/../b?keep=1"), 1h, false}, now);
    REQUIRE(std::holds_alternative<std::string>(valid));
    REQUIRE(std::get<std::string>(shelf.items.front().payload) == "https://example.test/b?keep=1");

    const auto malformed = add_quick_shelf_item(
        shelf, QuickShelfAddRequest{QuickShelfItemKind::url, "Invalid", "text/uri-list",
                                    std::string("javascript:alert(1)"), 1h, false}, now);
    CHECK(std::holds_alternative<OperationError>(malformed));
    const auto credentialed = add_quick_shelf_item(
        shelf, QuickShelfAddRequest{QuickShelfItemKind::url, "Credentialed", "text/uri-list",
                                    std::string("https://user:secret@example.test/"), 1h, false}, now);
    CHECK(std::holds_alternative<OperationError>(credentialed));
    CHECK(shelf.items.size() == 1U);
}

} // namespace
