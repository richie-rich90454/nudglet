// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/watermark_studio.h"

#include "../app/watermark_studio_batch_export.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stop_token>
#include <string>
#include <system_error>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::WatermarkArtifact;
using nudglet::diagnostics::WatermarkBatchInput;
using nudglet::diagnostics::WatermarkBatchReport;
using nudglet::diagnostics::WatermarkColor;
using nudglet::diagnostics::WatermarkExportFormat;
using nudglet::diagnostics::WatermarkFileBatchInput;
using nudglet::diagnostics::WatermarkImageLayer;
using nudglet::diagnostics::WatermarkPlacement;
using nudglet::diagnostics::WatermarkRasterView;
using nudglet::diagnostics::WatermarkSpec;
using nudglet::diagnostics::WatermarkTextLayer;
using nudglet::diagnostics::render_visible_watermark;
using nudglet::diagnostics::render_visible_watermark_batch;
using nudglet::diagnostics::render_visible_watermark_file;
using nudglet::diagnostics::render_visible_watermark_file_batch;
using nudglet::watermark_studio_app::BatchExportFile;
using nudglet::watermark_studio_app::write_batch_atomically;

struct TemporaryDirectory {
    std::filesystem::path path;
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

TemporaryDirectory make_temporary_directory() {
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto path = std::filesystem::temp_directory_path() /
        ("nudglet-watermark-test-" + std::to_string(nonce));
    std::filesystem::create_directory(path);
    return {path};
}

struct RasterFixture {
    std::uint32_t width{};
    std::uint32_t height{};
    std::vector<std::uint8_t> rgb;
    std::vector<std::uint8_t> alpha;

