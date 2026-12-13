// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/file_identity.h"
#include "nudglet/utility/utf8.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <string_view>
#include <system_error>
#include <utility>

namespace nudglet::diagnostics {
namespace {

enum class HeaderValidation { none, pdf_version };

struct Signature {
    std::string_view name;
    std::string_view bytes;
    std::size_t offset;
    std::initializer_list<std::string_view> extensions;
    std::string_view required_prefix{};
    std::size_t minimum_size{};
    HeaderValidation validation{HeaderValidation::none};
};

constexpr std::string_view kWebp = "WEBP";
constexpr std::string_view kWave = "WAVE";
constexpr std::string_view kAvi = "AVI ";
constexpr std::string_view kFtyp = "ftyp";
constexpr std::string_view kPdf = "%PDF-";
constexpr std::string_view kPng{"\x89PNG\r\n\x1a\n", 8};
constexpr std::string_view kJpeg{"\xff\xd8\xff", 3};
constexpr std::string_view kGif87a = "GIF87a";
constexpr std::string_view kGif89a = "GIF89a";
constexpr std::string_view kZipLocal{"PK\x03\x04", 4};
constexpr std::string_view kZipEmpty{"PK\x05\x06", 4};
constexpr std::string_view kZipSpanned{"PK\x07\x08", 4};
constexpr std::string_view kGzip{"\x1f\x8b\x08", 3};
constexpr std::string_view kSevenZip{"7z\xbc\xaf\x27\x1c", 6};
constexpr std::string_view kRar4{"Rar!\x1a\x07\x00", 7};
constexpr std::string_view kRar5{"Rar!\x1a\x07\x01\x00", 8};
constexpr std::string_view kElf{"\x7f"
                                "ELF",
                                4};
constexpr std::string_view kSqlite{"SQLite format 3\0", 16};
constexpr std::string_view kOle{"\xd0\xcf\x11\xe0\xa1\xb1\x1a\xe1", 8};
constexpr std::string_view kMachO32Be{"\xfe\xed\xfa\xce", 4};
constexpr std::string_view kMachO32Le{"\xce\xfa\xed\xfe", 4};
constexpr std::string_view kMachO64Be{"\xfe\xed\xfa\xcf", 4};
constexpr std::string_view kMachO64Le{"\xcf\xfa\xed\xfe", 4};
constexpr std::string_view kBmp = "BM";
constexpr std::string_view kTiffLe{"II*\0", 4};
constexpr std::string_view kTiffBe{"MM\0*", 4};
constexpr std::string_view kWasm{"\0asm", 4};
constexpr std::string_view kCab{"MSCF", 4};
constexpr std::string_view kIco{"\0\0\x01\0", 4};

constexpr std::array<Signature, 29> kSignatures{{
    {"PDF document", kPdf, 0, {".pdf"}, {}, 8, HeaderValidation::pdf_version},
    {"PNG image", kPng, 0, {".png"}},
    {"JPEG image", kJpeg, 0, {".jpg", ".jpeg", ".jpe"}},
    {"GIF image", kGif87a, 0, {".gif"}},
    {"GIF image", kGif89a, 0, {".gif"}},
    {"ZIP archive or ZIP-based document",
     kZipLocal,
     0,
     {".zip", ".docx", ".xlsx", ".pptx", ".jar", ".apk", ".odt", ".ods", ".odp", ".epub"}},
    {"ZIP archive or ZIP-based document",
     kZipEmpty,
     0,
     {".zip", ".docx", ".xlsx", ".pptx", ".jar", ".apk", ".odt", ".ods", ".odp", ".epub"}},
    {"ZIP archive or ZIP-based document",
     kZipSpanned,
     0,
     {".zip", ".docx", ".xlsx", ".pptx", ".jar", ".apk", ".odt", ".ods", ".odp", ".epub"}},
    {"GZIP archive", kGzip, 0, {".gz", ".tgz"}},
    {"7-Zip archive", kSevenZip, 0, {".7z"}},
    {"RAR archive", kRar4, 0, {".rar"}},
    {"RAR archive", kRar5, 0, {".rar"}},
    {"ELF executable or shared object", kElf, 0, {".elf", ".so", ".o", ".bin"}},
    {"SQLite database", kSqlite, 0, {".sqlite", ".sqlite3", ".db"}},
    {"OLE compound document", kOle, 0, {".doc", ".xls", ".ppt", ".msi", ".msg"}},
    {"Mach-O executable or object", kMachO32Be, 0, {".macho", ".dylib", ".o"}},
    {"Mach-O executable or object", kMachO32Le, 0, {".macho", ".dylib", ".o"}},
    {"Mach-O executable or object", kMachO64Be, 0, {".macho", ".dylib", ".o"}},
    {"Mach-O executable or object", kMachO64Le, 0, {".macho", ".dylib", ".o"}},
    {"BMP image", kBmp, 0, {".bmp", ".dib"}},
    {"TIFF image", kTiffLe, 0, {".tif", ".tiff"}},
    {"TIFF image", kTiffBe, 0, {".tif", ".tiff"}},
    {"WebAssembly module", kWasm, 0, {".wasm"}},
    {"Windows Cabinet archive", kCab, 0, {".cab"}},
    {"Windows icon", kIco, 0, {".ico"}},
    {"WebP image", kWebp, 8, {".webp"}, "RIFF"},
    {"WAVE audio", kWave, 8, {".wav"}, "RIFF"},
    {"AVI video", kAvi, 8, {".avi"}, "RIFF"},
    {"MP4-family media container", kFtyp, 4, {".mp4", ".m4v", ".mov", ".3gp", ".3g2"}},
}};

[[nodiscard]] std::string lowercase_ascii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char character) {
        if (character >= 'A' && character <= 'Z') {
            return static_cast<char>(character - 'A' + 'a');
        }
        return static_cast<char>(character);
    });
    return value;
}

