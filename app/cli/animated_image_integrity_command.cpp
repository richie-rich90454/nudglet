// SPDX-License-Identifier: GPL-3.0-only
#include "animated_image_integrity_command.h"

#include "nudglet/diagnostics/animated_image_integrity.h"

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

namespace {
using json = nlohmann::json;
using namespace nudglet::diagnostics;

[[nodiscard]] std::filesystem::path path_from_utf8(const std::string& input) {
    return std::filesystem::u8path(input);
}

[[nodiscard]] json serialize(const AnimatedImageIntegrityReport& report, const std::string& input,
                             const AnimatedImageIntegrityOptions& options) {
    json frames = json::array();
    for (const auto& frame : report.frames) {
        frames.push_back({
            {"index", frame.index}, {"x", frame.x}, {"y", frame.y},
            {"width", frame.width}, {"height", frame.height},
            {"duration_ms", frame.duration_ms ? json(*frame.duration_ms) : json(nullptr)},
            {"disposal", to_string(frame.disposal)}, {"blend", to_string(frame.blend)},
            {"uses_local_palette", frame.uses_local_palette},
            {"transparency_enabled", frame.transparency_enabled},
            {"transparent_palette_index", frame.transparent_palette_index
                ? json(*frame.transparent_palette_index) : json(nullptr)},
            {"palette_entries", frame.palette_entries},
            {"compressed_payload_bytes", frame.compressed_payload_bytes}});
    }
    json findings = json::array();
    for (const auto& finding : report.findings) {
        findings.push_back({{"severity", to_string(finding.severity)}, {"code", to_string(finding.code)},
            {"frame_index", finding.frame_index ? json(*finding.frame_index) : json(nullptr)},
            {"message", finding.message}});
    }
    return {{"schema_version", 1}, {"input_path", input}, {"format", to_string(report.format)},
        {"input_bytes", report.input_bytes}, {"canvas_width", report.canvas_width},
        {"canvas_height", report.canvas_height},
        {"declared_frame_count", report.declared_frame_count ? json(*report.declared_frame_count) : json(nullptr)},
        {"frames_examined", report.frames_examined}, {"chunks_examined", report.chunks_examined},
        {"metadata_scan_complete", report.metadata_scan_complete},
        {"loop_metadata_present", report.loop_metadata_present}, {"loop_count", report.loop_count
            ? json(*report.loop_count) : json(nullptr)}, {"loops_forever", report.loops_forever},
        {"transparency_present", report.transparency_present},
        {"global_palette_entries", report.global_palette_entries},
        {"decode_status", to_string(report.decode_status)}, {"decoded_frame_count", report.decoded_frame_count},
        {"frames", std::move(frames)}, {"findings", std::move(findings)},
        {"limits", {{"maximum_input_bytes", options.maximum_input_bytes},
            {"maximum_frames", options.maximum_frames}, {"maximum_chunks", options.maximum_chunks},
            {"maximum_frame_pixels", options.maximum_frame_pixels},
            {"maximum_total_decoded_pixels", options.maximum_total_decoded_pixels},
            {"long_frame_duration_ms", options.long_frame_duration_ms}}},
        {"limitations", json::array({
            "Exact encoded-payload matches are distinct from decoded full-canvas pixel matches.",
            "The report does not edit, optimize, or repair animation data.",
            "Decoder behavior and codec availability depend on the linked FFmpeg build."})}};
}

void print_error(const nudglet::OperationError& error, bool json_output, int& exit_code) {
    if (json_output) std::cout << json{{"error", error.message}, {"code", nudglet::to_string(error.code)}}.dump(2) << '\n';
    else std::cerr << "Animated image inspection failed: " << error.message << '\n';
    exit_code = error.code == nudglet::OperationErrorCode::cancelled ? 130 : 2;
}

struct AnimatedImageIntegrityCliState {
    std::string input_path;
    std::size_t maximum_frames{kAnimatedImageIntegrityMaximumFrames};
    std::uint64_t maximum_frame_pixels{kAnimatedImageIntegrityMaximumFramePixels};
    std::uint64_t maximum_total_pixels{kAnimatedImageIntegrityMaximumTotalDecodedPixels};
    std::uint32_t long_duration_ms{10'000U};
    bool json_output{};
};
} // namespace

void register_animated_image_integrity_command(CLI::App* image_command, int& operation_exit_code) {
    auto* command = image_command->add_subcommand("animation-integrity",
        "Inspect GIF, APNG, and animated WebP timing, disposal, palettes, loops, duplicate frames, and decoding.");
    // CLI11 stores references to these targets, so the state must outlive this registration function.
    auto state = std::make_shared<AnimatedImageIntegrityCliState>();
    command->add_option("input", state->input_path, "One explicitly selected local GIF, APNG, or animated WebP file.")->required();
    command->add_option("--max-frames", state->maximum_frames, "Bound container parsing and frame decoding.")
        ->check(CLI::Range(std::size_t{1U}, kAnimatedImageIntegrityMaximumFrames));
    command->add_option("--max-frame-pixels", state->maximum_frame_pixels, "Maximum decoded pixels in any one frame.")
        ->check(CLI::Range(std::uint64_t{1U}, kAnimatedImageIntegrityMaximumFramePixels));
    command->add_option("--max-total-pixels", state->maximum_total_pixels, "Maximum aggregate decoded pixels across frames.")
        ->check(CLI::Range(std::uint64_t{1U}, kAnimatedImageIntegrityMaximumTotalDecodedPixels));
    command->add_option("--long-duration-ms", state->long_duration_ms, "Flag durations above this threshold as unusually long.")
        ->check(CLI::Range(std::uint32_t{1U}, std::uint32_t{600'000U}));
    command->add_flag("--json", state->json_output, "Write the complete structured report as JSON.");
    command->callback([state, &operation_exit_code]() {
        auto& input_path = state->input_path;
        auto& maximum_frames = state->maximum_frames;
        auto& maximum_frame_pixels = state->maximum_frame_pixels;
        auto& maximum_total_pixels = state->maximum_total_pixels;
        auto& long_duration_ms = state->long_duration_ms;
        auto& json_output = state->json_output;
        AnimatedImageIntegrityOptions options;
        options.maximum_frames = maximum_frames;
        options.maximum_frame_pixels = maximum_frame_pixels;
        options.maximum_total_decoded_pixels = maximum_total_pixels;
        options.long_frame_duration_ms = long_duration_ms;
        const auto inspected = inspect_animated_image_file(path_from_utf8(input_path), options);
        if (const auto* error = std::get_if<nudglet::OperationError>(&inspected)) {
            print_error(*error, json_output, operation_exit_code);
            return;
        }
        const auto& report = std::get<AnimatedImageIntegrityReport>(inspected);
        if (json_output) {
            std::cout << serialize(report, input_path, options).dump(2) << '\n';
        } else {
            std::cout << to_string(report.format) << " animation: " << report.canvas_width << 'x'
                      << report.canvas_height << ", " << report.frames_examined << " frames inspected, "
                      << report.decoded_frame_count << " decoded (" << to_string(report.decode_status)
                      << "), " << report.findings.size() << " findings.\n";
            for (const auto& finding : report.findings) {
                std::cout << '[' << to_string(finding.severity) << "] " << to_string(finding.code) << ": "
                          << finding.message << '\n';
            }
        }
    });
}
