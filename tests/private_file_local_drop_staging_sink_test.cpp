// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/private_file_local_drop_staging_sink.h"

#include <catch2/catch_test_macros.hpp>
#include <openssl/evp.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationResult;
using nudglet::diagnostics::LocalDropManifest;
using nudglet::diagnostics::PrivateFileLocalDropStagingSink;

template <typename T> T take_value(OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<T>(result));
    return std::get<T>(std::move(result));
}

class TemporaryDirectory final {
  public:
    TemporaryDirectory() {
        static std::atomic_uint64_t next_id{};
        const auto base = std::filesystem::canonical(std::filesystem::temp_directory_path());
        for (std::size_t attempt = 0U; attempt < 100U; ++attempt) {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = base / ("nudglet-local-drop-stage-" + std::to_string(stamp) + "-" +
                            std::to_string(next_id.fetch_add(1U)));
            std::error_code filesystem_error;
            if (std::filesystem::create_directory(path_, filesystem_error)) return;
        }
        throw std::filesystem::filesystem_error("Could not create a staging test directory", path_,
                                                std::make_error_code(std::errc::file_exists));
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    [[nodiscard]] std::string read(std::string_view name) const {
        std::ifstream input(path_ / std::filesystem::path(name), std::ios::binary);
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }

    [[nodiscard]] std::size_t entries() const {
        return static_cast<std::size_t>(std::distance(std::filesystem::directory_iterator(path_),
                                                      std::filesystem::directory_iterator{}));
    }

  private:
    std::filesystem::path path_;
};

[[nodiscard]] std::array<std::uint8_t, 32> sha256(std::string_view bytes) {
    std::array<std::uint8_t, 32> digest{};
    unsigned int digest_size = 0U;
    REQUIRE(EVP_Digest(bytes.data(), bytes.size(), digest.data(), &digest_size, EVP_sha256(), nullptr) == 1);
    REQUIRE(digest_size == digest.size());
    return digest;
}

[[nodiscard]] LocalDropManifest manifest_for(std::string name, std::string_view bytes) {
    LocalDropManifest manifest;
    manifest.payload_kind = LocalDropManifest::PayloadKind::file;
    manifest.display_name = std::move(name);
    manifest.media_type = "application/octet-stream";
    manifest.total_bytes = bytes.size();
    manifest.sha256 = sha256(bytes);
    return manifest;
}

[[nodiscard]] std::vector<std::uint8_t> as_bytes(std::string_view bytes) {
    return {reinterpret_cast<const std::uint8_t*>(bytes.data()),
            reinterpret_cast<const std::uint8_t*>(bytes.data()) + bytes.size()};
}

TEST_CASE("Private Local Drop staging publishes the verified file under a safe basename") {
    TemporaryDirectory directory;
    constexpr std::string_view payload = "private local drop payload";
    auto sink_result = PrivateFileLocalDropStagingSink::create(directory.path());
    auto sink = take_value(sink_result);
    auto manifest = manifest_for("nested/path/received?.txt", payload);
    auto begun = sink->begin(manifest);
    REQUIRE(take_value(begun));
    const auto bytes = as_bytes(payload);
    auto appended = sink->append(bytes);
    REQUIRE(take_value(appended));
    auto committed = sink->commit();
    REQUIRE(take_value(committed));

    REQUIRE(sink->committed_path().has_value());
    CHECK(*sink->committed_path() == directory.path() / "received_.txt");
    CHECK(directory.read("received_.txt") == payload);
    CHECK(directory.entries() == 1U);
#if !defined(_WIN32)
    const auto permissions = std::filesystem::status(*sink->committed_path()).permissions();
    CHECK((permissions & (std::filesystem::perms::group_all | std::filesystem::perms::others_all)) ==
          std::filesystem::perms::none);
#endif
}

TEST_CASE("Private Local Drop staging rejects overwrite and preserves the first committed file") {
    TemporaryDirectory directory;
    constexpr std::string_view original = "original bytes";
    const auto manifest = manifest_for("same.bin", original);

    auto first_result = PrivateFileLocalDropStagingSink::create(directory.path());
    auto first = take_value(first_result);
    auto first_begin = first->begin(manifest);
    REQUIRE(take_value(first_begin));
    const auto original_bytes = as_bytes(original);
    auto first_append = first->append(original_bytes);
    REQUIRE(take_value(first_append));
    auto first_commit = first->commit();
    REQUIRE(take_value(first_commit));

    auto second_result = PrivateFileLocalDropStagingSink::create(directory.path());
    auto second = take_value(second_result);
    auto second_begin = second->begin(manifest);
    REQUIRE(take_value(second_begin));
    auto second_append = second->append(original_bytes);
    REQUIRE(take_value(second_append));
    auto second_commit = second->commit();
    CHECK(std::holds_alternative<OperationError>(second_commit));
    CHECK_FALSE(second->committed_path().has_value());
    CHECK(directory.read("same.bin") == original);
    CHECK(directory.entries() == 1U);
}

TEST_CASE("Private Local Drop staging enforces exact size and SHA-256 and discards failures") {
    TemporaryDirectory directory;
    auto sink_result = PrivateFileLocalDropStagingSink::create(directory.path(), 8U);
    auto sink = take_value(sink_result);
    auto manifest = manifest_for("digest.bin", "abc");
    auto begun = sink->begin(manifest);
    REQUIRE(take_value(begun));
    const auto too_many = as_bytes("abcd");
    auto overflow = sink->append(too_many);
    CHECK(std::holds_alternative<OperationError>(overflow));
    CHECK(directory.entries() == 0U);

    auto mismatch_result = PrivateFileLocalDropStagingSink::create(directory.path(), 8U);
    auto mismatch = take_value(mismatch_result);
    manifest.display_name = "mismatch.bin";
    manifest.sha256[0] ^= 0x01U;
    auto mismatch_begin = mismatch->begin(manifest);
    REQUIRE(take_value(mismatch_begin));
    const auto content = as_bytes("abc");
    auto mismatch_append = mismatch->append(content);
    REQUIRE(take_value(mismatch_append));
    auto mismatch_commit = mismatch->commit();
    CHECK(std::holds_alternative<OperationError>(mismatch_commit));
    CHECK_FALSE(mismatch->committed_path().has_value());
    CHECK(directory.entries() == 0U);

    auto short_result = PrivateFileLocalDropStagingSink::create(directory.path(), 8U);
    auto short_sink = take_value(short_result);
    manifest.display_name = "short.bin";
    manifest.sha256 = sha256("abc");
    auto short_begin = short_sink->begin(manifest);
    REQUIRE(take_value(short_begin));
    const auto only_two = as_bytes("ab");
    auto short_append = short_sink->append(only_two);
    REQUIRE(take_value(short_append));
    auto short_commit = short_sink->commit();
    CHECK(std::holds_alternative<OperationError>(short_commit));
    CHECK(directory.entries() == 0U);
}

TEST_CASE("Private Local Drop staging discard removes the uncommitted private artifact") {
    TemporaryDirectory directory;
    auto sink_result = PrivateFileLocalDropStagingSink::create(directory.path());
    auto sink = take_value(sink_result);
    auto manifest = manifest_for("cancelled.bin", "pending");
    auto begun = sink->begin(manifest);
    REQUIRE(take_value(begun));
    const auto bytes = as_bytes("pend");
    auto appended = sink->append(bytes);
    REQUIRE(take_value(appended));
    CHECK(directory.entries() == 1U);
    sink->discard();
    CHECK(directory.entries() == 0U);
    CHECK_FALSE(sink->committed_path().has_value());
}

TEST_CASE("Private Local Drop staging cancellation is safe when append overlaps discard") {
    TemporaryDirectory directory;
    constexpr std::size_t payload_size = 8U << 20U;
    std::vector<std::uint8_t> payload(payload_size, static_cast<std::uint8_t>('x'));
    const std::string_view payload_view(reinterpret_cast<const char*>(payload.data()), payload.size());
    auto sink_result = PrivateFileLocalDropStagingSink::create(directory.path(), payload_size);
    auto sink = take_value(sink_result);
    auto manifest = manifest_for("concurrent-cancel.bin", payload_view);
    auto begun = sink->begin(manifest);
    REQUIRE(take_value(begun));

    std::atomic<bool> append_entered{false};
    std::thread appender([&] {
        append_entered.store(true, std::memory_order_release);
        (void)sink->append(payload);
    });
    while (!append_entered.load(std::memory_order_acquire)) std::this_thread::yield();
    sink->discard();
    appender.join();

    CHECK(directory.entries() == 0U);
    CHECK_FALSE(sink->committed_path().has_value());
}

TEST_CASE("Private Local Drop staging rejects relative and linked destination paths") {
    auto relative_result = PrivateFileLocalDropStagingSink::create("relative-output");
    CHECK(std::holds_alternative<OperationError>(relative_result));

    TemporaryDirectory directory;
    const auto real_directory = directory.path() / "real";
    std::filesystem::create_directory(real_directory);
    const auto linked_directory = directory.path() / "linked";
    std::error_code link_error;
    std::filesystem::create_directory_symlink(real_directory, linked_directory, link_error);
    if (!link_error) {
        auto linked_result = PrivateFileLocalDropStagingSink::create(linked_directory);
        CHECK(std::holds_alternative<OperationError>(linked_result));
        CHECK(std::filesystem::is_empty(real_directory));
    }
}

} // namespace
