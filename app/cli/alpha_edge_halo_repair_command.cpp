// SPDX-License-Identifier: GPL-3.0-only
#include "alpha_edge_halo_repair_command.h"

#include "nudglet/diagnostics/alpha_edge_halo_repair.h"
#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/ffmpeg_image_encoder.h"

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using nlohmann::json;
using namespace nudglet::diagnostics;
using nudglet::OperationResult;

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

[[nodiscard]] std::optional<AlphaEdgeMatteColor> parse_matte(std::string_view value) {
    if (value == "white") return AlphaEdgeMatteColor{255U, 255U, 255U};
    if (value == "black") return AlphaEdgeMatteColor{0U, 0U, 0U};
    if (value.size() != 7U || value.front() != '#') return std::nullopt;
    std::array<std::uint8_t, 3U> channels{};
    for (std::size_t index = 0U; index < channels.size(); ++index) {
        unsigned parsed{};
        const auto begin = value.data() + 1U + index * 2U;
        const auto result = std::from_chars(begin, begin + 2U, parsed, 16);
        if (result.ec != std::errc{} || result.ptr != begin + 2U || parsed > 255U) return std::nullopt;
        channels[index] = static_cast<std::uint8_t>(parsed);
    }
    return AlphaEdgeMatteColor{channels[0U], channels[1U], channels[2U]};
}

[[nodiscard]] OperationResult<std::vector<std::uint8_t>> encode_rgba(
    std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> rgb,
    std::span<const std::uint8_t> alpha, std::stop_token cancellation = {}) {
    const auto pixels = static_cast<std::size_t>(width) * height;
    if (rgb.size() != pixels * 3U || alpha.size() != pixels) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "Alpha-edge output planes have inconsistent dimensions."};
    }
    std::vector<std::uint8_t> rgba(pixels * 4U);
    for (std::size_t pixel = 0U; pixel < pixels; ++pixel) {
        if ((pixel & 4095U) == 0U && cancellation.stop_requested()) {
            return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                           "Alpha-edge output encoding was cancelled."};
        }
        rgba[pixel * 4U] = rgb[pixel * 3U];
        rgba[pixel * 4U + 1U] = rgb[pixel * 3U + 1U];
        rgba[pixel * 4U + 2U] = rgb[pixel * 3U + 2U];
        rgba[pixel * 4U + 3U] = alpha[pixel];
    }
    return encode_raster_png({width, height, static_cast<std::size_t>(width) * 4U, rgba},
                             kRasterImageEncoderMaximumOutputBytes, cancellation);
}

[[nodiscard]] OperationResult<std::vector<std::uint8_t>> encode_preview(const AlphaEdgePreview& preview) {
    const auto pixels = static_cast<std::size_t>(preview.width) * preview.height;
    if (preview.width == 0U || preview.height == 0U || preview.rgb24.size() != pixels * 3U) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "Alpha-edge preview dimensions are invalid."};
    }
    std::vector<std::uint8_t> alpha(pixels, 255U);
    return encode_rgba(preview.width, preview.height, preview.rgb24, alpha);
}

