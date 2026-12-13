// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kVisualDuplicateFingerprintVariantCount = 15U;
inline constexpr std::size_t kVisualDuplicateHardMaximumImages = 2'000U;
inline constexpr std::uint32_t kVisualDuplicateHardMaximumDimension = 16'384U;
inline constexpr std::size_t kVisualDuplicateHardMaximumPixelsPerImage = 16'000'000U;
inline constexpr std::size_t kVisualDuplicateHardMaximumTotalPixels = 128'000'000U;
inline constexpr std::size_t kVisualDuplicateHardMaximumImageBytes = 64U << 20U;
inline constexpr std::size_t kVisualDuplicateHardMaximumReferenceBytes = 4U << 10U;
inline constexpr std::size_t kVisualDuplicateHardMaximumPairComparisons = 500'000U;
inline constexpr std::size_t kVisualDuplicateHardMaximumCandidatePairs = 250'000U;

enum class VisualDuplicateCropWindow { full_frame, centered_90_percent, centered_80_percent };
enum class VisualDuplicateClassification { likely_match, uncertain_match };

struct VisualDuplicateRaster {
    // A caller-provided stable identifier shown in the report; not interpreted as a filesystem path.
    std::string_view source_reference;
    // Borrowed, packed RGB24 pixels. The caller retains ownership for the whole analysis call.
    std::span<const std::uint8_t> rgb24;
    std::uint32_t width{};
    std::uint32_t height{};
    // Bytes between rows; zero means tightly packed RGB24.
    std::size_t row_stride{};
};

struct VisualDuplicateOptions {
    std::size_t maximum_images{250U};
    std::size_t maximum_pixels_per_image{8'000'000U};
    std::size_t maximum_total_pixels{64'000'000U};
    std::size_t maximum_source_reference_bytes{1U << 10U};
    // A 64-bit difference hash is a similarity signal only; it never confirms byte equality.
    std::uint8_t likely_hamming_distance{10U};
    std::uint8_t uncertainty_margin{4U};
    std::uint8_t low_detail_standard_deviation{3U};
    std::size_t maximum_pair_comparisons{50'000U};
    std::size_t maximum_candidate_pairs{20'000U};
};

struct VisualDuplicateFingerprint {
    std::uint64_t bits{};
    VisualDuplicateCropWindow crop_window{VisualDuplicateCropWindow::full_frame};
    std::int8_t rotation_degrees{};
    friend bool operator==(const VisualDuplicateFingerprint&, const VisualDuplicateFingerprint&) = default;
};

struct VisualDuplicateImageRecord {
    std::string source_reference;
    std::uint32_t width{};
    std::uint32_t height{};
    // The first variant is the full-frame, unrotated fingerprint.
    std::array<VisualDuplicateFingerprint, kVisualDuplicateFingerprintVariantCount> fingerprints{};
    double luminance_standard_deviation{};
    bool low_detail{};
};

struct VisualDuplicatePair {
    std::size_t left_image_index{};
    std::size_t right_image_index{};
    std::uint8_t hamming_distance{};
    // A normalized Hamming score, not a probability or a proof of common source pixels.
    double perceptual_similarity_score{};
    VisualDuplicateClassification classification{VisualDuplicateClassification::uncertain_match};
    VisualDuplicateCropWindow left_crop_window{VisualDuplicateCropWindow::full_frame};
    VisualDuplicateCropWindow right_crop_window{VisualDuplicateCropWindow::full_frame};
    std::int8_t left_rotation_degrees{};
    std::int8_t right_rotation_degrees{};
};

struct VisualDuplicateCluster {
    // Indexes into VisualDuplicateReport::images, sorted in caller input order.
    std::vector<std::size_t> image_indexes;
    // Indexes into VisualDuplicateReport::candidate_pairs for likely-match links in this cluster.
    std::vector<std::size_t> likely_pair_indexes;
    bool contains_low_detail_image{};
};

struct VisualDuplicateReport {
    std::uint32_t schema_version{1U};
    std::string fingerprint_algorithm{
        "deterministic RGB24 luminance difference hash (9x8 samples), 3 centered crop windows, "
        "5 fixed rotations (0,+/-2,+/-4 degrees)"};
    std::uint8_t likely_hamming_distance{};
    std::uint8_t uncertainty_margin{};
    std::uint8_t low_detail_standard_deviation{};
    std::vector<VisualDuplicateImageRecord> images;
    // Candidate matches only. No exact-duplicate claim is made or tested.
    std::vector<VisualDuplicatePair> candidate_pairs;
    // Connected components from likely-match pairs only; uncertain links remain separate review items.
    std::vector<VisualDuplicateCluster> clusters;
    std::size_t pair_comparisons{};
    std::size_t likely_pair_count{};
    std::size_t uncertain_pair_count{};
    bool pair_comparisons_truncated{};
    bool candidate_pairs_truncated{};
    // True when a truncated comparison/pair list may leave a cluster incomplete.
    bool clusters_may_be_incomplete{};
};

// Computes deterministic perceptual fingerprints from caller-supplied, already-decoded RGB24
// rasters, then clusters bounded candidate pairs. Resizing/recompression and small centered crops
// or rotations are considered; pairs are review hints, never exact duplicate determinations.
[[nodiscard]] OperationResult<VisualDuplicateReport>
cluster_visual_duplicates(std::span<const VisualDuplicateRaster> images,
                          const VisualDuplicateOptions& options = {},
                          std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(VisualDuplicateCropWindow window) noexcept;
[[nodiscard]] std::string_view to_string(VisualDuplicateClassification classification) noexcept;

} // namespace nudglet::diagnostics
