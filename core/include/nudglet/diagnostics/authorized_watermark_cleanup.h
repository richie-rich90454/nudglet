// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::uint32_t kAuthorizedWatermarkCleanupMaximumDimension = 16'384U;
inline constexpr std::size_t kAuthorizedWatermarkCleanupMaximumPixels = 16'000'000U;
inline constexpr std::size_t kAuthorizedWatermarkCleanupMaximumInputBytes = 64U << 20U;
inline constexpr std::size_t kAuthorizedWatermarkCleanupMaximumOutputBytes = 64U << 20U;
inline constexpr std::uint32_t kAuthorizedWatermarkCleanupMaximumPreviewDimension = 1'024U;
inline constexpr std::uint64_t kAuthorizedWatermarkCleanupMaximumWorkUnits = 512'000'000ULL;
inline constexpr std::uint32_t kAuthorizedWatermarkCleanupMaximumDilationRadius = 16U;
inline constexpr std::uint32_t kAuthorizedWatermarkCleanupMaximumPatchRadius = 4U;
inline constexpr std::uint32_t kAuthorizedWatermarkCleanupMaximumSearchRadius = 8U;
inline constexpr std::uint32_t kAuthorizedWatermarkCleanupMaximumIterations = 1'000U;

struct AuthorizedWatermarkRasterView {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t rgb24_row_stride{};
    std::span<const std::uint8_t> rgb24;
    // Optional one-byte-per-pixel straight alpha. Empty means fully opaque.
    std::span<const std::uint8_t> alpha8;
};

enum class AuthorizedWatermarkCleanupMethod {
    // Deterministic, bounded front propagation with distance-aware local averaging.
    frontier_inpaint,
    // Exemplar reconstruction from nearby unmasked texture, with front propagation fallback.
    texture_exemplar,
    // Iterative weighted Laplace diffusion initialized from the advancing boundary.
    harmonic_diffusion
};

struct AuthorizedWatermarkCleanupOptions {
    AuthorizedWatermarkCleanupMethod method{AuthorizedWatermarkCleanupMethod::texture_exemplar};
    // The mask is an explicit user-drawn one-byte-per-pixel plane. Zero preserves a pixel;
    // nonzero values mark it for cleanup and also control final blending (0..255).
    // Dilation extends the maximum mask coverage by this square radius.
    std::uint32_t mask_dilation_radius{1U};
    std::uint32_t texture_patch_radius{2U};
    std::uint32_t texture_search_radius{6U};
    std::uint32_t harmonic_iterations{80U};
    std::uint32_t preview_maximum_dimension{512U};
    std::uint64_t maximum_work_units{256'000'000ULL};
    std::size_t maximum_output_bytes{kAuthorizedWatermarkCleanupMaximumOutputBytes};
    // Must be explicitly set by the invoking UI or caller after user confirmation.
    bool user_confirms_ownership_or_edit_permission{};
};

struct AuthorizedWatermarkCleanupPreview {
    // Rectangular source crop represented by the preview, in full-resolution coordinates.
    std::uint32_t source_left{};
    std::uint32_t source_top{};
    std::uint32_t source_width{};
    std::uint32_t source_height{};
    std::uint32_t width{};
    std::uint32_t height{};
    // Before and after are straight RGBA8, row-major and exactly aligned.
    std::vector<std::uint8_t> before_rgba8;
    std::vector<std::uint8_t> after_rgba8;
};

struct AuthorizedWatermarkCleanupResult {
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t rgb24_row_stride{};
    // Repaired pixels only. Output is packed RGB24. Pixels outside the effective mask are
    // byte-for-byte preserved; alpha is returned separately and is never changed.
    std::vector<std::uint8_t> rgb24;
    std::vector<std::uint8_t> alpha8;
    // The effective mask after optional dilation, retained so the user can inspect the edit area.
    std::vector<std::uint8_t> applied_mask;
    std::size_t repaired_pixel_count{};
    AuthorizedWatermarkCleanupMethod method{AuthorizedWatermarkCleanupMethod::texture_exemplar};
    AuthorizedWatermarkCleanupPreview preview;
};

// Performs local visible-pixel restoration only. This operation requires explicit confirmation
// that the user owns the image or has permission to edit it. It accepts a manually supplied mask;
// it does not detect, remove, or alter invisible provenance credentials, metadata, signatures,
// or ownership information. File decoding, metadata preservation, and file writes remain the
// host application's responsibility. Review the aligned before/after preview before saving.
[[nodiscard]] OperationResult<AuthorizedWatermarkCleanupResult>
cleanup_authorized_visible_watermark(const AuthorizedWatermarkRasterView& source,
                                     std::span<const std::uint8_t> manual_mask,
                                     const AuthorizedWatermarkCleanupOptions& options = {},
                                     std::stop_token cancellation = {});

[[nodiscard]] const char* to_string(AuthorizedWatermarkCleanupMethod method) noexcept;

} // namespace nudglet::diagnostics
