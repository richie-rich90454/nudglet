// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cstddef>
#include <cstdint>

namespace nudglet::workers {

// Shared hard limits for the versioned PDFium worker request contract.
inline constexpr std::size_t kPdfiumWorkerMaximumInputBytes = 128U << 20U;
inline constexpr std::uint32_t kPdfiumWorkerMaximumPages = 1'000U;
// Worst-case JSON escaping expands control characters sixfold, keeping text under the 1 MiB frame cap.
inline constexpr std::size_t kPdfiumWorkerMaximumTextBytes = 160U << 10U;
inline constexpr std::size_t kPdfiumWorkerMaximumLayoutSpans = 2'500U;
inline constexpr std::size_t kPdfiumWorkerMaximumLayoutCharacters = 10'000U;
inline constexpr std::uint32_t kPdfiumWorkerMaximumRenderDimension = 16'384U;
inline constexpr std::size_t kPdfiumWorkerMaximumRenderPixels = 16U << 20U;
inline constexpr std::uint32_t kPdfiumWorkerMinimumDpi = 36U;
inline constexpr std::uint32_t kPdfiumWorkerMaximumDpi = 600U;

} // namespace nudglet::workers
