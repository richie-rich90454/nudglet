// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/exact_duplicate_finder.h"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>

namespace {

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic<unsigned long long> sequence{0U};
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("nudglet-exact-duplicate-report-" + std::to_string(stamp) + "-" +
                 std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed)));
        std::filesystem::create_directories(path_);
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    void write(std::string_view relative, std::string_view bytes) const {
        const auto path = path_ / std::filesystem::path(std::string(relative));
        std::filesystem::create_directories(path.parent_path());
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        REQUIRE(output.good());
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        REQUIRE(output.good());
    }

private:
    std::filesystem::path path_;
};

} // namespace

TEST_CASE("Exact duplicate report contains only review metadata and leaves source files unchanged") {
    TemporaryDirectory tree;
    constexpr std::string_view private_payload = "PRIVATE-CONTENT-THAT-MUST-NOT-ENTER-THE-REPORT";
    tree.write("copies/first.bin", private_payload);
    tree.write("copies/second.bin", private_payload);

    const auto first = tree.path() / "copies" / "first.bin";
    const auto second = tree.path() / "copies" / "second.bin";
    const auto result = nudglet::diagnostics::find_exact_duplicates(tree.path());

    REQUIRE(std::holds_alternative<nudglet::diagnostics::ExactDuplicateFinderReport>(result));
    const auto& report = std::get<nudglet::diagnostics::ExactDuplicateFinderReport>(result);
    REQUIRE(report.groups.size() == 1U);
    REQUIRE(report.groups.front().files.size() == 2U);
    CHECK(report.groups.front().files[0].relative_path == "copies/first.bin");
    CHECK(report.groups.front().files[1].relative_path == "copies/second.bin");
    CHECK(report.groups.front().files[0].relative_path.find(tree.path().string()) == std::string::npos);
    CHECK(report.groups.front().sha256.size() == 64U);
    CHECK(report.groups.front().size_bytes == private_payload.size());
    CHECK(report.duplicate_file_count == 2U);
    CHECK(report.duplicate_bytes_reclaimable == private_payload.size());

    // The public report schema contains paths, sizes, hashes, and aggregate counts only.
    for (const auto& group : report.groups) {
        for (const auto& file : group.files) {
            CHECK(file.relative_path.find(private_payload) == std::string::npos);
        }
    }
    REQUIRE(std::filesystem::exists(first));
    REQUIRE(std::filesystem::exists(second));
    std::ifstream first_input(first, std::ios::binary);
    std::ifstream second_input(second, std::ios::binary);
    const std::string first_contents(std::istreambuf_iterator<char>{first_input},
                                     std::istreambuf_iterator<char>{});
    const std::string second_contents(std::istreambuf_iterator<char>{second_input},
                                      std::istreambuf_iterator<char>{});
    CHECK(first_contents == private_payload);
    CHECK(second_contents == private_payload);
}

