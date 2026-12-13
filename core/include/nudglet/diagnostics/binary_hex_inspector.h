// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kBinaryHexInspectorMaximumViewBytes = 1U << 20U;
inline constexpr std::size_t kBinaryHexInspectorMaximumBytesPerRow = 64U;
inline constexpr std::size_t kBinaryHexInspectorMaximumComparisonBytes = 16U << 20U;
inline constexpr std::size_t kBinaryHexInspectorMaximumDifferences = 10'000U;
inline constexpr std::size_t kBinaryHexInspectorMaximumRegionBytes = 16U << 20U;

enum class BinaryFormat {
    empty,
    unknown,
    png,
    jpeg,
    gif,
    zip,
    gzip,
    seven_zip,
    rar,
    pdf,
    sqlite,
    elf,
    webassembly,
    bmp,
    tiff,
    webp,
    wave,
    avi,
    riff,
    mp4,
    dos_mz,
    portable_executable,
    mach_o,
    windows_icon,
    tar
};

enum class BinarySignatureMatch { none, exact, partial };

struct BinaryHexRow {
    // Absolute byte offset in the supplied input.
    std::size_t offset{};
    std::size_t byte_count{};
    // Uppercase, two-digit bytes separated by one space. The final row is not padded.
    std::string hexadecimal;
    // Printable ASCII bytes are preserved; all other byte values become '.'.
    std::string ascii;
};

struct BinaryHeaderField {
    std::string name;
    // Numeric and byte values use explicit decimal or hexadecimal notation. Arbitrary source
    // strings (such as archive filenames) are never copied into this metadata.
    std::string value;
    std::size_t offset{};
    std::size_t byte_length{};
};

struct BinaryInspectorOptions {
    std::size_t offset{};
    std::size_t maximum_bytes{256U};
    std::size_t bytes_per_row{16U};
};

struct BinaryInspectorReport {
    std::size_t total_bytes{};
    std::size_t view_offset{};
    std::size_t requested_view_bytes{};
    std::size_t bytes_shown{};
    bool view_truncated{};
    BinarySignatureMatch signature_match{BinarySignatureMatch::none};
    BinaryFormat format{BinaryFormat::unknown};
    std::vector<std::string> possible_formats;
    std::vector<BinaryHeaderField> header_fields;
    std::vector<BinaryHexRow> rows;
};

struct BinaryComparisonOptions {
    std::size_t offset{};
    std::size_t maximum_bytes{64U << 10U};
    std::size_t maximum_differences{1'000U};
};

struct BinaryDifference {
    std::size_t offset{};
    std::optional<std::uint8_t> left_byte;
    std::optional<std::uint8_t> right_byte;
};

struct BinaryComparisonReport {
    std::size_t left_size{};
    std::size_t right_size{};
    std::size_t offset{};
    std::size_t bytes_compared{};
    std::size_t difference_count{};
    bool difference_list_truncated{};
    bool comparison_truncated{};
    bool compared_range_equal{};
    // Set only when the compared range covers both inputs from byte zero through EOF.
    std::optional<bool> inputs_identical;
    std::vector<BinaryDifference> differences;
};

struct BinaryRegion {
    std::size_t offset{};
    std::string bytes;
};

// Inspects caller-supplied bytes only. It never opens, modifies, or writes a file. The byte view,
// rows, signature detection, and header interpretations are bounded and deterministic.
[[nodiscard]] OperationResult<BinaryInspectorReport>
inspect_binary_bytes(std::string_view bytes, const BinaryInspectorOptions& options = {},
                     std::stop_token cancellation = {});

// Compares a bounded region of two caller-supplied byte strings. Missing bytes on either side
// count as differences. The result never copies the compared payload.
[[nodiscard]] OperationResult<BinaryComparisonReport>
compare_binary_bytes(std::string_view left, std::string_view right,
                     const BinaryComparisonOptions& options = {}, std::stop_token cancellation = {});

// Copies an explicitly selected bounded region from caller-supplied bytes. The caller owns any
// subsequent persistence; this operation itself never performs file or other I/O.
[[nodiscard]] OperationResult<BinaryRegion> extract_binary_region(std::string_view bytes, std::size_t offset,
                                                                  std::size_t length,
                                                                  std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(BinaryFormat format) noexcept;
[[nodiscard]] std::string_view to_string(BinarySignatureMatch match) noexcept;

} // namespace nudglet::diagnostics
