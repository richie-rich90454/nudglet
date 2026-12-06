// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/file_identity.h"
#include "nudglet/utility/utf8.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <fstream>
#include <initializer_list>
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

} // namespace

OperationResult<FileIdentityReport> inspect_file_identity(const std::filesystem::path& path) {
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

    auto actual_extension = lowercase_ascii(path_text(path));
    const bool empty = byte_count == 0 && input.eof();

    for (const auto& signature : kSignatures) {
        if (bytes_match(bytes, signature)) {
            auto extensions = copy_extensions(signature);
            const bool mismatch =
                !actual_extension.empty() && !extension_is_expected(actual_extension, extensions);
            std::string explanation = "The file header matches the detected format.";
            if (mismatch) {
                explanation = "The file header does not match the filename extension.";
            }
            return FileIdentityReport{path,
                                      FileIdentityState::identified,
                                      std::string(signature.name),
                                      std::move(extensions),
                                      std::move(actual_extension),
                                      mismatch,
                                      std::move(explanation)};
        }
    }

    for (const auto& signature : kSignatures) {
        if (is_probable_truncated_match(bytes, signature)) {
            return FileIdentityReport{path,
                                      FileIdentityState::probable_truncated_signature,
                                      std::string(signature.name),
                                      copy_extensions(signature),
                                      std::move(actual_extension),
                                      false,
                                      "The file ends before the complete format signature is present."};
        }
    }

    if (empty) {
        return FileIdentityReport{path,
                                  FileIdentityState::empty,
                                  "Empty file",
                                  {},
                                  std::move(actual_extension),
                                  false,
                                  "The file contains no bytes to identify."};
    }

    return FileIdentityReport{path,
                              FileIdentityState::unknown,
                              "Unknown or unsupported format",
                              {},
                              std::move(actual_extension),
                              false,
                              "No supported signature matched the file header."};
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

} // namespace nudglet::diagnostics
