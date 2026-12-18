// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "authorized_watermark_cleanup_command.h"

#include "nudglet/diagnostics/authorized_watermark_cleanup.h"
#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/ffmpeg_image_encoder.h"
#include "nudglet/platform/private_temporary_workspace.h"
#include "nudglet/platform/user_directories.h"
#include "nudglet/utility/utf8.h"

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nlohmann::json;
using nudglet::diagnostics::AuthorizedWatermarkCleanupMethod;
using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;

constexpr std::size_t kMaximumMaskFileBytes = 64U << 20U;
constexpr std::size_t kMaximumPngFileBytes = 64U << 20U;
constexpr std::array<std::uint8_t, 8U> kPngSignature{137U, 80U, 78U, 71U, 13U, 10U, 26U, 10U};

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    std::u8string native;
    native.reserve(value.size());
    for (const auto character : value)
        native.push_back(static_cast<char8_t>(static_cast<unsigned char>(character)));
    return std::filesystem::path(native);
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    return nudglet::utility::to_utf8(path.u8string());
}

[[nodiscard]] std::optional<std::string> normalized_absolute_path_key(const std::filesystem::path& path) {
    std::error_code error;
    auto absolute = std::filesystem::absolute(path, error);
    if (error) return std::nullopt;
    absolute = absolute.lexically_normal();
    auto key = path_to_utf8(absolute);
#if defined(_WIN32)
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char value) {
        return static_cast<char>(std::tolower(value));
    });
#endif
    return key;
}

[[nodiscard]] OperationError fail(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationResult<std::string> read_bounded_file(const std::filesystem::path& path,
                                                             std::size_t maximum_bytes) {
    if (path.empty()) return fail(OperationErrorCode::invalid_input, "A selected input path is empty.");
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status))
        return fail(OperationErrorCode::invalid_input, "A selected input must be an ordinary non-symlink file.");
    const auto size = std::filesystem::file_size(path, error);
    if (error) return fail(OperationErrorCode::io_error, "A selected input size could not be read.");
    if (size == 0U || size > maximum_bytes)
        return fail(OperationErrorCode::invalid_input, "A selected input is empty or exceeds its byte limit.");
    std::ifstream input(path, std::ios::binary);
    if (!input) return fail(OperationErrorCode::io_error, "A selected input could not be opened.");
    std::string bytes(static_cast<std::size_t>(size), '\0');
    input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!input || input.peek() != std::char_traits<char>::eof())
        return fail(OperationErrorCode::io_error, "A selected input changed while it was read.");
    return bytes;
}

[[nodiscard]] bool path_matches_any(const std::filesystem::path& target,
                                    std::span<const std::filesystem::path> protected_paths,
                                    std::error_code& error) {
    for (const auto& source : protected_paths) {
        error.clear();
        if (std::filesystem::equivalent(source, target, error)) return true;
        if (error != std::errc::no_such_file_or_directory && error) return true;
    }
    error.clear();
    return false;
}

