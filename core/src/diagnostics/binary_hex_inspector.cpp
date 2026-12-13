// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/binary_hex_inspector.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kCancellationStride = 4U << 10U;
constexpr std::size_t kMaximumJpegHeaderScan = 64U << 10U;
constexpr char kHexDigits[] = "0123456789ABCDEF";

struct MagicSignature {
    BinaryFormat format;
    std::string_view bytes;
    std::size_t offset{};
    std::string_view required_prefix{};
};

constexpr std::string_view kPng{"\x89PNG\r\n\x1a\n", 8U};
constexpr std::string_view kJpeg{"\xff\xd8\xff", 3U};
constexpr std::string_view kGif87a = "GIF87a";
constexpr std::string_view kGif89a = "GIF89a";
constexpr std::string_view kZipLocal{"PK\x03\x04", 4U};
constexpr std::string_view kZipEmpty{"PK\x05\x06", 4U};
constexpr std::string_view kZipSpanned{"PK\x07\x08", 4U};
constexpr std::string_view kGzip{"\x1f\x8b\x08", 3U};
constexpr std::string_view kSevenZip{"7z\xbc\xaf\x27\x1c", 6U};
constexpr std::string_view kRar4{"Rar!\x1a\x07\x00", 7U};
constexpr std::string_view kRar5{"Rar!\x1a\x07\x01\x00", 8U};
constexpr std::string_view kPdf = "%PDF-";
constexpr std::string_view kSqlite{"SQLite format 3\0", 16U};
constexpr std::string_view kElf{"\x7f"
                                "ELF",
                                4U};
constexpr std::string_view kWasm{"\0asm", 4U};
constexpr std::string_view kBmp = "BM";
constexpr std::string_view kTiffLe{"II*\0", 4U};
constexpr std::string_view kTiffBe{"MM\0*", 4U};
constexpr std::string_view kWebp = "WEBP";
constexpr std::string_view kWave = "WAVE";
constexpr std::string_view kAvi = "AVI ";
constexpr std::string_view kRiff = "RIFF";
constexpr std::string_view kFtyp = "ftyp";
constexpr std::string_view kMz = "MZ";
constexpr std::string_view kMachO32Be{"\xfe\xed\xfa\xce", 4U};
constexpr std::string_view kMachO32Le{"\xce\xfa\xed\xfe", 4U};
constexpr std::string_view kMachO64Be{"\xfe\xed\xfa\xcf", 4U};
constexpr std::string_view kMachO64Le{"\xcf\xfa\xed\xfe", 4U};
constexpr std::string_view kIco{"\0\0\x01\0", 4U};

constexpr std::array<MagicSignature, 30U> kMagicSignatures{{
    {BinaryFormat::png, kPng},
    {BinaryFormat::jpeg, kJpeg},
    {BinaryFormat::gif, kGif87a},
    {BinaryFormat::gif, kGif89a},
    {BinaryFormat::zip, kZipLocal},
    {BinaryFormat::zip, kZipEmpty},
    {BinaryFormat::zip, kZipSpanned},
    {BinaryFormat::gzip, kGzip},
    {BinaryFormat::seven_zip, kSevenZip},
    {BinaryFormat::rar, kRar4},
    {BinaryFormat::rar, kRar5},
    {BinaryFormat::pdf, kPdf},
    {BinaryFormat::sqlite, kSqlite},
    {BinaryFormat::elf, kElf},
    {BinaryFormat::webassembly, kWasm},
    {BinaryFormat::bmp, kBmp},
    {BinaryFormat::tiff, kTiffLe},
    {BinaryFormat::tiff, kTiffBe},
    {BinaryFormat::webp, kWebp, 8U, kRiff},
    {BinaryFormat::wave, kWave, 8U, kRiff},
    {BinaryFormat::avi, kAvi, 8U, kRiff},
    {BinaryFormat::riff, kRiff},
    {BinaryFormat::mp4, kFtyp, 4U},
    {BinaryFormat::dos_mz, kMz},
    {BinaryFormat::mach_o, kMachO32Be},
    {BinaryFormat::mach_o, kMachO32Le},
    {BinaryFormat::mach_o, kMachO64Be},
    {BinaryFormat::mach_o, kMachO64Le},
    {BinaryFormat::windows_icon, kIco},
    {BinaryFormat::tar, "ustar", 257U},
}};

