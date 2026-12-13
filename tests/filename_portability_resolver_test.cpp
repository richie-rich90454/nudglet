// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/filename_portability_resolver.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <stdexcept>
#include <system_error>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::diagnostics::DriveTarget;
using nudglet::diagnostics::FilenamePortabilityChange;
using nudglet::diagnostics::FilenamePortabilityOptions;
using nudglet::diagnostics::FilenamePortabilityReport;
using nudglet::diagnostics::filename_collision_keys;
using nudglet::diagnostics::preview_filename_portability;

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic<unsigned long long> next_id{};
        const auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("nudglet-filename-portability-" + std::to_string(timestamp) + "-" +
                 std::to_string(next_id.fetch_add(1U, std::memory_order_relaxed)));
        std::error_code ec;
        if (!std::filesystem::create_directory(path_, ec) || ec) {
            throw std::filesystem::filesystem_error("Could not create a filename portability test directory", path_, ec);
        }
    }

    ~TemporaryDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    void write(const std::filesystem::path& relative, std::string_view contents = "sample") const {
        const auto destination = path_ / relative;
        std::filesystem::create_directories(destination.parent_path());
        std::ofstream output(destination, std::ios::binary);
        if (!output) {
            throw std::runtime_error("Could not create a filename portability test file");
        }
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        if (!output) {
            throw std::runtime_error("Could not write a filename portability test file");
        }
    }

private:
    std::filesystem::path path_;
};

[[nodiscard]] bool has_reason(const FilenamePortabilityChange& change, std::string_view reason) {
    for (const auto& item : change.reasons) {
        if (item == reason) return true;
    }
    return false;
}

TEST_CASE("filename collision keys normalize to NFC and use target Unicode case folding") {
    const auto decomposed = filename_collision_keys("e\xCC\x81.txt", DriveTarget::windows);
    const auto composed = filename_collision_keys("\xC3\xA9.txt", DriveTarget::windows);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::FilenameCollisionKeys>(decomposed));
    REQUIRE(std::holds_alternative<nudglet::diagnostics::FilenameCollisionKeys>(composed));
    const auto& decomposed_keys = std::get<nudglet::diagnostics::FilenameCollisionKeys>(decomposed);
    const auto& composed_keys = std::get<nudglet::diagnostics::FilenameCollisionKeys>(composed);
    CHECK(decomposed_keys.normalized_nfc == composed_keys.normalized_nfc);
    CHECK(decomposed_keys.target_comparison_key == composed_keys.target_comparison_key);

    const auto insensitive = filename_collision_keys("Stra\xC3\x9F" "e", DriveTarget::fat32);
    const auto expanded = filename_collision_keys("STRASSE", DriveTarget::fat32);
    const auto sensitive = filename_collision_keys("Stra\xC3\x9F" "e", DriveTarget::linux);
    const auto sensitive_upper = filename_collision_keys("STRASSE", DriveTarget::linux);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::FilenameCollisionKeys>(insensitive));
    REQUIRE(std::holds_alternative<nudglet::diagnostics::FilenameCollisionKeys>(expanded));
    REQUIRE(std::holds_alternative<nudglet::diagnostics::FilenameCollisionKeys>(sensitive));
    REQUIRE(std::holds_alternative<nudglet::diagnostics::FilenameCollisionKeys>(sensitive_upper));
    CHECK(std::get<nudglet::diagnostics::FilenameCollisionKeys>(insensitive).target_comparison_key ==
          std::get<nudglet::diagnostics::FilenameCollisionKeys>(expanded).target_comparison_key);
    CHECK(std::get<nudglet::diagnostics::FilenameCollisionKeys>(sensitive).target_comparison_key !=
          std::get<nudglet::diagnostics::FilenameCollisionKeys>(sensitive_upper).target_comparison_key);
    CHECK(std::holds_alternative<OperationError>(filename_collision_keys("name", static_cast<DriveTarget>(99))));
}