[[nodiscard]] std::string path_text(const std::filesystem::path& path) {
    return utility::to_utf8(path.extension().u8string());
}

[[nodiscard]] bool bytes_match(std::string_view bytes, const Signature& signature) noexcept {
    const auto minimum_size = std::max(signature.minimum_size, signature.offset + signature.bytes.size());
    if (bytes.size() < minimum_size) {
        return false;
    }
    if (!signature.required_prefix.empty() &&
        (bytes.size() < signature.required_prefix.size() ||
         bytes.substr(0, signature.required_prefix.size()) != signature.required_prefix)) {
        return false;
    }
    if (bytes.substr(signature.offset, signature.bytes.size()) != signature.bytes) {
        return false;
    }
    if (signature.validation == HeaderValidation::pdf_version) {
        return bytes[5] >= '0' && bytes[5] <= '9' && bytes[6] == '.' && bytes[7] >= '0' && bytes[7] <= '9';
    }
    return true;
}

[[nodiscard]] bool is_probable_truncated_match(std::string_view bytes, const Signature& signature) noexcept {
    if (signature.offset != 0 || bytes.empty()) {
        return false;
    }
    const auto minimum_size = std::max(signature.minimum_size, signature.bytes.size());
    if (bytes.size() >= minimum_size) {
        return false;
    }
    const auto comparable_size = std::min(bytes.size(), signature.bytes.size());
    if (signature.bytes.substr(0, comparable_size) != bytes.substr(0, comparable_size)) {
        return false;
    }
    if (signature.validation == HeaderValidation::pdf_version) {
        if (bytes.size() >= 6 && (bytes[5] < '0' || bytes[5] > '9')) {
            return false;
        }
        if (bytes.size() >= 7 && bytes[6] != '.') {
            return false;
        }
        if (bytes.size() >= 8 && (bytes[7] < '0' || bytes[7] > '9')) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool extension_is_expected(std::string_view actual, const std::vector<std::string>& expected) {
    return std::any_of(expected.begin(), expected.end(),
                       [actual](const std::string& candidate) { return actual == candidate; });
}

[[nodiscard]] std::vector<std::string> copy_extensions(const Signature& signature) {
    std::vector<std::string> result;
    result.reserve(signature.extensions.size());
    for (const auto extension : signature.extensions) {
        result.emplace_back(extension);
    }
    return result;
}

[[nodiscard]] std::optional<std::uint16_t> read_u16_le(std::string_view bytes, std::size_t offset) noexcept {
    if (offset > bytes.size() || bytes.size() - offset < 2) {
        return std::nullopt;
    }
    const auto low = static_cast<unsigned char>(bytes[offset]);
    const auto high = static_cast<unsigned char>(bytes[offset + 1]);
    return static_cast<std::uint16_t>(low | (static_cast<std::uint16_t>(high) << 8U));
}

[[nodiscard]] std::optional<std::uint16_t> read_u16_be(std::string_view bytes, std::size_t offset) noexcept {
    if (offset > bytes.size() || bytes.size() - offset < 2) {
        return std::nullopt;
    }
    const auto high = static_cast<unsigned char>(bytes[offset]);
    const auto low = static_cast<unsigned char>(bytes[offset + 1]);
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(high) << 8U) | low);
}

[[nodiscard]] std::optional<std::uint32_t> read_u32_le(std::string_view bytes, std::size_t offset) noexcept {
    if (offset > bytes.size() || bytes.size() - offset < 4) {
        return std::nullopt;
    }
    const auto b0 = static_cast<unsigned char>(bytes[offset]);
    const auto b1 = static_cast<unsigned char>(bytes[offset + 1]);
    const auto b2 = static_cast<unsigned char>(bytes[offset + 2]);
    const auto b3 = static_cast<unsigned char>(bytes[offset + 3]);
    return static_cast<std::uint32_t>(b0) | (static_cast<std::uint32_t>(b1) << 8U) |
           (static_cast<std::uint32_t>(b2) << 16U) | (static_cast<std::uint32_t>(b3) << 24U);
}

[[nodiscard]] std::optional<std::uint32_t> read_u32_be(std::string_view bytes, std::size_t offset) noexcept {
    if (offset > bytes.size() || bytes.size() - offset < 4) {
        return std::nullopt;
    }
    const auto b0 = static_cast<unsigned char>(bytes[offset]);
    const auto b1 = static_cast<unsigned char>(bytes[offset + 1]);
    const auto b2 = static_cast<unsigned char>(bytes[offset + 2]);
    const auto b3 = static_cast<unsigned char>(bytes[offset + 3]);
    return (static_cast<std::uint32_t>(b0) << 24U) | (static_cast<std::uint32_t>(b1) << 16U) |
           (static_cast<std::uint32_t>(b2) << 8U) | static_cast<std::uint32_t>(b3);
}

