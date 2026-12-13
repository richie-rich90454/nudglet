// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/share_check_extraction_backend.h"
#include "nudglet/workers/opencv_face_detection_worker_client.h"

#include <filesystem>
#include <span>
#include <stop_token>

namespace nudglet::desktop {

struct ShareCheckFaceDetectionOptions {
    workers::OpenCvFaceDetectionWorkerClientOptions worker;
    workers::PdfiumWorkerClientOptions pdfium;
    std::filesystem::path cascade_file;
    std::filesystem::path private_temporary_root;
};

// Adds opt-in local face counts to an already extracted report. Images are decoded by the
// existing bounded FFmpeg/PDFium paths; only RGB24 artifacts and a caller-selected local cascade
// are passed to the isolated OpenCV worker. Non-cancellation failures leave coverage incomplete.
[[nodiscard]] OperationResult<bool> apply_local_face_detection(
    diagnostics::ShareCheckExtractionReport& report,
    std::span<const std::filesystem::path> selected_files,
    const ShareCheckFaceDetectionOptions& options,
    std::stop_token cancellation = {});

} // namespace nudglet::desktop