[[nodiscard]] OperationResult<std::size_t> write_exclusive_output(
    const std::filesystem::path& output_path, std::string_view bytes) {
#if defined(_WIN32)
    HANDLE output = CreateFileW(output_path.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH |
                                    FILE_FLAG_OPEN_REPARSE_POINT,
                                nullptr);
    if (output == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        return fail(error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS
                        ? OperationErrorCode::invalid_input
                        : error == ERROR_ACCESS_DENIED ? OperationErrorCode::permission_denied
                                                       : OperationErrorCode::io_error,
                    "The output could not be created without replacing an existing file.");
    }
    bool succeeded = true;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD written = 0U;
        if (WriteFile(output, bytes.data() + offset, request, &written, nullptr) == 0 || written != request) {
            succeeded = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (succeeded && FlushFileBuffers(output) == 0) succeeded = false;
    if (CloseHandle(output) == 0) succeeded = false;
    if (!succeeded) {
        (void)DeleteFileW(output_path.c_str());
        return fail(OperationErrorCode::io_error, "The complete output could not be published safely.");
    }
#else
    int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int output = ::open(output_path.c_str(), flags, S_IRUSR | S_IWUSR);
    if (output < 0) {
        const auto error = errno;
        return fail(error == EEXIST ? OperationErrorCode::invalid_input
                                    : error == EACCES || error == EPERM ? OperationErrorCode::permission_denied
                                                                        : OperationErrorCode::io_error,
                    "The output could not be created without replacing an existing file.");
    }
    bool succeeded = true;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto written = ::write(output, bytes.data() + offset, bytes.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            succeeded = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (succeeded && ::fsync(output) != 0) succeeded = false;
    if (::close(output) != 0) succeeded = false;
    if (!succeeded) {
        (void)::unlink(output_path.c_str());
        return fail(OperationErrorCode::io_error, "The complete output could not be published safely.");
    }
#endif
    return bytes.size();
}

[[nodiscard]] OperationResult<std::size_t> write_new_file(
    std::span<const std::filesystem::path> protected_paths,
    const std::filesystem::path& output_path, std::string_view bytes) {
    std::error_code error;
    if (path_matches_any(output_path, protected_paths, error))
        return fail(error ? OperationErrorCode::io_error : OperationErrorCode::invalid_input,
                    "The output must not replace a selected input file.");
    const auto target_status = std::filesystem::symlink_status(output_path, error);
    if (error && error != std::errc::no_such_file_or_directory)
        return fail(OperationErrorCode::io_error, "The output path could not be inspected safely.");
    if (!error && target_status.type() != std::filesystem::file_type::not_found)
        return fail(OperationErrorCode::invalid_input, "The output already exists; choose a new path.");
    auto parent = output_path.parent_path();
    if (parent.empty()) parent = ".";
    error.clear();
    if (!std::filesystem::is_directory(std::filesystem::status(parent, error)) || error)
        return fail(OperationErrorCode::invalid_input, "The output directory must already exist.");
    if (output_path.filename().empty())
        return fail(OperationErrorCode::invalid_input, "The output path must name a file.");

    auto cache_root = nudglet::platform::ensure_user_application_directory(
        nudglet::platform::ApplicationDirectoryKind::cache);
    if (const auto* root_error = std::get_if<OperationError>(&cache_root))
        return fail(root_error->code, "A secure per-user cache directory is unavailable for private output staging.");
    auto workspace_result = nudglet::platform::PrivateTemporaryWorkspace::create(
        std::get<std::filesystem::path>(std::move(cache_root)));
    if (const auto* workspace_error = std::get_if<OperationError>(&workspace_result))
        return fail(workspace_error->code, "A private output staging workspace could not be created.");
    auto workspace = std::get<nudglet::platform::PrivateTemporaryWorkspace>(std::move(workspace_result));
    auto temporary_path_result = workspace.allocate_file_path(nudglet::platform::TemporaryArtifactKind::png);
    if (const auto* path_error = std::get_if<OperationError>(&temporary_path_result))
        return fail(path_error->code, "A private output staging file could not be reserved.");
    const auto temp_path = std::get<std::filesystem::path>(std::move(temporary_path_result));
    {
        std::ofstream output(temp_path, std::ios::binary | std::ios::out | std::ios::trunc);
        if (!output) {
            return fail(OperationErrorCode::io_error, "The temporary output could not be opened.");
        }
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        output.flush();
        if (!output) {
            output.close();
            return fail(OperationErrorCode::io_error, "The complete output could not be written.");
        }
    }
    error.clear();
    std::filesystem::create_hard_link(temp_path, output_path, error);
    if (error == std::errc::cross_device_link) {
        auto published = write_exclusive_output(output_path, bytes);
        if (const auto* publish_error = std::get_if<OperationError>(&published)) return *publish_error;
    } else if (error) {
        return fail(error == std::errc::file_exists ? OperationErrorCode::invalid_input
                                                    : OperationErrorCode::io_error,
                    "The output could not be published without replacing an existing file.");
    }
    const auto cleanup_result = workspace.cleanup();
    if (const auto* cleanup_error = std::get_if<OperationError>(&cleanup_result))
        return fail(cleanup_error->code, "The output was published, but private staging data could not be removed.");
    return bytes.size();
}

[[nodiscard]] std::uint32_t read_u32_be(std::string_view bytes, std::size_t offset) noexcept {
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset])) << 24U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 1U])) << 16U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 2U])) << 8U) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 3U]));
}

[[nodiscard]] std::uint32_t crc32_png(std::string_view bytes) noexcept {
    std::uint32_t crc = 0xffffffffU;
    for (const unsigned char byte : bytes) {
        crc ^= byte;
        for (std::size_t bit = 0U; bit < 8U; ++bit)
            crc = (crc >> 1U) ^ ((crc & 1U) != 0U ? 0xedb88320U : 0U);
    }
    return crc ^ 0xffffffffU;
}

