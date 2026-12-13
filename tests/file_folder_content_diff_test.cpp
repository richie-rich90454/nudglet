// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/file_folder_content_diff.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::FileFolderDiffKind;
using nudglet::diagnostics::FileFolderDiffReport;
using nudglet::diagnostics::compare_file_folder_trees;

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic_uint64_t sequence{};
        const auto base = std::filesystem::temp_directory_path();
        for (std::size_t attempt = 0U; attempt < 100U; ++attempt) {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = base / ("nudglet-file-folder-diff-" + std::to_string(stamp) + "-" +
                            std::to_string(sequence.fetch_add(1U)));
            std::error_code error;
            if (std::filesystem::create_directories(path_, error)) return;
        }
        throw std::filesystem::filesystem_error("Could not create a temporary tree comparison directory", path_,
                                                std::make_error_code(std::errc::file_exists));
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    void write(const std::filesystem::path& tree, std::string_view relative, std::string_view content) const {
        const auto destination = path_ / tree / std::filesystem::u8path(std::string(relative));
        std::filesystem::create_directories(destination.parent_path());
        std::ofstream output(destination, std::ios::binary);
        if (!output) {
            throw std::filesystem::filesystem_error("Could not create a tree comparison fixture", destination,
                                                    std::make_error_code(std::errc::io_error));
        }
        output.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!output) {
            throw std::filesystem::filesystem_error("Could not finish a tree comparison fixture", destination,
                                                    std::make_error_code(std::errc::io_error));
        }
    }

    [[nodiscard]] std::string read(const std::filesystem::path& tree, std::string_view relative) const {
        std::ifstream input(path_ / tree / std::filesystem::u8path(std::string(relative)), std::ios::binary);
        if (!input) throw std::filesystem::filesystem_error("Could not read a tree comparison fixture",
            path_ / tree / std::filesystem::u8path(std::string(relative)),
            std::make_error_code(std::errc::io_error));
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }

private:
    std::filesystem::path path_;
};

FileFolderDiffReport report_of(const OperationResult<FileFolderDiffReport>& result) {
    REQUIRE(std::holds_alternative<FileFolderDiffReport>(result));
    return std::get<FileFolderDiffReport>(result);
}

OperationError error_of(const OperationResult<FileFolderDiffReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

TEST_CASE("File and Folder Content Diff classifies additions, removals, changes, and exact renames") {
    TemporaryDirectory temporary;
    temporary.write("left", "changed.txt", "before contents");
    temporary.write("left", "removed.txt", "removed contents");
    temporary.write("left", "rename-before.bin", "identical rename payload");
    temporary.write("left", "nested/old.txt", "nested removal");
    temporary.write("right", "changed.txt", "after contents");
    temporary.write("right", "added.txt", "added contents");
    temporary.write("right", "rename-after.bin", "identical rename payload");
    temporary.write("right", "nested/new.txt", "nested addition");

    const auto report = report_of(compare_file_folder_trees(temporary.path() / "left", temporary.path() / "right"));
    CHECK(report.added_count == 2U);
    CHECK(report.removed_count == 2U);
    CHECK(report.changed_count == 1U);
    CHECK(report.renamed_count == 1U);
    CHECK(report.left_file_count == 4U);
    CHECK(report.right_file_count == 4U);
    REQUIRE(report.changes.size() == 6U);
    CHECK(report.changes.front().path == "added.txt");
    CHECK(report.changes.front().kind == FileFolderDiffKind::added);

    const auto changed = std::find_if(report.changes.begin(), report.changes.end(), [](const auto& item) {
        return item.path == "changed.txt";
    });
    REQUIRE(changed != report.changes.end());
    CHECK(changed->kind == FileFolderDiffKind::changed);
    CHECK(changed->contents_changed);
    const auto renamed = std::find_if(report.changes.begin(), report.changes.end(), [](const auto& item) {
        return item.kind == FileFolderDiffKind::renamed;
    });
    REQUIRE(renamed != report.changes.end());
    CHECK(renamed->path == "rename-after.bin");
    REQUIRE(renamed->previous_path.has_value());
    CHECK(*renamed->previous_path == "rename-before.bin");

    CHECK(temporary.read("left", "changed.txt") == "before contents");
    CHECK(temporary.read("right", "changed.txt") == "after contents");
}

TEST_CASE("File and Folder Content Diff rejects invalid roots, limits, and pre-cancelled work") {
    TemporaryDirectory temporary;
    temporary.write("left", "one.txt", "one");
    temporary.write("left", "two.txt", "two");
    temporary.write("right", "one.txt", "one");

    auto options = nudglet::diagnostics::FileFolderDiffOptions{};
    options.maximum_entries_per_tree = 1U;
    const auto limited = compare_file_folder_trees(temporary.path() / "left", temporary.path() / "right", options);
    REQUIRE(std::holds_alternative<OperationError>(limited));
    CHECK(error_of(limited).code == OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = compare_file_folder_trees(temporary.path() / "left", temporary.path() / "right", {},
                                                       cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    CHECK(error_of(cancelled).code == OperationErrorCode::cancelled);

    const auto missing = compare_file_folder_trees(temporary.path() / "missing", temporary.path() / "right");
    CHECK(std::holds_alternative<OperationError>(missing));
}

} // namespace
