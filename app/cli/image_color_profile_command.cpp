// SPDX-License-Identifier: GPL-3.0-only
#include "image_color_profile_command.h"

#include "nudglet/diagnostics/image_color_profile_doctor.h"

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using nlohmann::json;
using namespace nudglet::diagnostics;

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

[[nodiscard]] std::optional<std::vector<std::uint8_t>> read_bounded_file(
    const std::filesystem::path& path, std::size_t maximum_bytes) {
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return std::nullopt;
    BY_HANDLE_FILE_INFORMATION before{};
    LARGE_INTEGER size{};
    const bool valid = GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &before) != 0 &&
                       (before.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
                       GetFileSizeEx(file, &size) != 0 && size.QuadPart > 0 &&
                       static_cast<std::uint64_t>(size.QuadPart) <= maximum_bytes;
    if (!valid) {
        CloseHandle(file);
        return std::nullopt;
    }
    std::vector<std::uint8_t> bytes;
    try {
        bytes.resize(static_cast<std::size_t>(size.QuadPart));
    } catch (...) {
        CloseHandle(file);
        return std::nullopt;
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto count = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD read_count = 0U;
        if (ReadFile(file, bytes.data() + offset, count, &read_count, nullptr) == 0 || read_count == 0U) {
            CloseHandle(file);
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(read_count);
    }
    std::uint8_t trailing{};
    DWORD trailing_count = 0U;
    const bool unchanged = ReadFile(file, &trailing, 1U, &trailing_count, nullptr) != 0 && trailing_count == 0U;
    CloseHandle(file);
    return unchanged ? std::optional<std::vector<std::uint8_t>>{std::move(bytes)} : std::nullopt;
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) return std::nullopt;
    struct stat before {};
    if (::fstat(descriptor, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size <= 0 ||
        static_cast<std::uint64_t>(before.st_size) > maximum_bytes) {
        ::close(descriptor);
        return std::nullopt;
    }
    std::vector<std::uint8_t> bytes;
    try {
        bytes.resize(static_cast<std::size_t>(before.st_size));
    } catch (...) {
        ::close(descriptor);
        return std::nullopt;
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto count = std::min<std::size_t>(bytes.size() - offset, 1U << 20U);
        const auto read_count = ::read(descriptor, bytes.data() + offset, count);
        if (read_count < 0 && errno == EINTR) continue;
        if (read_count <= 0) {
            ::close(descriptor);
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(read_count);
    }
    std::uint8_t trailing{};
    ssize_t trailing_count = 0;
    do {
        trailing_count = ::read(descriptor, &trailing, 1U);
    } while (trailing_count < 0 && errno == EINTR);
    struct stat after {};
    const bool unchanged = trailing_count == 0 && ::fstat(descriptor, &after) == 0 &&
                           after.st_size == before.st_size && after.st_dev == before.st_dev &&
                           after.st_ino == before.st_ino;
    ::close(descriptor);
    return unchanged ? std::optional<std::vector<std::uint8_t>>{std::move(bytes)} : std::nullopt;
#endif
}

[[nodiscard]] bool write_new_file(const std::filesystem::path& path,
                                  std::span<const std::uint8_t> bytes) {
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    std::size_t offset = 0U;
    bool success = true;
    while (offset < bytes.size()) {
        const auto count = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD written = 0U;
        if (WriteFile(file, bytes.data() + offset, count, &written, nullptr) == 0 || written == 0U) {
            success = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (success && FlushFileBuffers(file) == 0) success = false;
    LARGE_INTEGER beginning{};
    if (success && SetFilePointerEx(file, beginning, nullptr, FILE_BEGIN) == 0) success = false;
    offset = 0U;
    while (success && offset < bytes.size()) {
        std::array<std::uint8_t, 64U << 10U> buffer{};
        const auto count = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, buffer.size()));
        DWORD read_count = 0U;
        if (ReadFile(file, buffer.data(), count, &read_count, nullptr) == 0 || read_count != count ||
            !std::equal(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(read_count),
                        bytes.begin() + static_cast<std::ptrdiff_t>(offset))) {
            success = false;
            break;
        }
        offset += static_cast<std::size_t>(read_count);
    }
    std::uint8_t trailing{};
    DWORD trailing_count = 0U;
    if (success && (ReadFile(file, &trailing, 1U, &trailing_count, nullptr) == 0 || trailing_count != 0U)) {
        success = false;
    }
    if (CloseHandle(file) == 0) success = false;
    if (!success) DeleteFileW(path.c_str());
    return success;
#else
    const int descriptor = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (descriptor < 0) return false;
    std::size_t offset = 0U;
    bool success = true;
    while (offset < bytes.size()) {
        const auto count = std::min<std::size_t>(bytes.size() - offset, 1U << 20U);
        const auto written = ::write(descriptor, bytes.data() + offset, count);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            success = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    if (success && ::fsync(descriptor) != 0) success = false;
    if (success && ::lseek(descriptor, 0, SEEK_SET) < 0) success = false;
    offset = 0U;
    while (success && offset < bytes.size()) {
        std::array<std::uint8_t, 64U << 10U> buffer{};
        const auto count = std::min<std::size_t>(bytes.size() - offset, buffer.size());
        const auto read_count = ::read(descriptor, buffer.data(), count);
        if (read_count < 0 && errno == EINTR) continue;
        if (read_count <= 0 || static_cast<std::size_t>(read_count) != count ||
            !std::equal(buffer.begin(), buffer.begin() + read_count,
                        bytes.begin() + static_cast<std::ptrdiff_t>(offset))) {
            success = false;
            break;
        }
        offset += static_cast<std::size_t>(read_count);
    }
    std::uint8_t trailing{};
    ssize_t trailing_count = 0;
    do {
        trailing_count = ::read(descriptor, &trailing, 1U);
    } while (trailing_count < 0 && errno == EINTR);
    if (success && trailing_count != 0) success = false;
    if (::close(descriptor) != 0) success = false;
    if (!success) ::unlink(path.c_str());
    return success;
#endif
}

[[nodiscard]] bool has_icc_profile_extension(const std::filesystem::path& path) {
    auto extension = path.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
        return static_cast<char>(std::tolower(value));
    });
    return extension == ".icc" || extension == ".icm";
}

[[nodiscard]] std::string_view embedded_container_name(ImageEmbeddedIccContainer container) noexcept {
    switch (container) {
    case ImageEmbeddedIccContainer::jpeg: return "jpeg";
    case ImageEmbeddedIccContainer::png: return "png";
    case ImageEmbeddedIccContainer::webp: return "webp";
    case ImageEmbeddedIccContainer::tiff: return "tiff";
    }
    return "unknown";
}

[[nodiscard]] std::optional<ImageColorSpace> parse_color_space(std::string_view value) noexcept {
    if (value == "unknown") return ImageColorSpace::unknown;
    if (value == "gray") return ImageColorSpace::gray;
    if (value == "rgb") return ImageColorSpace::rgb;
    if (value == "cmyk") return ImageColorSpace::cmyk;
    if (value == "indexed") return ImageColorSpace::indexed;
    if (value == "ycbcr") return ImageColorSpace::ycbcr;
    if (value == "lab") return ImageColorSpace::lab;
    if (value == "other") return ImageColorSpace::other;
    return std::nullopt;
}

[[nodiscard]] json optional_space_json(const std::optional<ImageColorSpace>& value) {
    return value ? json(std::string(to_string(*value))) : json(nullptr);
}

[[nodiscard]] json to_json(const ImageColorProfileReport& report) {
    return {{"schema_version", 1},
            {"operation", "inspect"},
            {"profile_present", true},
            {"profile_bytes", report.profile_bytes},
            {"profile_tags", report.profile_tags},
            {"profile_class", report.profile_class},
            {"data_color_space_signature", report.data_color_space},
            {"connection_space_signature", report.connection_space},
            {"rendering_intent", report.rendering_intent},
            {"structurally_valid", report.structurally_valid},
            {"rgb_matrix_trc_transform_supported", report.rgb_matrix_trc_transform_supported},
            {"transform_limitation", report.transform_limitation},
            {"expected_image_color_space", optional_space_json(report.expected_image_color_space)},
            {"assignment_mismatch_vs_expected_image_space",
             report.assignment_mismatch ? json(*report.assignment_mismatch) : json(nullptr)},
            {"image_container_inspected", false},
            {"embedded_profile_extracted", false}};
}

void print_error(const nudglet::OperationError& error, bool as_json, int& operation_exit_code) {
    if (as_json) {
        std::cout << json{{"error", {{"code", nudglet::to_string(error.code)}, {"message", error.message}}}}
                         .dump(2)
                  << '\n';
    } else {
        std::cerr << error.message << '\n';
    }
    if (error.code == nudglet::OperationErrorCode::cancelled) operation_exit_code = 130;
    else if (error.code == nudglet::OperationErrorCode::unsupported) operation_exit_code = 1;
    else operation_exit_code = 2;
}

[[nodiscard]] bool inspection_needs_review(const ImageColorProfileReport& report) noexcept {
    return !report.structurally_valid || !report.rgb_matrix_trc_transform_supported ||
           (report.assignment_mismatch && *report.assignment_mismatch);
}

struct InspectOptions {
    std::string profile_path;
    std::string expected_space_name;
    bool as_json{};
};

struct ConvertOptions {
    std::string input_path;
    std::string output_path;
    std::string source_profile_path;
    std::string target_profile_path;
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
    bool as_json{};
};

struct ExtractEmbeddedOptions {
    std::string image_path;
    std::string output_path;
    bool as_json{};
};

} // namespace

