// SPDX-License-Identifier: GPL-3.0-only
#include "archive_inspector_fixture.h"

#include "nudglet/diagnostics/archive_inspector.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("nudglet-archive-inspector-" + std::to_string(nonce));
        std::filesystem::create_directory(path_);
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
private:
    std::filesystem::path path_;
};

} // namespace

TEST_CASE("archive inspector reads bounded member data and extracts only selected files") {
    using namespace nudglet::diagnostics;
    const auto bytes = archive_inspector_fixture::make_tar("folder/note.txt", "safe content");
    const auto inspected = inspect_archive(bytes);
    REQUIRE(std::holds_alternative<ArchiveInspectorReport>(inspected));
    const auto& report = std::get<ArchiveInspectorReport>(inspected);
    REQUIRE(report.entries.size() == 1U);
    CHECK(report.entries[0].path == "folder/note.txt");
    CHECK(report.entries[0].safe_relative_path);
    CHECK(report.entries[0].extractable);
    CHECK(report.total_verified_bytes == std::string_view("safe content").size());

    TemporaryDirectory destination;
    const std::vector<std::size_t> selection{0U};
    const auto extracted = extract_archive_entries(bytes, selection, destination.path());
    REQUIRE(std::holds_alternative<ArchiveExtractionReport>(extracted));
    const auto output = destination.path() / "folder" / "note.txt";
    std::ifstream stream(output, std::ios::binary);
    REQUIRE(stream.good());
    const std::string content((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    CHECK(content == "safe content");

    const auto repeated = extract_archive_entries(bytes, selection, destination.path());
    CHECK(std::holds_alternative<nudglet::OperationError>(repeated));
    std::ifstream preserved(output, std::ios::binary);
    const std::string preserved_content((std::istreambuf_iterator<char>(preserved)), std::istreambuf_iterator<char>());
    CHECK(preserved_content == "safe content");
}

TEST_CASE("archive inspector marks traversal member paths as non-extractable") {
    using namespace nudglet::diagnostics;
    const auto bytes = archive_inspector_fixture::make_tar("../outside.txt", "blocked");
    const auto inspected = inspect_archive(bytes);
    REQUIRE(std::holds_alternative<ArchiveInspectorReport>(inspected));
    const auto& report = std::get<ArchiveInspectorReport>(inspected);
    REQUIRE(report.entries.size() == 1U);
    CHECK_FALSE(report.entries[0].safe_relative_path);
    CHECK_FALSE(report.entries[0].extractable);
    TemporaryDirectory destination;
    const std::vector<std::size_t> selection{0U};
    const auto extracted = extract_archive_entries(bytes, selection, destination.path());
    CHECK(std::holds_alternative<nudglet::OperationError>(extracted));
}