struct Detection {
    BinaryFormat format{BinaryFormat::unknown};
    BinarySignatureMatch match{BinarySignatureMatch::none};
    std::vector<std::string> possible_formats;
};

[[nodiscard]] std::uint8_t byte_at(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint8_t>(static_cast<unsigned char>(bytes[offset]));
}

[[nodiscard]] bool matches_at(std::string_view bytes, std::size_t offset,
                              std::string_view signature) noexcept {
    return offset <= bytes.size() && signature.size() <= bytes.size() - offset &&
           bytes.substr(offset, signature.size()) == signature;
}

[[nodiscard]] std::uint32_t read_u32_be(std::string_view bytes, std::size_t offset) noexcept {
    return (static_cast<std::uint32_t>(byte_at(bytes, offset)) << 24U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 1U)) << 16U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 2U)) << 8U) |
           static_cast<std::uint32_t>(byte_at(bytes, offset + 3U));
}

[[nodiscard]] std::uint32_t read_u32_le(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(byte_at(bytes, offset)) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 1U)) << 8U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 2U)) << 16U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 3U)) << 24U);
}

[[nodiscard]] std::uint16_t read_u16_be(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(byte_at(bytes, offset)) << 8U) |
                                      static_cast<std::uint16_t>(byte_at(bytes, offset + 1U)));
}

[[nodiscard]] std::uint16_t read_u16_le(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(byte_at(bytes, offset)) |
                                      (static_cast<std::uint16_t>(byte_at(bytes, offset + 1U)) << 8U));
}

[[nodiscard]] std::uint64_t read_uint(std::string_view bytes, std::size_t offset, std::size_t count,
                                      bool little_endian) noexcept {
    std::uint64_t value = 0U;
    for (std::size_t index = 0U; index < count; ++index) {
        const auto shift_index = little_endian ? index : count - index - 1U;
        value |= static_cast<std::uint64_t>(byte_at(bytes, offset + index)) << (shift_index * 8U);
    }
    return value;
}

[[nodiscard]] std::string hex_bytes(std::string_view bytes, std::size_t offset, std::size_t count) {
    std::string result;
    result.reserve(count * 2U + (count == 0U ? 0U : count - 1U));
    for (std::size_t index = 0U; index < count; ++index) {
        if (index != 0U) {
            result.push_back(' ');
        }
        const auto byte = byte_at(bytes, offset + index);
        result.push_back(kHexDigits[byte >> 4U]);
        result.push_back(kHexDigits[byte & 0x0FU]);
    }
    return result;
}

void add_field(std::vector<BinaryHeaderField>& fields, std::string name, std::string value,
               std::size_t offset, std::size_t length) {
    fields.push_back(BinaryHeaderField{std::move(name), std::move(value), offset, length});
}

void add_decimal(std::vector<BinaryHeaderField>& fields, std::string name, std::uint64_t value,
                 std::size_t offset, std::size_t length) {
    add_field(fields, std::move(name), std::to_string(value), offset, length);
}

void add_hex(std::vector<BinaryHeaderField>& fields, std::string name, std::uint64_t value,
             std::size_t offset, std::size_t length) {
    constexpr char digits[] = "0123456789ABCDEF";
    std::string output("0x");
    bool emitted = false;
    for (int shift = static_cast<int>(length * 8U); shift > 0; shift -= 4) {
        const auto digit = static_cast<unsigned int>((value >> static_cast<unsigned int>(shift - 4)) & 0x0FU);
        if (digit != 0U || emitted || shift == 4) {
            output.push_back(digits[digit]);
            emitted = true;
        }
    }
    add_field(fields, std::move(name), std::move(output), offset, length);
}

[[nodiscard]] bool prefix_matches_partial(std::string_view bytes, const MagicSignature& signature) noexcept {
    if (signature.offset >= bytes.size() ||
        (!signature.required_prefix.empty() && !matches_at(bytes, 0U, signature.required_prefix))) {
        return false;
    }
    const auto available = bytes.size() - signature.offset;
    if (available >= signature.bytes.size()) {
        return false;
    }
    return signature.bytes.substr(0U, available) == bytes.substr(signature.offset, available);
}