struct PngChunks {
    std::string before_idat;
    std::string after_idat;
    std::vector<std::string> dropped_pixel_chunks;
    std::size_t preserved_metadata_chunks{};
    std::size_t preserved_provenance_chunks{};
    std::size_t animation_chunks_dropped{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint8_t bit_depth{};
    std::uint8_t color_type{};
};

[[nodiscard]] OperationResult<PngChunks> read_png_metadata_chunks(std::string_view input) {
    if (input.size() < kPngSignature.size() ||
        !std::equal(kPngSignature.begin(), kPngSignature.end(),
                    reinterpret_cast<const std::uint8_t*>(input.data())))
        return fail(OperationErrorCode::unsupported, "Visible cleanup currently accepts PNG inputs only.");
    PngChunks result;
    std::size_t offset = kPngSignature.size();
    bool saw_ihdr = false;
    bool saw_idat = false;
    bool ended_idat = false;
    bool saw_iend = false;
    while (offset < input.size()) {
        if (input.size() - offset < 12U)
            return fail(OperationErrorCode::invalid_input, "The PNG contains a truncated chunk header.");
        const auto length = static_cast<std::size_t>(read_u32_be(input, offset));
        if (length > input.size() - offset - 12U)
            return fail(OperationErrorCode::invalid_input, "The PNG contains a truncated chunk body.");
        const auto type_and_data = input.substr(offset + 4U, 4U + length);
        const auto stored_crc = read_u32_be(input, offset + 8U + length);
        if (crc32_png(type_and_data) != stored_crc)
            return fail(OperationErrorCode::invalid_input, "The PNG contains an invalid chunk checksum.");
        const auto type = input.substr(offset + 4U, 4U);
        const auto chunk_size = 12U + length;
        if (!saw_ihdr) {
            if (type != "IHDR" || length != 13U)
                return fail(OperationErrorCode::invalid_input, "The PNG does not begin with a valid image header.");
            result.width = read_u32_be(input, offset + 8U);
            result.height = read_u32_be(input, offset + 12U);
            result.bit_depth = static_cast<std::uint8_t>(input[offset + 16U]);
            result.color_type = static_cast<std::uint8_t>(input[offset + 17U]);
            const auto compression_method = static_cast<std::uint8_t>(input[offset + 18U]);
            const auto filter_method = static_cast<std::uint8_t>(input[offset + 19U]);
            const auto interlace_method = static_cast<std::uint8_t>(input[offset + 20U]);
            const bool valid_color_type = result.color_type == 0U || result.color_type == 2U ||
                                          result.color_type == 3U || result.color_type == 4U ||
                                          result.color_type == 6U;
            if (result.width == 0U || result.height == 0U ||
                result.width > nudglet::diagnostics::kAuthorizedWatermarkCleanupMaximumDimension ||
                result.height > nudglet::diagnostics::kAuthorizedWatermarkCleanupMaximumDimension ||
                result.width > nudglet::diagnostics::kAuthorizedWatermarkCleanupMaximumPixels / result.height ||
                result.bit_depth != 8U || !valid_color_type || compression_method != 0U ||
                filter_method != 0U || interlace_method > 1U) {
                return fail(OperationErrorCode::unsupported,
                            "Cleanup accepts bounded 8-bit PNGs with a supported color type; 16-bit and unusual PNG encodings are not supported.");
            }
            saw_ihdr = true;
        } else if (type == "IHDR") {
            return fail(OperationErrorCode::invalid_input, "The PNG contains more than one image header.");
        } else if (type == "IDAT") {
            if (ended_idat)
                return fail(OperationErrorCode::invalid_input, "The PNG image-data chunks are not consecutive.");
            saw_idat = true;
        } else if (type == "IEND") {
            if (length != 0U || !saw_idat || offset + chunk_size != input.size())
                return fail(OperationErrorCode::invalid_input, "The PNG end marker or image data is incomplete.");
            saw_iend = true;
            break;
        } else if (type == "acTL" || type == "fcTL" || type == "fdAT") {
            // The decoder exposes a single frame; carrying animation controls would create an invalid file.
            ++result.animation_chunks_dropped;
        } else if (type == "PLTE" || type == "tRNS" || type == "bKGD" || type == "hIST" || type == "sBIT") {
            result.dropped_pixel_chunks.emplace_back(type);
        } else if ((static_cast<unsigned char>(type[0]) & 0x20U) != 0U) {
            (saw_idat ? result.after_idat : result.before_idat).append(input.substr(offset, chunk_size));
            ++result.preserved_metadata_chunks;
            if (type == "caBX") ++result.preserved_provenance_chunks;
        } else {
            return fail(OperationErrorCode::unsupported,
                        "The PNG contains an unknown critical chunk that cannot be preserved safely.");
        }
        if (saw_idat && type != "IDAT") ended_idat = true;
        offset += chunk_size;
    }
    if (!saw_ihdr || !saw_idat || !saw_iend)
        return fail(OperationErrorCode::invalid_input, "The PNG is missing a required image chunk.");
    return result;
}

[[nodiscard]] OperationResult<std::string> preserve_png_metadata(
    std::string_view encoded_png, const PngChunks& source_chunks, std::size_t maximum_bytes) {
    if (encoded_png.size() < kPngSignature.size() + 25U ||
        !std::equal(kPngSignature.begin(), kPngSignature.end(),
                    reinterpret_cast<const std::uint8_t*>(encoded_png.data())))
        return fail(OperationErrorCode::internal_error, "The image encoder did not return a complete PNG.");
    const auto header_length = static_cast<std::size_t>(read_u32_be(encoded_png, 8U));
    if (encoded_png.substr(12U, 4U) != "IHDR" || header_length != 13U ||
        header_length > encoded_png.size() - 20U)
        return fail(OperationErrorCode::internal_error, "The encoded PNG image header is invalid.");
    const auto header_end = 8U + 12U + header_length;
    const auto trailing_size = source_chunks.before_idat.size() + source_chunks.after_idat.size();
    if (trailing_size > maximum_bytes || encoded_png.size() > maximum_bytes - trailing_size)
        return fail(OperationErrorCode::io_error, "The metadata-preserving PNG exceeds the output byte limit.");
    std::size_t idat_chunk_start = std::string_view::npos;
    std::size_t iend_chunk_start = std::string_view::npos;
    for (std::size_t offset = 8U; offset + 12U <= encoded_png.size();) {
        const auto length = static_cast<std::size_t>(read_u32_be(encoded_png, offset));
        if (length > encoded_png.size() - offset - 12U) break;
        const auto type = encoded_png.substr(offset + 4U, 4U);
        if (type == "IDAT" && idat_chunk_start == std::string_view::npos) idat_chunk_start = offset;
        if (type == "IEND") {
            if (length == 0U && offset + 12U == encoded_png.size()) iend_chunk_start = offset;
            break;
        }
        offset += 12U + length;
    }
    if (idat_chunk_start == std::string_view::npos || iend_chunk_start == std::string_view::npos ||
        idat_chunk_start < header_end || iend_chunk_start < idat_chunk_start)
        return fail(OperationErrorCode::internal_error, "The encoded PNG is missing image data or its end marker.");
    std::string output;
    output.reserve(encoded_png.size() + trailing_size);
    output.append(encoded_png.substr(0U, header_end));
    output.append(source_chunks.before_idat);
    output.append(encoded_png.substr(header_end, idat_chunk_start - header_end));
    output.append(encoded_png.substr(idat_chunk_start, iend_chunk_start - idat_chunk_start));
    output.append(source_chunks.after_idat);
    output.append(encoded_png.substr(iend_chunk_start));
    return output;
}

class PgmCursor {
  public:
    explicit PgmCursor(std::string_view input) : input_(input) {}

