// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "authorized_watermark_cleanup_workspace.h"

#include "nudglet/diagnostics/authorized_watermark_cleanup.h"
#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/ffmpeg_image_encoder.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>
#include <FL/fl_draw.H>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

namespace cleanup = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kIoChunkBytes = 64U << 10U;
constexpr std::array<std::uint8_t, 8U> kPngSignature{{137U, 80U, 78U, 71U, 13U, 10U, 26U, 10U}};

enum class Action { choose_source, load_canvas, choose_output, choose_preview, reconstruct, save, cancel, clear, clear_mask, edit_mask };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct PngMetadata {
    std::string before_idat;
    std::string after_idat;
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t preserved_chunks{};
    std::size_t provenance_chunks{};
    std::size_t dropped_pixel_chunks{};
    std::size_t dropped_animation_chunks{};
};

struct WorkspaceResult {
    cleanup::AuthorizedWatermarkCleanupResult cleanup;
    std::vector<std::uint8_t> output_png;
    std::vector<std::uint8_t> comparison_png;
    std::size_t preserved_metadata_chunks{};
    std::size_t preserved_provenance_chunks{};
    std::size_t dropped_pixel_chunks{};
    std::size_t dropped_animation_chunks{};
};

struct LoadedSource {
    std::vector<std::uint8_t> original_bytes;
    cleanup::DecodedRasterImage raster;
    PngMetadata metadata;
};

struct CanvasLoadData {
    std::shared_ptr<LoadedSource> source;
    std::vector<std::uint8_t> preview_rgb24;
    std::uint32_t preview_width{};
    std::uint32_t preview_height{};
};

struct Completion {
    std::optional<WorkspaceResult> result;
    std::optional<CanvasLoadData> canvas;
    std::optional<nudglet::OperationError> error;
    std::string safe_message;
    bool loading_canvas{};
    bool saving{};
    bool saved{};
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code, std::string message);

[[nodiscard]] std::optional<std::uint32_t> parse_u32(std::string_view value) {
    std::uint32_t result{};
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    if (value.empty() || parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) return std::nullopt;
    return result;
}

[[nodiscard]] std::uint32_t read_u32_be(std::string_view bytes, std::size_t offset) noexcept {
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset])) << 24U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 1U])) << 16U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 2U])) << 8U) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 3U]));
}

[[nodiscard]] std::uint32_t png_crc32(std::string_view bytes) noexcept {
    std::uint32_t crc = 0xffffffffU;
    for (const unsigned char byte : bytes) {
        crc ^= byte;
        for (std::size_t bit = 0U; bit < 8U; ++bit)
            crc = (crc >> 1U) ^ ((crc & 1U) != 0U ? 0xedb88320U : 0U);
    }
    return crc ^ 0xffffffffU;
}

[[nodiscard]] nudglet::OperationResult<PngMetadata> read_png_metadata(std::string_view input) {
    if (input.size() < kPngSignature.size() ||
        !std::equal(kPngSignature.begin(), kPngSignature.end(), reinterpret_cast<const std::uint8_t*>(input.data())))
        return make_error(nudglet::OperationErrorCode::unsupported, "Visible cleanup accepts PNG inputs only.");
    PngMetadata metadata;
    std::size_t offset = kPngSignature.size();
    bool saw_ihdr = false;
    bool saw_idat = false;
    bool ended_idat = false;
    bool saw_iend = false;
    while (offset < input.size()) {
        if (input.size() - offset < 12U)
            return make_error(nudglet::OperationErrorCode::invalid_input, "The PNG contains a truncated chunk header.");
        const auto length = static_cast<std::size_t>(read_u32_be(input, offset));
        if (length > input.size() - offset - 12U)
            return make_error(nudglet::OperationErrorCode::invalid_input, "The PNG contains a truncated chunk body.");
        const auto type_and_data = input.substr(offset + 4U, 4U + length);
        if (png_crc32(type_and_data) != read_u32_be(input, offset + 8U + length))
            return make_error(nudglet::OperationErrorCode::invalid_input, "The PNG contains an invalid chunk checksum.");
        const auto type = input.substr(offset + 4U, 4U);
        const auto chunk_size = 12U + length;
        if (!saw_ihdr) {
            if (type != "IHDR" || length != 13U)
                return make_error(nudglet::OperationErrorCode::invalid_input, "The PNG does not begin with a valid image header.");
            metadata.width = read_u32_be(input, offset + 8U);
            metadata.height = read_u32_be(input, offset + 12U);
            const auto bit_depth = static_cast<std::uint8_t>(input[offset + 16U]);
            const auto color_type = static_cast<std::uint8_t>(input[offset + 17U]);
            const auto compression = static_cast<std::uint8_t>(input[offset + 18U]);
            const auto filter = static_cast<std::uint8_t>(input[offset + 19U]);
            const auto interlace = static_cast<std::uint8_t>(input[offset + 20U]);
            const bool known_color = color_type == 0U || color_type == 2U || color_type == 3U ||
                                     color_type == 4U || color_type == 6U;
            if (metadata.width == 0U || metadata.height == 0U ||
                metadata.width > cleanup::kAuthorizedWatermarkCleanupMaximumDimension ||
                metadata.height > cleanup::kAuthorizedWatermarkCleanupMaximumDimension ||
                metadata.width > cleanup::kAuthorizedWatermarkCleanupMaximumPixels / metadata.height ||
                bit_depth != 8U || !known_color || compression != 0U || filter != 0U || interlace > 1U)
                return make_error(nudglet::OperationErrorCode::unsupported,
                    "Cleanup accepts bounded 8-bit PNGs with standard color types; 16-bit or unusual PNG encodings are unsupported.");
            saw_ihdr = true;
        } else if (type == "IHDR") {
            return make_error(nudglet::OperationErrorCode::invalid_input, "The PNG contains more than one image header.");
        } else if (type == "IDAT") {
            if (ended_idat) return make_error(nudglet::OperationErrorCode::invalid_input, "The PNG image-data chunks are not consecutive.");
            saw_idat = true;
        } else if (type == "IEND") {
            if (length != 0U || !saw_idat || offset + chunk_size != input.size())
                return make_error(nudglet::OperationErrorCode::invalid_input, "The PNG end marker or image data is incomplete.");
            saw_iend = true;
            break;
        } else if (type == "acTL" || type == "fcTL" || type == "fdAT") {
            ++metadata.dropped_animation_chunks;
        } else if (type == "PLTE" || type == "tRNS" || type == "bKGD" || type == "hIST" || type == "sBIT") {
            ++metadata.dropped_pixel_chunks;
        } else if ((static_cast<unsigned char>(type[0]) & 0x20U) != 0U) {
            (saw_idat ? metadata.after_idat : metadata.before_idat).append(input.substr(offset, chunk_size));
            ++metadata.preserved_chunks;
            // Match the CLI's recognized C2PA PNG container chunk count.
            if (type == "caBX") ++metadata.provenance_chunks;
        } else {
            return make_error(nudglet::OperationErrorCode::unsupported,
                "The PNG contains an unknown critical chunk that cannot be preserved safely.");
        }
        if (saw_idat && type != "IDAT") ended_idat = true;
        offset += chunk_size;
    }
    if (!saw_ihdr || !saw_idat || !saw_iend)
        return make_error(nudglet::OperationErrorCode::invalid_input, "The PNG is missing a required image chunk.");
    return metadata;
}