[[nodiscard]] Detection detect_format(std::string_view bytes) {
    if (bytes.empty()) {
        return Detection{BinaryFormat::empty, BinarySignatureMatch::none, {}};
    }

    for (const auto& signature : kMagicSignatures) {
        if (matches_at(bytes, signature.offset, signature.bytes) &&
            (signature.required_prefix.empty() || matches_at(bytes, 0U, signature.required_prefix))) {
            return Detection{signature.format, BinarySignatureMatch::exact, {}};
        }
    }

    Detection detection;
    for (const auto& signature : kMagicSignatures) {
        if (prefix_matches_partial(bytes, signature)) {
            const auto candidate = std::string(to_string(signature.format));
            if (std::find(detection.possible_formats.begin(), detection.possible_formats.end(), candidate) ==
                detection.possible_formats.end()) {
                detection.possible_formats.push_back(candidate);
            }
        }
    }
    if (!detection.possible_formats.empty()) {
        detection.match = BinarySignatureMatch::partial;
    }
    return detection;
}

[[nodiscard]] bool is_jpeg_start_of_frame(std::uint8_t marker) noexcept {
    switch (marker) {
    case 0xC0U:
    case 0xC1U:
    case 0xC2U:
    case 0xC3U:
    case 0xC5U:
    case 0xC6U:
    case 0xC7U:
    case 0xC9U:
    case 0xCAU:
    case 0xCBU:
    case 0xCDU:
    case 0xCEU:
    case 0xCFU:
        return true;
    default:
        return false;
    }
}

void interpret_jpeg_header(std::string_view bytes, std::vector<BinaryHeaderField>& fields,
                           std::stop_token cancellation) {
    const auto scan_limit = std::min(bytes.size(), kMaximumJpegHeaderScan);
    std::size_t cursor = 2U;
    while (cursor < scan_limit) {
        if ((cursor & (kCancellationStride - 1U)) == 0U && cancellation.stop_requested()) {
            return;
        }
        if (byte_at(bytes, cursor) != 0xFFU) {
            return;
        }
        while (cursor < scan_limit && byte_at(bytes, cursor) == 0xFFU) {
            ++cursor;
        }
        if (cursor >= scan_limit) {
            return;
        }
        const auto marker = byte_at(bytes, cursor++);
        if (marker == 0x00U || marker == 0xD9U || marker == 0xDAU) {
            return;
        }
        if (marker == 0x01U || (marker >= 0xD0U && marker <= 0xD7U)) {
            continue;
        }
        if (cursor > scan_limit || scan_limit - cursor < 2U) {
            return;
        }
        const auto segment_length = static_cast<std::size_t>(read_u16_be(bytes, cursor));
        if (segment_length < 2U || segment_length > scan_limit - cursor) {
            return;
        }
        if (is_jpeg_start_of_frame(marker) && segment_length >= 8U) {
            const auto height = read_u16_be(bytes, cursor + 3U);
            const auto width = read_u16_be(bytes, cursor + 5U);
            add_decimal(fields, "Image width", width, cursor + 5U, 2U);
            add_decimal(fields, "Image height", height, cursor + 3U, 2U);
            add_decimal(fields, "Sample precision", byte_at(bytes, cursor + 2U), cursor + 2U, 1U);
            add_decimal(fields, "Component count", byte_at(bytes, cursor + 7U), cursor + 7U, 1U);
            return;
        }
        cursor += segment_length;
    }
}

