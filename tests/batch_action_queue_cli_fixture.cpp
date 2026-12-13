// SPDX-License-Identifier: GPL-3.0-only
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

void append_u16_le(std::string& output, std::uint16_t value) {
    output.push_back(static_cast<char>(value & 0xffU));
    output.push_back(static_cast<char>((value >> 8U) & 0xffU));
}

void append_u32_le(std::string& output, std::uint32_t value) {
    for (unsigned int shift = 0U; shift < 32U; shift += 8U)
        output.push_back(static_cast<char>((value >> shift) & 0xffU));
}

void append_u32_be(std::string& output, std::uint32_t value) {
    for (unsigned int shift = 24U; ; shift -= 8U) {
        output.push_back(static_cast<char>((value >> shift) & 0xffU));
        if (shift == 0U) break;
    }
}

std::uint32_t png_crc32(std::string_view input) {
    std::uint32_t crc = 0xffff'ffffU;
    for (const unsigned char value : input) {
        crc ^= value;
        for (unsigned int bit = 0U; bit < 8U; ++bit)
            crc = (crc >> 1U) ^ ((crc & 1U) != 0U ? 0xedb8'8320U : 0U);
    }
    return ~crc;
}

void append_png_chunk(std::string& output, std::string_view name, std::string_view body) {
    append_u32_be(output, static_cast<std::uint32_t>(body.size()));
    std::string checksum_input(name);
    checksum_input.append(body);
    output.append(checksum_input);
    append_u32_be(output, png_crc32(checksum_input));
}

void append_chunk(std::string& output, std::string_view name, std::string_view body) {
    output.append(name);
    append_u32_le(output, static_cast<std::uint32_t>(body.size()));
    output.append(body);
    if ((body.size() & 1U) != 0U) output.push_back('\0');
}

bool write_file(const std::filesystem::path& path, std::string_view content) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output.write(content.data(), static_cast<std::streamsize>(content.size()));
    output.close();
    return static_cast<bool>(output);
}

std::string pcm_samples() {
    constexpr std::size_t frame_count = 48'000U;
    std::string data;
    data.reserve(frame_count * 4U);
    for (std::size_t frame = 0U; frame < frame_count; ++frame) {
        const auto phase = frame % 64U;
        const auto sample = static_cast<std::int16_t>(phase < 32U
            ? static_cast<int>(phase) * 512 - 8'192
            : 8'192 - static_cast<int>(phase - 32U) * 512);
        append_u16_le(data, static_cast<std::uint16_t>(sample));
        append_u16_le(data, static_cast<std::uint16_t>(-sample));
    }
    return data;
}

std::string wave_file(std::string_view pcm) {
    std::string format;
    append_u16_le(format, 1U);
    append_u16_le(format, 2U);
    append_u32_le(format, 48'000U);
    append_u32_le(format, 192'000U);
    append_u16_le(format, 4U);
    append_u16_le(format, 16U);
    std::string riff_body{"WAVE"};
    append_chunk(riff_body, "fmt ", format);
    append_chunk(riff_body, "data", pcm);
    std::string wave{"RIFF"};
    append_u32_le(wave, static_cast<std::uint32_t>(riff_body.size()));
    wave.append(riff_body);
    return wave;
}

std::string png_file() {
    std::string png{"\x89PNG\r\n\x1a\n", 8U};
    std::string header;
    append_u32_be(header, 1U);
    append_u32_be(header, 1U);
    header.append("\x08\x02\0\0\0", 5U);
    append_png_chunk(png, "IHDR", header);
    append_png_chunk(png, "IEND", {});
    return png;
}

std::string minimal_mp4_file() {
    std::string file;
    append_u32_be(file, 20U);
    file.append("ftypisom", 8U);
    append_u32_be(file, 0U);
    file.append("isom", 4U);
    return file;
}

std::uint32_t zip_crc32(std::string_view input) {
    std::uint32_t crc = 0xffff'ffffU;
    for (const unsigned char value : input) {
        crc ^= value;
        for (unsigned int bit = 0U; bit < 8U; ++bit)
            crc = (crc >> 1U) ^ ((crc & 1U) != 0U ? 0xedb8'8320U : 0U);
    }
    return ~crc;
}

std::string zip_file() {
    constexpr std::string_view name = "archive-member.txt";
    constexpr std::string_view contents = "Local archive queue fixture.\n";
    const auto checksum = zip_crc32(contents);
    std::string archive;

    append_u32_le(archive, 0x04034b50U);
    append_u16_le(archive, 20U);
    append_u16_le(archive, 0U);
    append_u16_le(archive, 0U);
    append_u16_le(archive, 0U);
    append_u16_le(archive, 0U);
    append_u32_le(archive, checksum);
    append_u32_le(archive, static_cast<std::uint32_t>(contents.size()));
    append_u32_le(archive, static_cast<std::uint32_t>(contents.size()));
    append_u16_le(archive, static_cast<std::uint16_t>(name.size()));
    append_u16_le(archive, 0U);
    archive.append(name);
    archive.append(contents);

    const auto central_directory_offset = static_cast<std::uint32_t>(archive.size());
    append_u32_le(archive, 0x02014b50U);
    append_u16_le(archive, 20U);
    append_u16_le(archive, 20U);
    append_u16_le(archive, 0U);
    append_u16_le(archive, 0U);
    append_u16_le(archive, 0U);
    append_u16_le(archive, 0U);
    append_u32_le(archive, checksum);
    append_u32_le(archive, static_cast<std::uint32_t>(contents.size()));
    append_u32_le(archive, static_cast<std::uint32_t>(contents.size()));
    append_u16_le(archive, static_cast<std::uint16_t>(name.size()));
    append_u16_le(archive, 0U);
    append_u16_le(archive, 0U);
    append_u16_le(archive, 0U);
    append_u16_le(archive, 0U);
    append_u32_le(archive, 0U);
    append_u32_le(archive, 0U);
    archive.append(name);

    const auto central_directory_size = static_cast<std::uint32_t>(archive.size()) - central_directory_offset;
    append_u32_le(archive, 0x06054b50U);
    append_u16_le(archive, 0U);
    append_u16_le(archive, 0U);
    append_u16_le(archive, 1U);
    append_u16_le(archive, 1U);
    append_u32_le(archive, central_directory_size);
    append_u32_le(archive, central_directory_offset);
    append_u16_le(archive, 0U);
    return archive;
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::filesystem::path directory = std::filesystem::u8path(argv[1]);
    const auto pcm = pcm_samples();
    return write_file(directory / "queue-audio.raw", pcm) &&
                   write_file(directory / "queue-audio.wav", wave_file(pcm)) &&
                   write_file(directory / "queue-image.png", png_file()) &&
                   write_file(directory / "queue-video.mp4", minimal_mp4_file()) &&
                   write_file(directory / "queue-archive.zip", zip_file())
        ? 0 : 1;
}
