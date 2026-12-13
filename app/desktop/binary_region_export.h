// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/binary_hex_inspector.h"

#include <cstddef>
#include <filesystem>
#include <stop_token>
#include <string_view>

namespace nudglet::desktop {

struct BinaryRegionSaveReport {
    std::size_t bytes_written{};
    bool exact_readback_verified{};
};

// Creates the caller-selected destination as a new local file, writes only the supplied bounded
// region, flushes it, and verifies exact bytes through the same exclusive file handle. Existing
// files are never replaced. Cancellation or write/verification failure removes the partial file
// when the platform permits it.
[[nodiscard]] OperationResult<BinaryRegionSaveReport>
save_binary_region_new_file(const std::filesystem::path& source_path,
                            const std::filesystem::path& destination_path,
                            std::string_view region_bytes,
                            std::stop_token cancellation = {});

} // namespace nudglet::desktop
