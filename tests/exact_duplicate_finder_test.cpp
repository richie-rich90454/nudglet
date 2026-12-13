// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/exact_duplicate_finder.h"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>

namespace {

using namespace nudglet::diagnostics;

class TemporaryTree final {
public:
    TemporaryTree() {
        static std::atomic<unsigned long long> sequence{0U};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        root_ = std::filesystem::temp_directory_path() /
                ("nudglet-exact-duplicates-" + std::to_string(stamp) + "-" +
                 std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed)));
        std::filesystem::create_directories(root_);
    }

    ~TemporaryTree() {
        std::error_code ignored;
        std::filesystem::remove_all(root_, ignored);
    }

    TemporaryTree(const TemporaryTree&) = delete;
    TemporaryTree& operator=(const TemporaryTree&) = delete;

    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }

    void write(std::string_view relative_path, std::string_view contents) const {
        const auto path = root_ / std::filesystem::path(std::string(relative_path));
        std::filesystem::create_directories(path.parent_path());
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        REQUIRE(output.good());
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        REQUIRE(output.good());
    }

private:
    std::filesystem::path root_;
};

template <typename T> T report_of(const nudglet::OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<T>(result));
    return std::get<T>(result);
}

template <typename T> nudglet::OperationError error_of(const nudglet::OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    return std::get<nudglet::OperationError>(result);
}

} // namespace

TEST_CASE("Exact Duplicate Finder hashes streaming candidates and confirms exact groups") {
    TemporaryTree tree;
    tree.write("docs/a.bin", "same");
    tree.write("backup/a.bin", "same");
    tree.write("docs/other.bin", "else");
    tree.write("empty-a", "");
    tree.write("empty-b", "");

    const auto report = report_of(find_exact_duplicates(tree.root()));
    REQUIRE(report.schema_version == 1U);
    REQUIRE(report.directory_entries_visited == 7U);
    REQUIRE(report.directories_seen == 2U);
    REQUIRE(report.regular_files_seen == 5U);
    REQUIRE(report.candidate_files_hashed == 5U);
    REQUIRE(report.groups.size() == 2U);
    REQUIRE(report.duplicate_file_count == 4U);
    REQUIRE(report.duplicate_bytes_reclaimable == 4U);
    REQUIRE(report.exact_comparisons == 2U);
    REQUIRE(report.content_bytes_read == 20U);
    REQUIRE(report.result_bytes > sizeof(ExactDuplicateFinderReport));

    for (const auto& group : report.groups) {
        REQUIRE(group.sha256.size() == 64U);
        REQUIRE(group.files.size() == 2U);
        REQUIRE(group.files[0].relative_path < group.files[1].relative_path);
        REQUIRE(group.files[0].size_bytes == group.size_bytes);
        REQUIRE(group.files[1].size_bytes == group.size_bytes);
    }
}

TEST_CASE("Exact Duplicate Finder returns an empty report without hashing unique sizes") {
    TemporaryTree tree;
    tree.write("one.txt", "one");
    tree.write("two.txt", "two bytes");

    const auto report = report_of(find_exact_duplicates(tree.root()));
    REQUIRE(report.groups.empty());
    REQUIRE(report.regular_files_seen == 2U);
    REQUIRE(report.candidate_files_hashed == 0U);
    REQUIRE(report.content_bytes_read == 0U);
}

TEST_CASE("Exact Duplicate Finder enforces read limits before scanning file content") {
    TemporaryTree tree;
    tree.write("one", "long");
    tree.write("two", "long");
    ExactDuplicateFinderOptions options;
    options.maximum_read_bytes = 2U;

    const auto error = error_of(find_exact_duplicates(tree.root(), options));
    REQUIRE(error.code == nudglet::OperationErrorCode::invalid_input);
}

TEST_CASE("Exact Duplicate Finder enforces entry and report limits") {
    TemporaryTree tree;
    tree.write("one", "same");
    tree.write("two", "same");

    ExactDuplicateFinderOptions entry_limited;
    entry_limited.maximum_entries = 1U;
    REQUIRE(error_of(find_exact_duplicates(tree.root(), entry_limited)).code ==
            nudglet::OperationErrorCode::invalid_input);

    ExactDuplicateFinderOptions report_limited;
    report_limited.maximum_result_bytes = 512U;
    REQUIRE(error_of(find_exact_duplicates(tree.root(), report_limited)).code ==
            nudglet::OperationErrorCode::invalid_input);
}

#ifndef _WIN32
TEST_CASE("Exact Duplicate Finder never follows or reports symbolic links") {
    TemporaryTree tree;
    tree.write("inside", "same");
    tree.write("outside", "same");
    std::filesystem::create_symlink(tree.root() / "outside", tree.root() / "linked-file");

    const auto report = report_of(find_exact_duplicates(tree.root()));
    REQUIRE(report.excluded_symlink_or_reparse_count == 1U);
    REQUIRE(report.groups.size() == 1U);
    REQUIRE(report.groups[0].files.size() == 2U);
    for (const auto& file : report.groups[0].files) {
        REQUIRE(file.relative_path != "linked-file");
    }
}
#endif

TEST_CASE("Exact Duplicate Finder honors cancellation before traversing") {
    TemporaryTree tree;
    std::stop_source cancellation;
    cancellation.request_stop();

    const auto error = error_of(find_exact_duplicates(tree.root(), {}, cancellation.get_token()));
    REQUIRE(error.code == nudglet::OperationErrorCode::cancelled);
}

