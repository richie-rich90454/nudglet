// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kExifTimestampCorrectorMaximumImageBytes = 32U << 20U;
inline constexpr std::size_t kExifTimestampCorrectorMaximumBatchItems = 256U;
inline constexpr std::size_t kExifTimestampCorrectorMaximumBatchBytes = 256U << 20U;

struct ExifTimestampCorrectionOptions {
    // Used only when a timestamp has no corresponding EXIF OffsetTime tag. If absent, that
    // timestamp is ambiguous and is left unchanged with an error in its per-image result.
    std::optional<int> source_timezone_offset_minutes;
    // If absent, each timestamp keeps its effective source offset. A requested destination
    // offset must be representable by an existing corresponding OffsetTime tag.
    std::optional<int> target_timezone_offset_minutes;
    // Explicit fixed-minute DST corrections, in addition to EXIF/fallback source offset and
    // requested target offset. These values apply uniformly to every selected timestamp; the
    // corrector does not infer a region, historical rule, transition instant, DST gap, or overlap.
    // If a batch spans a DST transition, split it and provide the correct explicit offsets for
    // each group to preserve local wall time semantics.
    int source_daylight_saving_adjustment_minutes{};
    int target_daylight_saving_adjustment_minutes{};
    // A positive camera drift means the camera clock ran fast and is subtracted from the time.
    std::int64_t camera_clock_drift_seconds{};
    // Signed elapsed-time correction applied after drift; date corrections are 24-hour shifts.
    std::int64_t correction_seconds{};
    std::int64_t date_correction_days{};
    // May lower the hard image-size bound but cannot raise it.
    std::size_t maximum_image_bytes{kExifTimestampCorrectorMaximumImageBytes};
};

struct ExifTimestampImageInput {
    std::string id;
    std::vector<std::byte> bytes;
};

enum class ExifTimestampImageFormat { unknown, jpeg, tiff, png, webp };

enum class ExifTimestampImageStatus { corrected, unchanged, failed, cancelled };

struct ExifTimestampChangeRecord {
    // Stable tag descriptions: DateTime, DateTimeOriginal, DateTimeDigitized.
    std::string_view field;
    // Byte locations refer to the exact source image and are protected by the source/output hashes.
    std::uint64_t timestamp_byte_offset{};
    std::string before_timestamp;
    std::string after_timestamp;
    std::optional<std::uint64_t> offset_byte_offset;
    std::optional<std::string> before_offset;
    std::optional<std::string> after_offset;
    int source_offset_minutes{};
    int target_offset_minutes{};
};

struct ExifTimestampImageReport {
    std::string id;
    // Detected from container bytes, not inferred from the user-supplied filename.
    ExifTimestampImageFormat format{ExifTimestampImageFormat::unknown};
    ExifTimestampImageStatus status{ExifTimestampImageStatus::failed};
    std::size_t input_bytes{};
    std::size_t output_bytes{};
    std::size_t changed_timestamp_count{};
    std::string error;
    std::string source_sha256;
    std::string corrected_sha256;
    // Complete corrected image in memory; source bytes are never modified by the operation.
    std::vector<std::byte> corrected_bytes;
    std::vector<ExifTimestampChangeRecord> changes;
    // True only after byte comparison confirmed every byte outside changed date/offset payloads
    // and affected container checksums is identical, and reparsing confirmed corrected values.
    bool unrelated_bytes_preserved{};
    bool corrected_values_verified{};
};

struct ExifTimestampBatchReport {
    std::vector<ExifTimestampImageReport> images;
    std::size_t corrected_count{};
    std::size_t unchanged_count{};
    std::size_t failed_count{};
    std::size_t cancelled_count{};
};

// Corrects bounded JPEG, standalone TIFF, PNG eXIf, and WebP EXIF date fields in memory.
// Supported date fields are TIFF/IFD0 DateTime and EXIF DateTimeOriginal/DateTimeDigitized.
// Timestamps are converted through UTC using explicit numeric offsets and user-specified fixed
// DST adjustments; regional timezone rules are never guessed. PNG chunk checksums are validated
// and refreshed when its eXIf chunk changes. HEIF/AVIF, XMP-only dates, GPSDateStamp/GPSTimeStamp,
// malformed/ambiguous EXIF, and insertion of missing EXIF tags are unsupported. Only fixed-length
// ASCII timestamp/offset value bytes and affected PNG checksums may change; all other image bytes,
// including GPS and opaque metadata blocks, are verified unchanged.
[[nodiscard]] OperationResult<ExifTimestampBatchReport>
correct_exif_timestamps_batch(const std::vector<ExifTimestampImageInput>& images,
                              const ExifTimestampCorrectionOptions& options = {},
                              std::stop_token cancellation = {});

// Reverses one image report only when the supplied bytes still have the recorded corrected SHA-256
// and every recorded value is unchanged. The restored output must hash to the original SHA-256.
[[nodiscard]] OperationResult<std::vector<std::byte>>
reverse_exif_timestamp_changes(const ExifTimestampImageReport& report,
                               const std::vector<std::byte>& corrected_bytes);

// Creates a corrected image without ever replacing an existing path, then flushes and reads back
// the created file to verify exact bytes and SHA-256. The caller must still present the report and
// obtain any user approval required by its workflow before calling this function.
[[nodiscard]] OperationResult<bool>
write_exif_timestamp_output_no_overwrite(const ExifTimestampImageReport& report,
                                         const std::filesystem::path& destination);

[[nodiscard]] std::string_view to_string(ExifTimestampImageStatus status) noexcept;
[[nodiscard]] std::string_view to_string(ExifTimestampImageFormat format) noexcept;
[[nodiscard]] std::string_view file_extension(ExifTimestampImageFormat format) noexcept;

} // namespace nudglet::diagnostics