[[nodiscard]] BinaryFormat refine_and_interpret(std::string_view bytes, BinaryFormat format,
                                                std::vector<BinaryHeaderField>& fields,
                                                std::stop_token cancellation) {
    switch (format) {
    case BinaryFormat::png:
        if (bytes.size() >= 16U) {
            add_decimal(fields, "First chunk length", read_u32_be(bytes, 8U), 8U, 4U);
            add_field(fields, "First chunk type", hex_bytes(bytes, 12U, 4U), 12U, 4U);
        }
        if (bytes.size() >= 29U && bytes.substr(12U, 4U) == "IHDR" && read_u32_be(bytes, 8U) >= 13U) {
            add_decimal(fields, "Image width", read_u32_be(bytes, 16U), 16U, 4U);
            add_decimal(fields, "Image height", read_u32_be(bytes, 20U), 20U, 4U);
            add_decimal(fields, "Bit depth", byte_at(bytes, 24U), 24U, 1U);
            add_decimal(fields, "Color type", byte_at(bytes, 25U), 25U, 1U);
        }
        break;
    case BinaryFormat::jpeg:
        interpret_jpeg_header(bytes, fields, cancellation);
        break;
    case BinaryFormat::gif:
        if (bytes.size() >= 10U) {
            add_decimal(fields, "Canvas width", read_u16_le(bytes, 6U), 6U, 2U);
            add_decimal(fields, "Canvas height", read_u16_le(bytes, 8U), 8U, 2U);
        }
        break;
    case BinaryFormat::zip:
        if (bytes.size() >= 30U && matches_at(bytes, 0U, kZipLocal)) {
            add_hex(fields, "General-purpose flags", read_u16_le(bytes, 6U), 6U, 2U);
            add_decimal(fields, "Compression method", read_u16_le(bytes, 8U), 8U, 2U);
            add_decimal(fields, "Filename byte length", read_u16_le(bytes, 26U), 26U, 2U);
            add_decimal(fields, "Extra field byte length", read_u16_le(bytes, 28U), 28U, 2U);
        }
        break;
    case BinaryFormat::gzip:
        if (bytes.size() >= 10U) {
            add_hex(fields, "Flags", byte_at(bytes, 3U), 3U, 1U);
            add_decimal(fields, "Modification time (Unix seconds)", read_u32_le(bytes, 4U), 4U, 4U);
            add_decimal(fields, "Extra flags", byte_at(bytes, 8U), 8U, 1U);
            add_decimal(fields, "Compression OS code", byte_at(bytes, 9U), 9U, 1U);
        }
        break;
    case BinaryFormat::pdf:
        if (bytes.size() >= 8U) {
            const auto major = byte_at(bytes, 5U);
            const auto separator = byte_at(bytes, 6U);
            const auto minor = byte_at(bytes, 7U);
            if (major >= '0' && major <= '9' && separator == '.' && minor >= '0' && minor <= '9') {
                add_field(fields, "PDF version", std::string(bytes.substr(5U, 3U)), 5U, 3U);
            }
        }
        break;
    case BinaryFormat::sqlite:
        if (bytes.size() >= 20U) {
            const auto encoded_page_size = read_u16_be(bytes, 16U);
            const auto page_size = encoded_page_size == 1U ? 65'536U : encoded_page_size;
            add_decimal(fields, "Page size", page_size, 16U, 2U);
        }
        if (bytes.size() >= 64U) {
            add_decimal(fields, "Schema format version", byte_at(bytes, 44U), 44U, 1U);
            add_decimal(fields, "SQLite write format version", byte_at(bytes, 18U), 18U, 1U);
            add_decimal(fields, "SQLite read format version", byte_at(bytes, 19U), 19U, 1U);
        }
        break;
    case BinaryFormat::elf:
        if (bytes.size() >= 20U) {
            const auto class_code = byte_at(bytes, 4U);
            const auto data_code = byte_at(bytes, 5U);
            const bool valid_class = class_code == 1U || class_code == 2U;
            const bool valid_data = data_code == 1U || data_code == 2U;
            if (valid_class) {
                add_field(fields, "ELF class", class_code == 1U ? "32-bit" : "64-bit", 4U, 1U);
            }
            if (valid_data) {
                add_field(fields, "Byte order", data_code == 1U ? "little-endian" : "big-endian", 5U, 1U);
            }
            if (valid_data) {
                const bool little = data_code == 1U;
                add_hex(fields, "Object type", read_uint(bytes, 16U, 2U, little), 16U, 2U);
                add_hex(fields, "Machine", read_uint(bytes, 18U, 2U, little), 18U, 2U);
            }
        }
        break;
    case BinaryFormat::bmp:
        if (bytes.size() >= 14U) {
            add_decimal(fields, "Declared file size", read_u32_le(bytes, 2U), 2U, 4U);
            add_decimal(fields, "Pixel data offset", read_u32_le(bytes, 10U), 10U, 4U);
        }
        if (bytes.size() >= 26U && read_u32_le(bytes, 14U) >= 40U) {
            const auto width = std::bit_cast<std::int32_t>(read_u32_le(bytes, 18U));
            const auto signed_height = std::bit_cast<std::int32_t>(read_u32_le(bytes, 22U));
            const auto height = signed_height < 0 ? -static_cast<std::int64_t>(signed_height)
                                                  : static_cast<std::int64_t>(signed_height);
            add_field(fields, "Image width", std::to_string(width), 18U, 4U);
            add_decimal(fields, "Image height", static_cast<std::uint64_t>(height), 22U, 4U);
            add_field(fields, "Row order", signed_height < 0 ? "top-down" : "bottom-up", 22U, 4U);
        }
        break;
    case BinaryFormat::tiff:
        if (bytes.size() >= 4U) {
            const bool little = bytes.substr(0U, 2U) == "II";
            add_decimal(fields, "TIFF magic number", read_uint(bytes, 2U, 2U, little), 2U, 2U);
        }
        if (bytes.size() >= 8U) {
            const bool little = bytes.substr(0U, 2U) == "II";
            add_hex(fields, "First image directory offset", read_uint(bytes, 4U, 4U, little), 4U, 4U);
        }
        break;
    case BinaryFormat::webp:
    case BinaryFormat::wave:
    case BinaryFormat::avi:
    case BinaryFormat::riff:
        if (bytes.size() >= 12U) {
            add_decimal(fields, "Declared container size", read_u32_le(bytes, 4U) + 8ULL, 4U, 4U);
            add_field(fields, "Form type", hex_bytes(bytes, 8U, 4U), 8U, 4U);
        }
        if (format == BinaryFormat::riff && bytes.size() >= 12U) {
            const auto form_type = bytes.substr(8U, 4U);
            if (form_type == kWebp) {
                format = BinaryFormat::webp;
            } else if (form_type == kWave) {
                format = BinaryFormat::wave;
            } else if (form_type == kAvi) {
                format = BinaryFormat::avi;
            }
        }
        break;
    case BinaryFormat::mp4:
        if (bytes.size() >= 8U) {
            add_decimal(fields, "Declared box size", read_u32_be(bytes, 0U), 0U, 4U);
        }
        if (bytes.size() >= 12U) {
            add_field(fields, "Major brand", hex_bytes(bytes, 8U, 4U), 8U, 4U);
        }
        break;
    case BinaryFormat::dos_mz: {
        if (bytes.size() >= 64U) {
            const auto pe_offset = static_cast<std::size_t>(read_u32_le(bytes, 60U));
            add_decimal(fields, "PE header offset", pe_offset, 60U, 4U);
            if (pe_offset <= bytes.size() && bytes.size() - pe_offset >= 24U &&
                bytes.substr(pe_offset, 4U) == std::string_view("PE\0\0", 4U)) {
                format = BinaryFormat::portable_executable;
                add_hex(fields, "Machine", read_u16_le(bytes, pe_offset + 4U), pe_offset + 4U, 2U);
                add_decimal(fields, "Section count", read_u16_le(bytes, pe_offset + 6U), pe_offset + 6U, 2U);
                add_decimal(fields, "Optional header size", read_u16_le(bytes, pe_offset + 20U),
                            pe_offset + 20U, 2U);
            }
        }
        break;
    }
    case BinaryFormat::portable_executable:
        // The PE subtype is selected while interpreting a DOS MZ header above.
        break;
    case BinaryFormat::mach_o:
        if (bytes.size() >= 12U) {
            const bool little = bytes.substr(0U, 4U) == kMachO32Le || bytes.substr(0U, 4U) == kMachO64Le;
            const bool wide = bytes.substr(0U, 4U) == kMachO64Be || bytes.substr(0U, 4U) == kMachO64Le;
            add_hex(fields, "CPU type", read_uint(bytes, 4U, 4U, little), 4U, 4U);
            add_hex(fields, "CPU subtype", read_uint(bytes, 8U, 4U, little), 8U, 4U);
            add_field(fields, "Mach-O word size", wide ? "64-bit" : "32-bit", 0U, 4U);
        }
        break;
    case BinaryFormat::tar:
        if (bytes.size() >= 265U) {
            add_field(fields, "UStar version bytes", hex_bytes(bytes, 263U, 2U), 263U, 2U);
        }
        break;
    case BinaryFormat::webassembly:
        if (bytes.size() >= 8U) {
            add_decimal(fields, "WebAssembly version", read_u32_le(bytes, 4U), 4U, 4U);
        }
        break;
    case BinaryFormat::gif:
    case BinaryFormat::zip:
    case BinaryFormat::seven_zip:
    case BinaryFormat::rar:
    case BinaryFormat::windows_icon:
    case BinaryFormat::unknown:
    case BinaryFormat::empty:
        break;
    }
    return format;
}

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled_error() {
    return OperationError{OperationErrorCode::cancelled, "Binary inspection was cancelled."};
}

} // namespace