    [[nodiscard]] WatermarkRasterView view() const {
        return {width, height, static_cast<std::size_t>(width) * 3U, rgb, alpha};
    }
};

RasterFixture solid(std::uint32_t width, std::uint32_t height,
                    std::array<std::uint8_t, 3U> color,
                    std::uint8_t alpha = 255U) {
    RasterFixture image;
    image.width = width;
    image.height = height;
    image.rgb.resize(static_cast<std::size_t>(width) * height * 3U);
    image.alpha.assign(static_cast<std::size_t>(width) * height, alpha);
    for (std::size_t pixel = 0U; pixel < static_cast<std::size_t>(width) * height; ++pixel) {
        image.rgb[pixel * 3U] = color[0U];
        image.rgb[pixel * 3U + 1U] = color[1U];
        image.rgb[pixel * 3U + 2U] = color[2U];
    }
    return image;
}

WatermarkArtifact artifact_of(const auto& result) {
    REQUIRE(std::holds_alternative<WatermarkArtifact>(result));
    return std::get<WatermarkArtifact>(result);
}

const OperationError& error_of(const auto& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

std::uint32_t read_be32(const std::vector<std::uint8_t>& bytes, std::size_t offset) {
    REQUIRE(bytes.size() >= offset + 4U);
    return (static_cast<std::uint32_t>(bytes[offset]) << 24U) |
           (static_cast<std::uint32_t>(bytes[offset + 1U]) << 16U) |
           (static_cast<std::uint32_t>(bytes[offset + 2U]) << 8U) |
           static_cast<std::uint32_t>(bytes[offset + 3U]);
}

TEST_CASE("Watermark Studio renders text into bounded PNG bytes and a matching preview") {
    auto source = solid(80U, 40U, {12U, 34U, 56U});
    WatermarkSpec spec;
    spec.layer = WatermarkTextLayer{"Nudglet 22", WatermarkColor{255U, 240U, 32U}};
    spec.placement = WatermarkPlacement::bottom_right;
    spec.size_fraction = 0.18;
    spec.opacity = 0.8;

    const auto result = artifact_of(render_visible_watermark(source.view(), spec));
    REQUIRE(result.format == WatermarkExportFormat::png);
    REQUIRE(result.mime_type == "image/png");
    REQUIRE(result.width == source.width);
    REQUIRE(result.height == source.height);
    REQUIRE(result.watermark_placements == 1U);
    REQUIRE(result.preview_width == source.width);
    REQUIRE(result.preview_height == source.height);
    REQUIRE(result.preview_rgba8.size() == static_cast<std::size_t>(source.width) * source.height * 4U);
    REQUIRE(result.preview_png.size() > 24U);
    constexpr std::array<std::uint8_t, 8U> png_signature{0x89U, 'P', 'N', 'G', 0x0dU, 0x0aU, 0x1aU, 0x0aU};
    CHECK(std::equal(png_signature.begin(), png_signature.end(), result.bytes.begin()));
    CHECK(read_be32(result.bytes, 16U) == source.width);
    CHECK(read_be32(result.bytes, 20U) == source.height);
    CHECK(std::equal(png_signature.begin(), png_signature.end(), result.preview_png.begin()));
    std::size_t changed_pixels = 0U;
    for (std::size_t pixel = 0U; pixel < static_cast<std::size_t>(source.width) * source.height; ++pixel) {
        const auto offset = pixel * 4U;
        if (result.preview_rgba8[offset] != source.rgb[pixel * 3U] ||
            result.preview_rgba8[offset + 1U] != source.rgb[pixel * 3U + 1U] ||
            result.preview_rgba8[offset + 2U] != source.rgb[pixel * 3U + 2U]) {
            ++changed_pixels;
        }
    }
    CHECK(changed_pixels > 0U);
}

TEST_CASE("Watermark opacity and source alpha use source-over compositing") {
    auto source = solid(4U, 4U, {0U, 0U, 200U});
    std::vector<std::uint8_t> mark_rgb{200U, 0U, 0U};
    std::vector<std::uint8_t> mark_alpha{128U};
    const WatermarkRasterView mark{1U, 1U, 3U, mark_rgb, mark_alpha};
    WatermarkSpec spec;
    spec.layer = WatermarkImageLayer{mark};
    spec.placement = WatermarkPlacement::center;
    spec.size_fraction = 0.25;
    spec.opacity = 0.5;

    const auto artifact = artifact_of(render_visible_watermark(source.view(), spec));
    const auto pixel_offset = (2U * source.width + 2U) * 4U;
    CHECK(artifact.preview_rgba8[pixel_offset] >= 49U);
    CHECK(artifact.preview_rgba8[pixel_offset] <= 51U);
    CHECK(artifact.preview_rgba8[pixel_offset + 1U] == 0U);
    CHECK(artifact.preview_rgba8[pixel_offset + 2U] >= 148U);
    CHECK(artifact.preview_rgba8[pixel_offset + 2U] <= 152U);
    CHECK(artifact.preview_rgba8[pixel_offset + 3U] == 255U);

    auto transparent_source = solid(4U, 4U, {0U, 0U, 200U}, 0U);
    spec.opacity = 1.0;
    const auto transparent_result = artifact_of(render_visible_watermark(transparent_source.view(), spec));
    CHECK(transparent_result.preview_rgba8[pixel_offset] == 200U);
    CHECK(transparent_result.preview_rgba8[pixel_offset + 3U] == 128U);
    CHECK(transparent_result.preview_rgba8[3U] == 0U);
}

TEST_CASE("Watermark Studio supports rotation, custom placement, and a bounded tiled layout") {
    auto source = solid(24U, 18U, {20U, 20U, 20U});
    auto mark_source = solid(8U, 2U, {255U, 255U, 255U});
    WatermarkSpec spec;
    spec.layer = WatermarkImageLayer{mark_source.view()};
    spec.placement = WatermarkPlacement::custom;
    spec.size_fraction = 0.5;
    spec.custom_x_fraction = 0.0;
    spec.custom_y_fraction = 1.0;
    spec.rotation_degrees = 45.0;
    const auto rotated = artifact_of(render_visible_watermark(source.view(), spec));
    spec.rotation_degrees = 0.0;
    const auto unrotated = artifact_of(render_visible_watermark(source.view(), spec));
    CHECK(rotated.preview_rgba8 != unrotated.preview_rgba8);

    spec.placement = WatermarkPlacement::tiled;
    spec.tile_gap_fraction = 0.4;
    const auto tiled = artifact_of(render_visible_watermark(source.view(), spec));
    CHECK(tiled.watermark_placements > 1U);
    CHECK(tiled.watermark_placements <= 100'000U);

    spec.custom_x_fraction = 1.0;
    spec.custom_y_fraction = 0.0;
    spec.placement = WatermarkPlacement::custom;
    const auto moved = artifact_of(render_visible_watermark(source.view(), spec));
    CHECK(moved.preview_rgba8 != unrotated.preview_rgba8);
}

TEST_CASE("Watermark PDF export is a real single-page raster PDF with alpha preserved") {
    auto source = solid(3U, 2U, {10U, 20U, 30U}, 0U);
    WatermarkSpec spec;
    spec.layer = WatermarkTextLayer{"OK", WatermarkColor{255U, 255U, 255U}};
    spec.placement = WatermarkPlacement::center;
    spec.size_fraction = 0.8;
    spec.opacity = 0.65;
    const auto artifact = artifact_of(render_visible_watermark(source.view(), spec, WatermarkExportFormat::pdf));
    REQUIRE(artifact.format == WatermarkExportFormat::pdf);
    REQUIRE(artifact.mime_type == "application/pdf");
    REQUIRE(artifact.bytes.size() > 200U);
    const std::string bytes(artifact.bytes.begin(), artifact.bytes.end());
    CHECK(bytes.starts_with("%PDF-1.7\n"));
    CHECK(bytes.find("/Type /Catalog") != std::string::npos);
    CHECK(bytes.find("/Subtype /Image") != std::string::npos);
    CHECK(bytes.find("/SMask 5 0 R") != std::string::npos);
    CHECK(bytes.find("/Contents 6 0 R") != std::string::npos);
    CHECK(bytes.ends_with("%%EOF\n"));
    CHECK(artifact.preview_png.size() > 24U);
}

TEST_CASE("Watermark batches preserve input order and isolate invalid images") {
    auto good = solid(20U, 16U, {10U, 20U, 30U});
    const std::vector<std::uint8_t> malformed_rgb{1U, 2U, 3U};
    const std::vector<WatermarkBatchInput> batch{
        {"invalid", WatermarkRasterView{0U, 1U, 3U, malformed_rgb, {}}},
        {"valid", good.view()}};
    WatermarkSpec spec;
    spec.layer = WatermarkTextLayer{"BATCH", WatermarkColor{255U, 255U, 255U}};
    const auto result = render_visible_watermark_batch(batch, spec);
    REQUIRE(std::holds_alternative<WatermarkBatchReport>(result));
    const auto& report = std::get<WatermarkBatchReport>(result);
    REQUIRE(report.items.size() == 2U);
    CHECK(report.items[0].id == "invalid");
    REQUIRE(std::holds_alternative<OperationError>(report.items[0].outcome));
    CHECK(std::get<OperationError>(report.items[0].outcome).code == OperationErrorCode::invalid_input);
    CHECK(report.items[1].id == "valid");
    REQUIRE(std::holds_alternative<WatermarkArtifact>(report.items[1].outcome));
    CHECK(report.succeeded == 1U);
    CHECK(report.failed == 1U);
    CHECK(report.output_bytes == std::get<WatermarkArtifact>(report.items[1].outcome).bytes.size());
    CHECK(report.retained_bytes >= report.output_bytes);
}

TEST_CASE("Watermark Studio reads local still images and applies file batches") {
    auto source = solid(32U, 20U, {32U, 48U, 64U});
    WatermarkSpec first_spec;
    first_spec.layer = WatermarkTextLayer{"Seed", WatermarkColor{240U, 240U, 240U}};
    const auto seed = artifact_of(render_visible_watermark(source.view(), first_spec));
    auto directory = make_temporary_directory();
    REQUIRE(std::filesystem::is_directory(directory.path));
    const auto path = directory.path / "input.png";
    {
        std::ofstream output(path, std::ios::binary);
        REQUIRE(output.good());
        output.write(reinterpret_cast<const char*>(seed.bytes.data()),
                     static_cast<std::streamsize>(seed.bytes.size()));
        REQUIRE(output.good());
    }

    WatermarkSpec applied_spec;
    applied_spec.layer = WatermarkTextLayer{"Nudglet", WatermarkColor{255U, 128U, 64U}};
    const auto file_artifact = artifact_of(render_visible_watermark_file(path, applied_spec));
    CHECK(file_artifact.width == source.width);
    CHECK(file_artifact.height == source.height);
    CHECK(file_artifact.mime_type == "image/png");

    const std::vector<WatermarkFileBatchInput> files{{"first", path}, {"second", path}};
    const auto batch_result = render_visible_watermark_file_batch(files, applied_spec);
    REQUIRE(std::holds_alternative<WatermarkBatchReport>(batch_result));
    const auto& report = std::get<WatermarkBatchReport>(batch_result);
    REQUIRE(report.items.size() == files.size());
    CHECK(report.items[0].id == "first");
    CHECK(std::holds_alternative<WatermarkArtifact>(report.items[0].outcome));
    CHECK(report.items[1].id == "second");
    CHECK(std::holds_alternative<WatermarkArtifact>(report.items[1].outcome));
    CHECK(report.succeeded == 2U);
    CHECK(report.failed == 0U);
}

TEST_CASE("File-backed Watermark Studio preserves transparent source pixels") {
    auto transparent_source = solid(12U, 8U, {45U, 90U, 135U}, 0U);
    WatermarkSpec first_spec;
    first_spec.layer = WatermarkTextLayer{"A", WatermarkColor{240U, 240U, 240U}};
    first_spec.placement = WatermarkPlacement::center;
    first_spec.size_fraction = 0.5;
    const auto first = artifact_of(render_visible_watermark(transparent_source.view(), first_spec));

    auto directory = make_temporary_directory();
    REQUIRE(std::filesystem::is_directory(directory.path));
    const auto path = directory.path / "transparent.png";
    {
        std::ofstream output(path, std::ios::binary);
        REQUIRE(output.good());
        output.write(reinterpret_cast<const char*>(first.bytes.data()),
                     static_cast<std::streamsize>(first.bytes.size()));
        REQUIRE(output.good());
    }

    WatermarkSpec second_spec;
    second_spec.layer = WatermarkTextLayer{"B", WatermarkColor{0U, 200U, 255U}};
    second_spec.placement = WatermarkPlacement::center;
    second_spec.size_fraction = 0.25;
    const auto second = artifact_of(render_visible_watermark_file(path, second_spec));
    REQUIRE(second.preview_rgba8.size() == 12U * 8U * 4U);
    CHECK(second.preview_rgba8[3U] == 0U);
    CHECK(second.preview_rgba8[(7U * 12U + 11U) * 4U + 3U] == 0U);
}

TEST_CASE("Watermark Studio rejects unsupported text, malformed data, work excess, and cancellation") {
    auto source = solid(24U, 18U, {0U, 0U, 0U});
    WatermarkSpec spec;
    spec.layer = WatermarkTextLayer{"© Nudglet", WatermarkColor{255U, 255U, 255U}};
    auto unsupported = render_visible_watermark(source.view(), spec);
    CHECK(std::holds_alternative<OperationError>(unsupported));
    CHECK(error_of(unsupported).code == OperationErrorCode::unsupported);

    spec.layer = WatermarkTextLayer{"A", WatermarkColor{255U, 255U, 255U}};
    spec.opacity = 1.5;
    auto bad_opacity = render_visible_watermark(source.view(), spec);
    CHECK(std::holds_alternative<OperationError>(bad_opacity));
    CHECK(error_of(bad_opacity).code == OperationErrorCode::invalid_input);

    spec.opacity = 1.0;
    spec.placement = WatermarkPlacement::tiled;
    spec.size_fraction = 0.001;
    nudglet::diagnostics::WatermarkRenderOptions limited;
    limited.maximum_tile_count = 10U;
    auto too_many = render_visible_watermark(source.view(), spec, WatermarkExportFormat::png, limited);
    CHECK(std::holds_alternative<OperationError>(too_many));

    std::stop_source stop;
    stop.request_stop();
    const auto canceled = render_visible_watermark(source.view(), spec, WatermarkExportFormat::png, {}, stop.get_token());
    CHECK(std::holds_alternative<OperationError>(canceled));
    CHECK(error_of(canceled).code == OperationErrorCode::cancelled);
}

TEST_CASE("Watermark batch export commits verified files as a unit and never replaces inputs") {
    auto directory = make_temporary_directory();
    REQUIRE(std::filesystem::is_directory(directory.path));

    const std::vector<std::uint8_t> first_bytes{1U, 3U, 5U, 7U};
    const std::vector<std::uint8_t> second_bytes{2U, 4U, 6U, 8U, 10U};
    const auto first_path = directory.path / "first.png";
    const auto second_path = directory.path / "second.preview.png";
    const std::vector<BatchExportFile> files{
        {first_path, first_bytes}, {second_path, second_bytes}};
    const auto committed = write_batch_atomically({}, files);
    REQUIRE(committed.committed);
    CHECK_FALSE(committed.cancelled);
    CHECK(committed.bytes_written == first_bytes.size() + second_bytes.size());
    auto read_bytes = [](const std::filesystem::path& path) {
        std::ifstream input(path, std::ios::binary);
        std::vector<std::uint8_t> bytes;
        char value{};
        while (input.get(value))
            bytes.push_back(static_cast<std::uint8_t>(static_cast<unsigned char>(value)));
        return bytes;
    };
    CHECK(read_bytes(first_path) == first_bytes);
    CHECK(read_bytes(second_path) == second_bytes);
    for (const auto& entry : std::filesystem::directory_iterator(directory.path)) {
        CHECK_FALSE(entry.path().filename().string().starts_with(".nudglet-watermark-"));
    }

    const auto collision_directory = directory.path / "collision";
    REQUIRE(std::filesystem::create_directory(collision_directory));
    const auto earlier_path = collision_directory / "first.png";
    const auto existing_path = collision_directory / "second.png";
    const std::vector<std::uint8_t> sentinel{91U, 92U, 93U};
    {
        std::ofstream existing(existing_path, std::ios::binary);
        REQUIRE(existing.good());
        existing.write(reinterpret_cast<const char*>(sentinel.data()),
                       static_cast<std::streamsize>(sentinel.size()));
        REQUIRE(existing.good());
    }
    const std::vector<BatchExportFile> collision_files{
        {earlier_path, first_bytes}, {existing_path, second_bytes}};
    const auto rejected_collision = write_batch_atomically({}, collision_files);
    CHECK_FALSE(rejected_collision.committed);
    CHECK_FALSE(rejected_collision.cancelled);
    CHECK_FALSE(std::filesystem::exists(earlier_path));
    CHECK(read_bytes(existing_path) == sentinel);
    for (const auto& entry : std::filesystem::directory_iterator(collision_directory))
        CHECK(entry.path() == existing_path);

    const auto protected_source = directory.path / "protected-source.bin";
    {
        std::ofstream source(protected_source, std::ios::binary);
        REQUIRE(source.good());
        source.write(reinterpret_cast<const char*>(sentinel.data()),
                     static_cast<std::streamsize>(sentinel.size()));
        REQUIRE(source.good());
    }
    const std::vector<std::filesystem::path> protected_inputs{protected_source};
    const std::vector<BatchExportFile> protected_output{{protected_source, first_bytes}};
    const auto rejected_source = write_batch_atomically(protected_inputs, protected_output);
    CHECK_FALSE(rejected_source.committed);
    CHECK(read_bytes(protected_source) == sentinel);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled_path = directory.path / "cancelled.png";
    const std::vector<BatchExportFile> cancelled_files{{cancelled_path, first_bytes}};
    const auto cancelled = write_batch_atomically({}, cancelled_files, cancellation.get_token());
    CHECK_FALSE(cancelled.committed);
    CHECK(cancelled.cancelled);
    CHECK_FALSE(std::filesystem::exists(cancelled_path));
}

} // namespace