[[nodiscard]] OperationResult<std::size_t> write_new_verified(
    const std::filesystem::path& path, std::span<const std::uint8_t> bytes) {
    if (bytes.empty()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "Refusing to write an empty PNG artifact."};
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                       "The output path already exists or cannot be created as a new file."};
    }
    std::size_t offset{};
    bool success = true;
    while (offset < bytes.size()) {
        const auto count = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD written{};
        if (WriteFile(file, bytes.data() + offset, count, &written, nullptr) == 0 || written == 0U) {
            success = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    success = success && FlushFileBuffers(file) != 0;
    LARGE_INTEGER zero{};
    success = success && SetFilePointerEx(file, zero, nullptr, FILE_BEGIN) != 0;
    std::vector<std::uint8_t> verification;
    try {
        verification.resize(bytes.size());
    } catch (...) {
        success = false;
    }
    offset = 0U;
    while (success && offset < verification.size()) {
        const auto count = static_cast<DWORD>(std::min<std::size_t>(verification.size() - offset, 1U << 20U));
        DWORD read_count{};
        if (ReadFile(file, verification.data() + offset, count, &read_count, nullptr) == 0 || read_count == 0U) {
            success = false;
            break;
        }
        offset += static_cast<std::size_t>(read_count);
    }
    char trailing{};
    DWORD trailing_count{};
    success = success && ReadFile(file, &trailing, 1U, &trailing_count, nullptr) != 0 && trailing_count == 0U &&
              verification.size() == bytes.size() && std::equal(verification.begin(), verification.end(), bytes.begin());
    if (!success) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        (void)SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    }
    CloseHandle(file);
    if (!success) {
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                       "The newly created output could not be read back and verified."};
    }
#else
    const int descriptor = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (descriptor < 0) {
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                       "The output path already exists or cannot be created as a new file."};
    }
    std::size_t offset{};
    bool success = true;
    while (offset < bytes.size()) {
        const auto written = ::write(descriptor, bytes.data() + offset, bytes.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            success = false;
            break;
        }
        offset += static_cast<std::size_t>(written);
    }
    success = success && ::fsync(descriptor) == 0;
    struct stat before {};
    success = success && ::fstat(descriptor, &before) == 0 && S_ISREG(before.st_mode) &&
              before.st_size >= 0 && static_cast<std::uint64_t>(before.st_size) == bytes.size();
    std::vector<std::uint8_t> verification;
    try {
        verification.resize(bytes.size());
    } catch (...) {
        success = false;
    }
    offset = 0U;
    while (success && offset < verification.size()) {
        const auto count = std::min<std::size_t>(verification.size() - offset, 1U << 20U);
        const auto read_count = ::pread(descriptor, verification.data() + offset, count,
                                        static_cast<off_t>(offset));
        if (read_count < 0 && errno == EINTR) continue;
        if (read_count <= 0) {
            success = false;
            break;
        }
        offset += static_cast<std::size_t>(read_count);
    }
    struct stat after {};
    success = success && ::fstat(descriptor, &after) == 0 && after.st_dev == before.st_dev &&
              after.st_ino == before.st_ino && after.st_size == before.st_size &&
              verification.size() == bytes.size() && std::equal(verification.begin(), verification.end(), bytes.begin());
    if (!success) (void)::ftruncate(descriptor, 0);
    ::close(descriptor);
    if (!success) {
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                       "The newly created output could not be read back and verified."};
    }
#endif
    return bytes.size();
}

[[nodiscard]] OperationResult<bool> validate_new_artifact_paths(
    std::span<const std::filesystem::path> paths) {
    std::vector<std::filesystem::path> normalized;
    normalized.reserve(paths.size());
    for (const auto& path : paths) {
        if (path.empty()) {
            return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                           "Output artifact paths must not be empty."};
        }
        std::error_code error;
        const auto status = std::filesystem::symlink_status(path, error);
        if (!error && status.type() != std::filesystem::file_type::not_found) {
            return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                           "An output artifact already exists; existing paths are never replaced."};
        }
        if (error && error != std::errc::no_such_file_or_directory) {
            return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                           "An output artifact path could not be inspected safely."};
        }
        error.clear();
        const auto resolved = std::filesystem::weakly_canonical(path, error);
        if (error) {
            return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                           "An output artifact parent could not be resolved."};
        }
        for (const auto& previous : normalized) {
#if defined(_WIN32)
            const auto& left = resolved.native();
            const auto& right = previous.native();
            if (left.size() <= static_cast<std::size_t>(std::numeric_limits<int>::max()) &&
                right.size() <= static_cast<std::size_t>(std::numeric_limits<int>::max()) &&
                CompareStringOrdinal(left.c_str(), static_cast<int>(left.size()), right.c_str(),
                                     static_cast<int>(right.size()), TRUE) == CSTR_EQUAL) {
                return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                               "Two requested artifacts resolve to the same output path."};
            }