OperationResult<BinaryInspectorReport> inspect_binary_bytes(std::string_view bytes,
                                                            const BinaryInspectorOptions& options,
                                                            std::stop_token cancellation) {
    if (options.maximum_bytes > kBinaryHexInspectorMaximumViewBytes) {
        return invalid_input("The requested hex view exceeds the supported byte limit.");
    }
    if (options.bytes_per_row < 8U || options.bytes_per_row > kBinaryHexInspectorMaximumBytesPerRow) {
        return invalid_input("Bytes per row must be between 8 and 64.");
    }
    if (options.offset > bytes.size()) {
        return invalid_input("The requested view offset is past the end of the input.");
    }
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }

    BinaryInspectorReport report;
    report.total_bytes = bytes.size();
    report.view_offset = options.offset;
    report.requested_view_bytes = options.maximum_bytes;

    auto detection = detect_format(bytes);
    report.signature_match = detection.match;
    report.possible_formats = std::move(detection.possible_formats);
    report.format = refine_and_interpret(bytes, detection.format, report.header_fields, cancellation);
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }

    const auto remaining = bytes.size() - options.offset;
    report.bytes_shown = std::min(remaining, options.maximum_bytes);
    report.view_truncated = report.bytes_shown < remaining;
    if (report.bytes_shown == 0U) {
        return report;
    }

    const auto row_count = (report.bytes_shown - 1U) / options.bytes_per_row + 1U;
    report.rows.reserve(row_count);
    for (std::size_t row_start = 0U; row_start < report.bytes_shown;) {
        if ((row_start & (kCancellationStride - 1U)) == 0U && cancellation.stop_requested()) {
            return cancelled_error();
        }
        const auto row_length = std::min(options.bytes_per_row, report.bytes_shown - row_start);
        const auto absolute_offset = options.offset + row_start;
        const auto row_bytes = bytes.substr(absolute_offset, row_length);
        std::string hexadecimal;
        hexadecimal.reserve(row_length * 3U - 1U);
        std::string ascii;
        ascii.reserve(row_length);
        for (std::size_t index = 0U; index < row_length; ++index) {
            const auto value = byte_at(row_bytes, index);
            if (index != 0U) {
                hexadecimal.push_back(' ');
            }
            hexadecimal.push_back(kHexDigits[value >> 4U]);
            hexadecimal.push_back(kHexDigits[value & 0x0FU]);
            ascii.push_back(value >= 0x20U && value <= 0x7EU ? static_cast<char>(value) : '.');
        }
        report.rows.push_back(
            BinaryHexRow{absolute_offset, row_length, std::move(hexadecimal), std::move(ascii)});
        row_start += row_length;
    }
    return report;
}