TEST_CASE("filename portability preview proposes safe directory and descendant names without changing inputs") {
#if defined(_WIN32)
    SKIP("A colon cannot be created in a Windows filename.");
#else
    TemporaryDirectory temporary;
    temporary.write(std::filesystem::u8path("bad:directory/report.txt"));
    FilenamePortabilityOptions options;
    options.target = DriveTarget::windows;

    const auto result = preview_filename_portability(temporary.path(), options);
    REQUIRE(std::holds_alternative<FilenamePortabilityReport>(result));
    const auto& report = std::get<FilenamePortabilityReport>(result);
    REQUIRE(report.entries_scanned == 2U);
    REQUIRE(report.directories_scanned == 1U);
    REQUIRE(report.files_scanned == 1U);
    REQUIRE(report.changes.size() == 2U);

    const auto directory = std::find_if(report.changes.begin(), report.changes.end(), [](const auto& change) {
        return change.is_directory;
    });
    const auto descendant = std::find_if(report.changes.begin(), report.changes.end(), [](const auto& change) {
        return change.current_relative_path == "bad:directory/report.txt";
    });
    REQUIRE(directory != report.changes.end());
    REQUIRE(descendant != report.changes.end());
    CHECK(directory->proposed_relative_path == "bad_directory");
    CHECK(descendant->proposed_relative_path == "bad_directory/report.txt");
    CHECK(has_reason(*directory, "invalid_character_replaced"));
    CHECK(has_reason(*descendant, "parent_directory_renamed"));
    CHECK(std::filesystem::exists(temporary.path() / std::filesystem::u8path("bad:directory/report.txt")));
    CHECK_FALSE(std::filesystem::exists(temporary.path() / "bad_directory"));
#endif
}

TEST_CASE("filename portability preview resolves target collisions deterministically") {
    TemporaryDirectory temporary;
    temporary.write("Alpha.txt", "first");
    const auto second_spelling = temporary.path() / "alpha.txt";
    if (std::filesystem::exists(second_spelling)) {
        SKIP("The host filesystem cannot represent two names that differ only by case.");
    }
    temporary.write("alpha.txt", "second");

    FilenamePortabilityOptions options;
    options.target = DriveTarget::windows;
    const auto first_result = preview_filename_portability(temporary.path(), options);
    const auto second_result = preview_filename_portability(temporary.path(), options);
    REQUIRE(std::holds_alternative<FilenamePortabilityReport>(first_result));
    REQUIRE(std::holds_alternative<FilenamePortabilityReport>(second_result));
    const auto& first = std::get<FilenamePortabilityReport>(first_result);
    const auto& second = std::get<FilenamePortabilityReport>(second_result);
    REQUIRE(first.changes.size() == 1U);
    REQUIRE(second.changes.size() == 1U);
    CHECK(first.changes.front().current_relative_path == "alpha.txt");
    CHECK(first.changes.front().proposed_relative_path == "alpha (2).txt");
    CHECK(first.changes.front().proposed_relative_path == second.changes.front().proposed_relative_path);
    CHECK(std::filesystem::exists(temporary.path() / "Alpha.txt"));
    CHECK(std::filesystem::exists(temporary.path() / "alpha.txt"));
}

TEST_CASE("filename portability preview enforces limits and cancellation") {
    TemporaryDirectory temporary;
    temporary.write("one.txt");
    temporary.write("two.txt");
    FilenamePortabilityOptions options;

    options.maximum_entries = 1U;
    CHECK(std::holds_alternative<OperationError>(preview_filename_portability(temporary.path(), options)));
    options = {};
    options.maximum_findings = 0U;
    CHECK(std::holds_alternative<OperationError>(preview_filename_portability(temporary.path(), options)));
    options = {};
    std::stop_source cancelled;
    cancelled.request_stop();
    const auto cancelled_result = preview_filename_portability(temporary.path(), options, cancelled.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled_result));
    CHECK(std::get<OperationError>(cancelled_result).code == nudglet::OperationErrorCode::cancelled);
}

TEST_CASE("filename portability preview rejects a missing root and never follows a link root") {
    TemporaryDirectory temporary;
    CHECK(std::holds_alternative<OperationError>(preview_filename_portability(temporary.path() / "missing")));

    const auto link = temporary.path() / "root-link";
    std::error_code ec;
    std::filesystem::create_directory_symlink(temporary.path(), link, ec);
    if (ec) {
        SKIP("The host does not allow creating directory symlinks for this test.");
    }
    CHECK(std::holds_alternative<OperationError>(preview_filename_portability(link)));
}

} // namespace
