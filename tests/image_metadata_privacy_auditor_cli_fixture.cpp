// SPDX-License-Identifier: GPL-3.0-only
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string_view>
#include <vector>

namespace {

void append_u32_le(std::vector<std::byte>& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::byte>(value & 0xFFU));
    bytes.push_back(static_cast<std::byte>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<std::byte>((value >> 16U) & 0xFFU));
    bytes.push_back(static_cast<std::byte>((value >> 24U) & 0xFFU));
}

void write_u32_le(std::vector<std::byte>& bytes, std::size_t offset, std::uint32_t value) {
    bytes[offset] = static_cast<std::byte>(value & 0xFFU);
    bytes[offset + 1U] = static_cast<std::byte>((value >> 8U) & 0xFFU);
    bytes[offset + 2U] = static_cast<std::byte>((value >> 16U) & 0xFFU);
    bytes[offset + 3U] = static_cast<std::byte>((value >> 24U) & 0xFFU);
}

void append_chunk(std::vector<std::byte>& bytes, std::string_view name,
                  std::span<const std::byte> payload) {
    for (const char value : name) bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(value)));
    append_u32_le(bytes, static_cast<std::uint32_t>(payload.size()));
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    if ((payload.size() & 1U) != 0U) bytes.push_back(std::byte{0});
}

std::vector<std::byte> make_webp() {
    std::vector<std::byte> bytes{std::byte{'R'}, std::byte{'I'}, std::byte{'F'}, std::byte{'F'},
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
        std::byte{'W'}, std::byte{'E'}, std::byte{'B'}, std::byte{'P'}};
    const std::array<std::byte, 10U> extended{std::byte{0x08}, std::byte{0}, std::byte{0}, std::byte{0},
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
    append_chunk(bytes, "VP8X", extended);
    const std::array<std::byte, 14U> exif{std::byte{'I'}, std::byte{'I'}, std::byte{42}, std::byte{0},
        std::byte{8}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0},
        std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
    append_chunk(bytes, "EXIF", exif);
    const std::array<std::byte, 5U> image{std::byte{0x2F}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
    append_chunk(bytes, "VP8L", image);
    write_u32_le(bytes, 4U, static_cast<std::uint32_t>(bytes.size() - 8U));
    return bytes;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const auto bytes = make_webp();
    std::ofstream output(std::filesystem::u8path(argv[1]), std::ios::binary | std::ios::trunc);
    if (!output) return 1;
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    output.close();
    return output ? 0 : 1;
}
