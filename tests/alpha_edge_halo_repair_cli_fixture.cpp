// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/ffmpeg_image_encoder.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <variant>
#include <vector>

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    constexpr std::uint32_t width = 3U;
    constexpr std::uint32_t height = 3U;
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(width) * height * 4U, 0U);
    const auto set_pixel = [&](std::uint32_t x, std::uint32_t y, std::uint8_t red, std::uint8_t green,
                               std::uint8_t blue, std::uint8_t alpha) {
        const auto offset = (static_cast<std::size_t>(y) * width + x) * 4U;
        rgba[offset] = red;
        rgba[offset + 1U] = green;
        rgba[offset + 2U] = blue;
        rgba[offset + 3U] = alpha;
    };
    set_pixel(1U, 1U, 200U, 30U, 20U, 255U);
    set_pixel(2U, 1U, 228U, 143U, 138U, 128U);

    auto encoded = nudglet::diagnostics::encode_raster_png(
        {width, height, static_cast<std::size_t>(width) * 4U, rgba});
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