OperationResult<BinaryComparisonReport> compare_binary_bytes(std::string_view left, std::string_view right,
                                                             const BinaryComparisonOptions& options,
                                                             std::stop_token cancellation) {
    if (options.maximum_bytes > kBinaryHexInspectorMaximumComparisonBytes) {
        return invalid_input("The requested comparison exceeds the supported byte limit.");
    }
    if (options.maximum_differences > kBinaryHexInspectorMaximumDifferences) {
        return invalid_input("The requested difference list exceeds the supported item limit.");
    }
    if (options.offset > std::max(left.size(), right.size())) {
        return invalid_input("The comparison offset is past the end of both inputs.");
    }
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }

    BinaryComparisonReport report;
    report.left_size = left.size();
    report.right_size = right.size();
    report.offset = options.offset;
    const auto left_remaining = options.offset < left.size() ? left.size() - options.offset : 0U;
    const auto right_remaining = options.offset < right.size() ? right.size() - options.offset : 0U;
    const auto available = std::max(left_remaining, right_remaining);
    report.bytes_compared = std::min(available, options.maximum_bytes);
    report.comparison_truncated = report.bytes_compared < available;
    report.differences.reserve(std::min(options.maximum_differences, report.bytes_compared));

    for (std::size_t index = 0U; index < report.bytes_compared; ++index) {
        if ((index & (kCancellationStride - 1U)) == 0U && cancellation.stop_requested()) {
            return cancelled_error();
        }
        const bool has_left = index < left_remaining;
        const bool has_right = index < right_remaining;
        const auto left_byte =
            has_left ? std::optional<std::uint8_t>{byte_at(left, options.offset + index)} : std::nullopt;
        const auto right_byte =
            has_right ? std::optional<std::uint8_t>{byte_at(right, options.offset + index)} : std::nullopt;
        if (left_byte == right_byte) {
            continue;
        }
        ++report.difference_count;
        if (report.differences.size() < options.maximum_differences) {
            report.differences.push_back(BinaryDifference{options.offset + index, left_byte, right_byte});
        } else {
            report.difference_list_truncated = true;
        }
    }
    report.compared_range_equal = report.difference_count == 0U;
    if (options.offset == 0U && !report.comparison_truncated) {
        report.inputs_identical = report.compared_range_equal;
    }
    return report;
}

