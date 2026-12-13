// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/verified_file_splitter.h"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::VerifiedFileJoinOptions;
using nudglet::diagnostics::VerifiedFileSplitOptions;
using nudglet::diagnostics::join_file_verified;
using nudglet::diagnostics::parse_verified_file_manifest;
using nudglet::diagnostics::serialize_verified_file_manifest;
using nudglet::diagnostics::split_file_verified;

template <typename T> T value_of(const nudglet::OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<T>(result));
    return std::get<T>(result);
}

template <typename T> OperationError error_of(const nudglet::OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

class TemporaryDirectory final {
  public:
    TemporaryDirectory() {
        static std::atomic_uint64_t next_id{};
        const auto base = std::filesystem::temp_directory_path();
        for (std::size_t attempt = 0U; attempt < 100U; ++attempt) {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = base / ("nudglet-verified-split-" + std::to_string(stamp) + "-" +
                            std::to_string(next_id.fetch_add(1U)));
            std::error_code filesystem_error;
            if (std::filesystem::create_directories(path_, filesystem_error)) {
                return;
            }
        }
        throw std::filesystem::filesystem_error("Could not create a temporary test directory", path_,
                                                std::make_error_code(std::errc::file_exists));
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    [[nodiscard]] std::filesystem::path write(std::string_view name, std::string_view bytes) const {
        const auto file = path_ / std::filesystem::path(name);
        std::ofstream output(file, std::ios::binary);
        if (!output) {
            throw std::filesystem::filesystem_error("Could not open temporary test file", file,
                                                    std::make_error_code(std::errc::io_error));
        }
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!output) {
            throw std::filesystem::filesystem_error("Could not write temporary test file", file,
                                                    std::make_error_code(std::errc::io_error));
        }
        return file;
    }

    [[nodiscard]] std::string read(const std::filesystem::path& file) const {
        std::ifstream input(file, std::ios::binary);
        if (!input) {
            throw std::filesystem::filesystem_error("Could not open test output", file,
                                                    std::make_error_code(std::errc::io_error));
        }
        return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    }

  private:
    std::filesystem::path path_;
};

TEST_CASE("Verified File Splitter streams chunks and verifies the reconstructed file") {
    TemporaryDirectory directory;
    const std::string original = "Nudglet split-and-join integrity check.";
    const auto input = directory.write("source.bin", original);
    const auto chunks = directory.path() / "chunks";
    std::filesystem::create_directory(chunks);

    VerifiedFileSplitOptions split_options;
    split_options.output_directory = chunks;
    split_options.chunk_size = 7U;
    const auto split = value_of(split_file_verified(input, split_options));

    REQUIRE(split.manifest.original_size == original.size());
    REQUIRE(split.manifest.chunks.size() == (original.size() + 6U) / 7U);
    CHECK(split.manifest.original_sha256.size() == 64U);
    CHECK(std::filesystem::exists(split.manifest_path));

    const auto manifest_text = directory.read(split.manifest_path);
    const auto parsed = value_of(parse_verified_file_manifest(manifest_text));
    REQUIRE(parsed.chunks.size() == split.manifest.chunks.size());
    CHECK(parsed.original_sha256 == split.manifest.original_sha256);
    CHECK(value_of(serialize_verified_file_manifest(parsed)) == manifest_text);

    const auto repeat_chunks = directory.path() / "repeat-chunks";
    std::filesystem::create_directory(repeat_chunks);
    split_options.output_directory = repeat_chunks;
    const auto repeat = value_of(split_file_verified(input, split_options));
    REQUIRE(repeat.manifest.chunks.size() == split.manifest.chunks.size());
    for (std::size_t index = 0U; index < split.manifest.chunks.size(); ++index) {
        CHECK(repeat.manifest.chunks[index].id == split.manifest.chunks[index].id);
    }

    const auto destination = directory.path() / "reconstructed.bin";
    CHECK(value_of(join_file_verified(split.manifest_path, destination)) == destination);
    CHECK(directory.read(destination) == original);
}

TEST_CASE("Verified File Splitter rejects tampered chunks and preserves existing destinations") {
    TemporaryDirectory directory;
    const std::string original = "integrity matters";
    const auto input = directory.write("source.bin", original);
    const auto chunks = directory.path() / "chunks";
    std::filesystem::create_directory(chunks);
    VerifiedFileSplitOptions split_options;
    split_options.output_directory = chunks;
    split_options.chunk_size = 5U;
    const auto split = value_of(split_file_verified(input, split_options));

    const auto existing_output = directory.write("existing.bin", "keep this file");
    const auto existing = join_file_verified(split.manifest_path, existing_output);
    CHECK(std::holds_alternative<OperationError>(existing));
    CHECK(directory.read(existing_output) == "keep this file");

    const auto first_chunk = chunks / ("chunk-" + split.manifest.chunks.front().id + ".part");
    {
        std::ofstream tampered(first_chunk, std::ios::binary | std::ios::trunc);
        tampered << "evil!";
    }
    const auto rejected_output = directory.path() / "must-not-exist.bin";
    const auto rejected = join_file_verified(split.manifest_path, rejected_output);
    CHECK(std::holds_alternative<OperationError>(rejected));
    CHECK_FALSE(std::filesystem::exists(rejected_output));
}

TEST_CASE("Verified File Splitter rejects path-like chunk IDs and honors cancellation") {
    TemporaryDirectory directory;
    const std::string original = "bounded cancellation";
    const auto input = directory.write("source.bin", original);
    const auto chunks = directory.path() / "chunks";
    std::filesystem::create_directory(chunks);
    VerifiedFileSplitOptions split_options;
    split_options.output_directory = chunks;
    split_options.chunk_size = 4U;
    const auto split = value_of(split_file_verified(input, split_options));

    auto invalid_manifest = split.manifest;
    invalid_manifest.chunks.front().id = "../../outside";
    const auto serialized = serialize_verified_file_manifest(invalid_manifest);
    CHECK(std::holds_alternative<OperationError>(serialized));

    const auto cancelled_chunks = directory.path() / "cancelled-chunks";
    std::filesystem::create_directory(cancelled_chunks);
    std::stop_source stop;
    stop.request_stop();
    split_options.output_directory = cancelled_chunks;
    const auto cancelled = split_file_verified(input, split_options, stop.get_token());
    CHECK(std::holds_alternative<OperationError>(cancelled));
    CHECK(error_of(cancelled).code == OperationErrorCode::cancelled);
    CHECK(std::filesystem::is_empty(cancelled_chunks));
}

TEST_CASE("Verified File Splitter supports empty files without inventing chunks") {
    TemporaryDirectory directory;
    const auto input = directory.write("empty.bin", "");
    const auto chunks = directory.path() / "chunks";
    std::filesystem::create_directory(chunks);
    VerifiedFileSplitOptions options;
    options.output_directory = chunks;
    const auto split = value_of(split_file_verified(input, options));
    CHECK(split.manifest.chunks.empty());
    CHECK(split.manifest.original_size == 0U);

    const auto destination = directory.path() / "empty-copy.bin";
    value_of(join_file_verified(split.manifest_path, destination));
    CHECK(std::filesystem::file_size(destination) == 0U);
}

} // namespace
