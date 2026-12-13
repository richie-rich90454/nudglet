// SPDX-License-Identifier: GPL-3.0-only
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace {

void write_u16_le(std::array<std::byte, 46U>& bytes, std::size_t offset, std::uint16_t value) {
    bytes[offset] = static_cast<std::byte>(value & 0xFFU);
    bytes[offset + 1U] = static_cast<std::byte>(value >> 8U);
}

void write_u32_le(std::array<std::byte, 46U>& bytes, std::size_t offset, std::uint32_t value) {
    bytes[offset] = static_cast<std::byte>(value & 0xFFU);
    bytes[offset + 1U] = static_cast<std::byte>((value >> 8U) & 0xFFU);
    bytes[offset + 2U] = static_cast<std::byte>((value >> 16U) & 0xFFU);
    bytes[offset + 3U] = static_cast<std::byte>((value >> 24U) & 0xFFU);
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    std::array<std::byte, 46U> bytes{};
    bytes[0U] = static_cast<std::byte>('I');
    bytes[1U] = static_cast<std::byte>('I');
    write_u16_le(bytes, 2U, 42U);
    write_u32_le(bytes, 4U, 8U);
    write_u16_le(bytes, 8U, 1U);
    write_u16_le(bytes, 10U, 0x0132U);
    write_u16_le(bytes, 12U, 2U);
    write_u32_le(bytes, 14U, 20U);
    write_u32_le(bytes, 18U, 26U);
    write_u32_le(bytes, 22U, 0U);
    constexpr char timestamp[] = "2024:01:01 00:00:00";
    for (std::size_t index = 0U; index < sizeof(timestamp); ++index) {
        bytes[26U + index] = static_cast<std::byte>(timestamp[index]);
    }
    std::ofstream output(std::filesystem::u8path(argv[1]), std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!output) {
        std::cerr << "Could not write the bounded TIFF fixture.\n";
        return 1;
    }
    return 0;
}
