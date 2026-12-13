// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/ffmpeg_image_encoder.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <span>
#include <variant>
#include <vector>

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    constexpr std::uint32_t width = 100U;
    constexpr std::uint32_t height = 70U;
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(width) * height * 4U, 255U);
    const auto black_pixel = [&](std::uint32_t x, std::uint32_t y) {
        const std::size_t offset = (static_cast<std::size_t>(y) * width + x) * 4U;
        rgba[offset] = 0U;
        rgba[offset + 1U] = 0U;
        rgba[offset + 2U] = 0U;
    };
    for (const std::uint32_t x : {10U, 50U, 90U}) {
        for (std::uint32_t y = 10U; y < 50U; ++y) black_pixel(x, y);
    }
    for (const std::uint32_t y : {10U, 30U, 50U}) {
        for (std::uint32_t x = 10U; x < 90U; ++x) black_pixel(x, y);
    }
    const auto encoded = nudglet::diagnostics::encode_raster_png(
        {width, height, static_cast<std::size_t>(width) * 4U, std::span<const std::uint8_t>(rgba)});
    if (const auto* error = std::get_if<nudglet::OperationError>(&encoded)) {
        std::cerr << error->message << '\n';
        return 1;
    }
    const auto& bytes = std::get<std::vector<std::uint8_t>>(encoded);
    std::ofstream output(std::filesystem::u8path(argv[1]), std::ios::binary | std::ios::trunc);
    if (!output || bytes.empty()) return 1;
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    output.close();
    return output ? 0 : 1;
}