    [[nodiscard]] std::optional<std::string_view> token() {
        skip_space_and_comments();
        if (position_ >= input_.size()) return std::nullopt;
        const auto start = position_;
        while (position_ < input_.size() && !is_space(input_[position_]) && input_[position_] != '#') ++position_;
        if (start == position_) return std::nullopt;
        return input_.substr(start, position_ - start);
    }

    [[nodiscard]] std::optional<std::string_view> raw_payload(std::size_t expected_bytes) {
        if (position_ >= input_.size() || !is_space(input_[position_])) return std::nullopt;
        if (input_[position_] == '\r' && position_ + 1U < input_.size() && input_[position_ + 1U] == '\n')
            position_ += 2U;
        else
            ++position_;
        if (expected_bytes != input_.size() - position_) return std::nullopt;
        return input_.substr(position_);
    }

    [[nodiscard]] bool no_extra_tokens() { return !token().has_value(); }

  private:
    [[nodiscard]] static bool is_space(char value) noexcept {
        return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\f' || value == '\v';
    }

    void skip_space_and_comments() {
        for (;;) {
            while (position_ < input_.size() && is_space(input_[position_])) ++position_;
            if (position_ >= input_.size() || input_[position_] != '#') return;
            while (position_ < input_.size() && input_[position_] != '\n' && input_[position_] != '\r') ++position_;
        }
    }

