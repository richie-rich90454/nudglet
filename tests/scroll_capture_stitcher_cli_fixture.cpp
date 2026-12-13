// SPDX-License-Identifier: GPL-3.0-only
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <string_view>
#include <vector>

namespace {

constexpr std::uint32_t kWidth = 48U;
constexpr std::uint32_t kFrameHeight = 96U;
constexpr std::uint32_t kSourceHeight = 150U;
constexpr std::uint32_t kAdvance = 54U;

[[nodiscard]] bool write_ppm(const std::filesystem::path& path,
                             std::span<const std::uint8_t> content,
                             std::uint32_t source_y) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output << "P6\n" << kWidth << ' ' << kFrameHeight << "\n255\n";
    std::array<char, static_cast<std::size_t>(kWidth) * 3U> row{};
    for (std::uint32_t y = 0U; y < kFrameHeight; ++y) {
        for (std::uint32_t x = 0U; x < kWidth; ++x) {
            const auto value = static_cast<char>(content[static_cast<std::size_t>(source_y + y) * kWidth + x]);
            const auto offset = static_cast<std::size_t>(x) * 3U;
            row[offset] = value;
            row[offset + 1U] = value;
            row[offset + 2U] = value;
        }
        output.write(row.data(), static_cast<std::streamsize>(row.size()));
    }
    output.close();
    return static_cast<bool>(output);
}

[[nodiscard]] bool write_solid_ppm(const std::filesystem::path& path, std::uint8_t value) {
    std::vector<std::uint8_t> content(static_cast<std::size_t>(kWidth) * kFrameHeight, value);
    return write_ppm(path, content, 0U);
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 5) return 2;
    std::vector<std::uint8_t> content(static_cast<std::size_t>(kWidth) * kSourceHeight);
    std::uint32_t state = 0x12345678U;
    for (auto& pixel : content) {
        state ^= state << 13U;
        state ^= state >> 17U;
        state ^= state << 5U;
        pixel = static_cast<std::uint8_t>(state >> 24U);
    }
    const auto first_path = std::filesystem::u8path(argv[1]);
    const auto second_path = std::filesystem::u8path(argv[2]);
    const auto duplicate_path = std::filesystem::u8path(argv[3]);
    const auto unrelated_path = std::filesystem::u8path(argv[4]);
    if (!write_ppm(first_path, content, 0U) || !write_ppm(second_path, content, kAdvance) ||
        !write_ppm(duplicate_path, content, 0U) || !write_solid_ppm(unrelated_path, 127U)) {
        std::cerr << "Could not write the bounded capture fixtures.\n";
        return 1;
    }
    return 0;
}
