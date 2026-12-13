// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::workers {

inline constexpr std::uint32_t kTesseractOcrWorkerProtocolVersion = 1U;
inline constexpr std::uint32_t kTesseractOcrWorkerMaximumDimension = 16'384U;
inline constexpr std::size_t kTesseractOcrWorkerMaximumPixels = 16U << 20U;
inline constexpr std::size_t kTesseractOcrWorkerMaximumImageBytes = 48U << 20U;
inline constexpr std::size_t kTesseractOcrWorkerMaximumLanguages = 16U;
inline constexpr std::size_t kTesseractOcrWorkerMaximumLanguageBytes = 35U;
inline constexpr std::size_t kTesseractOcrWorkerMaximumBlocks = 4'000U;
inline constexpr std::size_t kTesseractOcrWorkerMaximumTextBytes = 128U << 10U;
inline constexpr std::size_t kTesseractOcrWorkerMaximumTessdataPathBytes = 32'768U;
inline constexpr std::size_t kTesseractOcrWorkerMaximumPathBytes = 32'768U;

struct TesseractOcrWorkerAvailability {
    bool tessdata_directory_available{};
    std::string tesseract_version;
    std::vector<std::string> installed_languages;
};

struct TesseractOcrWorkerRawBlock {
    std::string text;
    std::uint32_t left_pixels{};
    std::uint32_t top_pixels{};
    std::uint32_t right_pixels{};
    std::uint32_t bottom_pixels{};
    std::uint32_t reading_order{};
    double confidence{};
    std::string language_tag;
};

struct TesseractOcrWorkerResult {
    std::uint32_t width_pixels{};
    std::uint32_t height_pixels{};
    bool no_text{};
    std::vector<TesseractOcrWorkerRawBlock> blocks;
};

// Decodes and validates the bounded result payload returned by one OCR worker operation. The
// expected dimensions and selected languages come from the parent request, not from the worker.
[[nodiscard]] OperationResult<TesseractOcrWorkerResult>
decode_tesseract_ocr_worker_result(std::string_view payload_json, std::uint32_t expected_width,
                                   std::uint32_t expected_height,
                                   const std::vector<std::string>& selected_languages);

// Decodes a language-discovery payload. The worker only enumerates local *.traineddata files;
// it never downloads, installs, or modifies language data.
[[nodiscard]] OperationResult<TesseractOcrWorkerAvailability>
decode_tesseract_ocr_worker_availability(std::string_view payload_json);

} // namespace nudglet::workers