void add_filename_indicators(FileIdentityReport& report, const std::filesystem::path& path) {
    if (report.extension_mismatch) {
        report.filename_indicators.push_back(FileIdentityNameIndicator::extension_mismatch);
    }

    const auto filename = lowercase_ascii(utility::to_utf8(path.filename().u8string()));
    if (filename.empty()) {
        return;
    }
    if (filename.back() == '.' || filename.back() == ' ') {
        report.filename_indicators.push_back(FileIdentityNameIndicator::trailing_dot_or_space);
    }

    constexpr std::array<std::string_view, 8> kBidirectionalControls{
        "\xe2\x80\xaa", "\xe2\x80\xab", "\xe2\x80\xac", "\xe2\x80\xad",
        "\xe2\x80\xae", "\xe2\x81\xa6", "\xe2\x81\xa7", "\xe2\x81\xa8"};
    if (std::any_of(kBidirectionalControls.begin(), kBidirectionalControls.end(),
                    [&filename](std::string_view control) { return filename.find(control) != std::string::npos; }) ||
        filename.find("\xe2\x81\xa9") != std::string::npos) {
        report.filename_indicators.push_back(FileIdentityNameIndicator::bidirectional_control);
    }

    const auto last_dot = filename.rfind('.');
    if (last_dot == std::string::npos || last_dot == 0) {
        return;
    }
    const auto previous_dot = filename.rfind('.', last_dot - 1);
    if (previous_dot == std::string::npos || previous_dot == 0 || previous_dot + 1 >= last_dot) {
        return;
    }
    const auto preceding_suffix = std::string_view(filename).substr(previous_dot, last_dot - previous_dot);
    const auto final_suffix = std::string_view(filename).substr(last_dot);
    constexpr std::array<std::string_view, 11> kActiveSuffixes{
        ".exe", ".com", ".scr", ".bat", ".cmd", ".ps1", ".js", ".vbs", ".hta", ".lnk", ".sh"};
    constexpr std::array<std::string_view, 16> kDisguiseSuffixes{
        ".pdf", ".doc", ".docx", ".xls", ".xlsx", ".ppt", ".pptx", ".txt",
        ".rtf", ".jpg", ".jpeg", ".png", ".gif", ".bmp", ".tif", ".tiff"};
    const auto is_active = [&kActiveSuffixes](std::string_view suffix) {
        return std::find(kActiveSuffixes.begin(), kActiveSuffixes.end(), suffix) != kActiveSuffixes.end();
    };
    const auto is_disguise = [&kDisguiseSuffixes](std::string_view suffix) {
        return std::find(kDisguiseSuffixes.begin(), kDisguiseSuffixes.end(), suffix) != kDisguiseSuffixes.end();
    };
    if ((is_active(preceding_suffix) && is_disguise(final_suffix)) ||
        (is_disguise(preceding_suffix) && is_active(final_suffix))) {
        report.filename_indicators.push_back(FileIdentityNameIndicator::active_suffix_in_double_extension);
    }
}

[[nodiscard]] std::optional<std::string> mime_for_format(std::string_view name) {
    if (name == "PDF document") return "application/pdf";
    if (name == "PNG image") return "image/png";
    if (name == "JPEG image") return "image/jpeg";
    if (name == "GIF image") return "image/gif";
    // A ZIP signature cannot distinguish plain ZIP from the many ZIP-based
    // document and application formats, so no MIME claim is made here.
    if (name == "GZIP archive") return "application/gzip";
    if (name == "7-Zip archive") return "application/x-7z-compressed";
    if (name == "RAR archive") return "application/vnd.rar";
    if (name == "SQLite database") return "application/vnd.sqlite3";
    if (name == "BMP image") return "image/bmp";
    if (name == "TIFF image") return "image/tiff";
    if (name == "WebAssembly module") return "application/wasm";
    if (name == "Windows Cabinet archive") return "application/vnd.ms-cab-compressed";
    if (name == "Windows icon") return "image/vnd.microsoft.icon";
    if (name == "WebP image") return "image/webp";
    if (name == "WAVE audio") return "audio/wave";
    if (name == "AVI video") return "video/x-msvideo";
    // MP4-family brands, OLE, ELF, and Mach-O identify broad containers or
    // executable families whose precise media type cannot be inferred here.
    return std::nullopt;
}

[[nodiscard]] std::optional<std::string> canonical_mime(std::string_view mime) {
    if (mime == "application/x-pdf") return "application/pdf";
    if (mime == "image/jpg" || mime == "image/pjpeg") return "image/jpeg";
    if (mime == "application/x-gzip" || mime == "application/gzip") return "application/gzip";
    if (mime == "application/x-7z-compressed") return "application/x-7z-compressed";
    if (mime == "application/x-rar-compressed" || mime == "application/vnd.rar") return "application/vnd.rar";
    if (mime == "audio/wav" || mime == "audio/x-wav" || mime == "audio/wave") return "audio/wave";
    if (mime == "image/x-icon" || mime == "image/vnd.microsoft.icon") return "image/vnd.microsoft.icon";
    return std::string(mime);
}