[[nodiscard]] nudglet::OperationResult<std::vector<std::uint8_t>> preserve_png_metadata(
    std::span<const std::uint8_t> encoded_png, const PngMetadata& metadata) {
    const std::string_view encoded(reinterpret_cast<const char*>(encoded_png.data()), encoded_png.size());
    if (encoded.size() < kPngSignature.size() + 25U ||
        !std::equal(kPngSignature.begin(), kPngSignature.end(), reinterpret_cast<const std::uint8_t*>(encoded.data())))
        return make_error(nudglet::OperationErrorCode::internal_error, "The image encoder did not return a complete PNG.");
    const auto header_length = static_cast<std::size_t>(read_u32_be(encoded, 8U));
    if (encoded.substr(12U, 4U) != "IHDR" || header_length != 13U || header_length > encoded.size() - 20U)
        return make_error(nudglet::OperationErrorCode::internal_error, "The encoded PNG image header is invalid.");
    const auto header_end = 8U + 12U + header_length;
    const auto trailing_size = metadata.before_idat.size() + metadata.after_idat.size();
    if (trailing_size > cleanup::kAuthorizedWatermarkCleanupMaximumOutputBytes ||
        encoded.size() > cleanup::kAuthorizedWatermarkCleanupMaximumOutputBytes - trailing_size)
        return make_error(nudglet::OperationErrorCode::io_error, "Metadata-preserving PNG exceeds the output byte limit.");
    std::size_t first_idat = std::string_view::npos;
    std::size_t iend = std::string_view::npos;
    for (std::size_t offset = 8U; offset + 12U <= encoded.size();) {
        const auto length = static_cast<std::size_t>(read_u32_be(encoded, offset));
        if (length > encoded.size() - offset - 12U) break;
        const auto type = encoded.substr(offset + 4U, 4U);
        if (type == "IDAT" && first_idat == std::string_view::npos) first_idat = offset;
        if (type == "IEND") {
            if (length == 0U && offset + 12U == encoded.size()) iend = offset;
            break;
        }
        offset += 12U + length;
    }
    if (first_idat == std::string_view::npos || iend == std::string_view::npos || first_idat < header_end || iend < first_idat)
        return make_error(nudglet::OperationErrorCode::internal_error, "Encoded PNG is missing image data or its end marker.");
    std::string output;
    output.reserve(encoded.size() + trailing_size);
    output.append(encoded.substr(0U, header_end));
    output.append(metadata.before_idat);
    output.append(encoded.substr(header_end, first_idat - header_end));
    output.append(encoded.substr(first_idat, iend - first_idat));
    output.append(metadata.after_idat);
    output.append(encoded.substr(iend));
    std::vector<std::uint8_t> bytes(output.size());
    std::transform(output.begin(), output.end(), bytes.begin(), [](char value) { return static_cast<std::uint8_t>(value); });
    return bytes;
}

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] bool is_windows_network_or_unknown_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    if (root.empty()) return true;
    const auto drive = GetDriveTypeW(root.c_str());
    return drive != DRIVE_FIXED && drive != DRIVE_REMOVABLE && drive != DRIVE_CDROM && drive != DRIVE_RAMDISK;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::optional<std::filesystem::path> choose_path(
    int type, const char* title, const char* filter, std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title(title);
    chooser.type(type);
    chooser.options(0);
    chooser.filter(filter);
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local file dialog could not be opened.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string selected_text(selected);
    if (selected_text.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the supported path-length limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a local file path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] bool has_extension(const std::filesystem::path& path, std::string_view expected) {
    try {
        auto extension = path.extension().u8string();
        std::string ascii;
        ascii.reserve(extension.size());
        for (const auto c : extension) {
            if (c > 0x7fU) return false;
            ascii.push_back(static_cast<char>(c));
        }
        std::transform(ascii.begin(), ascii.end(), ascii.begin(),
            [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return ascii == expected;
    } catch (const std::exception&) {
        return false;
    }
}

[[nodiscard]] bool is_ordinary_file(const std::filesystem::path& path, std::string& error) {
    if (is_windows_network_or_unknown_path(path)) {
        error = "This workspace accepts only Windows drives classified as local; network and unknown locations are not opened.";
        return false;
    }
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        error = "Choose an existing ordinary file. Links and special files are not accepted.";
        return false;
    }
    return true;
}

[[nodiscard]] bool is_local_directory(const std::filesystem::path& path, std::string& error) {
    if (is_windows_network_or_unknown_path(path)) {
        error = "This workspace saves only to Windows drives classified as local.";
        return false;
    }
    const auto parent = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
    std::error_code ec;
    if (!std::filesystem::is_directory(parent, ec) || ec) {
        error = "Choose a destination inside an existing directory.";
        return false;
    }
    return true;
}

[[nodiscard]] std::optional<std::filesystem::path> normalized_path(const std::filesystem::path& path) {
    std::error_code ec;
    auto absolute = std::filesystem::absolute(path, ec);
    if (ec) return std::nullopt;
    return absolute.lexically_normal();
}

[[nodiscard]] bool paths_same(const std::filesystem::path& first, const std::filesystem::path& second) {
    const auto a = normalized_path(first);
    const auto b = normalized_path(second);
    if (!a || !b) return true;
#if defined(_WIN32)
    const auto a_native = a->native();
    const auto b_native = b->native();
    if (a_native.size() <= static_cast<std::size_t>(std::numeric_limits<int>::max()) &&
        b_native.size() <= static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return CompareStringOrdinal(a_native.c_str(), static_cast<int>(a_native.size()),
                                    b_native.c_str(), static_cast<int>(b_native.size()), TRUE) == CSTR_EQUAL;
    }
    return false;
#else
    return *a == *b;
#endif
}

[[nodiscard]] nudglet::OperationResult<std::vector<std::uint8_t>> read_local_file(
    const std::filesystem::path& path, std::size_t maximum_bytes, std::stop_token cancellation) {
    if (cancellation.stop_requested())
        return make_error(nudglet::OperationErrorCode::cancelled, "The selected file read was cancelled.");
    if (is_windows_network_or_unknown_path(path))
        return make_error(nudglet::OperationErrorCode::unsupported, "Windows network or unclassified drives are not opened.");
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return make_error(nudglet::OperationErrorCode::io_error, "A selected local file could not be opened.");
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER size{};
    bool valid = GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &info) != 0 &&
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
        GetFileSizeEx(file, &size) != 0 && size.QuadPart > 0 &&
        static_cast<std::uint64_t>(size.QuadPart) <= maximum_bytes;
    if (!valid) {
        CloseHandle(file);
        return make_error(nudglet::OperationErrorCode::invalid_input, "The selected local file is empty, linked, special, or exceeds its byte limit.");
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size.QuadPart));
    std::size_t offset{};
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            return make_error(nudglet::OperationErrorCode::cancelled, "The selected file read was cancelled.");
        }
        const DWORD request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, kIoChunkBytes));
        DWORD received{};
        if (ReadFile(file, bytes.data() + offset, request, &received, nullptr) == 0 || received == 0U) {
            CloseHandle(file);
            return make_error(nudglet::OperationErrorCode::io_error, "A selected local file could not be read completely.");
        }
        offset += static_cast<std::size_t>(received);
    }
    std::uint8_t trailing{};
    DWORD trailing_count{};
    LARGE_INTEGER final_size{};
    const bool read_stable = ReadFile(file, &trailing, 1U, &trailing_count, nullptr) != 0 && trailing_count == 0U &&
        GetFileSizeEx(file, &final_size) != 0 && final_size.QuadPart == size.QuadPart;
    const bool closed = CloseHandle(file) != 0;
    if (!read_stable || !closed)
        return make_error(nudglet::OperationErrorCode::io_error, "A selected local file changed while it was being read.");
    return bytes;
#else
    int flags = O_RDONLY | O_CLOEXEC;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int file = ::open(path.c_str(), flags);
    if (file < 0)
        return make_error(errno == ELOOP ? nudglet::OperationErrorCode::invalid_input : nudglet::OperationErrorCode::io_error,
                          "A selected local file could not be opened without following links.");
    struct stat initial{};
    if (::fstat(file, &initial) != 0 || !S_ISREG(initial.st_mode) || initial.st_size <= 0 ||
        static_cast<std::uint64_t>(initial.st_size) > maximum_bytes) {
        (void)::close(file);
        return make_error(nudglet::OperationErrorCode::invalid_input, "The selected local file is empty, special, or exceeds its byte limit.");
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(initial.st_size));
    std::size_t offset{};
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            (void)::close(file);
            return make_error(nudglet::OperationErrorCode::cancelled, "The selected file read was cancelled.");
        }
        const auto amount = ::read(file, bytes.data() + offset, std::min<std::size_t>(bytes.size() - offset, kIoChunkBytes));
        if (amount < 0 && errno == EINTR) continue;
        if (amount <= 0) {
            (void)::close(file);
            return make_error(nudglet::OperationErrorCode::io_error, "A selected local file could not be read completely.");
        }
        offset += static_cast<std::size_t>(amount);
    }
    struct stat final{};
    const auto closed = ::close(file);
    if (closed != 0 || ::lstat(path.c_str(), &final) != 0 || !S_ISREG(final.st_mode) ||
        initial.st_dev != final.st_dev || initial.st_ino != final.st_ino || initial.st_size != final.st_size) {
        return make_error(nudglet::OperationErrorCode::io_error, "A selected local file changed while it was being read.");
    }
    return bytes;
#endif
}

[[nodiscard]] std::string safe_error(nudglet::OperationErrorCode code) {
    switch (code) {
    case nudglet::OperationErrorCode::invalid_input:
        return "The PNG, painted mask, or cleanup settings are outside supported limits.";
    case nudglet::OperationErrorCode::not_found:
        return "A selected file is no longer available.";
    case nudglet::OperationErrorCode::permission_denied:
        return "Access to a selected local file was denied.";
    case nudglet::OperationErrorCode::io_error:
        return "A selected file could not be read, decoded, or saved completely.";
    case nudglet::OperationErrorCode::cancelled:
        return "The operation was cancelled. No new result was retained.";
    case nudglet::OperationErrorCode::unsupported:
        return "The selected file uses an unsupported format or location.";
    case nudglet::OperationErrorCode::internal_error:
        return "The operation stopped after an internal processing error.";
    }
    return "The operation did not complete.";
}

