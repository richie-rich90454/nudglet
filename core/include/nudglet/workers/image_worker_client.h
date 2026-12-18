// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/workers/image_worker_protocol.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>

namespace nudglet::workers {

struct ImageWorkerClientOptions {
    // The helper path is explicit or resolved only as an installed sibling of the application.
    std::filesystem::path executable;
    std::chrono::milliseconds timeout{std::chrono::minutes{2}};
    std::size_t maximum_input_bytes{kImageWorkerMaximumInputBytes};
    std::size_t maximum_pixels{kImageWorkerMaximumPixels};
    std::uint32_t maximum_dimension{kImageWorkerMaximumDimension};
    std::size_t maximum_output_bytes{kImageWorkerMaximumOutputBytes};
};

// Runs two bounded operations on explicitly selected local files through a separately installed
// FFmpeg image worker:
//   * decode() reads one ordinary non-symlink image, decodes it to RGB24 in worker memory, and
//     returns only dimensions, stride, byte count, and an alpha fact. Pixels are discarded.
//   * encode() reads caller-supplied raw RGB24/RGBA8 pixels from one ordinary non-symlink file and
//     writes a PNG to a brand-new output path. The worker creates the output exclusively, verifies
//     it by read-back, and never replaces an existing file.
// Neither operation accepts network, pseudo-protocol, or non-regular inputs, and no path, pixel,
// or image payload is logged.
class ImageWorkerClient final {
  public:
    explicit ImageWorkerClient(ImageWorkerClientOptions options);

    [[nodiscard]] OperationResult<ImageWorkerDecodedImage>
    decode(const std::filesystem::path& image_path, std::string request_id,
           std::stop_token cancellation = {}) const;

    [[nodiscard]] OperationResult<ImageWorkerEncodedImage>
    encode(const std::filesystem::path& pixel_path, const std::filesystem::path& output_path,
           ImageWorkerPixelFormat pixel_format, std::uint32_t width, std::uint32_t height,
           std::size_t row_stride, std::string request_id, std::stop_token cancellation = {}) const;

  private:
    ImageWorkerClientOptions options_;
};

} // namespace nudglet::workers
