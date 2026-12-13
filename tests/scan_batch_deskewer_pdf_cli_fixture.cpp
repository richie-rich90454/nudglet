// SPDX-License-Identifier: GPL-3.0-only
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <vector>

namespace {

void write_u16_le(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint16_t value) {
    bytes[offset] = static_cast<std::uint8_t>(value & 0xffU);
    bytes[offset + 1U] = static_cast<std::uint8_t>((value >> 8U) & 0xffU);
}

void write_u32_le(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint32_t value) {
    for (std::size_t index = 0U; index < 4U; ++index)
        bytes[offset + index] = static_cast<std::uint8_t>((value >> (index * 8U)) & 0xffU);
}

std::vector<std::uint8_t> make_bitmap() {
    constexpr std::uint32_t width = 256U;
    constexpr std::uint32_t height = 320U;
    constexpr std::size_t row_bytes = width * 3U;
    constexpr std::uint32_t pixel_offset = 54U;
    constexpr std::uint32_t image_bytes = static_cast<std::uint32_t>(row_bytes * height);
    std::vector<std::uint8_t> bytes(pixel_offset + image_bytes, 0U);
    bytes[0U] = static_cast<std::uint8_t>('B');
    bytes[1U] = static_cast<std::uint8_t>('M');
    write_u32_le(bytes, 2U, static_cast<std::uint32_t>(bytes.size()));
    write_u32_le(bytes, 10U, pixel_offset);
    write_u32_le(bytes, 14U, 40U);
    write_u32_le(bytes, 18U, width);
    write_u32_le(bytes, 22U, height);
    write_u16_le(bytes, 26U, 1U);
    write_u16_le(bytes, 28U, 24U);
    write_u32_le(bytes, 34U, image_bytes);

    // Bottom-up BGR pixels: a dark scanner surround, a white sheet, and visible text marks.
    for (std::uint32_t y = 0U; y < height; ++y) {
        for (std::uint32_t x = 0U; x < width; ++x) {
            std::uint8_t shade = 35U;
            if (x >= 12U && x < width - 12U && y >= 12U && y < height - 12U) shade = 245U;
            if (x >= 48U && x < 208U && ((y >= 72U && y < 78U) || (y >= 108U && y < 114U) ||
                                         (y >= 144U && y < 150U) || (y >= 180U && y < 186U))) shade = 12U;
            const auto bottom_up_y = height - 1U - y;
            const auto offset = pixel_offset + static_cast<std::size_t>(bottom_up_y) * row_bytes +
                                static_cast<std::size_t>(x) * 3U;
            bytes[offset] = shade;
            bytes[offset + 1U] = shade;
            bytes[offset + 2U] = shade;
        }
    }
    return bytes;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const auto bytes = make_bitmap();
    std::ofstream output(std::filesystem::u8path(argv[1]), std::ios::binary | std::ios::trunc);
    if (!output) return 1;
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    output.close();
    return output ? 0 : 1;
}