[[nodiscard]] nudglet::OperationResult<CanvasLoadData> load_canvas(
    const std::filesystem::path& path, std::stop_token cancellation) {
    const auto file = read_local_file(path, cleanup::kAuthorizedWatermarkCleanupMaximumInputBytes, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&file)) return *error;
    auto bytes = std::get<std::vector<std::uint8_t>>(file);
    if (bytes.size() < kPngSignature.size() || !std::equal(kPngSignature.begin(), kPngSignature.end(), bytes.begin()))
        return make_error(nudglet::OperationErrorCode::unsupported, "Choose a PNG source image.");
    const std::string_view source_view(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    const auto metadata_result = read_png_metadata(source_view);
    if (const auto* error = std::get_if<nudglet::OperationError>(&metadata_result)) return *error;
    auto metadata = std::get<PngMetadata>(metadata_result);
    cleanup::RasterImageDecodeOptions decode_options;
    decode_options.preserve_alpha = true;
    const auto decoded = cleanup::decode_raster_image_file(path, decode_options, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&decoded)) return *error;
    auto raster = std::get<cleanup::DecodedRasterImage>(decoded);
    if (raster.width != metadata.width || raster.height != metadata.height)
        return make_error(nudglet::OperationErrorCode::invalid_input, "PNG header dimensions do not match its decoded frame.");
    const auto after_decode = read_local_file(path, cleanup::kAuthorizedWatermarkCleanupMaximumInputBytes, cancellation);
    if (!std::holds_alternative<std::vector<std::uint8_t>>(after_decode) ||
        std::get<std::vector<std::uint8_t>>(after_decode) != bytes)
        return make_error(nudglet::OperationErrorCode::io_error, "The source changed while it was being decoded.");

    std::uint32_t preview_width = std::min<std::uint32_t>(raster.width, 1'024U);
    std::uint32_t preview_height = std::min<std::uint32_t>(raster.height, 1'024U);
    if (raster.width >= raster.height && raster.width > preview_width)
        preview_height = std::max<std::uint32_t>(1U, static_cast<std::uint32_t>(
            (static_cast<std::uint64_t>(raster.height) * preview_width) / raster.width));
    else if (raster.height > preview_height)
        preview_width = std::max<std::uint32_t>(1U, static_cast<std::uint32_t>(
            (static_cast<std::uint64_t>(raster.width) * preview_height) / raster.height));
    CanvasLoadData canvas;
    canvas.preview_width = preview_width;
    canvas.preview_height = preview_height;
    canvas.preview_rgb24.resize(static_cast<std::size_t>(preview_width) * preview_height * 3U);
    for (std::uint32_t y = 0U; y < preview_height; ++y) {
        if ((y & 31U) == 0U && cancellation.stop_requested())
            return make_error(nudglet::OperationErrorCode::cancelled, "Loading the mask canvas was cancelled.");
        const auto source_y = std::min<std::uint32_t>(raster.height - 1U, static_cast<std::uint32_t>(
            (static_cast<std::uint64_t>(2U * y + 1U) * raster.height) / (2ULL * preview_height)));
        for (std::uint32_t x = 0U; x < preview_width; ++x) {
            const auto source_x = std::min<std::uint32_t>(raster.width - 1U, static_cast<std::uint32_t>(
                (static_cast<std::uint64_t>(2U * x + 1U) * raster.width) / (2ULL * preview_width)));
            const auto pixel = static_cast<std::size_t>(source_y) * raster.width + source_x;
            const auto source_offset = pixel * 3U;
            const auto target_offset = (static_cast<std::size_t>(y) * preview_width + x) * 3U;
            const auto alpha = raster.alpha8.empty() ? 255U : raster.alpha8[pixel];
            const auto checker = ((x / 12U + y / 12U) & 1U) != 0U ? 196U : 238U;
            for (std::size_t channel = 0U; channel < 3U; ++channel)
                canvas.preview_rgb24[target_offset + channel] = static_cast<std::uint8_t>(
                    (static_cast<std::uint32_t>(raster.rgb24[source_offset + channel]) * alpha +
                     checker * (255U - alpha) + 127U) / 255U);
        }
    }
    canvas.source = std::make_shared<LoadedSource>();
    canvas.source->original_bytes = std::move(bytes);
    canvas.source->raster = std::move(raster);
    canvas.source->metadata = std::move(metadata);
    return canvas;
}

[[nodiscard]] nudglet::OperationResult<WorkspaceResult> run_cleanup(
    const std::filesystem::path& source_path, const std::shared_ptr<LoadedSource>& source,
    std::span<const std::uint8_t> mask, const cleanup::AuthorizedWatermarkCleanupOptions& options,
    std::stop_token cancellation) {
    if (cancellation.stop_requested())
        return make_error(nudglet::OperationErrorCode::cancelled, "Reconstruction was cancelled.");
    const auto before = read_local_file(source_path, cleanup::kAuthorizedWatermarkCleanupMaximumInputBytes, cancellation);
    if (!std::holds_alternative<std::vector<std::uint8_t>>(before) ||
        std::get<std::vector<std::uint8_t>>(before) != source->original_bytes)
        return make_error(nudglet::OperationErrorCode::io_error, "The source file changed after mask preparation.");

    const auto& raster = source->raster;
    const cleanup::AuthorizedWatermarkRasterView view{
        raster.width, raster.height, raster.row_stride, raster.rgb24, raster.alpha8};
    const auto repaired = cleanup::cleanup_authorized_visible_watermark(view, mask, options, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&repaired)) return *error;
    WorkspaceResult result;
    result.cleanup = std::get<cleanup::AuthorizedWatermarkCleanupResult>(repaired);
    result.preserved_metadata_chunks = source->metadata.preserved_chunks;
    result.preserved_provenance_chunks = source->metadata.provenance_chunks;
    result.dropped_pixel_chunks = source->metadata.dropped_pixel_chunks;
    result.dropped_animation_chunks = source->metadata.dropped_animation_chunks;

    const auto pixel_count = static_cast<std::size_t>(result.cleanup.width) * result.cleanup.height;
    std::vector<std::uint8_t> rgba(pixel_count * 4U);
    for (std::size_t pixel = 0U; pixel < pixel_count; ++pixel) {
        if ((pixel & 0xffffU) == 0U && cancellation.stop_requested())
            return make_error(nudglet::OperationErrorCode::cancelled, "PNG encoding was cancelled.");
        rgba[pixel * 4U] = result.cleanup.rgb24[pixel * 3U];
        rgba[pixel * 4U + 1U] = result.cleanup.rgb24[pixel * 3U + 1U];
        rgba[pixel * 4U + 2U] = result.cleanup.rgb24[pixel * 3U + 2U];
        rgba[pixel * 4U + 3U] = result.cleanup.alpha8.empty() ? 255U : result.cleanup.alpha8[pixel];
    }
    const auto encoded = cleanup::encode_raster_png(
        cleanup::RgbaRasterView{result.cleanup.width, result.cleanup.height,
            static_cast<std::size_t>(result.cleanup.width) * 4U, rgba},
        cleanup::kAuthorizedWatermarkCleanupMaximumOutputBytes, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&encoded)) return *error;
    const auto preserved = preserve_png_metadata(std::get<std::vector<std::uint8_t>>(encoded), source->metadata);
    if (const auto* error = std::get_if<nudglet::OperationError>(&preserved)) return *error;
    result.output_png = std::get<std::vector<std::uint8_t>>(preserved);

    const auto& before_rgba = result.cleanup.preview.before_rgba8;
    const auto& after_rgba = result.cleanup.preview.after_rgba8;
    const auto preview_width = result.cleanup.preview.width * 2U;
    const auto preview_height = result.cleanup.preview.height;
    std::vector<std::uint8_t> preview_rgba(static_cast<std::size_t>(preview_width) * preview_height * 4U);
    for (std::uint32_t y = 0U; y < preview_height; ++y) {
        if ((y & 31U) == 0U && cancellation.stop_requested())
            return make_error(nudglet::OperationErrorCode::cancelled, "Comparison preview encoding was cancelled.");
        const auto input = static_cast<std::size_t>(y) * result.cleanup.preview.width * 4U;
        const auto output = static_cast<std::size_t>(y) * preview_width * 4U;
        std::copy_n(before_rgba.data() + input, result.cleanup.preview.width * 4U, preview_rgba.data() + output);
        std::copy_n(after_rgba.data() + input, result.cleanup.preview.width * 4U,
                    preview_rgba.data() + output + result.cleanup.preview.width * 4U);
    }
    const auto preview = cleanup::encode_raster_png(
        cleanup::RgbaRasterView{preview_width, preview_height,
            static_cast<std::size_t>(preview_width) * 4U, preview_rgba},
        cleanup::kAuthorizedWatermarkCleanupMaximumOutputBytes, cancellation);
    if (const auto* error = std::get_if<nudglet::OperationError>(&preview)) return *error;
    result.comparison_png = std::get<std::vector<std::uint8_t>>(preview);

    const auto after = read_local_file(source_path, cleanup::kAuthorizedWatermarkCleanupMaximumInputBytes, cancellation);
    if (!std::holds_alternative<std::vector<std::uint8_t>>(after) ||
        std::get<std::vector<std::uint8_t>>(after) != source->original_bytes)
        return make_error(nudglet::OperationErrorCode::io_error, "The source changed while reconstruction was running.");
    return result;
}

void make_caption(int x, int y, int width, const char* text) {
    auto* box = new Fl_Box(x, y, width, 19, text);
    box->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    box->labelfont(FL_HELVETICA_BOLD);
    box->labelsize(11);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 32, text);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

class CreatedOutput final {
public:
    CreatedOutput() = default;
    ~CreatedOutput() { discard(); }
    CreatedOutput(const CreatedOutput&) = delete;
    CreatedOutput& operator=(const CreatedOutput&) = delete;

    [[nodiscard]] bool create(const std::filesystem::path& path, std::string& error) {
        path_ = path;
#if defined(_WIN32)
        file_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE, 0U, nullptr, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) {
            const auto creation_error = GetLastError();
            error = creation_error == ERROR_FILE_EXISTS || creation_error == ERROR_ALREADY_EXISTS
                ? "That output already exists. Existing files are never replaced."
                : "A new output file could not be created.";
            return false;
        }
        BY_HANDLE_FILE_INFORMATION info{};
        if (GetFileType(file_) != FILE_TYPE_DISK || GetFileInformationByHandle(file_, &info) == 0 ||
            (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0U) {
            error = "The new output handle is not an ordinary file.";
            return false;
        }
#else
        int flags = O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC;
#ifdef O_NOFOLLOW
        flags |= O_NOFOLLOW;
#endif
        file_ = ::open(path.c_str(), flags, S_IRUSR | S_IWUSR);
        if (file_ < 0) {
            error = errno == EEXIST ? "That output already exists. Existing files are never replaced."
                                    : "A new output file could not be created.";
            return false;
        }
        if (::fstat(file_, &created_) != 0 || !S_ISREG(created_.st_mode)) {
            error = "The new output handle is not an ordinary file.";
            return false;
        }
#endif
        opened_ = true;
        return true;
    }

    [[nodiscard]] bool write_and_verify(std::span<const std::uint8_t> bytes,
                                        std::stop_token cancellation, std::string& error) {
        if (!opened_ || bytes.empty()) {
            error = "The output data is empty or its file could not be opened.";
            return false;
        }
        std::size_t offset{};
#if defined(_WIN32)
        while (offset < bytes.size()) {
            if (cancellation.stop_requested()) { error = "Saving was cancelled; new outputs will be removed."; return false; }
            const auto amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, kIoChunkBytes));
            DWORD written{};
            if (WriteFile(file_, bytes.data() + offset, amount, &written, nullptr) == 0 || written == 0U) {
                error = "The complete output could not be written."; return false;
            }
            offset += written;
        }
        if (cancellation.stop_requested() || FlushFileBuffers(file_) == 0) {
            error = cancellation.stop_requested() ? "Saving was cancelled; new outputs will be removed."
                                                  : "The new output could not be flushed to disk.";
            return false;
        }
        LARGE_INTEGER zero{};
        if (SetFilePointerEx(file_, zero, nullptr, FILE_BEGIN) == 0) { error = "Output read-back could not start."; return false; }
        std::array<std::uint8_t, kIoChunkBytes> buffer{};
        offset = 0U;
        while (offset < bytes.size()) {
            if (cancellation.stop_requested()) { error = "Verification was cancelled; new outputs will be removed."; return false; }
            DWORD received{};
            const DWORD amount = static_cast<DWORD>(std::min<std::size_t>(buffer.size(), bytes.size() - offset));
            if (ReadFile(file_, buffer.data(), amount, &received, nullptr) == 0 || received == 0U ||
                !std::equal(buffer.begin(), buffer.begin() + received, bytes.begin() + static_cast<std::ptrdiff_t>(offset))) {
                error = "Saved output bytes did not match the generated PNG."; return false;
            }
            offset += received;
        }
        std::uint8_t trailing{};
        DWORD trailing_count{};
        LARGE_INTEGER final_size{};
        if (ReadFile(file_, &trailing, 1U, &trailing_count, nullptr) == 0 || trailing_count != 0U ||
            GetFileSizeEx(file_, &final_size) == 0 || final_size.QuadPart < 0 ||
            static_cast<std::uint64_t>(final_size.QuadPart) != bytes.size()) {
            error = "Output read-back found an unexpected file size."; return false;
        }
