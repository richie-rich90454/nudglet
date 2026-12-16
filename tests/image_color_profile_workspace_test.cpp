// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/image_color_profile_workspace.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        const auto root = std::filesystem::temp_directory_path();
        for (unsigned int attempt = 0U; attempt < 32U; ++attempt) {
            const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = root / ("nudglet-icc-workspace-" + std::to_string(nonce) + "-" +
                            std::to_string(attempt));
            std::error_code error;
            if (std::filesystem::create_directory(path_, error)) return;
            if (error && error != std::errc::file_exists) {
                throw std::filesystem::filesystem_error("create ICC workspace test directory", path_, error);
            }
        }
        throw std::runtime_error("could not reserve a unique ICC workspace test directory");
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

void write_bytes(const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!output) throw std::runtime_error("could not write ICC workspace fixture");
}

[[nodiscard]] std::vector<std::uint8_t> read_bytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("could not read ICC workspace output");
    input.seekg(0, std::ios::end);
    const auto end = input.tellg();
    if (end < 0) throw std::runtime_error("could not size ICC workspace output");
    input.seekg(0, std::ios::beg);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(end));
    input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!input) throw std::runtime_error("could not read complete ICC workspace output");
    return bytes;
}

void write_be16(std::vector<std::uint8_t>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value >> 8U));
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

void write_be32(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint32_t value) {
    bytes[offset] = static_cast<std::uint8_t>(value >> 24U);
    bytes[offset + 1U] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
    bytes[offset + 2U] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    bytes[offset + 3U] = static_cast<std::uint8_t>(value & 0xFFU);
}

[[nodiscard]] std::vector<std::uint8_t> make_valid_minimal_profile() {
    std::vector<std::uint8_t> profile(132U, 0U);
    write_be32(profile, 0U, static_cast<std::uint32_t>(profile.size()));
    profile[8U] = 4U;
    for (std::size_t index = 0U; index < 4U; ++index) {
        profile[12U + index] = static_cast<std::uint8_t>("mntr"[index]);
        profile[16U + index] = static_cast<std::uint8_t>("RGB "[index]);
        profile[20U + index] = static_cast<std::uint8_t>("XYZ "[index]);
        profile[36U + index] = static_cast<std::uint8_t>("acsp"[index]);
    }
    return profile;
}

[[nodiscard]] std::vector<std::uint8_t> make_jpeg_with_profile(const std::vector<std::uint8_t>& profile) {
    std::vector<std::uint8_t> image{0xFFU, 0xD8U, 0xFFU, 0xE2U};
    write_be16(image, static_cast<std::uint16_t>(2U + 14U + profile.size()));
    constexpr std::string_view icc_signature{"ICC_PROFILE\0", 12U};
    for (const auto byte : icc_signature) image.push_back(static_cast<std::uint8_t>(byte));
    image.push_back(1U);
    image.push_back(1U);
    image.insert(image.end(), profile.begin(), profile.end());
    // Minimal baseline frame header; a JPEG scan must follow a frame.
    image.insert(image.end(), {0xFFU, 0xC0U, 0U, 11U, 8U, 0U, 1U, 0U, 1U, 1U, 1U, 17U, 0U});
    image.insert(image.end(), {0xFFU, 0xDAU, 0U, 8U, 1U, 1U, 0U, 0U, 63U, 0U,
                               0U, 0xFFU, 0xD9U});
    return image;
}

[[nodiscard]] std::vector<std::uint8_t> make_jpeg_without_profile() {
    return {0xFFU, 0xD8U, 0xFFU, 0xC0U, 0U, 11U, 8U, 0U, 1U, 0U, 1U, 1U, 1U, 17U, 0U,
            0xFFU, 0xDAU, 0U, 8U, 1U, 1U, 0U, 0U, 63U, 0U, 0U, 0xFFU, 0xD9U};
}

} // namespace