[[nodiscard]] std::optional<std::string> normalize_mime(std::string_view input) {
    constexpr std::size_t kMaximumMimeLength = 256;
    if (input.empty() || input.size() > kMaximumMimeLength) {
        return std::nullopt;
    }
    const auto parameters = input.find(';');
    auto media_type = input.substr(0, parameters);
    while (!media_type.empty() && (media_type.front() == ' ' || media_type.front() == '\t')) media_type.remove_prefix(1);
    while (!media_type.empty() && (media_type.back() == ' ' || media_type.back() == '\t')) media_type.remove_suffix(1);
    const auto slash = media_type.find('/');
    if (slash == std::string_view::npos || slash == 0 || slash + 1 >= media_type.size() ||
        media_type.find('/', slash + 1) != std::string_view::npos) {
        return std::nullopt;
    }
    const auto valid_token = [](std::string_view token) {
        return std::all_of(token.begin(), token.end(), [](unsigned char c) {
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
            constexpr std::string_view kTokenPunctuation = "!#$%&'+-.^_`|~";
            return kTokenPunctuation.find(static_cast<char>(c)) != std::string_view::npos;
        });
    };
    if (!valid_token(media_type.substr(0, slash)) || !valid_token(media_type.substr(slash + 1)) ||
        media_type.find('*') != std::string_view::npos) {
        return std::nullopt;
    }
    return lowercase_ascii(std::string(media_type));
}

void apply_mime_comparison(FileIdentityReport& report, std::optional<std::string> declared_mime) {
    if (report.state == FileIdentityState::identified) {
        report.detected_mime_type = mime_for_format(report.format_name);
    }
    if (!declared_mime) {
        return;
    }
    report.declared_mime_type = std::move(*declared_mime);
    if (!report.detected_mime_type) {
        return;
    }
    report.mime_comparison_available = true;
    const auto canonical_declared = canonical_mime(*report.declared_mime_type);
    const auto canonical_detected = canonical_mime(*report.detected_mime_type);
    report.mime_mismatch = canonical_declared != canonical_detected;
}

void set_structure(FileIdentityReport& report, FileIdentityStructureState state, std::string explanation) {
    report.structure_state = state;
    report.structure_explanation = std::move(explanation);
}