#else
        while (offset < bytes.size()) {
            if (cancellation.stop_requested()) { error = "Saving was cancelled; new outputs will be removed."; return false; }
            const auto amount = std::min<std::size_t>(bytes.size() - offset, kIoChunkBytes);
            const auto written = ::write(file_, bytes.data() + offset, amount);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) { error = "The complete output could not be written."; return false; }
            offset += static_cast<std::size_t>(written);
        }
        if (cancellation.stop_requested() || ::fsync(file_) != 0) {
            error = cancellation.stop_requested() ? "Saving was cancelled; new outputs will be removed."
                                                  : "The new output could not be flushed to disk.";
            return false;
        }
        std::array<std::uint8_t, kIoChunkBytes> buffer{};
        offset = 0U;
        while (offset < bytes.size()) {
            if (cancellation.stop_requested()) { error = "Verification was cancelled; new outputs will be removed."; return false; }
            const auto amount = std::min<std::size_t>(buffer.size(), bytes.size() - offset);
            const auto received = ::pread(file_, buffer.data(), amount, static_cast<off_t>(offset));
            if (received < 0 && errno == EINTR) continue;
            if (received <= 0 || !std::equal(buffer.begin(), buffer.begin() + received,
                    bytes.begin() + static_cast<std::ptrdiff_t>(offset))) {
                error = "Saved output bytes did not match the generated PNG."; return false;
            }
            offset += static_cast<std::size_t>(received);
        }
        struct stat final{};
        std::uint8_t trailing{};
        const auto trailing_count = ::pread(file_, &trailing, 1U, static_cast<off_t>(bytes.size()));
        if (::fstat(file_, &final) != 0 || !S_ISREG(final.st_mode) || final.st_dev != created_.st_dev ||
            final.st_ino != created_.st_ino || final.st_size < 0 ||
            static_cast<std::uint64_t>(final.st_size) != bytes.size() || trailing_count != 0) {
            error = "Output read-back found an unexpected file identity or size."; return false;
        }
#endif
        verified_ = true;
        return true;
    }

    void keep() noexcept { keep_ = verified_; }

private:
    void discard() noexcept {
#if defined(_WIN32)
        if (file_ != INVALID_HANDLE_VALUE) {
            if (!keep_) {
                FILE_DISPOSITION_INFO disposition{TRUE};
                (void)SetFileInformationByHandle(file_, FileDispositionInfo, &disposition, sizeof(disposition));
            }
            (void)CloseHandle(file_);
            file_ = INVALID_HANDLE_VALUE;
        }
#else
        if (file_ >= 0) {
            if (!keep_) {
                struct stat current{};
                if (::lstat(path_.c_str(), &current) == 0 && S_ISREG(current.st_mode) &&
                    current.st_dev == created_.st_dev && current.st_ino == created_.st_ino)
                    (void)::unlink(path_.c_str());
            }
            (void)::close(file_);
            file_ = -1;
        }
#endif
    }

    std::filesystem::path path_;
#if defined(_WIN32)
    HANDLE file_{INVALID_HANDLE_VALUE};
#else
    int file_{-1};
    struct stat created_{};
#endif
    bool opened_{};
    bool verified_{};
    bool keep_{};
};

// One-line keyboard hint drawn along the bottom edge of an interactive canvas.
void draw_keyboard_hint(const Fl_Widget& widget, const char* text) {
    constexpr int hint_height = 16;
    const int top = widget.y() + widget.h() - hint_height;
    fl_font(FL_HELVETICA, 10);
    fl_color(fl_rgb_color(34U, 43U, 49U));
    fl_rectf(widget.x() + 1, top, widget.w() - 2, hint_height - 1);
    fl_color(FL_WHITE);
    fl_push_clip(widget.x() + 1, top, widget.w() - 2, hint_height - 1);
    fl_draw(text, widget.x() + 6, top + 12);
    fl_pop_clip();
}

constexpr char kMaskKeyboardHint[] =
    "Arrows move cursor (Shift = 10 px)  P paint  E erase  [ ] brush  Enter apply  Esc undo";

class MaskCanvas final : public Fl_Widget {
public:
    MaskCanvas(int x, int y, int width, int height) : Fl_Widget(x, y, width, height) {
        box(FL_DOWN_BOX);
        color(fl_rgb_color(242U, 244U, 246U));
        set_visible_focus();
        tooltip("Keyboard: arrows move the brush cursor (Shift = 10 px), P paints, E erases, [ and ] change the brush radius, Enter applies, Escape undoes the current stroke.");
    }

    void set_source(std::vector<std::uint8_t> pixels, std::uint32_t preview_width,
                    std::uint32_t preview_height, std::uint32_t source_width,
                    std::uint32_t source_height, std::vector<std::uint8_t>* mask) {
        pixels_ = std::move(pixels);
        image_width_ = preview_width;
        image_height_ = preview_height;
        source_width_ = source_width;
        source_height_ = source_height;
        mask_ = mask;
        editable_ = mask_ != nullptr;
        comparison_ = false;
        cursor_x_ = source_width_ / 2U;
        cursor_y_ = source_height_ / 2U;
        cursor_valid_ = source_width_ != 0U && source_height_ != 0U;
        stroke_undo_.clear();
        redraw();
    }

    void set_comparison(std::vector<std::uint8_t> pixels, std::uint32_t width, std::uint32_t height) {
        pixels_ = std::move(pixels);
        image_width_ = width;
        image_height_ = height;
        source_width_ = width;
        source_height_ = height;
        mask_ = nullptr;
        editable_ = false;
        comparison_ = true;
        cursor_valid_ = false;
        stroke_undo_.clear();
        redraw();
    }

    void clear_image() {
        pixels_.clear();
        image_width_ = image_height_ = source_width_ = source_height_ = 0U;
        mask_ = nullptr;
        editable_ = false;
        comparison_ = false;
        cursor_valid_ = false;
        stroke_undo_.clear();
        redraw();
    }

    void reset_mask() noexcept { marked_pixels_ = 0U; stroke_undo_.clear(); redraw(); }
    [[nodiscard]] std::size_t marked_pixels() const noexcept { return marked_pixels_; }

    void set_brush_radius(std::uint32_t radius) noexcept { brush_radius_ = radius; }
    void set_brush_radius_callback(std::function<void(std::uint32_t)> callback) {
        brush_callback_ = std::move(callback);
    }
    void set_editable(bool value) noexcept {
        editable_ = value && mask_ != nullptr;
        painting_ = false;
        if (!editable_) stroke_undo_.clear();
        redraw();
    }
    void set_change_callback(std::function<void()> callback) { change_callback_ = std::move(callback); }

    int handle(int event) override {
        switch (event) {
        case FL_FOCUS:
        case FL_UNFOCUS:
            if (!editable_) return 0;
            redraw();
            return 1;
        case FL_PUSH:
            if (editable_ && mask_ != nullptr) (void)take_focus();
            break;
        default:
            break;
        }
        if (!editable_ || mask_ == nullptr) return Fl_Widget::handle(event);
        switch (event) {
        case FL_PUSH:
            if (Fl::event_button() != FL_LEFT_MOUSE && Fl::event_button() != FL_RIGHT_MOUSE) return 0;
            stroke_undo_.clear();
            painting_value_ = Fl::event_button() == FL_LEFT_MOUSE ? 255U : 0U;
            painting_ = true;
            previous_center_valid_ = false;
            paint_at_event();
            return 1;
        case FL_DRAG:
            if (!painting_) return 0;
            paint_at_event();
            return 1;
        case FL_RELEASE:
            if (!painting_) return 0;
            paint_at_event();
            painting_ = false;
            stroke_undo_.clear();
            return 1;
        case FL_KEYDOWN:
            return handle_key();
        default:
            return Fl_Widget::handle(event);
        }
    }

    void draw() override {
        draw_box();
        fl_push_clip(x() + 1, y() + 1, w() - 2, h() - 2);
        const auto rect = image_rect();
        if (pixels_.empty() || rect.width <= 0 || rect.height <= 0) {
            fl_color(fl_rgb_color(106U, 116U, 122U));
            fl_font(FL_HELVETICA, 12);
            fl_draw("Choose and load a PNG to draw a grayscale mask.", x() + 12, y() + 12,
                    w() - 24, h() - 24, FL_ALIGN_CENTER | FL_ALIGN_WRAP);
            fl_pop_clip();
            if (editable_) draw_keyboard_hint(*this, kMaskKeyboardHint);
            if (Fl::focus() == this) draw_focus();
            return;
        }
        std::vector<std::uint8_t> display(static_cast<std::size_t>(rect.width) * rect.height * 3U);
        for (int py = 0; py < rect.height; ++py) {
            const auto image_y = std::min<std::uint32_t>(image_height_ - 1U,
                static_cast<std::uint32_t>((static_cast<std::uint64_t>(py) * image_height_) / rect.height));
            const auto source_y = std::min<std::uint32_t>(source_height_ - 1U,
                static_cast<std::uint32_t>((static_cast<std::uint64_t>(py) * source_height_) / rect.height));
            for (int px = 0; px < rect.width; ++px) {
                const auto image_x = std::min<std::uint32_t>(image_width_ - 1U,
                    static_cast<std::uint32_t>((static_cast<std::uint64_t>(px) * image_width_) / rect.width));
                const auto source_x = std::min<std::uint32_t>(source_width_ - 1U,
                    static_cast<std::uint32_t>((static_cast<std::uint64_t>(px) * source_width_) / rect.width));
                const auto input = (static_cast<std::size_t>(image_y) * image_width_ + image_x) * 3U;
                const auto output = (static_cast<std::size_t>(py) * rect.width + px) * 3U;
                const bool marked = editable_ && mask_ != nullptr &&
                    (*mask_)[static_cast<std::size_t>(source_y) * source_width_ + source_x] != 0U;
                if (marked) {
                    display[output] = static_cast<std::uint8_t>((pixels_[input] + 2U * 238U) / 3U);
                    display[output + 1U] = static_cast<std::uint8_t>((pixels_[input + 1U] + 2U * 58U) / 3U);
                    display[output + 2U] = static_cast<std::uint8_t>((pixels_[input + 2U] + 2U * 90U) / 3U);
                } else {
                    display[output] = pixels_[input];
                    display[output + 1U] = pixels_[input + 1U];
                    display[output + 2U] = pixels_[input + 2U];
                }
            }
        }
        fl_draw_image(display.data(), rect.x, rect.y, rect.width, rect.height, 3);
        if (editable_) {
            fl_color(fl_rgb_color(255U, 255U, 255U));
            fl_font(FL_HELVETICA_BOLD, 11);
            fl_draw("Left: mark   Right: erase", rect.x + 8, rect.y + 18);
            draw_brush_cursor(rect);
        }
        if (comparison_) {
            const int half = rect.width / 2;
            fl_color(fl_rgb_color(34U, 43U, 49U));
            fl_rectf(rect.x + 6, rect.y + 6, 70, 22);
            fl_rectf(rect.x + half + 6, rect.y + 6, 64, 22);
            fl_color(FL_WHITE);
            fl_font(FL_HELVETICA_BOLD, 11);
            fl_draw("BEFORE", rect.x + 12, rect.y + 21);
            fl_draw("AFTER", rect.x + half + 12, rect.y + 21);
            fl_color(fl_rgb_color(255U, 255U, 255U));
            fl_line_style(FL_SOLID, 1);
            fl_line(rect.x + half, rect.y, rect.x + half, rect.y + rect.height);
            fl_line_style(0);
        }
        fl_pop_clip();
        if (editable_) draw_keyboard_hint(*this, kMaskKeyboardHint);
        if (Fl::focus() == this) draw_focus();
    }

private:
    struct ImageRect { int x{}; int y{}; int width{}; int height{}; };

