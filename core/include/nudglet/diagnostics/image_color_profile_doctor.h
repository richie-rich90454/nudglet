// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kImageColorProfileMaximumProfileBytes = 4U << 20U;
inline constexpr std::size_t kImageColorProfileMaximumPixels = 16'000'000U;
inline constexpr std::uint32_t kImageColorProfileMaximumDimension = 16'384U;
inline constexpr std::size_t kImageColorProfileMaximumRasterBytes = 256U << 20U;
inline constexpr std::size_t kImageColorProfileMaximumContainerBytes = 256U << 20U;

enum class ImageColorSpace { unknown, gray, rgb, cmyk, indexed, ycbcr, lab, other };

struct ImageColorProfileReport {
    std::size_t profile_bytes{};
    std::size_t profile_tags{};
    std::string profile_class;
    std::string data_color_space;
    std::string connection_space;
    std::uint32_t rendering_intent{};
    bool structurally_valid{};
    bool rgb_matrix_trc_transform_supported{};
    std::string transform_limitation;
    std::optional<ImageColorSpace> expected_image_color_space;
    std::optional<bool> assignment_mismatch;
};

struct ImageColorProfileTransformOptions {
    std::size_t maximum_pixels{kImageColorProfileMaximumPixels};
    std::uint32_t maximum_dimension{kImageColorProfileMaximumDimension};
};

struct ImageColorProfileRgbView {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
    std::span<const std::uint8_t> rgb24;
};

struct ImageColorProfileRgbResult {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
    // The entire input buffer is copied; row padding is retained byte-for-byte.
    std::vector<std::uint8_t> rgb24;
};

enum class ImageEmbeddedIccContainer { jpeg, png, webp, tiff };

struct ImageEmbeddedIccProfile {
    ImageEmbeddedIccContainer container{};
    std::vector<std::uint8_t> profile;
};

struct ImageEmbeddedIccExtractionOptions {
    std::size_t maximum_container_bytes{kImageColorProfileMaximumContainerBytes};
    std::size_t maximum_profile_bytes{kImageColorProfileMaximumProfileBytes};
};

// Extracts an embedded ICC profile from JPEG APP2, PNG iCCP, WebP ICCP, or classic TIFF
// ICCProfile data. A successful empty optional means the recognized image has no profile;
// unsupported container types and malformed data return an OperationError. Container parsing,
// profile allocation, and PNG decompression are bounded and observe cancellation. Pixel data and
// source bytes are never decoded or modified.
[[nodiscard]] OperationResult<std::optional<ImageEmbeddedIccProfile>>
extract_image_embedded_icc_profile(
    std::span<const std::uint8_t> image,
    const ImageEmbeddedIccExtractionOptions& options = {},
    std::stop_token cancellation = {});

// Validates a bounded ICC profile header and tag table. Inspection recognizes the declared
// color-space and PCS signatures even when the profile uses a transform form not implemented
// here. It does not validate every optional ICC tag or extract a profile from an image container.
// The built-in transform is limited to ICC v2/v4 RGB matrix/TRC profiles with XYZ PCS and
// supported `curv` or parametric `para` transfer curves. `expected_image_color_space` is supplied
// by the caller and is not inferred from pixels or a container.
[[nodiscard]] OperationResult<ImageColorProfileReport>
inspect_image_color_profile(std::span<const std::uint8_t> profile,
                            std::optional<ImageColorSpace> expected_image_color_space = std::nullopt);

// Applies an explicit ICC profile-to-profile matrix/TRC transform to packed RGB24 pixels through
// XYZ PCS. Both profiles must be supported ICC v2/v4 RGB profiles. This does not guess a missing
// source profile: callers must explicitly provide the profile that describes the input values.
// The transform does not use a color-management engine, select a rendering intent, or implement
// LUT profiles. Out-of-gamut values are clipped to [0, 1] before 8-bit quantization. Alpha and
// image-container metadata are outside this raster API and are not preserved by it.
[[nodiscard]] OperationResult<ImageColorProfileRgbResult>
convert_image_color_profile_rgb(const ImageColorProfileRgbView& image,
                                std::span<const std::uint8_t> source_profile,
                                std::span<const std::uint8_t> target_profile,
                                const ImageColorProfileTransformOptions& options = {},
                                std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(ImageColorSpace color_space) noexcept;

} // namespace nudglet::diagnostics