#else
            if (resolved == previous) {
                return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                               "Two requested artifacts resolve to the same output path."};
            }
#endif
        }
        normalized.push_back(resolved);
    }
    return true;
}

void print_output_failure(const nudglet::OperationError& error, bool as_json,
                          int& exit_code, const std::vector<std::string>& verified_files,
                          const std::optional<std::string>& attempted_file = std::nullopt) {
    if (as_json) {
        std::cout << json{{"error", {{"code", nudglet::to_string(error.code)}, {"message", error.message}}},
                         {"verified_files_created_before_failure", verified_files},
                         {"attempted_file_may_exist_unverified", attempted_file}}
                         .dump(2)
                  << '\n';
    } else {
        std::cerr << error.message << '\n';
        if (attempted_file.has_value()) {
            std::cerr << "The attempted output may exist but could not be verified: "
                      << json(*attempted_file).dump() << '\n';
        }
        if (!verified_files.empty()) {
            std::cerr << "Earlier artifacts were created and byte-verified before this failure:\n";
            for (const auto& path : verified_files) std::cerr << "  " << json(path).dump() << '\n';
        }
    }
    exit_code = error.code == nudglet::OperationErrorCode::cancelled ? 130 : 2;
}

[[nodiscard]] json report_json(const AlphaEdgeRepairResult& result,
                               const std::vector<std::string>& outputs) {
    const auto& report = result.report;
    json findings = json::array();
    for (const auto& finding : report.findings) {
        findings.push_back({{"code", finding.code}, {"message", finding.message},
                            {"affected_pixels", finding.affected_pixels}, {"confidence", finding.confidence}});
    }
    json limitations = report.limitations;
    json preview_dimensions = json::array();
    for (const auto& preview : result.previews) {
        preview_dimensions.push_back({{"background", to_string(preview.background)},
                                      {"width", preview.width}, {"height", preview.height}});
    }
    return {{"schema_version", 1}, {"width", report.width}, {"height", report.height},
            {"pixel_count", report.pixel_count}, {"partial_alpha_pixels", report.partial_alpha_pixels},
            {"edge_pixels", report.edge_pixels},
            {"suspected_premultiplied_pixels", report.suspected_premultiplied_pixels},
            {"suspected_white_matte_pixels", report.suspected_white_matte_pixels},
            {"suspected_black_matte_pixels", report.suspected_black_matte_pixels},
            {"suspected_color_fringe_pixels", report.suspected_color_fringe_pixels},
            {"jagged_edge_indicator", report.jagged_edge_indicator},
            {"input_alpha_storage", to_string(report.input_alpha_storage)},
            {"repair_applied", report.repair_applied}, {"metadata_profiles_preserved", false},
            {"previews", std::move(preview_dimensions)}, {"findings", std::move(findings)},
            {"limitations", std::move(limitations)}, {"written_files", outputs}};
}

void print_error(const nudglet::OperationError& error, bool as_json, int& exit_code) {
    if (as_json) {
        std::cout << json{{"error", {{"code", nudglet::to_string(error.code)}, {"message", error.message}}}}.dump(2)
                  << '\n';
    } else {
        std::cerr << error.message << '\n';
    }
    exit_code = error.code == nudglet::OperationErrorCode::cancelled ? 130 : 2;
}

struct AlphaEdgeHaloRepairCliState {
    std::string input_path;
    std::optional<std::string> output_path;
    std::optional<std::string> preview_prefix;
    std::optional<std::string> matte_text;
    bool assume_premultiplied{};
    bool as_json{};
    double matte_strength{1.0};
    double alpha_smoothing{0.0};
    std::uint32_t color_bleed{};
    CLI::Option* matte_strength_option{};
};

} // namespace