OperationResult<BinaryRegion> extract_binary_region(std::string_view bytes, std::size_t offset,
                                                    std::size_t length, std::stop_token cancellation) {
    if (length > kBinaryHexInspectorMaximumRegionBytes) {
        return invalid_input("The requested extraction exceeds the supported byte limit.");
    }
    if (offset > bytes.size() || length > bytes.size() - offset) {
        return invalid_input("The requested region is outside the available input bytes.");
    }
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }

    BinaryRegion result;
    result.offset = offset;
    result.bytes.reserve(length);
    for (std::size_t copied = 0U; copied < length;) {
        if ((copied & (kCancellationStride - 1U)) == 0U && cancellation.stop_requested()) {
            return cancelled_error();
        }
        const auto chunk_size = std::min(kCancellationStride, length - copied);
        result.bytes.append(bytes.data() + offset + copied, chunk_size);
        copied += chunk_size;
    }
    return result;
}

std::string_view to_string(BinaryFormat format) noexcept {
    switch (format) {
    case BinaryFormat::empty:
        return "empty input";
    case BinaryFormat::unknown:
        return "unknown binary data";
    case BinaryFormat::png:
        return "PNG image";
    case BinaryFormat::jpeg:
        return "JPEG image";
    case BinaryFormat::gif:
        return "GIF image";
    case BinaryFormat::zip:
        return "ZIP archive or ZIP-based document";
    case BinaryFormat::gzip:
        return "GZIP stream";
    case BinaryFormat::seven_zip:
        return "7-Zip archive";
    case BinaryFormat::rar:
        return "RAR archive";
    case BinaryFormat::pdf:
        return "PDF document";
    case BinaryFormat::sqlite:
        return "SQLite database";
    case BinaryFormat::elf:
        return "ELF executable or object";
    case BinaryFormat::webassembly:
        return "WebAssembly module";
    case BinaryFormat::bmp:
        return "BMP image";
    case BinaryFormat::tiff:
        return "TIFF image";
    case BinaryFormat::webp:
        return "WebP image";
    case BinaryFormat::wave:
        return "WAVE audio";
    case BinaryFormat::avi:
        return "AVI video";
    case BinaryFormat::riff:
        return "RIFF container";
    case BinaryFormat::mp4:
        return "ISO Base Media container";
    case BinaryFormat::dos_mz:
        return "DOS MZ executable";
    case BinaryFormat::portable_executable:
        return "PE executable or object";
    case BinaryFormat::mach_o:
        return "Mach-O executable or object";
    case BinaryFormat::windows_icon:
        return "Windows icon";
    case BinaryFormat::tar:
        return "UStar tar archive";
    }
    return "unknown binary data";
}

std::string_view to_string(BinarySignatureMatch match) noexcept {
    switch (match) {
    case BinarySignatureMatch::none:
        return "none";
    case BinarySignatureMatch::exact:
        return "exact";
    case BinarySignatureMatch::partial:
        return "partial";
    }
    return "none";
}

} // namespace nudglet::diagnostics
