// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/workers/media_worker_protocol.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <stop_token>
#include <string>

namespace nudglet::workers {

struct MediaWorkerClientOptions {
    // The helper path is explicit or resolved only as an installed sibling of the application.
    std::filesystem::path executable;
    std::chrono::milliseconds timeout{std::chrono::minutes{2}};
    std::uint64_t maximum_input_bytes{kMediaWorkerMaximumInputBytes};
    std::size_t maximum_streams{kMediaWorkerMaximumStreams};
    std::size_t maximum_probe_bytes{kMediaWorkerMaximumProbeBytes};
};

// Probes one explicitly selected local media file through a separately installed FFmpeg worker.
// The worker reads metadata only: it never converts, extracts, or writes media data, and no frame
// is returned or retained. It cannot open network or nested external inputs because it reads
// through a private bounded AVIO context over an already opened no-follow file.
class MediaWorkerClient final {
  public:
    explicit MediaWorkerClient(MediaWorkerClientOptions options);

    [[nodiscard]] OperationResult<MediaWorkerProbe>
    probe(const std::filesystem::path& media_path, std::string request_id,
          std::stop_token cancellation = {}) const;

  private:
    MediaWorkerClientOptions options_;
};

} // namespace nudglet::workers
