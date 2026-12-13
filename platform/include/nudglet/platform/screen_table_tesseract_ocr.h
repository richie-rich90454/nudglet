// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/screen_to_table_extractor.h"
#include "nudglet/operation/operation_result.h"
#include "nudglet/workers/tesseract_ocr_worker_protocol.h"
#include "nudglet/workers/tesseract_ocr_worker_client.h"

#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::platform {

struct ScreenTableLocalOcrOptions {
    // A local directory containing explicitly installed *.traineddata files.
    std::filesystem::path tessdata_directory;
    // Exact installed Tesseract language identifiers, for example "eng" or "chi_sim".
    std::vector<std::string> selected_languages;
    workers::TesseractOcrWorkerClientOptions worker;
};

// Owns a local Tesseract worker configuration and a private artifact workspace. Each callback
// invocation copies only the requested cell crop to a bounded RGB24 artifact, calls the isolated
// worker, and deletes the artifact before returning cell text.
class ScreenTableLocalOcrProvider final {
  public:
    [[nodiscard]] static OperationResult<workers::TesseractOcrWorkerAvailability> discover_languages(
        const std::filesystem::path& tessdata_directory,
        workers::TesseractOcrWorkerClientOptions worker = {}, std::stop_token cancellation = {});

    [[nodiscard]] static OperationResult<std::shared_ptr<ScreenTableLocalOcrProvider>> create(
        ScreenTableLocalOcrOptions options, std::stop_token cancellation = {});

    [[nodiscard]] const workers::TesseractOcrWorkerAvailability& availability() const noexcept;
    [[nodiscard]] const std::vector<std::string>& selected_languages() const noexcept;
    [[nodiscard]] diagnostics::ScreenTableOcrCallback callback() const;

  private:
    struct Impl;
    explicit ScreenTableLocalOcrProvider(std::shared_ptr<Impl> impl) noexcept;

    std::shared_ptr<Impl> impl_;
};

} // namespace nudglet::platform
