// SPDX-License-Identifier: GPL-3.0-only
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string_view>
#include <vector>

#include <zlib.h>

namespace {

void append_u32_be(std::vector<std::byte>& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::byte>((value >> 24U) & 0xFFU));
    bytes.push_back(static_cast<std::byte>((value >> 16U) & 0xFFU));
    bytes.push_back(static_cast<std::byte>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<std::byte>(value & 0xFFU));
}

void append_text(std::vector<std::byte>& bytes, std::string_view text) {
    for (const char character : text) {
        bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(character)));
    }
}

std::vector<std::byte> compress_text(std::string_view text) {
    uLongf size = compressBound(static_cast<uLong>(text.size()));
    std::vector<std::byte> result(static_cast<std::size_t>(size));
    if (compress2(reinterpret_cast<Bytef*>(result.data()), &size,
                  reinterpret_cast<const Bytef*>(text.data()), static_cast<uLong>(text.size()),
                  Z_BEST_SPEED) != Z_OK) {
        return {};
    }
    result.resize(static_cast<std::size_t>(size));
    return result;
}

void append_chunk(std::vector<std::byte>& png, std::string_view type,
                  std::span<const std::byte> data) {
    append_u32_be(png, static_cast<std::uint32_t>(data.size()));
    append_text(png, type);
    png.insert(png.end(), data.begin(), data.end());
    std::uint32_t crc = 0xFFFF'FFFFU;
    const auto consume = [&crc](std::uint8_t value) {
        crc ^= value;
        for (unsigned int bit = 0U; bit < 8U; ++bit) {
            crc = (crc & 1U) != 0U ? (crc >> 1U) ^ 0xEDB8'8320U : crc >> 1U;
        }
    };
    for (const char character : type) consume(static_cast<std::uint8_t>(static_cast<unsigned char>(character)));
    for (const auto value : data) consume(std::to_integer<std::uint8_t>(value));
    const auto checksum = crc ^ 0xFFFF'FFFFU;
    append_u32_be(png, checksum);
}

std::vector<std::byte> make_png() {
    std::vector<std::byte> png{std::byte{0x89}, std::byte{'P'}, std::byte{'N'}, std::byte{'G'},
                               std::byte{0x0D}, std::byte{0x0A}, std::byte{0x1A}, std::byte{0x0A}};
    const std::array<std::byte, 13U> ihdr{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1},
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{1}, std::byte{8}, std::byte{2},
        std::byte{0}, std::byte{0}, std::byte{0}};
    append_chunk(png, "IHDR", ihdr);

    std::vector<std::byte> ztxt;
    append_text(ztxt, "Software");
    ztxt.insert(ztxt.end(), {std::byte{0}, std::byte{0}});
    const auto software = compress_text("CameraSuite");
    if (software.empty()) return {};
    ztxt.insert(ztxt.end(), software.begin(), software.end());
    append_chunk(png, "zTXt", ztxt);

    std::vector<std::byte> itxt;
    append_text(itxt, "Location");
    itxt.insert(itxt.end(), {std::byte{0}, std::byte{1}, std::byte{0}, std::byte{0}, std::byte{0}});
    const auto location = compress_text("37.7749,-122.4194");
    if (location.empty()) return {};
    itxt.insert(itxt.end(), location.begin(), location.end());
    append_chunk(png, "iTXt", itxt);

    const std::array<std::byte, 15U> image_data{std::byte{0x78}, std::byte{0x01}, std::byte{0x01},
        std::byte{0x04}, std::byte{0x00}, std::byte{0xFB}, std::byte{0xFF}, std::byte{0x00},
        std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
        std::byte{0x00}, std::byte{0x01}};
    append_chunk(png, "IDAT", image_data);
    append_chunk(png, "IEND", {});
    return png;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const auto bytes = make_png();
    if (bytes.empty()) return 1;
    std::ofstream output(std::filesystem::u8path(argv[1]), std::ios::binary | std::ios::trunc);
    if (!output) return 1;
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    output.close();
    return output ? 0 : 1;
}