void validate_structure(FileIdentityReport& report, std::string_view bytes,
                        std::optional<std::uintmax_t> file_size) {
    const auto truncated = [&report](std::string explanation) {
        set_structure(report, FileIdentityStructureState::truncated, std::move(explanation));
    };
    const auto malformed = [&report](std::string explanation) {
        set_structure(report, FileIdentityStructureState::malformed, std::move(explanation));
    };
    const auto consistent = [&report](std::string explanation) {
        set_structure(report, FileIdentityStructureState::consistent, std::move(explanation));
    };
    const auto inconclusive = [&report](std::string explanation) {
        set_structure(report, FileIdentityStructureState::inconclusive, std::move(explanation));
    };

    if (report.format_name == "PNG image") {
        if (bytes.size() < 33) {
            truncated("The PNG signature is present, but the complete IHDR chunk is missing.");
            return;
        }
        // PNG integers are big-endian; read directly to avoid host-endian assumptions.
        const auto length = (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[8])) << 24U) |
                            (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[9])) << 16U) |
                            (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[10])) << 8U) |
                            static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[11]));
        const auto width = (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[16])) << 24U) |
                           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[17])) << 16U) |
                           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[18])) << 8U) |
                           static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[19]));
        const auto height = (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[20])) << 24U) |
                            (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[21])) << 16U) |
                            (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[22])) << 8U) |
                            static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[23]));
        const auto bit_depth = static_cast<unsigned char>(bytes[24]);
        const auto color_type = static_cast<unsigned char>(bytes[25]);
        const bool depth_valid = (color_type == 0 && (bit_depth == 1 || bit_depth == 2 || bit_depth == 4 || bit_depth == 8 || bit_depth == 16)) ||
                                 (color_type == 2 && (bit_depth == 8 || bit_depth == 16)) ||
                                 (color_type == 3 && (bit_depth == 1 || bit_depth == 2 || bit_depth == 4 || bit_depth == 8)) ||
                                 ((color_type == 4 || color_type == 6) && (bit_depth == 8 || bit_depth == 16));
        if (length != 13 || bytes.substr(12, 4) != "IHDR" || width == 0 || height == 0 || !depth_valid ||
            bytes[26] != 0 || bytes[27] != 0 || static_cast<unsigned char>(bytes[28]) > 1) {
            malformed("The PNG IHDR fields contain an invalid length, dimensions, color layout, or method value.");
            return;
        }
        consistent("PNG signature and IHDR fields are structurally consistent; chunk CRCs and image data were not checked.");
        return;
    }

    if (report.format_name == "GIF image") {
        if (bytes.size() < 13) {
            truncated("The GIF signature is present, but the logical screen descriptor is incomplete.");
            return;
        }
        if (read_u16_le(bytes, 6).value_or(0) == 0 || read_u16_le(bytes, 8).value_or(0) == 0) {
            malformed("The GIF logical screen has a zero width or height.");
            return;
        }
        consistent("GIF signature and logical screen descriptor are structurally consistent; image blocks were not checked.");
        return;
    }

    if (report.format_name == "WebP image" || report.format_name == "WAVE audio" || report.format_name == "AVI video") {
        if (bytes.size() < 12) {
            truncated("The RIFF signature is present, but the RIFF header is incomplete.");
            return;
        }
        const auto riff_size = read_u32_le(bytes, 4);
        if (!riff_size || *riff_size < 4) {
            malformed("The RIFF size field is smaller than the required form identifier.");
            return;
        }
        if (!file_size) {
            inconclusive("The RIFF header is plausible, but the file size could not be obtained for a bounds check.");
            return;
        }
        const auto declared_size = static_cast<std::uint64_t>(*riff_size) + 8U;
        if (declared_size > *file_size) {
            truncated("The RIFF-declared length extends beyond the available file size.");
            return;
        }
        consistent("RIFF size and form identifier are consistent; nested chunks were not checked.");
        return;
    }

    if (report.format_name == "GZIP archive") {
        if (bytes.size() < 10) {
            truncated("The GZIP signature is present, but its fixed header is incomplete.");
            return;
        }
        const auto flags = static_cast<unsigned char>(bytes[3]);
        if (static_cast<unsigned char>(bytes[2]) != 8 || (flags & 0xe0U) != 0) {
            malformed("The GZIP compression method or reserved flag bits are invalid.");
            return;
        }
        consistent("GZIP fixed header fields are structurally consistent; optional fields and trailer checks were not performed.");
        return;
    }

    if (report.format_name == "ZIP archive or ZIP-based document") {
        if (bytes.substr(0, 4) == kZipLocal) {
            if (bytes.size() < 30) {
                truncated("The ZIP local file header is incomplete.");
                return;
            }
            const auto name_size = read_u16_le(bytes, 26).value_or(0);
            const auto extra_size = read_u16_le(bytes, 28).value_or(0);
            const auto data_offset = 30ULL + static_cast<std::uint64_t>(name_size) + extra_size;
            if (name_size == 0) {
                malformed("The ZIP local file header has an empty filename.");
                return;
            }
            if (file_size && data_offset > *file_size) {
                truncated("The ZIP local file name and extra field extend beyond the available file size.");
                return;
            }
            if (data_offset > bytes.size()) {
                inconclusive("The ZIP local header exceeds the bounded sample, so its data range was not checked.");
                return;
            }
            const auto flags = read_u16_le(bytes, 6).value_or(0);
            const auto compressed_size = read_u32_le(bytes, 18).value_or(0);
            if ((flags & 0x0008U) == 0 && file_size &&
                data_offset + static_cast<std::uint64_t>(compressed_size) > *file_size) {
                truncated("The ZIP entry's declared compressed data extends beyond the available file size.");
                return;
            }
            consistent("ZIP local header and declared entry range are plausible; compressed data and central directory were not checked.");
            return;
        }
        if (bytes.substr(0, 4) == kZipEmpty) {
            if (bytes.size() < 22) {
                truncated("The ZIP end-of-central-directory record is incomplete.");
                return;
            }
            const auto comment_size = read_u16_le(bytes, 20).value_or(0);
            const auto record_size = 22ULL + comment_size;
            if (file_size && record_size > *file_size) {
                truncated("The ZIP end-of-central-directory comment extends beyond the available file size.");
                return;
            }
            if (record_size > bytes.size()) {
                inconclusive("The ZIP archive comment exceeds the bounded sample.");
                return;
            }
            consistent("ZIP end-of-central-directory record is structurally consistent; directory entries were not checked.");
            return;
        }
        inconclusive("This ZIP signature variant was recognized, but its structure was not checked.");
        return;
    }

    if (report.format_name == "BMP image") {
        if (bytes.size() < 26) {
            truncated("The BMP signature is present, but the file and DIB headers are incomplete.");
            return;
        }
        const auto declared_size = read_u32_le(bytes, 2).value_or(0);
        const auto pixel_offset = read_u32_le(bytes, 10).value_or(0);
        const auto dib_size = read_u32_le(bytes, 14).value_or(0);
        if (dib_size == 12) {
            const auto minimum_pixel_offset = 26U;
            if (read_u16_le(bytes, 18).value_or(0) == 0 || read_u16_le(bytes, 20).value_or(0) == 0 ||
                read_u16_le(bytes, 22).value_or(0) != 1 || read_u16_le(bytes, 24).value_or(0) == 0 ||
                pixel_offset < minimum_pixel_offset ||
                (declared_size != 0 && declared_size < pixel_offset)) {
                malformed("The BMP core header has inconsistent planes, pixel offset, or file size.");
                return;
            }
        } else if (dib_size >= 40 && (dib_size == 40 || dib_size == 52 || dib_size == 56 || dib_size == 108 || dib_size == 124)) {
            const auto required = 14ULL + static_cast<std::uint64_t>(dib_size);
            if (bytes.size() < required) {
                truncated("The BMP DIB header is incomplete.");
                return;
            }
            const auto width = read_u32_le(bytes, 18).value_or(0);
            const auto height = read_u32_le(bytes, 22).value_or(0);
            if (width == 0 || width > 0x7fffffffU || height == 0 || height == 0x80000000U ||
                read_u16_le(bytes, 26).value_or(0) != 1 || pixel_offset < required ||
                (declared_size != 0 && declared_size < pixel_offset)) {
                malformed("The BMP dimensions, plane count, or file offsets are inconsistent.");
                return;
            }
        } else {
            inconclusive("The BMP DIB header size is not one of the bounded layouts validated here.");
            return;
        }
        if (file_size && pixel_offset > *file_size) {
            truncated("The BMP pixel-data offset extends beyond the available file size.");
            return;
        }
        if (declared_size != 0 && file_size && declared_size > *file_size) {
            truncated("The BMP header-declared file size extends beyond the available file size.");
            return;
        }
        consistent("BMP file and DIB header fields are structurally consistent; pixel data was not checked.");
        return;
    }

    if (report.format_name == "Windows icon") {
        if (bytes.size() < 6) {
            truncated("The icon directory header is incomplete.");
            return;
        }
        const auto count = read_u16_le(bytes, 4).value_or(0);
        if (count == 0) {
            malformed("The icon directory contains no image entries.");
            return;
        }
        const auto directory_size = 6ULL + static_cast<std::uint64_t>(count) * 16ULL;
        if (file_size && directory_size > *file_size) {
            truncated("The icon directory extends beyond the available file size.");
            return;
        }
        if (directory_size > bytes.size()) {
            inconclusive("The icon directory exceeds the bounded header sample, so entry offsets were not checked.");
            return;
        }
        for (std::size_t i = 0; i < count; ++i) {
            const auto entry = 6 + i * 16;
            const auto image_size = read_u32_le(bytes, entry + 8).value_or(0);
            const auto image_offset = read_u32_le(bytes, entry + 12).value_or(0);
            if (image_size == 0 || image_offset < directory_size || !file_size ||
                static_cast<std::uint64_t>(image_offset) + image_size > *file_size) {
                if (!file_size) {
                    inconclusive("Icon entries are present, but file size could not be obtained for offset checks.");
                } else {
                    malformed("An icon directory entry has an empty or out-of-bounds image range.");
                }
                return;
            }
        }
        consistent("Icon directory and image ranges are within file bounds; image payloads were not decoded.");
        return;
    }

    if (report.format_name == "WebAssembly module") {
        if (bytes.size() < 8) {
            truncated("The WebAssembly version field is incomplete.");
            return;
        }
        const auto version = read_u32_le(bytes, 4).value_or(0);
        if (version == 0) {
            malformed("The WebAssembly version field is zero.");
            return;
        }
        if (version != 1) {
            inconclusive("The WebAssembly version is not the currently validated version 1.");
            return;
        }
        consistent("WebAssembly version 1 header is structurally consistent; sections and code were not validated.");
        return;
    }

    if (report.format_name == "TIFF image") {
        if (bytes.size() < 8) {
            truncated("The TIFF header and first-directory offset are incomplete.");
            return;
        }
        const bool little_endian = bytes.substr(0, 2) == "II";
        const auto version = little_endian ? read_u16_le(bytes, 2) : read_u16_be(bytes, 2);
        if (!version || *version != 42) {
            inconclusive("The TIFF variant is not the classic layout validated here.");
            return;
        }
        const auto first_ifd = little_endian ? read_u32_le(bytes, 4) : read_u32_be(bytes, 4);
        if (!first_ifd) {
            inconclusive("The TIFF first-directory offset could not be read.");
            return;
        }
        if (*first_ifd == 0) {
            inconclusive("The TIFF header has no first-directory offset; no stronger structural conclusion is made.");
            return;
        }
        if (*first_ifd < 8) {
            malformed("The classic TIFF first-directory offset points inside the fixed header.");
            return;
        }
        if (!file_size) {
            inconclusive("The TIFF header is plausible, but file size could not be obtained for directory bounds checks.");
            return;
        }
        if (static_cast<std::uint64_t>(*first_ifd) + 2U > *file_size) {
            truncated("The TIFF first-directory offset extends beyond the available file size.");
            return;
        }
        if (static_cast<std::uint64_t>(*first_ifd) + 2U > bytes.size()) {
            inconclusive("The TIFF directory is outside the bounded header sample, so its entries were not checked.");
            return;
        }
        const auto entry_count = little_endian ? read_u16_le(bytes, *first_ifd) : read_u16_be(bytes, *first_ifd);
        if (!entry_count) {
            inconclusive("The TIFF directory count could not be read from the bounded sample.");
            return;
        }
        const auto directory_end = static_cast<std::uint64_t>(*first_ifd) + 2U +
                                   static_cast<std::uint64_t>(*entry_count) * 12U + 4U;
        if (directory_end > *file_size) {
            truncated("The TIFF first directory extends beyond the available file size.");
            return;
        }
        if (directory_end > bytes.size()) {
            inconclusive("The TIFF directory exceeds the bounded sample, so tag entries were not checked.");
            return;
        }
        consistent("Classic TIFF header and first-directory bounds are consistent; tag values and pixel data were not checked.");
        return;
    }

    if (report.format_name == "SQLite database") {
        if (bytes.size() < 100) {
            truncated("The SQLite database header is incomplete.");
            return;
        }
        const auto encoded_page_size = read_u16_be(bytes, 16).value_or(0);
        const auto page_size = encoded_page_size == 1 ? 65536U : static_cast<std::uint32_t>(encoded_page_size);
        const auto write_version = static_cast<unsigned char>(bytes[18]);
        const auto read_version = static_cast<unsigned char>(bytes[19]);
        const auto reserved_bytes = static_cast<unsigned char>(bytes[20]);
        const bool valid_page_size = page_size >= 512U && page_size <= 65536U &&
                                     (page_size & (page_size - 1U)) == 0;
        if (!valid_page_size || (write_version != 1 && write_version != 2) ||
            (read_version != 1 && read_version != 2) || reserved_bytes >= page_size ||
            static_cast<unsigned char>(bytes[21]) != 64 || static_cast<unsigned char>(bytes[22]) != 32 ||
            static_cast<unsigned char>(bytes[23]) != 32) {
            malformed("The SQLite page size, format versions, or reserved-space fields are invalid.");
            return;
        }
        if (!file_size) {
            inconclusive("The SQLite header is plausible, but file size could not be obtained for page bounds checks.");
            return;
        }
        if (*file_size % page_size != 0) {
            truncated("The SQLite file size is not a whole number of database pages.");
            return;
        }
        const auto page_count = read_u32_be(bytes, 28).value_or(0);
        if (page_count != 0 && static_cast<std::uint64_t>(page_count) * page_size > *file_size) {
            truncated("The SQLite header page count exceeds the available file size.");
            return;
        }
        consistent("SQLite header and page bounds are consistent; database pages and b-tree integrity were not checked.");
        return;
    }

    if (report.format_name == "ELF executable or shared object") {
        if (bytes.size() < 16) {
            truncated("The ELF identification header is incomplete.");
            return;
        }
        const auto elf_class = static_cast<unsigned char>(bytes[4]);
        const auto data_encoding = static_cast<unsigned char>(bytes[5]);
        const auto ident_version = static_cast<unsigned char>(bytes[6]);
        if ((elf_class != 1 && elf_class != 2) || (data_encoding != 1 && data_encoding != 2) ||
            ident_version != 1) {
            malformed("The ELF class, byte order, or identification version is invalid.");
            return;
        }
        const auto minimum_header_size = elf_class == 1 ? 52ULL : 64ULL;
        if (bytes.size() < minimum_header_size) {
            truncated("The ELF file header is incomplete for its declared class.");
            return;
        }
        if (!file_size) {
            inconclusive("The ELF header is plausible, but file size could not be obtained for a bounds check.");
            return;
        }
        if (*file_size < minimum_header_size) {
            truncated("The ELF file is smaller than its fixed file header.");
            return;
        }
        const auto header_size = data_encoding == 1 ? read_u16_le(bytes, elf_class == 1 ? 40 : 52)
                                                    : read_u16_be(bytes, elf_class == 1 ? 40 : 52);
        if (!header_size || *header_size < minimum_header_size) {
            malformed("The ELF header-size field is smaller than the fixed header for its class.");
            return;
        }
        if (*header_size > *file_size) {
            truncated("The ELF header-size field extends beyond the available file size.");
            return;
        }
        consistent("ELF identification and fixed header sizes are consistent; program and section tables were not checked.");
        return;
    }

    if (report.format_name == "MP4-family media container") {
        if (bytes.size() < 12) {
            truncated("The MP4-family file type box header is incomplete.");
            return;
        }
        const auto box_size = read_u32_be(bytes, 0).value_or(0);
        if (box_size == 1) {
            inconclusive("The MP4-family file type box uses an extended size that is not validated by this bounded check.");
            return;
        }
        if (box_size != 0 && box_size < 16) {
            malformed("The MP4-family file type box is smaller than its fixed fields.");
            return;
        }
        if (box_size == 0 && bytes.size() < 16) {
            truncated("The MP4-family file type box is shorter than its fixed fields.");
            return;
        }
        if (box_size == 0 && !file_size) {
            inconclusive("The MP4-family box extends to end of file, but file size could not be obtained.");
            return;
        }
        if (box_size == 0 && *file_size < 16) {
            truncated("The MP4-family file is shorter than the fixed file type box fields.");
            return;
        }
        if (box_size != 0 && file_size && box_size > *file_size) {
            truncated("The MP4-family file type box extends beyond the available file size.");
            return;
        }
        if (box_size != 0 && !file_size) {
            inconclusive("The MP4-family box size is plausible, but file size could not be obtained for a bounds check.");
            return;
        }
        consistent("MP4-family file type box size is plausible; brands and media tracks were not validated.");
        return;
    }

    report.structure_state = FileIdentityStructureState::not_checked;
    report.structure_explanation = "No bounded structural validator is available for this detected format.";
}

} // namespace