void register_alpha_edge_halo_repair_command(CLI::App* image_app, int& operation_exit_code) {
    auto* command = image_app->add_subcommand(
        "alpha-edge", "Inspect transparent image edges and create bounded repair candidates and background previews.");
    // CLI11 stores references to these targets, so the state must outlive this registration function.
    auto state = std::make_shared<AlphaEdgeHaloRepairCliState>();
    command->add_option("file", state->input_path, "Explicitly selected local raster image with transparency.")->required();
    command->add_option("--output", state->output_path, "Optional new PNG path for the repaired transparent image.");
    command->add_option("--preview-prefix", state->preview_prefix,
                        "Optional new filename prefix for light, dark, and checkerboard PNG previews.");
    command->add_option("--matte", state->matte_text, "Known prior matte: white, black, or #RRGGBB.");
    command->add_flag("--assume-premultiplied", state->assume_premultiplied,
                      "Treat decoded RGB as premultiplied and explicitly un-premultiply it.");
    state->matte_strength_option = command->add_option("--matte-strength", state->matte_strength,
                        "Matte-removal blend strength from 0 to 1; requires --matte.")
        ->check(CLI::Range(0.0, 1.0));
    command->add_option("--smooth-alpha", state->alpha_smoothing,
                        "Conservative edge-alpha smoothing strength from 0 to 0.5.")
        ->check(CLI::Range(0.0, 0.5));
    command->add_option("--color-bleed", state->color_bleed,
                        "Copy nearby visible colors into fully transparent pixels; radius 0 through 4.")
        ->check(CLI::Range(0U, kAlphaEdgeRepairMaximumColorBleedRadius));
    command->add_flag("--json", state->as_json, "Write a structured JSON report.");
    command->callback([state, &operation_exit_code]() {
        auto& input_path = state->input_path;
        auto& output_path = state->output_path;
        auto& preview_prefix = state->preview_prefix;
        auto& matte_text = state->matte_text;
        auto& assume_premultiplied = state->assume_premultiplied;
        auto& as_json = state->as_json;
        auto& matte_strength = state->matte_strength;
        auto& alpha_smoothing = state->alpha_smoothing;
        auto& color_bleed = state->color_bleed;
        auto* matte_strength_option = state->matte_strength_option;
        if (matte_text.has_value() && !parse_matte(*matte_text).has_value()) {
            print_error({nudglet::OperationErrorCode::invalid_input,
                         "The matte must be white, black, or a six-digit #RRGGBB color."}, as_json,
                        operation_exit_code);
            return;
        }
        if (matte_strength_option->count() > 0 && !matte_text.has_value()) {
            print_error({nudglet::OperationErrorCode::invalid_input,
                         "--matte-strength requires --matte."}, as_json, operation_exit_code);
            return;
        }
        if (output_path.has_value() && !assume_premultiplied && !matte_text.has_value() &&
            alpha_smoothing == 0.0 && color_bleed == 0U) {
            print_error({nudglet::OperationErrorCode::invalid_input,
                         "--output requires at least one explicit repair option."}, as_json, operation_exit_code);
            return;
        }
        auto decoded = decode_raster_image_file(path_from_utf8(input_path),
                                                RasterImageDecodeOptions{.preserve_alpha = true});
        if (const auto* error = std::get_if<nudglet::OperationError>(&decoded)) {
            print_error(*error, as_json, operation_exit_code);
            return;
        }
        auto& image = std::get<DecodedRasterImage>(decoded);
        if (image.alpha8.empty()) image.alpha8.assign(static_cast<std::size_t>(image.width) * image.height, 255U);
        AlphaEdgeRepairOptions options;
        options.input_alpha_storage = assume_premultiplied ? AlphaEdgeStorage::premultiplied : AlphaEdgeStorage::straight;
        options.known_matte = matte_text.has_value() ? parse_matte(*matte_text) : std::nullopt;
        options.matte_removal_strength = matte_strength;
        options.alpha_smoothing_strength = alpha_smoothing;
        options.transparent_color_bleed_radius = color_bleed;
        const AlphaEdgeRasterView view{image.width, image.height, image.row_stride, image.rgb24, image.alpha8};
        const auto inspected = inspect_and_repair_alpha_edges(view, options);
        if (const auto* error = std::get_if<nudglet::OperationError>(&inspected)) {
            print_error(*error, as_json, operation_exit_code);
            return;
        }
        const auto& result = std::get<AlphaEdgeRepairResult>(inspected);
        struct OutputArtifact {
            std::filesystem::path path;
            std::string display_path;
            std::vector<std::uint8_t> bytes;
        };
        std::vector<OutputArtifact> artifacts;
        std::vector<std::string> written_files;
        if (output_path.has_value()) {
            const auto encoded = encode_rgba(image.width, image.height, result.rgb24, result.alpha8);
            if (const auto* error = std::get_if<nudglet::OperationError>(&encoded)) {
                print_error(*error, as_json, operation_exit_code);
                return;
            }
            artifacts.push_back({path_from_utf8(*output_path), *output_path,
                                 std::get<std::vector<std::uint8_t>>(encoded)});
        }
        if (preview_prefix.has_value()) {
            constexpr std::array<std::string_view, 3U> suffixes{"-light.png", "-dark.png", "-checkerboard.png"};
            for (std::size_t index = 0U; index < result.previews.size(); ++index) {
                auto preview_path = path_from_utf8(*preview_prefix);
                preview_path += path_from_utf8(suffixes[index]);
                const auto encoded = encode_preview(result.previews[index]);
                if (const auto* error = std::get_if<nudglet::OperationError>(&encoded)) {
                    print_error(*error, as_json, operation_exit_code);
                    return;
                }
                auto display_path = *preview_prefix + std::string(suffixes[index]);
                artifacts.push_back({std::move(preview_path), std::move(display_path),
                                     std::get<std::vector<std::uint8_t>>(encoded)});
            }
        }
        std::vector<std::filesystem::path> artifact_paths;
        artifact_paths.reserve(artifacts.size());
        for (const auto& artifact : artifacts) artifact_paths.push_back(artifact.path);
        const auto paths_valid = validate_new_artifact_paths(artifact_paths);
        if (const auto* error = std::get_if<nudglet::OperationError>(&paths_valid)) {
            print_error(*error, as_json, operation_exit_code);
            return;
        }
        for (const auto& artifact : artifacts) {
            const auto written = write_new_verified(artifact.path, artifact.bytes);
            if (const auto* error = std::get_if<nudglet::OperationError>(&written)) {
                print_output_failure(*error, as_json, operation_exit_code, written_files, artifact.display_path);
                return;
            }
            written_files.push_back(artifact.display_path);
        }
        if (as_json) {
            std::cout << report_json(result, written_files).dump(2) << '\n';
        } else {
            std::cout << "Image: " << result.report.width << 'x' << result.report.height
                      << "; partial-alpha edge pixels: " << result.report.partial_alpha_pixels
                      << "; possible white matte: " << result.report.suspected_white_matte_pixels
                      << "; possible black matte: " << result.report.suspected_black_matte_pixels
                      << "; possible color fringe: " << result.report.suspected_color_fringe_pixels << ".\n"
                      << "Alpha repair changed pixels: " << (result.report.repair_applied ? "yes" : "no")
                      << "; profile metadata preserved: no.\n";
            for (const auto& finding : result.report.findings) {
                std::cout << '[' << finding.code << "] " << finding.message << " ("
                          << finding.affected_pixels << " pixel(s), confidence " << finding.confidence << ").\n";
            }
            for (const auto& output : written_files)
                std::cout << "Wrote and verified: " << json(output).dump() << '\n';
            for (const auto& limitation : result.report.limitations) std::cout << "Limitation: " << limitation << '\n';
        }
        if (!result.report.findings.empty()) operation_exit_code = 1;
    });
}
