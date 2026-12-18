// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::workers {

// Request payload contract for the isolated PoDoFo writer process. The API calls in this worker
// target the checked-in PoDoFo 1.1.3 package. Its release keeps source compatibility within 1.1.x.
inline constexpr std::uint32_t kPodofoSearchablePdfWorkerProtocolVersion = 1U;
inline constexpr std::size_t kPodofoSearchablePdfWorkerMaximumInputBytes = 128U << 20U;
inline constexpr std::size_t kPodofoSearchablePdfWorkerMaximumOutputBytes = 256U << 20U;
inline constexpr std::size_t kPodofoSearchablePdfWorkerMaximumFontBytes = 32U << 20U;
inline constexpr std::size_t kPodofoSearchablePdfWorkerMaximumPathBytes = 32U << 10U;
inline constexpr std::size_t kPodofoSearchablePdfWorkerMaximumPages = 1'000U;
inline constexpr std::size_t kPodofoSearchablePdfWorkerMaximumBlocksPerPage = 500U;
inline constexpr std::size_t kPodofoSearchablePdfWorkerMaximumBlocks = 1'500U;
inline constexpr std::size_t kPodofoSearchablePdfWorkerMaximumTextBytesPerBlock = 4U << 10U;
inline constexpr std::size_t kPodofoSearchablePdfWorkerMaximumTotalTextBytes = 64U << 10U;
inline constexpr std::size_t kPodofoSearchablePdfWorkerMaximumBlockIdBytes = 64U;
inline constexpr std::size_t kPodofoSearchablePdfWorkerMaximumLanguageTagBytes = 35U;
inline constexpr double kPodofoSearchablePdfWorkerMaximumPageDimensionPoints = 14'400.0;
inline constexpr double kPodofoSearchablePdfWorkerMaximumCoordinatePoints = 14'400.0;
inline constexpr double kPodofoSearchablePdfWorkerGeometryTolerancePoints = 0.05;
inline constexpr double kPodofoSearchablePdfWorkerMinimumHorizontalScale = 0.35;

enum class PodofoSearchablePdfPageState { complete, no_text };

struct PodofoSearchablePdfOcrBlock {
    std::string block_id;
    std::string text;
    double x_points{};
    double y_points{};
    double width_points{};
    double height_points{};
    std::uint32_t reading_order{};
    double confidence{};
    std::string language_tag;
};

struct PodofoSearchablePdfPage {
    std::uint32_t page_index{};
    double display_width_points{};
    double display_height_points{};
    std::uint16_t rotation_degrees{};
    PodofoSearchablePdfPageState state{PodofoSearchablePdfPageState::no_text};
    std::vector<PodofoSearchablePdfOcrBlock> blocks;
};

struct PodofoSearchablePdfWorkerRequest {
    std::string input_path_utf8;
    // Must name a new file: the worker publishes exclusively and never replaces an existing path.
    // Callers allocate it from platform::PrivateTemporaryWorkspace when staging is required.
    std::string output_path_utf8;
    std::string font_path_utf8;
    std::size_t maximum_output_bytes{kPodofoSearchablePdfWorkerMaximumOutputBytes};
    std::vector<PodofoSearchablePdfPage> pages;
};

// Serializes the exact same validated shape consumed by the worker. The result remains a JSON
// payload; callers frame it with encode_worker_request() and the shared versioned worker codec.
[[nodiscard]] OperationResult<std::string>
encode_podofo_searchable_pdf_worker_request(const PodofoSearchablePdfWorkerRequest& request);

// The request must contain exactly one ordered OCR result for every input page. Partial, failed,
// and unavailable OCR are explicit errors, so the writer cannot imply complete page coverage.
[[nodiscard]] OperationResult<PodofoSearchablePdfWorkerRequest>
decode_podofo_searchable_pdf_worker_request(std::string_view payload_json);

} // namespace nudglet::workers