static OperationResult<FileIdentityReport> inspect_file_identity_impl(
    const std::filesystem::path& path, std::optional<std::string> declared_mime) {
    std::error_code filesystem_error;
    const auto status = std::filesystem::status(path, filesystem_error);
    if (filesystem_error) {
        if (filesystem_error == std::errc::no_such_file_or_directory) {
            return OperationError{OperationErrorCode::not_found, "The input file does not exist."};
        }
        const auto code = filesystem_error == std::errc::permission_denied
                              ? OperationErrorCode::permission_denied
                              : OperationErrorCode::io_error;
        return OperationError{code, "Could not inspect the input path: " + filesystem_error.message()};
    }
    if (!std::filesystem::exists(status)) {
        return OperationError{OperationErrorCode::not_found, "The input file does not exist."};
    }
    if (!std::filesystem::is_regular_file(status)) {
        return OperationError{OperationErrorCode::invalid_input, "The input path is not a regular file."};
    }

    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return OperationError{OperationErrorCode::io_error, "The input file could not be opened."};
    }

    constexpr std::size_t kReadLimit = 512;
    std::array<char, kReadLimit> buffer{};
    input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const auto byte_count = static_cast<std::size_t>(input.gcount());
    if (input.bad()) {
        return OperationError{OperationErrorCode::io_error,
                              "An I/O error occurred while reading the file header."};
    }
    const std::string_view bytes(buffer.data(), byte_count);

    std::optional<std::uintmax_t> observed_size;
    std::error_code size_error;
    const auto size = std::filesystem::file_size(path, size_error);
    if (!size_error) {
        observed_size = size;
    }

    auto actual_extension = lowercase_ascii(path_text(path));
    const bool empty = byte_count == 0 && input.eof();
    const auto complete_report = [&path, &bytes, &observed_size, &declared_mime](FileIdentityReport report,
                                                                                 bool recognized) {
        if (recognized) {
            validate_structure(report, bytes, observed_size);
        } else {
            report.structure_state = FileIdentityStructureState::not_checked;
            report.structure_explanation = "A format signature was not fully identified, so format-specific structure checks were not applied.";
        }
        apply_mime_comparison(report, declared_mime);
        add_filename_indicators(report, path);
        return report;
    };

    for (const auto& signature : kSignatures) {
        if (bytes_match(bytes, signature)) {
            auto extensions = copy_extensions(signature);
            const bool mismatch =
                !actual_extension.empty() && !extension_is_expected(actual_extension, extensions);
            std::string explanation = "The file header matches the detected format.";
            if (mismatch) {
                explanation = "The file header does not match the filename extension.";
            }
            return complete_report(FileIdentityReport{path,
                                                       FileIdentityState::identified,
                                                       std::string(signature.name),
                                                       std::move(extensions),
                                                       std::move(actual_extension),
                                                       mismatch,
                                                       std::move(explanation)},
                                   true);
        }
    }

    for (const auto& signature : kSignatures) {
        if (is_probable_truncated_match(bytes, signature)) {
            return complete_report(FileIdentityReport{path,
                                                       FileIdentityState::probable_truncated_signature,
                                                       std::string(signature.name),
                                                       copy_extensions(signature),
                                                       std::move(actual_extension),
                                                       false,
                                                       "The file ends before the complete format signature is present."},
                                   false);
        }
    }

    if (empty) {
        return complete_report(FileIdentityReport{path,
                                                   FileIdentityState::empty,
                                                   "Empty file",
                                                   {},
                                                   std::move(actual_extension),
                                                   false,
                                                   "The file contains no bytes to identify."},
                               false);
    }

    return complete_report(FileIdentityReport{path,
                                               FileIdentityState::unknown,
                                               "Unknown or unsupported format",
                                               {},
                                               std::move(actual_extension),
                                               false,
                                               "No supported signature matched the file header."},
                           false);
}