TEST_CASE("Image Color Profile workspace extracts a validated ICC profile to a new verified file") {
    TemporaryDirectory directory;
    const auto image_path = directory.path() / "source.jpg";
    const auto output_path = directory.path() / "extracted.icc";
    const auto profile = make_valid_minimal_profile();
    const auto image = make_jpeg_with_profile(profile);
    write_bytes(image_path, image);

    auto result = nudglet::desktop::extract_embedded_icc_profile_to_new_file(image_path, output_path);
    if (const auto* debug_error = std::get_if<nudglet::OperationError>(&result))
        std::fprintf(stderr, "ICC DBG code=%s message=%s\n",
                     std::string(nudglet::to_string(debug_error->code)).c_str(), debug_error->message.c_str());
    REQUIRE(std::holds_alternative<nudglet::desktop::EmbeddedIccExtractionSummary>(result));
    const auto& summary = std::get<nudglet::desktop::EmbeddedIccExtractionSummary>(result);
    CHECK(summary.profile_exported);
    REQUIRE(summary.container.has_value());
    CHECK(*summary.container == nudglet::diagnostics::ImageEmbeddedIccContainer::jpeg);
    CHECK(summary.profile_bytes == profile.size());
    CHECK(summary.profile_class == "mntr");
    CHECK(read_bytes(output_path) == profile);
    CHECK(read_bytes(image_path) == image);

    const std::vector<std::uint8_t> sentinel{7U, 8U, 9U};
    write_bytes(output_path, sentinel);
    auto duplicate = nudglet::desktop::extract_embedded_icc_profile_to_new_file(image_path, output_path);
    CHECK(std::holds_alternative<nudglet::OperationError>(duplicate));
    CHECK(read_bytes(output_path) == sentinel);
}

TEST_CASE("Image Color Profile workspace reports a supported image with no ICC profile without creating output") {
    TemporaryDirectory directory;
    const auto image_path = directory.path() / "plain.jpg";
    const auto output_path = directory.path() / "plain.icm";
    write_bytes(image_path, make_jpeg_without_profile());

    auto result = nudglet::desktop::extract_embedded_icc_profile_to_new_file(image_path, output_path);
    REQUIRE(std::holds_alternative<nudglet::desktop::EmbeddedIccExtractionSummary>(result));
    const auto& summary = std::get<nudglet::desktop::EmbeddedIccExtractionSummary>(result);
    CHECK_FALSE(summary.profile_exported);
    CHECK_FALSE(summary.container.has_value());
    CHECK_FALSE(std::filesystem::exists(output_path));
}

TEST_CASE("Image Color Profile workspace rejects invalid image data and unsupported destinations") {
    TemporaryDirectory directory;
    const auto image_path = directory.path() / "invalid.png";
    const auto output_path = directory.path() / "profile.icc";
    write_bytes(image_path, {0U, 1U, 2U, 3U, 4U});

    auto invalid_image = nudglet::desktop::extract_embedded_icc_profile_to_new_file(image_path, output_path);
    CHECK(std::holds_alternative<nudglet::OperationError>(invalid_image));
    CHECK_FALSE(std::filesystem::exists(output_path));

    auto invalid_destination = nudglet::desktop::extract_embedded_icc_profile_to_new_file(
        image_path, directory.path() / "profile.bin");
    CHECK(std::holds_alternative<nudglet::OperationError>(invalid_destination));
}

TEST_CASE("Image Color Profile workspace cancellation returns without creating profile output") {
    TemporaryDirectory directory;
    const auto image_path = directory.path() / "source.jpg";
    const auto output_path = directory.path() / "cancelled.icc";
    write_bytes(image_path, make_jpeg_with_profile(make_valid_minimal_profile()));

    std::stop_source cancellation;
    cancellation.request_stop();
    auto result = nudglet::desktop::extract_embedded_icc_profile_to_new_file(
        image_path, output_path, cancellation.get_token());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::cancelled);
    CHECK_FALSE(std::filesystem::exists(output_path));
}