    static constexpr std::size_t kMaximumStrokeUndoEntries = 1U << 20U;

    [[nodiscard]] ImageRect image_rect() const noexcept {
        if (image_width_ == 0U || image_height_ == 0U || w() < 4 || h() < 4) return {};
        const double available_width = static_cast<double>(w() - 20);
        const double available_height = static_cast<double>(h() - 20);
        const double scale = std::min(available_width / image_width_, available_height / image_height_);
        if (!std::isfinite(scale) || scale <= 0.0) return {};
        const int draw_width = std::max(1, static_cast<int>(std::lround(image_width_ * scale)));
        const int draw_height = std::max(1, static_cast<int>(std::lround(image_height_ * scale)));
        return {x() + (w() - draw_width) / 2, y() + (h() - draw_height) / 2, draw_width, draw_height};
    }

    void paint_at_event() {
        const auto rect = image_rect();
        const int mx = Fl::event_x();
        const int my = Fl::event_y();
        if (mx < rect.x || my < rect.y || mx >= rect.x + rect.width || my >= rect.y + rect.height ||
            rect.width <= 0 || rect.height <= 0) return;
        const auto center_x = static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(mx - rect.x) * source_width_ / rect.width);
        const auto center_y = static_cast<std::uint32_t>(
            static_cast<std::uint64_t>(my - rect.y) * source_height_ / rect.height);
        const auto delta_x = static_cast<std::int64_t>(center_x) - previous_center_x_;
        const auto delta_y = static_cast<std::int64_t>(center_y) - previous_center_y_;
        const auto absolute_x = delta_x < 0 ? -delta_x : delta_x;
        const auto absolute_y = delta_y < 0 ? -delta_y : delta_y;
        const auto distance = static_cast<std::uint64_t>(std::max(absolute_x, absolute_y));
        const auto spacing = std::max<std::uint32_t>(1U, brush_radius_ / 2U);
        const auto steps = previous_center_valid_
            ? std::max<std::uint64_t>(1U, (distance + spacing - 1U) / spacing) : 1U;
        for (std::uint64_t step = 1U; step <= steps; ++step) {
            const auto x = previous_center_valid_
                ? static_cast<std::uint32_t>(static_cast<std::int64_t>(previous_center_x_) + delta_x * static_cast<std::int64_t>(step) / static_cast<std::int64_t>(steps))
                : center_x;
            const auto y = previous_center_valid_
                ? static_cast<std::uint32_t>(static_cast<std::int64_t>(previous_center_y_) + delta_y * static_cast<std::int64_t>(step) / static_cast<std::int64_t>(steps))
                : center_y;
            paint_disc(x, y);
        }
        previous_center_x_ = center_x;
        previous_center_y_ = center_y;
        previous_center_valid_ = true;
        redraw();
        if (change_callback_) change_callback_();
    }

    void paint_disc(std::uint32_t center_x, std::uint32_t center_y) {
        const auto radius = static_cast<std::int64_t>(brush_radius_);
        const auto min_x = center_x > brush_radius_ ? center_x - brush_radius_ : 0U;
        const auto min_y = center_y > brush_radius_ ? center_y - brush_radius_ : 0U;
        const auto max_x = std::min<std::uint32_t>(source_width_ - 1U, center_x + brush_radius_);
        const auto max_y = std::min<std::uint32_t>(source_height_ - 1U, center_y + brush_radius_);
        for (std::uint32_t py = min_y; py <= max_y; ++py) {
            const auto dy = static_cast<std::int64_t>(py) - center_y;
            for (std::uint32_t px = min_x; px <= max_x; ++px) {
                const auto dx = static_cast<std::int64_t>(px) - center_x;
                if (dx * dx + dy * dy <= radius * radius) {
                    const auto index = static_cast<std::size_t>(py) * source_width_ + px;
                    auto& pixel = (*mask_)[index];
                    if (pixel != painting_value_) {
                        // shortcut: stroke undo is capped at 1M pixel records, upgrade to a
                        // tiled snapshot if full-stroke undo of very large brushes is required.
                        if (stroke_undo_.size() < kMaximumStrokeUndoEntries)
                            stroke_undo_.emplace_back(index, pixel);
                        if (pixel == 0U) ++marked_pixels_;
                        if (painting_value_ == 0U) --marked_pixels_;
                        pixel = painting_value_;
                    }
                }
            }
        }
    }

    int handle_key() {
        if (mask_ == nullptr || source_width_ == 0U || source_height_ == 0U) return 0;
        const bool shift = (Fl::event_state() & FL_SHIFT) != 0;
        const int step = shift ? 10 : 1;
        switch (Fl::event_key()) {
        case FL_Left: move_cursor(-step, 0); return 1;
        case FL_Right: move_cursor(step, 0); return 1;
        case FL_Up: move_cursor(0, -step); return 1;
        case FL_Down: move_cursor(0, step); return 1;
        case 'p':
        case 'P':
        case ' ':
            paint_at_cursor(255U);
            return 1;
        case 'e':
        case 'E':
        case FL_BackSpace:
        case FL_Delete:
            paint_at_cursor(0U);
            return 1;
        case '[':
        case '{':
        case '-':
        case '_':
            adjust_brush_radius(-1);
            return 1;
        case ']':
        case '}':
        case '=':
        case '+':
            adjust_brush_radius(1);
            return 1;
        case FL_Enter:
            stroke_undo_.clear();
            return 1;
        case FL_Escape:
            return undo_stroke();
        default:
            return 0;
        }
    }

    void move_cursor(int dx, int dy) {
        if (source_width_ == 0U || source_height_ == 0U) return;
        if (!cursor_valid_) {
            cursor_x_ = source_width_ / 2U;
            cursor_y_ = source_height_ / 2U;
            cursor_valid_ = true;
        }
        const int maximum_x = static_cast<int>(source_width_) - 1;
        const int maximum_y = static_cast<int>(source_height_) - 1;
        cursor_x_ = static_cast<std::uint32_t>(
            std::clamp(static_cast<int>(cursor_x_) + dx, 0, maximum_x));
        cursor_y_ = static_cast<std::uint32_t>(
            std::clamp(static_cast<int>(cursor_y_) + dy, 0, maximum_y));
        redraw();
    }

    void paint_at_cursor(std::uint8_t value) {
        if (mask_ == nullptr || source_width_ == 0U || source_height_ == 0U) return;
        if (!cursor_valid_) {
            cursor_x_ = source_width_ / 2U;
            cursor_y_ = source_height_ / 2U;
            cursor_valid_ = true;
        }
        painting_value_ = value;
        paint_disc(cursor_x_, cursor_y_);
        redraw();
        if (change_callback_) change_callback_();
    }

    void adjust_brush_radius(int delta) {
        const int current = static_cast<int>(brush_radius_);
        const int next = std::clamp(current + delta, 1, 256);
        if (next == current) return;
        brush_radius_ = static_cast<std::uint32_t>(next);
        if (brush_callback_) brush_callback_(brush_radius_);
        redraw();
    }

    int undo_stroke() {
        if (stroke_undo_.empty() || mask_ == nullptr) return 0;
        for (auto entry = stroke_undo_.rbegin(); entry != stroke_undo_.rend(); ++entry) {
            auto& pixel = (*mask_)[entry->first];
            if (pixel == entry->second) continue;
            if (pixel == 0U && entry->second != 0U) ++marked_pixels_;
            else if (pixel != 0U && entry->second == 0U) --marked_pixels_;
            pixel = entry->second;
        }
        stroke_undo_.clear();
        redraw();
        if (change_callback_) change_callback_();
        return 1;
    }

    void draw_brush_cursor(const ImageRect& rect) const {
        if (!cursor_valid_ || source_width_ == 0U || source_height_ == 0U) return;
        const int cx = rect.x + static_cast<int>(
            (static_cast<std::uint64_t>(cursor_x_) * static_cast<std::uint64_t>(rect.width)) / source_width_);
        const int cy = rect.y + static_cast<int>(
            (static_cast<std::uint64_t>(cursor_y_) * static_cast<std::uint64_t>(rect.height)) / source_height_);
        const int radius = std::max(1, static_cast<int>(
            (static_cast<std::uint64_t>(brush_radius_) * static_cast<std::uint64_t>(rect.width)) / source_width_));
        const bool focused = Fl::focus() == this;
        fl_color(focused ? fl_rgb_color(255U, 140U, 0U) : FL_WHITE);
        fl_line_style(FL_SOLID, 1);
        fl_circle(cx, cy, radius);
        fl_line(cx - 4, cy, cx + 4, cy);
        fl_line(cx, cy - 4, cx, cy + 4);
        fl_line_style(0);
    }

    std::vector<std::uint8_t> pixels_;
    std::uint32_t image_width_{};
    std::uint32_t image_height_{};
    std::uint32_t source_width_{};
    std::uint32_t source_height_{};
    std::vector<std::uint8_t>* mask_{};
    std::function<void()> change_callback_;
    std::function<void(std::uint32_t)> brush_callback_;
    std::vector<std::pair<std::size_t, std::uint8_t>> stroke_undo_;
    std::uint32_t brush_radius_{8U};
    std::uint32_t cursor_x_{};
    std::uint32_t cursor_y_{};
    std::size_t marked_pixels_{};
    std::uint8_t painting_value_{255U};
    bool editable_{};
    bool comparison_{};
    bool painting_{};
    bool cursor_valid_{};
    bool previous_center_valid_{};
    std::uint32_t previous_center_x_{};
    std::uint32_t previous_center_y_{};
};

} // namespace

class AuthorizedWatermarkCleanupWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) { build_page(); }
    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) { worker_.request_stop(); worker_.join(); }
        clear_canvas();
        parent_tabs_->remove(page_);
        delete page_;
    }

