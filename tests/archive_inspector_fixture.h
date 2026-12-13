// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace archive_inspector_fixture {

inline void set_octal(std::array<char, 512U>& header, std::size_t offset, std::size_t length,
                      std::uint64_t value) {
    for (std::size_t index = length; index > 0U; --index) {
        if (index == length) header[offset + index - 1U] = '\0';
        else {
            header[offset + index - 1U] = static_cast<char>('0' + (value & 7U));
            value >>= 3U;
        }
    }
}

inline std::vector<std::byte> make_tar(std::string_view path, std::string_view content) {
    std::array<char, 512U> header{};
    std::memcpy(header.data(), path.data(), path.size());
    set_octal(header, 100U, 8U, 0644U);
    set_octal(header, 108U, 8U, 0U);
    set_octal(header, 116U, 8U, 0U);
    set_octal(header, 124U, 12U, content.size());
    set_octal(header, 136U, 12U, 0U);
    for (std::size_t index = 148U; index < 156U; ++index) header[index] = ' ';
    header[156U] = '0';
    std::memcpy(header.data() + 257U, "ustar", 5U);
    std::memcpy(header.data() + 263U, "00", 2U);
    std::uint64_t checksum = 0U;
    for (const unsigned char byte : header) checksum += byte;
    auto value = checksum;
    for (std::size_t index = 155U; index > 147U; --index) {
        if (index == 155U) header[index] = ' ';
        else if (index == 154U) header[index] = '\0';
        else {
            header[index] = static_cast<char>('0' + (value & 7U));
            value >>= 3U;
        }
    }

    std::vector<std::byte> bytes;
    bytes.reserve(2U * 512U + ((content.size() + 511U) / 512U) * 512U);
    for (const char byte : header) bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(byte)));
    for (const unsigned char byte : content) bytes.push_back(static_cast<std::byte>(byte));
    while ((bytes.size() % 512U) != 0U) bytes.push_back(std::byte{});
    bytes.insert(bytes.end(), 1024U, std::byte{});
    return bytes;
}

} // namespace archive_inspector_fixture
