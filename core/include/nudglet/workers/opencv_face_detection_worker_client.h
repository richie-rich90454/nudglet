// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/workers/opencv_face_detection_worker_protocol.h"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <stop_token>
#include <string>

namespace nudglet::workers {

struct OpenCvFaceDetectionWorkerClientOptions {
    // The helper path is explicit or resolved only as an installed sibling of the application.
    std::filesystem::path executable;
    std::chrono::milliseconds timeout{std::chrono::minutes{2}};
    std::size_t maximum_image_bytes{kOpenCvFaceDetectionMaximumImageBytes};
    std::size_t maximum_model_bytes{kOpenCvFaceDetectionMaximumModelBytes};
};

// The main process sends a bounded RGB24 artifact and caller-selected local cascade path. OpenCV
// is linked only by the helper process; the client returns aggregate counts without coordinates.
class OpenCvFaceDetectionWorkerClient final {
  public:
    explicit OpenCvFaceDetectionWorkerClient(OpenCvFaceDetectionWorkerClientOptions options);

    [[nodiscard]] OperationResult<OpenCvFaceDetectionResult>
    detect_faces_rgb24(const std::filesystem::path& rgb24_artifact,
                       std::uint32_t width_pixels,
                       std::uint32_t height_pixels,
                       std::size_t row_stride_bytes,
                       const std::filesystem::path& local_cascade_file,
                       std::string request_id,
                       std::stop_token cancellation = {}) const;

  private:
    OpenCvFaceDetectionWorkerClientOptions options_;
};

} // namespace nudglet::workers