private:
    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_scheduled_ = false;
        self->poll_completion();
        if (self->busy_) self->schedule_poll();
    }
    void schedule_poll() {
        if (poll_scheduled_) return;
        poll_scheduled_ = true;
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }
    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context && context->owner) static_cast<Impl*>(context->owner)->handle_action(context->action);
    }
    static void settings_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->result_.reset();
        self->show_mask_canvas();
        self->update_controls();
        self->set_status("Authorization or reconstruction settings changed. Run reconstruction again to refresh the preview.");
    }
    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = {this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 22;
        const int full = std::max(120, width - 44);
        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Authorized Watermark Cleanup");
        page_->begin();
        auto* intro = new Fl_Box(left, y + 12, full, 42,
            "Reconstruct only a manually masked visible mark in a PNG you own or are authorized to edit. It changes visible pixels, cannot recover original pixels, and does not remove invisible provenance credentials or ownership information.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        source_button_ = make_button(left, y + 61, 164, "Choose source PNG...", true);
        load_canvas_button_ = make_button(left + 174, y + 61, 164, "Load drawing canvas");
        source_status_ = new Fl_Box(left + 348, y + 65, std::max(100, full - 348), 22,
            "No source selected; full path stays hidden.");
        source_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        source_status_->labelsize(11);

        make_caption(left, y + 99, full, "Draw the manual mask and configure local reconstruction");
        const std::array<int, 6U> offsets{{0, 190, 320, 450, 580, 710}};
        const std::array<int, 6U> widths{{180, 120, 120, 120, 120, 120}};
        const std::array<const char*, 6U> labels{{"Method", "Dilation px", "Patch radius", "Search radius", "Diffusion steps", "Brush radius px"}};
        for (std::size_t i = 0U; i < labels.size(); ++i) make_caption(left + offsets[i], y + 159, widths[i], labels[i]);
        method_ = new Fl_Choice(left, y + 180, widths[0], 28);
        method_->add("Texture exemplar (default)");
        method_->add("Frontier inpainting");
        method_->add("Harmonic diffusion");
        method_->value(0);
        dilation_ = new Fl_Input(left + offsets[1], y + 180, widths[1], 28); dilation_->value("1"); dilation_->maximum_size(3);
        patch_ = new Fl_Input(left + offsets[2], y + 180, widths[2], 28); patch_->value("2"); patch_->maximum_size(2);
        search_ = new Fl_Input(left + offsets[3], y + 180, widths[3], 28); search_->value("6"); search_->maximum_size(2);
        iterations_ = new Fl_Input(left + offsets[4], y + 180, widths[4], 28); iterations_->value("80"); iterations_->maximum_size(4);
        brush_radius_ = new Fl_Input(left + offsets[5], y + 180, widths[5], 28); brush_radius_->value("8"); brush_radius_->maximum_size(4);
        make_caption(left, y + 216, full, "Output destinations — both are required; existing files are never replaced");
        output_button_ = make_button(left, y + 237, 214, "Choose new repaired PNG...");
        output_status_ = new Fl_Box(left + 224, y + 242, std::max(120, full - 224), 21, "No output selected.");
        output_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); output_status_->labelsize(10);
        preview_button_ = make_button(left, y + 273, 214, "Choose new comparison PNG...");
        preview_status_ = new Fl_Box(left + 224, y + 278, std::max(120, full - 224), 21, "No comparison selected.");
        preview_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); preview_status_->labelsize(10);
        authorization_ = new Fl_Check_Button(left, y + 310, full, 24,
            "I own this image or have permission to modify its visible pixels.");
        authorization_->value(0);
        authorization_->labelsize(12);
        authorization_->callback(settings_callback, this);
        method_->callback(settings_callback, this);
        for (Fl_Input* input : {dilation_, patch_, search_, iterations_, brush_radius_}) input->callback(settings_callback, this);

        reconstruct_button_ = make_button(left, y + 343, 184, "Reconstruct and preview", true);
        save_button_ = make_button(left + 194, y + 343, 158, "Save both new PNGs"); save_button_->deactivate();
        cancel_button_ = make_button(left + 362, y + 343, 86, "Cancel"); cancel_button_->deactivate();
        edit_mask_button_ = make_button(left + 458, y + 343, 88, "Edit mask"); edit_mask_button_->deactivate();
        clear_mask_button_ = make_button(left + 554, y + 343, 106, "Clear mask");
        clear_button_ = make_button(left + 668, y + 343, 78, "Reset");
        status_ = new Fl_Box(left + 754, y + 347, std::max(100, full - 754), 30,
            "Local processing only; confirm authority before reconstruction.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); status_->labelsize(10);

        summary_ = new Fl_Multiline_Output(left, y + 381, full, 68,
            "Paint white to select pixels and erase with the right mouse button. Classical reconstruction synthesizes replacements and cannot recover original pixels. Invisible provenance and ownership information are not removed. The repaired PNG retains transferable ancillary metadata and provenance chunks; credentials may no longer validate after pixel edits. APNG is processed as its first decoded frame; animation controls are dropped. POSIX mount type cannot be reliably classified by this workspace.");
        summary_->readonly(true); summary_->textsize(10); summary_->color(fl_rgb_color(248U, 249U, 250U));
        make_caption(left, y + 454, full, "Draw the gray mask over the source; after reconstruction, review the aligned before / after pair");
        mask_canvas_ = new MaskCanvas(left, y + 475, full, std::max(160, height - 505));
        mask_canvas_->set_change_callback([this]() {
            result_.reset();
            update_controls();
            set_status("Manual mask changed. Reconstruct again to refresh the before/after preview.");
        });
        mask_canvas_->set_brush_radius_callback([this](std::uint32_t radius) {
            brush_radius_->value(std::to_string(radius).c_str());
        });

        bind(source_button_, Action::choose_source, 0U);
        bind(load_canvas_button_, Action::load_canvas, 1U);
        bind(output_button_, Action::choose_output, 2U);
        bind(preview_button_, Action::choose_preview, 3U);
        bind(reconstruct_button_, Action::reconstruct, 4U);
        bind(save_button_, Action::save, 5U);
        bind(cancel_button_, Action::cancel, 6U);
        bind(clear_button_, Action::clear, 7U);
        bind(clear_mask_button_, Action::clear_mask, 8U);
        bind(edit_mask_button_, Action::edit_mask, 9U);
        page_->end();
        parent_tabs_->end();
        update_controls();
    }

    void set_status(std::string_view text) { const std::string copy(text); status_->copy_label(copy.c_str()); }
    void set_summary(std::string_view text) { const std::string copy(text); summary_->value(copy.c_str()); }
    void clear_canvas() {
        if (mask_canvas_) mask_canvas_->clear_image();
    }

    void show_mask_canvas() {
        if (!loaded_source_ || source_preview_rgb_.empty() || mask_.empty()) {
            clear_canvas();
            return;
        }
        mask_canvas_->set_source(source_preview_rgb_, preview_width_, preview_height_,
                                 loaded_source_->raster.width, loaded_source_->raster.height, &mask_);
        mask_canvas_->set_brush_radius(current_brush_radius());
        mask_canvas_->set_editable(!busy_);
    }

    [[nodiscard]] std::uint32_t current_brush_radius() const noexcept {
        const char* raw = brush_radius_ == nullptr ? nullptr : brush_radius_->value();
        if (raw == nullptr) return 8U;
        const auto parsed = parse_u32(std::string_view(raw));
        return parsed && *parsed >= 1U && *parsed <= 256U ? *parsed : 8U;
    }

    [[nodiscard]] bool parse_settings(cleanup::AuthorizedWatermarkCleanupOptions& options, std::string& error) const {
        const auto parse = [](const Fl_Input& input, std::uint32_t maximum, std::uint32_t& output) {
            const char* raw = input.value();
            if (raw == nullptr) return false;
            const std::string_view text(raw);
            const auto parsed = parse_u32(text);
            if (!parsed || *parsed > maximum) return false;
            output = *parsed;
            return true;
        };
        if (!parse(*dilation_, cleanup::kAuthorizedWatermarkCleanupMaximumDilationRadius, options.mask_dilation_radius)) {
            error = "Mask dilation must be between 0 and 16 pixels."; return false;
        }
        if (!parse(*patch_, cleanup::kAuthorizedWatermarkCleanupMaximumPatchRadius, options.texture_patch_radius) || options.texture_patch_radius == 0U) {
            error = "Texture patch radius must be between 1 and 4 pixels."; return false;
        }
        if (!parse(*search_, cleanup::kAuthorizedWatermarkCleanupMaximumSearchRadius, options.texture_search_radius) || options.texture_search_radius == 0U) {
            error = "Texture search radius must be between 1 and 8 pixels."; return false;
        }
        if (!parse(*iterations_, cleanup::kAuthorizedWatermarkCleanupMaximumIterations, options.harmonic_iterations) || options.harmonic_iterations == 0U) {
            error = "Harmonic diffusion steps must be between 1 and 1,000."; return false;
        }
        const char* raw_brush = brush_radius_->value();
        const auto parsed_brush = raw_brush == nullptr ? std::nullopt : parse_u32(std::string_view(raw_brush));
        if (!parsed_brush || *parsed_brush == 0U || *parsed_brush > 256U) {
            error = "Brush radius must be between 1 and 256 source-image pixels."; return false;
        }
        if (method_->value() == 1) options.method = cleanup::AuthorizedWatermarkCleanupMethod::frontier_inpaint;
        else if (method_->value() == 2) options.method = cleanup::AuthorizedWatermarkCleanupMethod::harmonic_diffusion;
        else if (method_->value() != 0) { error = "Choose a supported reconstruction method."; return false; }
        options.preview_maximum_dimension = cleanup::kAuthorizedWatermarkCleanupMaximumPreviewDimension;
        options.maximum_work_units = cleanup::kAuthorizedWatermarkCleanupMaximumWorkUnits;
        options.maximum_output_bytes = cleanup::kAuthorizedWatermarkCleanupMaximumOutputBytes;
        options.user_confirms_ownership_or_edit_permission = authorization_->value() != 0;
        if (!options.user_confirms_ownership_or_edit_permission) {
            error = "Confirm that you own the image or have permission to edit it before reconstruction."; return false;
        }
        return true;
    }

    [[nodiscard]] bool valid_destinations(std::string& error) const {
        if (!source_path_ || !output_path_ || !preview_path_) {
            error = "Choose the source PNG, repaired PNG destination, and comparison PNG destination.";
            return false;
        }
        if (!has_extension(*source_path_, ".png") || !has_extension(*output_path_, ".png") ||
            !has_extension(*preview_path_, ".png")) {
            error = "Use .png for the source and both output files.";
            return false;
        }
        if (paths_same(*output_path_, *preview_path_) || paths_same(*output_path_, *source_path_) ||
            paths_same(*preview_path_, *source_path_)) {
            error = "Choose distinct new output paths that do not match the selected source.";
            return false;
        }
        if (!is_local_directory(*output_path_, error) || !is_local_directory(*preview_path_, error)) return false;
        return true;
    }

    void handle_action(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_source: choose_source(); break;
        case Action::load_canvas: start_canvas_load(); break;
        case Action::choose_output: choose_destination(false); break;
        case Action::choose_preview: choose_destination(true); break;
        case Action::reconstruct: start_reconstruction(); break;
        case Action::save: start_save(); break;
        case Action::cancel:
            if (busy_) { cancellation_.request_stop(); if (worker_.joinable()) worker_.request_stop(); cancel_button_->deactivate(); set_status("Cancellation requested; source files remain unchanged."); }
            break;
        case Action::clear: clear_all(); break;
        case Action::clear_mask: clear_mask(); break;
        case Action::edit_mask: edit_mask(); break;
        }
    }

    void choose_source() {
        std::string error;
        const auto selected = choose_path(Fl_Native_File_Chooser::BROWSE_FILE, "Choose a local source PNG",
            "PNG image\t*.{png,PNG}\nAll files\t*", error);
        if (!error.empty()) { set_status(error); return; }
        if (!selected) return;
        if (!has_extension(*selected, ".png") || !is_ordinary_file(*selected, error)) {
            set_status(error.empty() ? "Choose a .png source image." : error); return;
        }
        source_path_ = *selected;
        source_status_->copy_label("Source selected; name and full path are hidden.");
        loaded_source_.reset(); source_preview_rgb_.clear(); mask_.clear(); preview_width_ = preview_height_ = 0U;
        authorization_->value(0);
        result_.reset(); clear_canvas(); update_controls();
        set_status("Source selected. Load the local drawing canvas to mark the visible region.");
    }

    void start_canvas_load() {
        if (!source_path_) { set_status("Choose a source PNG before loading the drawing canvas."); return; }
        std::string error;
        if (!is_ordinary_file(*source_path_, error)) { set_status(error); return; }
        const auto source = *source_path_;
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        busy_ = true;
        mask_canvas_->set_editable(false);
        update_controls();
        set_status("Loading the bounded local PNG preview for mask drawing...");
        try {
            worker_ = std::jthread([this, source, token](std::stop_token thread_stop) mutable {
                Completion completed;
                completed.loading_canvas = true;
                if (thread_stop.stop_requested()) cancellation_.request_stop();
                try {
                    auto loaded = load_canvas(source, token);
                    if (const auto* failure = std::get_if<nudglet::OperationError>(&loaded)) {
                        completed.error = *failure;
                        completed.safe_message = safe_error(failure->code);
                    } else {
                        completed.canvas.emplace(std::get<CanvasLoadData>(std::move(loaded)));
                    }
                } catch (...) {
                    completed.error = make_error(nudglet::OperationErrorCode::internal_error, "Canvas load failed.");
                    completed.safe_message = safe_error(completed.error->code);
                }
                if (token.stop_requested()) {
                    completed.canvas.reset();
                    if (!completed.error) completed.error = make_error(nudglet::OperationErrorCode::cancelled, "Cancelled.");
                    completed.safe_message = safe_error(completed.error->code);
                }
                std::lock_guard lock(result_mutex_);
                completion_.emplace(std::move(completed));
            });
            schedule_poll();
        } catch (...) {
            busy_ = false;
            update_controls();
            set_status("The local canvas loader could not be started.");
        }
    }

    void choose_destination(bool preview) {
        std::string error;
        auto selected = choose_path(Fl_Native_File_Chooser::BROWSE_SAVE_FILE,
            preview ? "Choose a new side-by-side comparison PNG" : "Choose a new repaired PNG",
            "PNG image\t*.png", error);
        if (!error.empty()) { set_status(error); return; }
        if (!selected) return;
        if (!has_extension(*selected, ".png") || !is_local_directory(*selected, error)) {
            set_status(error.empty() ? "Choose a destination ending in .png." : error); return;
        }
        std::error_code ec;
        const auto status = std::filesystem::symlink_status(*selected, ec);
        if ((!ec && status.type() != std::filesystem::file_type::not_found) ||
            (ec && ec != std::errc::no_such_file_or_directory)) {
            set_status("That destination already exists or cannot be checked. Choose a new filename."); return;
        }
        if (preview) { preview_path_ = *selected; preview_status_->copy_label("Comparison destination selected; path hidden."); }
        else { output_path_ = *selected; output_status_->copy_label("Repaired-image destination selected; path hidden."); }
        update_controls();
        set_status("Output destination selected. Exclusive creation will reject existing files.");
    }

    void start_reconstruction() {
        std::string error;
        if (!valid_destinations(error)) { set_status(error); return; }
        if (!loaded_source_) { set_status("Load the source drawing canvas before reconstruction."); return; }
        cleanup::AuthorizedWatermarkCleanupOptions options;
        if (!parse_settings(options, error)) { set_status(error); return; }
        if (!is_ordinary_file(*source_path_, error)) { set_status(error); return; }
        if (mask_.size() != static_cast<std::size_t>(loaded_source_->raster.width) * loaded_source_->raster.height ||
            mask_canvas_->marked_pixels() == 0U) {
            set_status("Paint a white mask over the visible area to reconstruct. Right-click erases mask pixels.");
            return;
        }
        const auto source_path = *source_path_;
        const auto source = loaded_source_;
        const auto mask = mask_;
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        busy_ = true;
        mask_canvas_->set_editable(false);
        result_.reset();
        update_controls();
        set_status("Reconstructing the manually masked pixels within the core work and image limits...");
        try {
            worker_ = std::jthread([this, source_path, source, mask, options, token](std::stop_token thread_stop) mutable {
                Completion completed;
                try {
                    if (thread_stop.stop_requested()) cancellation_.request_stop();
                    auto reconstructed = run_cleanup(source_path, source, mask, options, token);
                    if (const auto* failure = std::get_if<nudglet::OperationError>(&reconstructed)) {
                        completed.error = *failure;
                        completed.safe_message = safe_error(failure->code);
                    } else {
                        completed.result.emplace(std::get<WorkspaceResult>(std::move(reconstructed)));
                    }
                } catch (...) {
                    completed.error = make_error(nudglet::OperationErrorCode::internal_error, "Reconstruction failed.");
                    completed.safe_message = safe_error(completed.error->code);
                }
                if (token.stop_requested()) {
                    completed.result.reset();
                    if (!completed.error) completed.error = make_error(nudglet::OperationErrorCode::cancelled, "Cancelled.");
                    completed.safe_message = safe_error(completed.error->code);
                }
                std::lock_guard lock(result_mutex_);
                completion_.emplace(std::move(completed));
            });
            schedule_poll();
        } catch (...) {
            busy_ = false;
            show_mask_canvas();
            update_controls();
            set_status("The local reconstruction worker could not be started.");
        }
    }
    void start_save() {
        if (!result_) { set_status("Reconstruct and review the before/after preview first."); return; }
        std::string error;
        if (!valid_destinations(error)) { set_status(error); return; }
        if (is_windows_network_or_unknown_path(*output_path_) || is_windows_network_or_unknown_path(*preview_path_)) {
            set_status("Choose output paths on supported local drives."); return;
        }
        const auto image_path = *output_path_;
        const auto preview_path = *preview_path_;
        const auto source_path = *source_path_;
        const auto source = loaded_source_;
        const std::span<const std::uint8_t> image(result_->output_png);
        const std::span<const std::uint8_t> preview(result_->comparison_png);
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        busy_ = true; update_controls(); set_status("Creating and verifying both new PNGs. Existing files will not be replaced...");
        try {
            worker_ = std::jthread([this, image_path, preview_path, source_path, source, image, preview, token](std::stop_token thread_stop) {
                Completion completed; completed.saving = true;
                if (thread_stop.stop_requested()) cancellation_.request_stop();
                try {
                    std::string error;
                    CreatedOutput image_file;
                    CreatedOutput preview_file;
                    const auto source_matches_snapshot = [&](std::string_view changed_message) {
                        const auto snapshot = read_local_file(
                            source_path, cleanup::kAuthorizedWatermarkCleanupMaximumInputBytes, token);
                        if (const auto* failure = std::get_if<nudglet::OperationError>(&snapshot)) {
                            completed.safe_message = failure->code == nudglet::OperationErrorCode::cancelled
                                ? "Saving was cancelled before both outputs were retained."
                                : "The selected source could not be rechecked. Saving stopped; new outputs were removed when possible.";
                            return false;
                        }
                        if (std::get<std::vector<std::uint8_t>>(snapshot) != source->original_bytes) {
                            completed.safe_message.assign(changed_message);
                            return false;
                        }
                        return true;
                    };
                    if (!source_matches_snapshot("The source changed after preview. Reopen it and reconstruct a fresh result.")) {
                        // The paired outputs are not created unless the reviewed source is unchanged.
                    }
                    else if (!image_file.create(image_path, error)) completed.safe_message = error;
                    else if (token.stop_requested()) completed.safe_message = "Saving was cancelled before output data was written.";
                    else if (!preview_file.create(preview_path, error)) completed.safe_message = error;
                    else if (!image_file.write_and_verify(image, token, error)) completed.safe_message = error;
                    else if (!preview_file.write_and_verify(preview, token, error)) completed.safe_message = error;
                    else if (token.stop_requested()) completed.safe_message = "Saving was cancelled; new outputs will be removed.";
                    else {
                        if (!source_matches_snapshot("The source changed while outputs were being saved. Incomplete outputs were removed when possible.")) {
                            // Destructors discard both outputs unless both read-back and source checks succeed.
                        } else {
                            image_file.keep();
                            preview_file.keep();
                            completed.saved = true;
                            completed.safe_message = "Both new PNGs were saved and their persisted bytes were verified.";
                        }
                    }
                } catch (...) {
                    completed.safe_message = "Saving stopped after an internal error; incomplete new outputs were removed when possible.";
                }
                if (token.stop_requested() && !completed.saved)
                    completed.safe_message = "Saving was cancelled; newly created outputs were removed when possible.";
                std::lock_guard lock(result_mutex_);
                completion_.emplace(std::move(completed));
            });
            schedule_poll();
        } catch (...) {
            busy_ = false; update_controls(); set_status("The local save worker could not be started.");
        }
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(result_mutex_);
            if (completion_) {
                completed.emplace(std::move(*completion_));
                completion_.reset();
            }
        }
        if (!completed) return;
        if (worker_.joinable()) worker_.join();
        busy_ = false;
        if (completed->loading_canvas) {
            if (completed->canvas) {
                auto loaded = std::move(*completed->canvas);
                loaded_source_ = std::move(loaded.source);
                source_preview_rgb_ = std::move(loaded.preview_rgb24);
                preview_width_ = loaded.preview_width;
                preview_height_ = loaded.preview_height;
                mask_.assign(static_cast<std::size_t>(loaded_source_->raster.width) * loaded_source_->raster.height, 0U);
                mask_canvas_->reset_mask();
                result_.reset();
                show_mask_canvas();
                const std::string summary = "Ready to paint on a " + std::to_string(loaded_source_->raster.width) +
                    " × " + std::to_string(loaded_source_->raster.height) +
                    " px PNG. Brush radius is measured in source-image pixels. The decoder exposes only the first frame; APNG animation controls are omitted from repaired output. Paint white over only the visible mark; right-click erases. The source is rechecked before and after reconstruction.";
                set_summary(summary);
                set_status("Drawing canvas ready. Paint the region to reconstruct, then confirm authority and review a result.");
            } else {
                show_mask_canvas();
                set_status(completed->safe_message.empty() ? "The drawing canvas could not be loaded." : completed->safe_message);
            }
        } else if (completed->saving) {
            if (completed->saved) {
                set_status(completed->safe_message);
                if (result_) {
                    result_->output_png.clear();
                    result_->comparison_png.clear();
                }
            } else {
                set_status(completed->safe_message.empty() ? "The two outputs were not saved." : completed->safe_message);
            }
        } else if (completed->result) {
            result_.emplace(std::move(*completed->result));
            render_preview();
            const auto& report = result_->cleanup;
            const auto mask_count = static_cast<std::size_t>(std::count_if(
                report.applied_mask.begin(), report.applied_mask.end(), [](std::uint8_t value) { return value != 0U; }));
            const std::string metadata_summary = "Transferable ancillary chunks retained: " +
                std::to_string(result_->preserved_metadata_chunks) + "; recognized provenance chunks retained: " +
                std::to_string(result_->preserved_provenance_chunks) + "; pixel-dependent chunks omitted: " +
                std::to_string(result_->dropped_pixel_chunks) + "; APNG control chunks omitted: " +
                std::to_string(result_->dropped_animation_chunks) +
                ". Invisible provenance and ownership information are not removed. Preserved credentials may no longer validate after pixels change. The side-by-side preview does not copy source metadata.";
            const std::string summary = "Decoded PNG: " + std::to_string(report.width) + " × " +
                std::to_string(report.height) + " px. Method: " + cleanup::to_string(report.method) +
                ". Reconstructed pixels: " + std::to_string(report.repaired_pixel_count) +
                "; effective mask coverage: " + std::to_string(mask_count) + " px. Before/after crop: " +
                std::to_string(report.preview.source_width) + " × " + std::to_string(report.preview.source_height) +
                " px, downscaled to " + std::to_string(report.preview.width) + " × " +
                std::to_string(report.preview.height) +
                " px. Classical local synthesis creates plausible replacements; it does not recover original pixels. The mask can include non-mark content, and results may show seams, repeated texture, or color mismatch. Alpha is preserved. " +
                metadata_summary + " Review before saving.";
            set_summary(summary);
            set_status("Preview ready. Inspect the masked region before saving both new PNGs.");
        } else {
            result_.reset();
            show_mask_canvas();
            set_summary("No result retained. The source pixels and hand-painted mask remain unchanged.");
            set_status(completed->safe_message.empty() ? "Reconstruction did not complete." : completed->safe_message);
        }
        update_controls();
    }
    void render_preview() {
        if (!result_) return;
        const auto& before = result_->cleanup.preview.before_rgba8;
        const auto& after = result_->cleanup.preview.after_rgba8;
        const int source_width = static_cast<int>(result_->cleanup.preview.width);
        const int preview_height = static_cast<int>(result_->cleanup.preview.height);
        const int preview_width = source_width * 2;
        if (source_width <= 0 || preview_height <= 0 || before.size() != after.size() ||
            before.size() != static_cast<std::size_t>(source_width) * preview_height * 4U) return;
        std::vector<std::uint8_t> preview_pixels(static_cast<std::size_t>(preview_width) * preview_height * 3U);
        for (std::size_t row = 0U; row < static_cast<std::size_t>(preview_height); ++row) {
            for (std::size_t column = 0U; column < static_cast<std::size_t>(preview_width); ++column) {
                const bool after_side = column >= static_cast<std::size_t>(source_width);
                const auto local_column = after_side ? column - static_cast<std::size_t>(source_width) : column;
                const auto input = (row * static_cast<std::size_t>(source_width) + local_column) * 4U;
                const auto output = (row * static_cast<std::size_t>(preview_width) + column) * 3U;
                const auto& rgba = after_side ? after : before;
                const auto alpha = rgba[input + 3U];
                for (std::size_t channel = 0U; channel < 3U; ++channel)
                    preview_pixels[output + channel] = static_cast<std::uint8_t>(
                        (static_cast<std::uint32_t>(rgba[input + channel]) * alpha + 255U * (255U - alpha) + 127U) / 255U);
            }
        }
        mask_canvas_->set_comparison(std::move(preview_pixels), static_cast<std::uint32_t>(preview_width),
                                     static_cast<std::uint32_t>(preview_height));
    }

    void clear_mask() {
        if (busy_ || !loaded_source_) return;
        std::fill(mask_.begin(), mask_.end(), 0U);
        mask_canvas_->reset_mask();
        result_.reset();
        show_mask_canvas();
        set_summary("The mask has been cleared. Paint white over only the visible mark; right-click erases. Source pixels remain unchanged.");
        set_status("Manual mask cleared.");
        update_controls();
    }

    void edit_mask() {
        if (busy_ || !loaded_source_ || !result_) return;
        result_.reset();
        show_mask_canvas();
        set_summary("Edit the painted mask on the source view. White selects pixels and right-click erases them. Reconstruct again to produce a fresh before/after preview.");
        set_status("Mask editing resumed.");
        update_controls();
    }

    void clear_all() {
        if (busy_) return;
        source_path_.reset(); output_path_.reset(); preview_path_.reset(); result_.reset(); loaded_source_.reset();
        source_preview_rgb_.clear(); mask_.clear(); preview_width_ = preview_height_ = 0U;
        authorization_->value(0);
        source_status_->copy_label("No source selected; full path stays hidden.");
        output_status_->copy_label("No output selected.");
        preview_status_->copy_label("No comparison selected.");
        clear_canvas();
        set_summary("Paint white to select pixels and erase with the right mouse button. Classical reconstruction synthesizes replacements and cannot recover original pixels. Invisible provenance and ownership information are not removed. The repaired PNG retains transferable ancillary metadata and provenance chunks; credentials may no longer validate after pixel edits. APNG is processed as its first decoded frame; animation controls are dropped. POSIX mount type cannot be reliably classified by this workspace.");
        set_status("Selections and in-memory preview cleared.");
        update_controls();
    }

    void update_controls() {
        if (busy_) {
            for (Fl_Widget* widget : std::initializer_list<Fl_Widget*>{source_button_, load_canvas_button_, output_button_, preview_button_,
                                      reconstruct_button_, clear_button_, clear_mask_button_, edit_mask_button_, method_, dilation_, patch_, search_, iterations_, brush_radius_, authorization_})
                widget->deactivate();
            save_button_->deactivate(); cancel_button_->activate();
            mask_canvas_->set_editable(false);
            return;
        }
        for (Fl_Widget* widget : std::initializer_list<Fl_Widget*>{source_button_, load_canvas_button_, output_button_, preview_button_,
                                  reconstruct_button_, clear_button_, clear_mask_button_, edit_mask_button_, method_, dilation_, patch_, search_, iterations_, brush_radius_, authorization_})
            widget->activate();
        cancel_button_->deactivate();
        if (source_path_) load_canvas_button_->activate(); else load_canvas_button_->deactivate();
        if (loaded_source_ && mask_canvas_->marked_pixels() != 0U) clear_mask_button_->activate();
        else clear_mask_button_->deactivate();
        if (loaded_source_ && result_) edit_mask_button_->activate(); else edit_mask_button_->deactivate();
        std::string error;
        const bool ready = loaded_source_ && valid_destinations(error) && authorization_->value() != 0 && mask_canvas_->marked_pixels() != 0U;
        if (ready) reconstruct_button_->activate(); else reconstruct_button_->deactivate();
        if (result_ && !result_->output_png.empty() && !result_->comparison_png.empty()) save_button_->activate();
        else save_button_->deactivate();
        if (loaded_source_ && !result_) {
            mask_canvas_->set_brush_radius(current_brush_radius());
            mask_canvas_->set_editable(true);
        } else mask_canvas_->set_editable(false);
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* source_button_{};
    Fl_Button* load_canvas_button_{};
    Fl_Button* output_button_{};
    Fl_Button* preview_button_{};
    Fl_Button* reconstruct_button_{};
    Fl_Button* save_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* clear_mask_button_{};
    Fl_Button* edit_mask_button_{};
    Fl_Choice* method_{};
    Fl_Input* dilation_{};
    Fl_Input* patch_{};
    Fl_Input* search_{};
    Fl_Input* iterations_{};
    Fl_Input* brush_radius_{};
    Fl_Check_Button* authorization_{};
    Fl_Box* source_status_{};
    Fl_Box* output_status_{};
    Fl_Box* preview_status_{};
    Fl_Box* status_{};
    MaskCanvas* mask_canvas_{};
    Fl_Multiline_Output* summary_{};
    std::array<ActionContext, 10U> contexts_{};
    std::optional<std::filesystem::path> source_path_;
    std::optional<std::filesystem::path> output_path_;
    std::optional<std::filesystem::path> preview_path_;
    std::optional<WorkspaceResult> result_;
    std::shared_ptr<LoadedSource> loaded_source_;
    std::vector<std::uint8_t> source_preview_rgb_;
    std::vector<std::uint8_t> mask_;
    std::uint32_t preview_width_{};
    std::uint32_t preview_height_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex result_mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
    bool poll_scheduled_{};
};

AuthorizedWatermarkCleanupWorkspace::AuthorizedWatermarkCleanupWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}
AuthorizedWatermarkCleanupWorkspace::~AuthorizedWatermarkCleanupWorkspace() = default;

} // namespace nudglet::desktop
