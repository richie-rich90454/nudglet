// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <variant>

namespace nudglet::workers {

inline constexpr std::uint32_t kImageWorkerProtocolVersion = 1U;
// Inputs and outputs are ordinary local files opened without following links; their paths are
// carried as bounded UTF-8.
inline constexpr std::size_t kImageWorkerMaximumPathBytes = 32'768U;
// Compressed source image bound for the read-only decode operation.
inline constexpr std::size_t kImageWorkerMaximumInputBytes = 64U << 20U;
// Raw caller-supplied pixel buffer bound for the encode operation (4 bytes per pixel).
inline constexpr std::size_t kImageWorkerMaximumPixelBytes = 64U << 20U;
inline constexpr std::size_t kImageWorkerMaximumPixels = 16'000'000U;
inline constexpr std::uint32_t kImageWorkerMaximumDimension = 16'384U;
// Encoded PNG output bound. The worker never publishes more than this.
inline constexpr std::size_t kImageWorkerMaximumOutputBytes = 64U << 20U;
// Two path fields can each reach kImageWorkerMaximumPathBytes, so the request budget leaves room
// for both plus small integers while remaining far below the 1 MiB framed JSON limit.
inline constexpr std::size_t kImageWorkerMaximumRequestBytes = 256U << 10U;
inline constexpr std::size_t kImageWorkerMaximumReportBytes = 8U << 10U;

enum class ImageWorkerPixelFormat { rgb24, rgba8 };

struct ImageWorkerDecodeRequest {
    // Absolute normalized local path as UTF-8. Filesystem and regular-file checks happen in the
    // client and again in the worker.
    std::string image_path;
    std::size_t maximum_input_bytes{kImageWorkerMaximumInputBytes};
    std::size_t maximum_pixels{kImageWorkerMaximumPixels};
    std::uint32_t maximum_dimension{kImageWorkerMaximumDimension};
};

// Facts about the one decoded RGB24 image. Pixels are bounded, decoded, and then discarded: they
// are never returned over the JSON protocol.
struct ImageWorkerDecodedImage {
    std::uint32_t width{};
    std::uint32_t height{};
    // Packed RGB24 row length, always width * 3.
    std::size_t row_stride{};
    std::size_t rgb24_bytes{};
    // True when every decoded alpha sample is 255. The worker always decodes an alpha plane so a
    // transparent source is reported accurately without transmitting pixels.
    bool alpha_opaque{true};
};

struct ImageWorkerEncodeRequest {
    // Raw caller-owned pixels staged in one bounded local regular file, row-major with the
    // declared stride. RGB24 rows are width * 3 bytes; RGBA8 rows are at least width * 4.
    std::string pixel_path;
    // Must name a new file. The worker publishes exclusively and never replaces an existing path.
    std::string output_path;
    ImageWorkerPixelFormat pixel_format{ImageWorkerPixelFormat::rgba8};
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t row_stride{};
    std::size_t maximum_output_bytes{kImageWorkerMaximumOutputBytes};
};

struct ImageWorkerEncodedImage {
    std::uint32_t width{};
    std::uint32_t height{};
    // Exact byte count of the verified PNG written to the requested output path.
    std::size_t output_bytes{};
};

using ImageWorkerRequest = std::variant<ImageWorkerDecodeRequest, ImageWorkerEncodeRequest>;

[[nodiscard]] std::string_view to_string(ImageWorkerPixelFormat format) noexcept;
[[nodiscard]] OperationResult<ImageWorkerPixelFormat>
image_pixel_format_from_string(std::string_view value);

// True only for a nonempty path within the byte bound, free of NUL bytes, and not written as a
// remote or pseudo protocol such as https://, ftp://, file:, concat:, pipe:, or data:. The
// absolute-path and regular-file policy is enforced by the client and worker before opening.
[[nodiscard]] bool image_path_within_bounds(std::string_view path) noexcept;

// Decodes one bounded request and selects its operation by the "operation" member. A decode
// request must contain exactly protocol_version, operation, image_path, maximum_input_bytes,
// maximum_pixels, and maximum_dimension. An encode request must contain exactly protocol_version,
// operation, pixel_path, output_path, pixel_format, width, height, row_stride, and
// maximum_output_bytes. Every path, count, stride, and budget is validated here.
[[nodiscard]] OperationResult<ImageWorkerRequest>
decode_image_worker_request(std::string_view payload_json);

// Decodes and validates one bounded decode report. The stride must equal width * 3 and the byte
// count must equal stride * height within the hard caps.
[[nodiscard]] OperationResult<ImageWorkerDecodedImage>
decode_image_worker_decoded_image(std::string_view payload_json);

// Decodes and validates one bounded encode report. Dimensions stay within the hard caps and the
// verified output byte count must be nonzero and within kImageWorkerMaximumOutputBytes.
[[nodiscard]] OperationResult<ImageWorkerEncodedImage>
decode_image_worker_encoded_image(std::string_view payload_json);

} // namespace nudglet::workers
