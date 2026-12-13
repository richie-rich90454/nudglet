// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/scan_batch_deskewer_output.h"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using nudglet::desktop::ScanBatchPagePublishResult;
using nudglet::desktop::write_scan_batch_page_ppm;
using nudglet::diagnostics::ScanPageDeskewResult;

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic<std::uint64_t> sequence{};
        path_ = std::filesystem::temp_directory_path() /
            ("nudglet-deskewer-output-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
             std::to_string(sequence.fetch_add(1U)));
        std::error_code error;
        if (!std::filesystem::create_directory(path_, error) || error)
            throw std::runtime_error("The deskewer output test directory could not be created.");
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

[[nodiscard]] std::string read_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

[[nodiscard]] bool has_private_staging_file(const std::filesystem::path& directory) {
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        if (entry.path().filename().string().starts_with(".nudglet-scan-page-")) return true;
    }
    return false;
}

TEST_CASE("Deskewer PPM output is complete before atomic no-overwrite publication") {
    TemporaryDirectory temporary;
    const auto destination = temporary.path() / "reviewed.ppm";
    ScanPageDeskewResult page;
    page.output_width = 2U;
    page.output_height = 2U;
    page.preview_rgba = {
        255U, 0U, 0U, 255U, 0U, 0U, 255U, 0U,
        0U, 255U, 0U, 128U, 12U, 34U, 56U, 255U,
    };

    const auto written = write_scan_batch_page_ppm(destination, page);
    REQUIRE(written.success);
    CHECK_FALSE(written.cancelled);
    CHECK(written.bytes == std::string("P6\n2 2\n255\n").size() + 12U);
    std::string expected = "P6\n2 2\n255\n";
    constexpr std::array<std::uint8_t, 12U> pixels{
        255U, 0U, 0U, 255U, 255U, 255U,
        127U, 255U, 127U, 12U, 34U, 56U,
    };
    expected.append(reinterpret_cast<const char*>(pixels.data()), pixels.size());
    CHECK(read_file(destination) == expected);
    CHECK_FALSE(has_private_staging_file(temporary.path()));

    const auto rejected = write_scan_batch_page_ppm(destination, page);
    CHECK_FALSE(rejected.success);
    CHECK(read_file(destination).starts_with("P6\n2 2\n255\n"));
    CHECK_FALSE(has_private_staging_file(temporary.path()));
}

TEST_CASE("Cancelling substantial deskewer PPM output removes the private file before publication") {
    TemporaryDirectory temporary;
    const auto destination = temporary.path() / "cancelled.ppm";
    constexpr std::uint32_t dimension = 4'096U;
    constexpr std::size_t pixels = static_cast<std::size_t>(dimension) * dimension;
    ScanPageDeskewResult page;
    page.output_width = dimension;
    page.output_height = dimension;
    page.preview_rgba.assign(pixels * 4U, 0x7fU);

    std::stop_source cancellation;
    std::atomic_bool finished{};
    ScanBatchPagePublishResult result;
    std::jthread worker([&] {
        result = write_scan_batch_page_ppm(destination, page, cancellation.get_token());
        finished.store(true, std::memory_order_release);
    });

    bool observed_partial_staging = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!finished.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline) {
        for (const auto& entry : std::filesystem::directory_iterator(temporary.path())) {
            if (!entry.path().filename().string().starts_with(".nudglet-scan-page-")) continue;
            std::error_code error;
            const auto size = std::filesystem::file_size(entry.path(), error);
            if (!error && size > (1U << 20U) && !std::filesystem::exists(destination)) {
                observed_partial_staging = true;
                cancellation.request_stop();
                break;
            }
        }
        if (observed_partial_staging) break;
        std::this_thread::yield();
    }
    if (!observed_partial_staging) cancellation.request_stop();
    worker.join();

    REQUIRE(observed_partial_staging);
    CHECK_FALSE(result.success);
    CHECK(result.cancelled);
    CHECK_FALSE(std::filesystem::exists(destination));
    CHECK_FALSE(has_private_staging_file(temporary.path()));
}

} // namespace