    std::string_view input_;
    std::size_t position_{};
};

[[nodiscard]] std::optional<std::uint32_t> parse_u32(std::string_view value) {
    std::uint32_t result{};
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    if (value.empty() || parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) return std::nullopt;
    return result;
}

[[nodiscard]] OperationResult<std::vector<std::uint8_t>> read_pgm_mask(
    std::string_view bytes, std::uint32_t expected_width, std::uint32_t expected_height) {
    PgmCursor cursor(bytes);
    const auto magic = cursor.token();
    const auto width_token = cursor.token();
    const auto height_token = cursor.token();
    const auto maximum_token = cursor.token();
    if (!magic || (*magic != "P2" && *magic != "P5") || !width_token || !height_token || !maximum_token)
        return fail(OperationErrorCode::invalid_input, "The manual mask must be a grayscale PGM image (P2 or P5).");
    const auto width = parse_u32(*width_token);
    const auto height = parse_u32(*height_token);
    const auto maximum = parse_u32(*maximum_token);
    if (!width || !height || !maximum || *width == 0U || *height == 0U ||
        *width != expected_width || *height != expected_height ||
        *maximum == 0U || *maximum > 255U ||
        static_cast<std::size_t>(*width) > nudglet::diagnostics::kAuthorizedWatermarkCleanupMaximumPixels / *height)
        return fail(OperationErrorCode::invalid_input, "The grayscale mask dimensions or sample range are invalid.");
    const auto pixel_count = static_cast<std::size_t>(*width) * *height;
    std::vector<std::uint8_t> mask(pixel_count);
    if (*magic == "P5") {
        const auto raw = cursor.raw_payload(pixel_count);
        if (!raw) return fail(OperationErrorCode::invalid_input, "The binary PGM mask has an invalid payload length.");
        for (std::size_t index = 0U; index < pixel_count; ++index) {
            const auto sample = static_cast<unsigned char>((*raw)[index]);
            if (sample > *maximum)
                return fail(OperationErrorCode::invalid_input, "The binary PGM mask contains an out-of-range sample.");
            mask[index] = static_cast<std::uint8_t>((static_cast<std::uint32_t>(sample) * 255U + *maximum / 2U) /
                                                    *maximum);
        }
    } else {
        for (std::size_t index = 0U; index < pixel_count; ++index) {
            const auto token = cursor.token();
            const auto sample = token ? parse_u32(*token) : std::nullopt;
            if (!sample || *sample > *maximum)
                return fail(OperationErrorCode::invalid_input, "The ASCII PGM mask contains an invalid sample.");
            mask[index] = static_cast<std::uint8_t>((static_cast<std::uint64_t>(*sample) * 255U + *maximum / 2U) /
                                                    *maximum);
        }
        if (!cursor.no_extra_tokens())
            return fail(OperationErrorCode::invalid_input, "The ASCII PGM mask contains more samples than expected.");
    }
    return mask;
}

[[nodiscard]] std::vector<std::uint8_t> make_preview_rgba(
    const nudglet::diagnostics::AuthorizedWatermarkCleanupPreview& preview) {
    const auto width = static_cast<std::size_t>(preview.width) * 2U;
    const auto height = static_cast<std::size_t>(preview.height);
    std::vector<std::uint8_t> pixels(width * height * 4U);
    for (std::size_t row = 0U; row < height; ++row) {
        const auto source_offset = row * static_cast<std::size_t>(preview.width) * 4U;
        const auto output_offset = row * width * 4U;
        std::copy_n(preview.before_rgba8.data() + source_offset, static_cast<std::size_t>(preview.width) * 4U,
                    pixels.data() + output_offset);
        std::copy_n(preview.after_rgba8.data() + source_offset, static_cast<std::size_t>(preview.width) * 4U,
                    pixels.data() + output_offset + static_cast<std::size_t>(preview.width) * 4U);
    }
    return pixels;
}

[[nodiscard]] std::string_view as_bytes(std::span<const std::uint8_t> bytes) {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

} // namespace

struct AuthorizedWatermarkCliState {
    std::string input_path_text;
    std::string mask_path_text;
    std::string output_path_text;
    std::string preview_path_text;
    std::string method_name{"texture_exemplar"};
    std::uint32_t dilation_radius{1U};
    std::uint32_t patch_radius{2U};
    std::uint32_t search_radius{6U};
    std::uint32_t iterations{80U};
    bool confirm_authorized_edit{};
};

void register_authorized_watermark_cleanup_command(CLI::App* image_command, int& operation_exit_code) {
    using namespace nudglet::diagnostics;
    auto* command = image_command->add_subcommand(
        "watermark-cleanup", "Review and reconstruct a manually masked visible mark in an authorized PNG.");
    // CLI11 stores references to these targets, so the state must outlive this registration function.
    auto state = std::make_shared<AuthorizedWatermarkCliState>();
    command->add_option("input", state->input_path_text,
                        "Explicitly selected PNG image whose visible pixels may be edited.")
        ->required();
    command->add_option("--mask", state->mask_path_text,
                        "User-drawn grayscale PGM mask (P2 or P5), matching the image dimensions.")
        ->required();
    command->add_option("--output", state->output_path_text,
                        "New metadata-preserving PNG output path; existing files are never replaced.")
        ->required();
    command->add_option("--preview", state->preview_path_text,
                        "New side-by-side before/after PNG preview path.")
        ->required();
    command->add_option("--method", state->method_name, "frontier_inpaint, texture_exemplar, or harmonic_diffusion.")
        ->check(CLI::IsMember({"frontier_inpaint", "texture_exemplar", "harmonic_diffusion"}));
    command->add_option("--dilation-radius", state->dilation_radius, "Maximum mask expansion in pixels.")
        ->check(CLI::Range(0U, kAuthorizedWatermarkCleanupMaximumDilationRadius));
    command->add_option("--patch-radius", state->patch_radius, "Texture reconstruction patch radius in pixels.")
        ->check(CLI::Range(1U, kAuthorizedWatermarkCleanupMaximumPatchRadius));
    command->add_option("--search-radius", state->search_radius, "Texture exemplar search radius in pixels.")
        ->check(CLI::Range(1U, kAuthorizedWatermarkCleanupMaximumSearchRadius));
    command->add_option("--iterations", state->iterations, "Bounded harmonic diffusion iteration count.")
        ->check(CLI::Range(1U, kAuthorizedWatermarkCleanupMaximumIterations));
    command->add_flag("--confirm-authorized-edit", state->confirm_authorized_edit,
        "Confirm that you own this image or have permission to modify it.")->required();
    command->callback([state, &operation_exit_code]() {
        auto& input_path_text = state->input_path_text;
        auto& mask_path_text = state->mask_path_text;
        auto& output_path_text = state->output_path_text;
        auto& preview_path_text = state->preview_path_text;
        auto& method_name = state->method_name;
        auto& dilation_radius = state->dilation_radius;
        auto& patch_radius = state->patch_radius;
        auto& search_radius = state->search_radius;
        auto& iterations = state->iterations;
        auto& confirm_authorized_edit = state->confirm_authorized_edit;
        if (output_path_text == preview_path_text) {
            std::cerr << "The repaired image and comparison preview need separate output paths.\n";
            operation_exit_code = 2;
            return;
        }
        const auto input_path = path_from_utf8(input_path_text);
        const auto mask_path = path_from_utf8(mask_path_text);
        const auto output_path = path_from_utf8(output_path_text);
        const auto preview_path = path_from_utf8(preview_path_text);
        const auto output_key = normalized_absolute_path_key(output_path);
        const auto preview_key = normalized_absolute_path_key(preview_path);
        if (!output_key || !preview_key || *output_key == *preview_key) {
            std::cerr << "The repaired image and comparison preview need distinct, resolvable output paths.\n";
            operation_exit_code = 2;
            return;
        }
        const auto source_result = read_bounded_file(input_path, kRasterImageDecoderMaximumInputBytes);
        if (const auto* error = std::get_if<OperationError>(&source_result)) {
            std::cerr << error->message << '\n';
            operation_exit_code = 2;
            return;
        }
        const auto& source_bytes = std::get<std::string>(source_result);
        const auto parsed_metadata = read_png_metadata_chunks(source_bytes);
        if (const auto* error = std::get_if<OperationError>(&parsed_metadata)) {
            std::cerr << error->message << '\n';
            operation_exit_code = 2;
            return;
        }
        const auto mask_result = read_bounded_file(mask_path, kMaximumMaskFileBytes);
        if (const auto* error = std::get_if<OperationError>(&mask_result)) {
            std::cerr << error->message << '\n';
            operation_exit_code = 2;
            return;
        }
        RasterImageDecodeOptions decode_options;
        decode_options.preserve_alpha = true;
        const auto decoded = decode_raster_image_file(input_path, decode_options);
        if (const auto* error = std::get_if<OperationError>(&decoded)) {
            std::cerr << error->message << '\n';
            operation_exit_code = 2;
            return;
        }
        const auto& raster = std::get<DecodedRasterImage>(decoded);
        const auto& source_png = std::get<PngChunks>(parsed_metadata);
        if (source_png.width != raster.width || source_png.height != raster.height) {
            std::cerr << "The PNG header dimensions do not match the decoded image frame.\n";
            operation_exit_code = 2;
            return;
        }
        const auto source_after_decode = read_bounded_file(input_path, kRasterImageDecoderMaximumInputBytes);
        if (!std::holds_alternative<std::string>(source_after_decode) ||
            std::get<std::string>(source_after_decode) != source_bytes) {
            std::cerr << "The source PNG changed while it was being decoded.\n";
            operation_exit_code = 2;
            return;
        }
        const auto mask = read_pgm_mask(std::get<std::string>(mask_result), raster.width, raster.height);
        if (const auto* error = std::get_if<OperationError>(&mask)) {
            std::cerr << error->message << '\n';
            operation_exit_code = 2;
            return;
        }
        const auto alpha = raster.alpha8.empty()
            ? std::vector<std::uint8_t>(static_cast<std::size_t>(raster.width) * raster.height, 255U)
            : raster.alpha8;
        const AuthorizedWatermarkRasterView source{raster.width, raster.height, raster.row_stride,
                                                    raster.rgb24, alpha};
        AuthorizedWatermarkCleanupOptions options;
        options.user_confirms_ownership_or_edit_permission = confirm_authorized_edit;
        options.mask_dilation_radius = dilation_radius;
        options.texture_patch_radius = patch_radius;
        options.texture_search_radius = search_radius;
        options.harmonic_iterations = iterations;
        if (method_name == "frontier_inpaint") options.method = AuthorizedWatermarkCleanupMethod::frontier_inpaint;
        else if (method_name == "harmonic_diffusion") options.method = AuthorizedWatermarkCleanupMethod::harmonic_diffusion;
        const auto cleanup = cleanup_authorized_visible_watermark(source, std::get<std::vector<std::uint8_t>>(mask), options);
        if (const auto* error = std::get_if<OperationError>(&cleanup)) {
            std::cerr << error->message << '\n';
            operation_exit_code = error->code == OperationErrorCode::invalid_input ? 2 : 1;
            return;
        }
        const auto& result = std::get<AuthorizedWatermarkCleanupResult>(cleanup);
        const auto pixel_count = static_cast<std::size_t>(result.width) * result.height;
        std::vector<std::uint8_t> rgba(pixel_count * 4U);
        for (std::size_t pixel = 0U; pixel < pixel_count; ++pixel) {
            rgba[pixel * 4U] = result.rgb24[pixel * 3U];
            rgba[pixel * 4U + 1U] = result.rgb24[pixel * 3U + 1U];
            rgba[pixel * 4U + 2U] = result.rgb24[pixel * 3U + 2U];
            rgba[pixel * 4U + 3U] = result.alpha8.empty() ? 255U : result.alpha8[pixel];
        }
        const auto encoded_image = encode_raster_png(
            RgbaRasterView{result.width, result.height, static_cast<std::size_t>(result.width) * 4U, rgba});
        if (const auto* error = std::get_if<OperationError>(&encoded_image)) {
            std::cerr << error->message << '\n';
            operation_exit_code = 1;
            return;
        }
        const auto preserved = preserve_png_metadata(
            as_bytes(std::get<std::vector<std::uint8_t>>(encoded_image)),
            std::get<PngChunks>(parsed_metadata), kMaximumPngFileBytes);
        if (const auto* error = std::get_if<OperationError>(&preserved)) {
            std::cerr << error->message << '\n';
            operation_exit_code = 1;
            return;
        }

        const auto& preview = result.preview;
        auto preview_rgba = make_preview_rgba(preview);
        const auto preview_width = preview.width * 2U;
        const auto encoded_preview = encode_raster_png(
            RgbaRasterView{preview_width, preview.height, static_cast<std::size_t>(preview_width) * 4U,
                           preview_rgba});
        if (const auto* error = std::get_if<OperationError>(&encoded_preview)) {
            std::cerr << error->message << '\n';
            operation_exit_code = 1;
            return;
        }

        const std::array<std::filesystem::path, 2U> protected_paths{input_path, mask_path};
        const auto written_image = write_new_file(protected_paths, output_path, std::get<std::string>(preserved));
        if (const auto* error = std::get_if<OperationError>(&written_image)) {
            std::cerr << error->message << '\n';
            operation_exit_code = 1;
            return;
        }
        const std::array<std::filesystem::path, 3U> preview_protected_paths{input_path, mask_path, output_path};
        const auto written_preview = write_new_file(
            preview_protected_paths, preview_path, as_bytes(std::get<std::vector<std::uint8_t>>(encoded_preview)));
        if (const auto* error = std::get_if<OperationError>(&written_preview)) {
            std::cerr << "The repaired PNG was written to " << path_to_utf8(output_path)
                      << ", but the comparison preview failed: " << error->message << '\n';
            operation_exit_code = 1;
            return;
        }
        const auto saved_image = read_bounded_file(output_path, kMaximumPngFileBytes);
        const auto saved_preview = read_bounded_file(preview_path, kMaximumPngFileBytes);
        if (!std::holds_alternative<std::string>(saved_image) || !std::holds_alternative<std::string>(saved_preview) ||
            std::get<std::string>(saved_image) != std::get<std::string>(preserved) ||
            std::get<std::string>(saved_preview) != as_bytes(std::get<std::vector<std::uint8_t>>(encoded_preview))) {
            std::cerr << "A saved cleanup artifact did not match the generated bytes.\n";
            operation_exit_code = 1;
            return;
        }
        const auto& png_chunks = std::get<PngChunks>(parsed_metadata);
        json dropped_chunks = json::array();
        for (const auto& type : png_chunks.dropped_pixel_chunks) dropped_chunks.push_back(type);
        std::cout << json{{"schema_version", 1}, {"operation", "authorized_visible_watermark_cleanup"},
            {"method", to_string(result.method)}, {"input", path_to_utf8(input_path)},
            {"output", path_to_utf8(output_path)}, {"preview", path_to_utf8(preview_path)},
            {"width", result.width}, {"height", result.height},
            {"repaired_pixel_count", result.repaired_pixel_count},
            {"effective_mask_pixel_count", std::count_if(result.applied_mask.begin(), result.applied_mask.end(),
                                                           [](std::uint8_t value) { return value != 0U; })},
            {"preview_crop", {{"left", preview.source_left}, {"top", preview.source_top},
                              {"width", preview.source_width}, {"height", preview.source_height}}},
            {"metadata_chunks_preserved", png_chunks.preserved_metadata_chunks},
            {"c2pa_cabx_chunks_preserved", png_chunks.preserved_provenance_chunks},
            {"embedded_credentials_may_not_validate_after_pixels_change", png_chunks.preserved_provenance_chunks != 0U},
            {"retained_metadata_may_include_location_or_device_information", png_chunks.preserved_metadata_chunks != 0U},
            {"review_metadata_before_sharing", true},
            {"animation_chunks_dropped", png_chunks.animation_chunks_dropped},
            {"dropped_pixel_dependent_chunks", std::move(dropped_chunks)},
            {"image_data_changed", true}, {"source_modified", false},
            {"review_required", true},
            {"note", "Classical local reconstruction changes visible pixels. PNG metadata chunks are retained when transferable; APNG animation controls are dropped and only the decoded still frame is saved. C2PA credentials are preserved byte-for-byte but may no longer validate against changed pixels."},
            {"output_bytes", std::get<std::size_t>(written_image)},
            {"preview_bytes", std::get<std::size_t>(written_preview)}}.dump(2) << '\n';
    });
}
