// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"
#include "nudglet/workers/podofo_searchable_pdf_worker_protocol.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::workers {

struct PodofoSearchablePdfWorkerClientOptions {
    // The worker must be installed locally and is launched directly by absolute path.
    std::filesystem::path executable;
    std::chrono::milliseconds timeout{std::chrono::minutes{3}};
    std::size_t maximum_output_bytes{kPodofoSearchablePdfWorkerMaximumOutputBytes};
    std::size_t maximum_pages{kPodofoSearchablePdfWorkerMaximumPages};
    std::size_t maximum_blocks_per_page{kPodofoSearchablePdfWorkerMaximumBlocksPerPage};
    std::size_t maximum_total_blocks{kPodofoSearchablePdfWorkerMaximumBlocks};
    std::size_t maximum_text_bytes_per_block{kPodofoSearchablePdfWorkerMaximumTextBytesPerBlock};
    std::size_t maximum_total_text_bytes{kPodofoSearchablePdfWorkerMaximumTotalTextBytes};
};

struct PodofoSearchablePdfWorkerProgress {
    std::size_t completed_pages{};
    std::size_t total_pages{};
};

using PodofoSearchablePdfWorkerProgressCallback =
    std::function<void(const PodofoSearchablePdfWorkerProgress&)>;

struct PodofoSearchablePdfWorkerResult {
    std::string podofo_api_release;
    std::size_t source_bytes{};
    std::size_t output_bytes{};
    std::size_t page_count{};
    std::size_t text_block_count{};
    std::size_t no_text_page_count{};
    std::filesystem::path output_path;
    bool original_page_content_retained{};
    bool text_is_invisible{};
    bool visual_preservation_independently_verified{};
    std::vector<std::string> limitations;
};

// Runs the isolated PoDoFo worker once. Input PDF and font reads, output exclusivity,
// serialization limits, and cancellation are enforced again by the worker process.
class PodofoSearchablePdfWorkerClient {
  public:
    explicit PodofoSearchablePdfWorkerClient(PodofoSearchablePdfWorkerClientOptions options);

    [[nodiscard]] OperationResult<PodofoSearchablePdfWorkerResult> add_invisible_text(
        const PodofoSearchablePdfWorkerRequest& request, std::string request_id,
        const PodofoSearchablePdfWorkerProgressCallback& progress = {},
        std::stop_token cancellation = {}) const;

  private:
    PodofoSearchablePdfWorkerClientOptions options_;
};

} // namespace nudglet::workers
