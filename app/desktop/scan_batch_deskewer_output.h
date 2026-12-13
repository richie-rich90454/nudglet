// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/scan_batch_deskewer.h"

#include <cstddef>
#include <filesystem>
#include <stop_token>
#include <string>

namespace nudglet::desktop {

struct ScanBatchPagePublishResult {
    bool success{};
    bool cancelled{};
    std::size_t bytes{};
    std::string error;
};

// Writes a PPM preview into a private sibling file, verifies it by read-back, and
// publishes it atomically without replacing an existing destination. Cancellation
// removes the private file and leaves the destination absent.
[[nodiscard]] ScanBatchPagePublishResult write_scan_batch_page_ppm(
    const std::filesystem::path& destination,
    const diagnostics::ScanPageDeskewResult& page,
    std::stop_token cancellation = {});

} // namespace nudglet::desktop
