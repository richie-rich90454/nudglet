// SPDX-License-Identifier: GPL-3.0-only
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <vector>

#include <zlib.h>

namespace {

void append_signature(std::vector<std::uint8_t>& bytes, std::string_view value) {
    for (const char character : value) bytes.push_back(static_cast<std::uint8_t>(character));
}

void append_be16(std::vector<std::uint8_t>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value >> 8U));
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

void append_be32(std::vector<std::uint8_t>& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value >> 24U));
    bytes.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

void write_be32(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint32_t value) {
    bytes[offset] = static_cast<std::uint8_t>(value >> 24U);
    bytes[offset + 1U] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
    bytes[offset + 2U] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    bytes[offset + 3U] = static_cast<std::uint8_t>(value & 0xFFU);
}

void append_xyz(std::vector<std::uint8_t>& bytes, std::int32_t x, std::int32_t y, std::int32_t z) {
    append_signature(bytes, "XYZ ");
    append_be32(bytes, 0U);
    append_be32(bytes, static_cast<std::uint32_t>(x));
    append_be32(bytes, static_cast<std::uint32_t>(y));
    append_be32(bytes, static_cast<std::uint32_t>(z));
}

std::vector<std::uint8_t> make_rgb_profile() {
    std::vector<std::uint8_t> profile(128U, 0U);
    profile[8U] = 4U;
    for (std::size_t index = 0U; index < 4U; ++index) {
        profile[12U + index] = static_cast<std::uint8_t>("mntr"[index]);
        profile[16U + index] = static_cast<std::uint8_t>("RGB "[index]);
        profile[20U + index] = static_cast<std::uint8_t>("XYZ "[index]);
        profile[36U + index] = static_cast<std::uint8_t>("acsp"[index]);
    }
    constexpr std::array<std::string_view, 6U> tags{"rXYZ", "gXYZ", "bXYZ", "rTRC", "gTRC", "bTRC"};
    append_be32(profile, static_cast<std::uint32_t>(tags.size()));
    const std::size_t records_begin = profile.size();
    profile.resize(records_begin + tags.size() * 12U, 0U);
    std::vector<std::vector<std::uint8_t>> payloads;
    payloads.emplace_back();
    append_xyz(payloads.back(), 65'536, 0, 0);
    payloads.emplace_back();
    append_xyz(payloads.back(), 0, 65'536, 0);
    payloads.emplace_back();
    append_xyz(payloads.back(), 0, 0, 65'536);
    for (std::size_t index = 0U; index < 3U; ++index) {
        payloads.emplace_back();
        append_signature(payloads.back(), "curv");
        append_be32(payloads.back(), 0U);
        append_be32(payloads.back(), 0U);
    }
    std::size_t payload_offset = records_begin + tags.size() * 12U;
    for (std::size_t index = 0U; index < tags.size(); ++index) {
        const std::size_t record_offset = records_begin + index * 12U;
        for (std::size_t character = 0U; character < 4U; ++character) {
            profile[record_offset + character] = static_cast<std::uint8_t>(tags[index][character]);
        }
        write_be32(profile, record_offset + 4U, static_cast<std::uint32_t>(payload_offset));
        write_be32(profile, record_offset + 8U, static_cast<std::uint32_t>(payloads[index].size()));
        profile.insert(profile.end(), payloads[index].begin(), payloads[index].end());
        payload_offset += payloads[index].size();
    }
    write_be32(profile, 0U, static_cast<std::uint32_t>(profile.size()));
    return profile;
}

std::vector<std::uint8_t> compress_bytes(const std::vector<std::uint8_t>& input) {
    uLongf output_size = compressBound(static_cast<uLong>(input.size()));
    std::vector<std::uint8_t> output(static_cast<std::size_t>(output_size));
    if (compress2(output.data(), &output_size, input.data(), static_cast<uLong>(input.size()),
                  Z_BEST_COMPRESSION) != Z_OK) {
        return {};
    }
    output.resize(static_cast<std::size_t>(output_size));
    return output;
}

void append_png_chunk(std::vector<std::uint8_t>& png, std::string_view type,
                      const std::vector<std::uint8_t>& data) {
    append_be32(png, static_cast<std::uint32_t>(data.size()));
    const std::size_t crc_start = png.size();
    append_signature(png, type);
    png.insert(png.end(), data.begin(), data.end());
    const auto crc = crc32(0L, png.data() + crc_start, static_cast<uInt>(png.size() - crc_start));
    append_be32(png, static_cast<std::uint32_t>(crc));
}

std::vector<std::uint8_t> make_png(const std::vector<std::uint8_t>* profile) {
    constexpr std::array<std::uint8_t, 8U> signature{137U, 80U, 78U, 71U, 13U, 10U, 26U, 10U};
    std::vector<std::uint8_t> png(signature.begin(), signature.end());
    std::array<std::uint8_t, 13U> ihdr{};
    ihdr[3U] = 1U;
    ihdr[7U] = 1U;
    ihdr[8U] = 8U;
    ihdr[9U] = 2U;
    append_png_chunk(png, "IHDR", std::vector<std::uint8_t>(ihdr.begin(), ihdr.end()));
    if (profile != nullptr) {
        const auto compressed = compress_bytes(*profile);
        if (compressed.empty()) return {};
        std::vector<std::uint8_t> iccp{'N', 'u', 'd', 'g', 'l', 'e', 't', 0U, 0U};
        iccp.insert(iccp.end(), compressed.begin(), compressed.end());
        append_png_chunk(png, "iCCP", iccp);
    }
    const std::vector<std::uint8_t> scanline{0U, 0U, 0U, 0U};
    const auto compressed_scanline = compress_bytes(scanline);
    if (compressed_scanline.empty()) return {};
    append_png_chunk(png, "IDAT", compressed_scanline);
    append_png_chunk(png, "IEND", {});
    return png;
}

bool write_bytes(const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    if (!bytes.empty()) {
        output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    output.close();
    return output.good();
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::filesystem::path directory(argv[1]);
    const auto profile = make_rgb_profile();
    const auto embedded_png = make_png(&profile);
    const auto plain_png = make_png(nullptr);
    if (embedded_png.empty() || plain_png.empty() ||
        !write_bytes(directory / "embedded.png", embedded_png) ||
        !write_bytes(directory / "embedded.expected.icc", profile) ||
        !write_bytes(directory / "no-profile.png", plain_png) ||
        !write_bytes(directory / "malformed.png", std::vector<std::uint8_t>{'n', 'o', 't', '-', 'p', 'n', 'g'})) {
        return 1;
    }
    return 0;
}