OperationResult<FileIdentityReport> inspect_file_identity(const std::filesystem::path& path) {
    return inspect_file_identity_impl(path, std::nullopt);
}

OperationResult<FileIdentityReport> inspect_file_identity(const std::filesystem::path& path,
                                                            std::string_view declared_mime_type) {
    const auto normalized_mime = normalize_mime(declared_mime_type);
    if (!normalized_mime) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The declared MIME type must be a bounded type/subtype media type."};
    }
    return inspect_file_identity_impl(path, normalized_mime);
}

std::string to_string(FileIdentityState state) {
    switch (state) {
    case FileIdentityState::identified:
        return "identified";
    case FileIdentityState::probable_truncated_signature:
        return "probable_truncated_signature";
    case FileIdentityState::unknown:
        return "unknown";
    case FileIdentityState::empty:
        return "empty";
    }
    return "unknown";
}

std::string to_string(FileIdentityStructureState state) {
    switch (state) {
    case FileIdentityStructureState::not_checked:
        return "not_checked";
    case FileIdentityStructureState::consistent:
        return "consistent";
    case FileIdentityStructureState::malformed:
        return "malformed";
    case FileIdentityStructureState::truncated:
        return "truncated";
    case FileIdentityStructureState::inconclusive:
        return "inconclusive";
    }
    return "not_checked";
}

std::string to_string(FileIdentityNameIndicator indicator) {
    switch (indicator) {
    case FileIdentityNameIndicator::extension_mismatch:
        return "extension_mismatch";
    case FileIdentityNameIndicator::active_suffix_in_double_extension:
        return "active_suffix_in_double_extension";
    case FileIdentityNameIndicator::bidirectional_control:
        return "bidirectional_control";
    case FileIdentityNameIndicator::trailing_dot_or_space:
        return "trailing_dot_or_space";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
