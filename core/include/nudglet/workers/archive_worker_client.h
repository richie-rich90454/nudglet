// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/workers/archive_worker_protocol.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>

namespace nudglet::workers {

struct ArchiveWorkerClientOptions {
    // The helper path is explicit or resolved only as an installed sibling of the application.
    std::filesystem::path executable;
    std::chrono::milliseconds timeout{std::chrono::minutes{2}};
    std::size_t maximum_input_bytes{kArchiveWorkerMaximumInputBytes};
    std::size_t maximum_entries{kArchiveWorkerMaximumEntries};
    std::uint64_t maximum_total_bytes{kArchiveWorkerMaximumTotalBytes};
};

// Lists one explicitly selected local archive through a separately installed libarchive worker.
// The worker only reads headers and skips entry data: it never extracts, writes, or follows links,
// and the client rejects unsafe or encrypted archives instead of returning a partial listing.
class ArchiveWorkerClient final {
  public:
    explicit ArchiveWorkerClient(ArchiveWorkerClientOptions options);

    [[nodiscard]] OperationResult<ArchiveWorkerListing>
    list_entries(const std::filesystem::path& archive_path, std::string request_id,
                 std::stop_token cancellation = {}) const;

  private:
    ArchiveWorkerClientOptions options_;
};

} // namespace nudglet::workers
