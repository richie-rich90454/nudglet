// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/searchable_pdf_maker.h"
#include "nudglet/operation/operation_result.h"
#include "nudglet/workers/tesseract_ocr_worker_protocol.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::workers {

struct TesseractOcrWorkerClientOptions {
    // The helper is launched by absolute path with a direct argv and bounded protocol pipes. An
    // empty path resolves only to the installed nudglet-worker-ocr sibling of the current app.
    std::filesystem::path executable;
    std::chrono::milliseconds timeout{std::chrono::minutes{5}};
    std::uint32_t maximum_dimension{kTesseractOcrWorkerMaximumDimension};
    std::size_t maximum_pixels{kTesseractOcrWorkerMaximumPixels};
    std::size_t maximum_image_bytes{kTesseractOcrWorkerMaximumImageBytes};
};

using TesseractOcrProgressCallback = std::function<void(std::uint32_t percent)>;

// Calls a separately installed local Tesseract worker. OCR and tessdata stay out of the desktop
// process; this client has no network path and never installs or downloads language data.
class TesseractOcrWorkerClient {
  public:
    explicit TesseractOcrWorkerClient(TesseractOcrWorkerClientOptions options);

    [[nodiscard]] OperationResult<TesseractOcrWorkerAvailability>
    list_installed_languages(const std::filesystem::path& tessdata_directory,
                             std::string request_id, std::stop_token cancellation = {}) const;

    // The RGB24 artifact must be the local, top-down image produced for this page. Cancellation
    // terminates the worker process. Tesseract does not expose a reliable cooperative interrupt
    // during recognition, so progress is emitted at stage boundaries rather than per word.
    [[nodiscard]] OperationResult<diagnostics::SearchablePdfOcrPage>
    recognize_rgb24_page(const std::filesystem::path& rgb24_artifact,
                         std::uint32_t width_pixels, std::uint32_t height_pixels,
                         std::size_t row_stride_bytes, std::uint32_t source_dpi,
                         const std::filesystem::path& tessdata_directory,
                         const diagnostics::SearchablePdfPageGeometry& page_geometry,
                         const std::vector<std::string>& selected_languages,
                         std::string request_id,
                         const TesseractOcrProgressCallback& progress = {},
                         std::stop_token cancellation = {}) const;

  private:
    TesseractOcrWorkerClientOptions options_;
};

} // namespace nudglet::workers
