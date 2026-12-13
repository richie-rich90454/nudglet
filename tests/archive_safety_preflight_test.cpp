// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/archive_safety_preflight.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using nudglet::diagnostics::ArchiveSafetyFinding;
using nudglet::diagnostics::ArchiveSafetyPreflightReport;
using nudglet::diagnostics::ArchiveSafetyPreflightOptions;
using nudglet::diagnostics::preflight_archive_safety;

struct ZipMember {
    std::string name;
    std::vector<std::byte> data;
    std::uint32_t unix_mode{0100644U};
};

void append_u16(std::vector<std::byte>& output, std::uint16_t value) {
    output.push_back(static_cast<std::byte>(value & 0xffU));
    output.push_back(static_cast<std::byte>((value >> 8U) & 0xffU));
}

void append_u32(std::vector<std::byte>& output, std::uint32_t value) {
    for (unsigned int shift = 0U; shift < 32U; shift += 8U) {
        output.push_back(static_cast<std::byte>((value >> shift) & 0xffU));
    }
}

void append_text(std::vector<std::byte>& output, std::string_view value) {
    for (const unsigned char byte : value) {
        output.push_back(static_cast<std::byte>(byte));
    }
}

[[nodiscard]] std::uint32_t crc32(std::span<const std::byte> bytes) {
    std::uint32_t crc = 0xffffffffU;
    for (const std::byte value : bytes) {
        crc ^= std::to_integer<std::uint8_t>(value);
        for (unsigned int bit = 0U; bit < 8U; ++bit) {
            const std::uint32_t mask = 0U - (crc & 1U);
            crc = (crc >> 1U) ^ (0xedb88320U & mask);
        }
    }
    return ~crc;
}

[[nodiscard]] std::vector<std::byte> bytes_from(std::string_view text) {
    std::vector<std::byte> bytes;
    bytes.reserve(text.size());
    for (const unsigned char value : text) {
        bytes.push_back(static_cast<std::byte>(value));
    }
    return bytes;
}

[[nodiscard]] std::vector<std::byte> make_zip(const std::vector<ZipMember>& members) {
    struct CentralMember {
        const ZipMember* member{};
        std::uint32_t crc{};
        std::uint32_t offset{};
    };
    std::vector<std::byte> archive;
    std::vector<CentralMember> central;
    central.reserve(members.size());
    for (const auto& member : members) {
        const auto offset = static_cast<std::uint32_t>(archive.size());
        const auto checksum = crc32(member.data);
        append_u32(archive, 0x04034b50U);
        append_u16(archive, 20U);
        append_u16(archive, 0U);
        append_u16(archive, 0U);
        append_u16(archive, 0U);
        append_u16(archive, 0U);
        append_u32(archive, checksum);
        append_u32(archive, static_cast<std::uint32_t>(member.data.size()));
        append_u32(archive, static_cast<std::uint32_t>(member.data.size()));
        append_u16(archive, static_cast<std::uint16_t>(member.name.size()));
        append_u16(archive, 0U);
        append_text(archive, member.name);
        archive.insert(archive.end(), member.data.begin(), member.data.end());
        central.push_back(CentralMember{&member, checksum, offset});
    }

    const auto central_offset = static_cast<std::uint32_t>(archive.size());
    for (const auto& item : central) {
        append_u32(archive, 0x02014b50U);
        append_u16(archive, 0x0314U);
        append_u16(archive, 20U);
        append_u16(archive, 0U);
        append_u16(archive, 0U);
        append_u16(archive, 0U);
        append_u16(archive, 0U);
        append_u32(archive, item.crc);
        append_u32(archive, static_cast<std::uint32_t>(item.member->data.size()));
        append_u32(archive, static_cast<std::uint32_t>(item.member->data.size()));
        append_u16(archive, static_cast<std::uint16_t>(item.member->name.size()));
        append_u16(archive, 0U);
        append_u16(archive, 0U);
        append_u16(archive, 0U);
        append_u16(archive, 0U);
        append_u32(archive, item.member->unix_mode << 16U);
        append_u32(archive, item.offset);
        append_text(archive, item.member->name);
    }
    const auto central_size = static_cast<std::uint32_t>(archive.size()) - central_offset;
    append_u32(archive, 0x06054b50U);
    append_u16(archive, 0U);
    append_u16(archive, 0U);
    append_u16(archive, static_cast<std::uint16_t>(members.size()));
    append_u16(archive, static_cast<std::uint16_t>(members.size()));
    append_u32(archive, central_size);
    append_u32(archive, central_offset);
    append_u16(archive, 0U);
    return archive;
}

[[nodiscard]] bool has_code(const ArchiveSafetyPreflightReport& report, std::string_view expected) {
    for (const ArchiveSafetyFinding& finding : report.findings) {
        if (finding.code == expected) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("archive safety preflight blocks traversal and absolute extraction paths") {
    const auto bytes = make_zip({{"../outside.txt", bytes_from("x")},
                                 {"C:/Windows/system.ini", bytes_from("y")}});
    auto result = preflight_archive_safety(bytes);

    REQUIRE(std::holds_alternative<ArchiveSafetyPreflightReport>(result));
    const auto& report = std::get<ArchiveSafetyPreflightReport>(result);
    CHECK_FALSE(report.safe_to_extract);
    CHECK(has_code(report, "zip_slip"));
    CHECK(has_code(report, "absolute_extraction_path"));
}

TEST_CASE("archive safety preflight detects exact, case, and Unicode normalization collisions") {
    const auto bytes = make_zip({{"same.txt", bytes_from("1")},
                                 {"same.txt", bytes_from("2")},
                                 {"Readme.txt", bytes_from("3")},
                                 {"README.TXT", bytes_from("4")},
                                 {"caf\xc3\xa9.txt", bytes_from("5")},
                                 {"cafe\xcc\x81.txt", bytes_from("6")}});
    auto result = preflight_archive_safety(bytes);

    REQUIRE(std::holds_alternative<ArchiveSafetyPreflightReport>(result));
    const auto& report = std::get<ArchiveSafetyPreflightReport>(result);
    CHECK_FALSE(report.safe_to_extract);
    CHECK(has_code(report, "duplicate_path"));
    CHECK(has_code(report, "case_collision"));
    CHECK(has_code(report, "unicode_normalization_collision"));
}

TEST_CASE("archive safety preflight detects an archive nested in a member") {
    const auto inner = make_zip({{"inside.txt", bytes_from("content")}});
    const auto outer = make_zip({{"nested.zip", inner}});
    auto result = preflight_archive_safety(outer);

    REQUIRE(std::holds_alternative<ArchiveSafetyPreflightReport>(result));
    const auto& report = std::get<ArchiveSafetyPreflightReport>(result);
    CHECK(has_code(report, "nested_archive"));
    CHECK(report.safe_to_extract);
}

TEST_CASE("archive safety preflight reports escaping symbolic link targets") {
    const auto bytes = make_zip({{"dir/link", bytes_from("../../outside"), 0120777U}});
    ArchiveSafetyPreflightOptions options;
    options.archive.maximum_expanded_bytes = 1U << 20U;
    auto result = preflight_archive_safety(bytes, options);

    REQUIRE(std::holds_alternative<ArchiveSafetyPreflightReport>(result));
    const auto& report = std::get<ArchiveSafetyPreflightReport>(result);
    CHECK(has_code(report, "symbolic_link_present"));
    CHECK(has_code(report, "suspicious_symbolic_link"));
    CHECK_FALSE(report.safe_to_extract);
}