void register_image_color_profile_command(CLI::App* image_app, int& operation_exit_code) {
    auto* command = image_app->add_subcommand(
        "color-profile", "Inspect ICC profiles, extract an embedded profile, or convert an explicit raw RGB24 raster.");
    command->require_subcommand(1);

    auto* inspect = command->add_subcommand("inspect", "Inspect a bounded standalone ICC profile.");
    const auto inspect_options = std::make_shared<InspectOptions>();
    inspect->add_option("profile", inspect_options->profile_path,
                        "Explicitly selected local .icc or .icm profile file.")->required();
    inspect->add_option("--expected-space", inspect_options->expected_space_name,
                        "Optional caller-supplied pixel color space: gray, rgb, cmyk, indexed, ycbcr, lab, other, or unknown.");
    inspect->add_flag("--json", inspect_options->as_json, "Write the structured report as JSON.");
    inspect->callback([inspect_options, &operation_exit_code]() {
        std::optional<ImageColorSpace> expected_space;
        if (!inspect_options->expected_space_name.empty()) {
            expected_space = parse_color_space(inspect_options->expected_space_name);
            if (!expected_space) {
                print_error({nudglet::OperationErrorCode::invalid_input,
                             "Unknown --expected-space value; use gray, rgb, cmyk, indexed, ycbcr, lab, other, or unknown."},
                            inspect_options->as_json, operation_exit_code);
                return;
            }
        }
        const auto profile = read_bounded_file(path_from_utf8(inspect_options->profile_path),
                                               kImageColorProfileMaximumProfileBytes);
        if (!profile) {
            print_error({nudglet::OperationErrorCode::io_error,
                         "The selected profile could not be read as a bounded ordinary file."},
                        inspect_options->as_json, operation_exit_code);
            return;
        }
        const auto inspected = inspect_image_color_profile(*profile, expected_space);
        if (const auto* error = std::get_if<nudglet::OperationError>(&inspected)) {
            print_error(*error, inspect_options->as_json, operation_exit_code);
            return;
        }
        const auto& report = std::get<ImageColorProfileReport>(inspected);
        if (inspect_options->as_json) {
            std::cout << to_json(report).dump(2) << '\n';
        } else {
            std::cout << "ICC profile: " << (report.structurally_valid ? "structurally valid" : "invalid") << '\n'
                      << "Data color space: " << report.data_color_space << "\n"
                      << "Connection space: " << report.connection_space << "\n"
                      << "Profile class: " << report.profile_class << "\n"
                      << "Tags: " << report.profile_tags << "\n"
                      << "RGB matrix/TRC transform: "
                      << (report.rgb_matrix_trc_transform_supported ? "supported" : "unsupported") << "\n";
            if (report.expected_image_color_space) {
                std::cout << "Caller-supplied image color space: " << to_string(*report.expected_image_color_space) << '\n';
                if (report.assignment_mismatch.value_or(false)) {
                    std::cout << "Profile assignment: mismatch with the caller-supplied color space.\n";
                }
            }
            if (!report.transform_limitation.empty()) std::cout << "Transform limitation: " << report.transform_limitation << '\n';
            std::cout << "Image container inspected: no; use extract-embedded to inspect an image container.\n";
        }
        if (inspection_needs_review(report)) operation_exit_code = 1;
    });

    auto* extract_embedded = command->add_subcommand(
        "extract-embedded", "Extract a validated embedded ICC profile without decoding image pixels.");
    const auto extract_options = std::make_shared<ExtractEmbeddedOptions>();
    extract_embedded->add_option("image", extract_options->image_path,
        "Explicitly selected local JPEG, PNG, WebP, or classic TIFF image.")->required();
    extract_embedded->add_option("output", extract_options->output_path,
        "New .icc or .icm profile path; existing paths are never overwritten.")->required();
    extract_embedded->add_flag("--json", extract_options->as_json, "Write a structured result as JSON.");
    extract_embedded->callback([extract_options, &operation_exit_code]() {
        const auto image = read_bounded_file(path_from_utf8(extract_options->image_path),
                                             kImageColorProfileMaximumContainerBytes);
        if (!image) {
            print_error({nudglet::OperationErrorCode::io_error,
                         "The selected image could not be read as a bounded ordinary file."},
                        extract_options->as_json, operation_exit_code);
            return;
        }
        const auto output_path = path_from_utf8(extract_options->output_path);
        if (!has_icc_profile_extension(output_path)) {
            print_error({nudglet::OperationErrorCode::invalid_input,
                         "The extracted profile output must use an .icc or .icm extension."},
                        extract_options->as_json, operation_exit_code);
            return;
        }
        const auto extracted = extract_image_embedded_icc_profile(
            *image, ImageEmbeddedIccExtractionOptions{});
        if (const auto* error = std::get_if<nudglet::OperationError>(&extracted)) {
            print_error(*error, extract_options->as_json, operation_exit_code);
            return;
        }
        const auto& profile = std::get<std::optional<ImageEmbeddedIccProfile>>(extracted);
        if (!profile) {
            if (extract_options->as_json) {
                std::cout << json{{"schema_version", 1},
                                  {"operation", "extract-embedded"},
                                  {"profile_present", false},
                                  {"output_created", false}}
                                 .dump(2)
                          << '\n';
            } else {
                std::cout << "No embedded ICC profile was found. No output file was created.\n";
            }
            return;
        }
        if (!write_new_file(output_path, profile->profile)) {
            print_error({nudglet::OperationErrorCode::io_error,
                         "The extracted profile could not be created and verified; existing paths are not overwritten."},
                        extract_options->as_json, operation_exit_code);
            return;
        }
        if (extract_options->as_json) {
            std::cout << json{{"schema_version", 1},
                              {"operation", "extract-embedded"},
                              {"profile_present", true},
                              {"container", std::string(embedded_container_name(profile->container))},
                              {"profile_bytes", profile->profile.size()},
                              {"output_created", true},
                              {"output_verified", true}}
                             .dump(2)
                      << '\n';
        } else {
            std::cout << "Extracted and verified a " << profile->profile.size() << "-byte ICC profile from "
                      << embedded_container_name(profile->container) << ".\n";
        }
    });

    auto* convert = command->add_subcommand("convert", "Convert raw packed RGB24 values between explicit ICC profiles.");
    const auto convert_options = std::make_shared<ConvertOptions>();
    convert->add_option("input", convert_options->input_path,
                        "Packed raw RGB24 input; no image container or metadata is read.")->required();
    convert->add_option("output", convert_options->output_path,
                        "New raw RGB24 output path; an existing file is never overwritten.")->required();
    convert->add_option("--width", convert_options->width, "Raster width in pixels.")->required();
    convert->add_option("--height", convert_options->height, "Raster height in pixels.")->required();
    convert->add_option("--stride", convert_options->row_stride,
                        "Optional input/output row stride in bytes; defaults to width * 3.");
    convert->add_option("--source-profile", convert_options->source_profile_path,
                        "ICC profile describing input RGB values.")->required();
    convert->add_option("--target-profile", convert_options->target_profile_path,
                        "ICC profile describing output RGB values.")->required();
    convert->add_flag("--json", convert_options->as_json, "Write a structured result as JSON.");
    convert->callback([convert_options, &operation_exit_code]() {
        const auto input = read_bounded_file(path_from_utf8(convert_options->input_path),
                                             kImageColorProfileMaximumRasterBytes);
        if (!input) {
            print_error({nudglet::OperationErrorCode::io_error,
                         "The selected raster could not be read as a bounded ordinary file."},
                        convert_options->as_json, operation_exit_code);
            return;
        }
        const auto source_profile = read_bounded_file(path_from_utf8(convert_options->source_profile_path),
                                                      kImageColorProfileMaximumProfileBytes);
        if (!source_profile) {
            print_error({nudglet::OperationErrorCode::io_error,
                         "The source profile could not be read as a bounded ordinary file."},
                        convert_options->as_json, operation_exit_code);
            return;
        }
        const auto target_profile = read_bounded_file(path_from_utf8(convert_options->target_profile_path),
                                                      kImageColorProfileMaximumProfileBytes);
        if (!target_profile) {
            print_error({nudglet::OperationErrorCode::io_error,
                         "The target profile could not be read as a bounded ordinary file."},
                        convert_options->as_json, operation_exit_code);
            return;
        }
        if (convert_options->row_stride == 0U) {
            if (convert_options->width > kImageColorProfileMaximumDimension) {
                print_error({nudglet::OperationErrorCode::invalid_input,
                             "The requested raster width exceeds the supported color-conversion dimension limit."},
                            convert_options->as_json, operation_exit_code);
                return;
            }
            convert_options->row_stride = static_cast<std::size_t>(convert_options->width) * 3U;
        }
        const ImageColorProfileRgbView view{convert_options->width, convert_options->height,
                                            convert_options->row_stride,
                                            std::span<const std::uint8_t>(input->data(), input->size())};
        const auto converted = convert_image_color_profile_rgb(
            view, *source_profile, *target_profile, ImageColorProfileTransformOptions{});
        if (const auto* error = std::get_if<nudglet::OperationError>(&converted)) {
            print_error(*error, convert_options->as_json, operation_exit_code);
            return;
        }
        const auto& result = std::get<ImageColorProfileRgbResult>(converted);
        if (!write_new_file(path_from_utf8(convert_options->output_path), result.rgb24)) {
            print_error({nudglet::OperationErrorCode::io_error,
                         "The output could not be created exclusively; existing paths are not overwritten."},
                        convert_options->as_json, operation_exit_code);
            return;
        }
        if (convert_options->as_json) {
            std::cout << json{{"schema_version", 1},
                              {"operation", "convert"},
                              {"width", result.width},
                              {"height", result.height},
                              {"row_stride", result.row_stride},
                              {"output_bytes", result.rgb24.size()},
                              {"pixel_format", "RGB24"},
                              {"source_profile_applied", true},
                              {"target_profile_embedded", false},
                              {"image_container_metadata_preserved", false},
                              {"transform_policy", "matrix/TRC through XYZ PCS; out-of-gamut values clipped to [0,1]"}}
                             .dump(2)
                      << '\n';
        } else {
            std::cout << "Wrote " << result.width << 'x' << result.height << " raw RGB24 pixels to a new file.\n"
                      << "The source profile was applied; the target profile was not embedded. Container metadata was not read or preserved.\n"
                      << "Transform policy: RGB matrix/TRC through XYZ PCS, with out-of-gamut values clipped to [0,1].\n";
        }
    });
}
