// SPDX-License-Identifier: GPL-3.0-only
#include "audio_gap_inspector_trim.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::desktop {
namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;

constexpr std::uint32_t kRiffSizeSentinel = std::numeric_limits<std::uint32_t>::max();
constexpr std::size_t kMaximumWaveChunks = 1'024U;

struct DataChunk {
    std::size_t payload{};
    std::size_t padded_end{};
    std::size_t size{};
    std::uint64_t logical_begin{};
    std::size_t output_header{};
    std::size_t retained_size{};
};

[[nodiscard]] OperationError invalid_report(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError unsupported(std::string message) {
    return {OperationErrorCode::unsupported, std::move(message)};
}

[[nodiscard]] std::uint8_t byte_at(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint8_t>(static_cast<unsigned char>(bytes[offset]));
}

[[nodiscard]] std::uint32_t read_u32_le(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(byte_at(bytes, offset)) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 1U)) << 8U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 2U)) << 16U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 3U)) << 24U);
}

[[nodiscard]] std::uint64_t read_u64_le(std::string_view bytes, std::size_t offset) noexcept {
    return static_cast<std::uint64_t>(read_u32_le(bytes, offset)) |
           (static_cast<std::uint64_t>(read_u32_le(bytes, offset + 4U)) << 32U);
}

[[nodiscard]] std::uint32_t read_u32_ordered(std::string_view bytes, std::size_t offset,
                                             bool big_endian) noexcept {
    if (!big_endian) return read_u32_le(bytes, offset);
    return (static_cast<std::uint32_t>(byte_at(bytes, offset)) << 24U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 1U)) << 16U) |
           (static_cast<std::uint32_t>(byte_at(bytes, offset + 2U)) << 8U) |
           static_cast<std::uint32_t>(byte_at(bytes, offset + 3U));
}

void write_u32_ordered(std::string& bytes, std::size_t offset, std::uint32_t value,
                       bool big_endian) noexcept {
    for (std::size_t index = 0U; index < 4U; ++index) {
        const auto shift = big_endian ? (3U - index) * 8U : index * 8U;
        bytes[offset + index] = static_cast<char>((value >> shift) & 0xffU);
    }
}

void write_u64_le(std::string& bytes, std::size_t offset, std::uint64_t value) noexcept {
    for (std::size_t index = 0U; index < 8U; ++index) {
        bytes[offset + index] = static_cast<char>((value >> (index * 8U)) & 0xffU);
    }
}

[[nodiscard]] bool has_fourcc(std::string_view bytes, std::size_t offset,
                              std::string_view fourcc) noexcept {
    return offset <= bytes.size() && bytes.size() - offset >= fourcc.size() &&
           bytes.substr(offset, fourcc.size()) == fourcc;
}

} // namespace

OperationResult<std::string> make_audio_gap_trimmed_wave(
    std::string_view source, const diagnostics::AudioGapInspectorReport& report) {
    if (!report.trim_preview || !report.trim_output_supported) {
        return invalid_report("The analysis report does not authorize a safe new WAV trim.");
    }
    const bool big_endian = has_fourcc(source, 0U, "RIFX");
    const bool rf64 = has_fourcc(source, 0U, "RF64");
    if (source.size() != report.input_bytes || source.size() < 12U ||
        (!has_fourcc(source, 0U, "RIFF") && !big_endian && !rf64) ||
        !has_fourcc(source, 8U, "WAVE")) {
        return invalid_report("The selected bytes do not match the analyzed RIFF-family WAVE input.");
    }
    if (!diagnostics::audio_gap_inspector_report_matches_source(source, report)) {
        return invalid_report("The selected bytes differ from the source used for the trim analysis.");
    }

    std::uint64_t rf64_data_size{};
    std::size_t ds64_payload{};
    std::uint32_t ds64_size{};
    std::uint64_t declared_end_u64{};
    if (rf64) {
        if (read_u32_le(source, 4U) != kRiffSizeSentinel ||
            !has_fourcc(source, 12U, "ds64")) {
            return invalid_report("RF64 must use the size sentinel and begin with a ds64 chunk.");
        }
        ds64_size = read_u32_le(source, 16U);
        ds64_payload = 20U;
        const std::uint64_t ds64_end = static_cast<std::uint64_t>(ds64_payload) + ds64_size;
        if (ds64_size < 28U || ds64_end > source.size() ||
            ds64_end + (ds64_size & 1U) > source.size()) {
            return invalid_report("RF64 ds64 chunk is truncated or shorter than its required fields.");
        }
        const auto table_length = read_u32_le(source, ds64_payload + 24U);
        if (static_cast<std::uint64_t>(table_length) >
            (static_cast<std::uint64_t>(ds64_size) - 28ULL) / 12ULL) {
            return invalid_report("RF64 ds64 size table is truncated.");
        }
        const std::uint64_t riff_size = read_u64_le(source, ds64_payload);
        rf64_data_size = read_u64_le(source, ds64_payload + 8U);
        if (riff_size > std::numeric_limits<std::uint64_t>::max() - 8ULL) {
            return invalid_report("RF64 container size overflows its supported representation.");
        }
        declared_end_u64 = riff_size + 8ULL;
    } else {
        declared_end_u64 = static_cast<std::uint64_t>(read_u32_ordered(source, 4U, big_endian)) + 8ULL;
    }
    if (declared_end_u64 < 12ULL || declared_end_u64 != source.size()) {
        return invalid_report("The RIFF-family WAVE container size is invalid.");
    }
    const auto declared_end = static_cast<std::size_t>(declared_end_u64);

    std::size_t cursor = 12U;
    std::vector<DataChunk> data_chunks;
    std::uint64_t total_data_size{};
    std::size_t total_old_padding{};
    std::string_view first_format_data;
    bool have_format = false;
    std::size_t chunk_count{};
    while (cursor < declared_end) {
        if (declared_end - cursor < 8U || ++chunk_count > kMaximumWaveChunks) {
            return invalid_report("The WAVE chunk layout is truncated or exceeds the supported limit.");
        }
        const std::uint32_t chunk_size_field = read_u32_ordered(source, cursor + 4U, big_endian);
        std::uint64_t chunk_size_u64 = chunk_size_field;
        const bool data_chunk = has_fourcc(source, cursor, "data");
        if (rf64 && data_chunk) {
            if (chunk_size_field != kRiffSizeSentinel) {
                return invalid_report("RF64 data chunks must use the 32-bit size sentinel.");
            }
            chunk_size_u64 = rf64_data_size;
        } else if (rf64 && chunk_size_field == kRiffSizeSentinel) {
            return unsupported("RF64 size-table overrides for non-data chunks are not supported.");
        }

        const std::uint64_t payload_begin_u64 = static_cast<std::uint64_t>(cursor) + 8ULL;
        if (chunk_size_u64 > std::numeric_limits<std::uint64_t>::max() - payload_begin_u64) {
            return invalid_report("A WAVE chunk size overflows its supported representation.");
        }
        const std::uint64_t payload_end_u64 = payload_begin_u64 + chunk_size_u64;
        const std::uint64_t padded_end_u64 = payload_end_u64 + (chunk_size_u64 & 1ULL);
        if (payload_end_u64 > declared_end || padded_end_u64 > declared_end ||
            chunk_size_u64 > std::numeric_limits<std::size_t>::max()) {
            return invalid_report("A WAVE chunk extends beyond the declared container size.");
        }
        if (data_chunk) {
            if (rf64 && !data_chunks.empty()) {
                return unsupported("Multiple RF64 data chunks cannot be trimmed with its single ds64 data-size field.");
            }
            if (chunk_size_u64 > std::numeric_limits<std::uint64_t>::max() - total_data_size) {
                return invalid_report("Combined WAVE data size overflows its supported representation.");
            }
            const auto chunk_size = static_cast<std::size_t>(chunk_size_u64);
            const std::size_t chunk_padding = chunk_size & 1U;
            if (chunk_padding > std::numeric_limits<std::size_t>::max() - total_old_padding) {
                return invalid_report("Combined WAVE padding exceeds its supported representation.");
            }
            total_old_padding += chunk_padding;
            data_chunks.push_back({static_cast<std::size_t>(payload_begin_u64),
                                   static_cast<std::size_t>(padded_end_u64), chunk_size,
                                   total_data_size, 0U, 0U});
            total_data_size += chunk_size_u64;
        } else if (has_fourcc(source, cursor, "fmt ")) {
            if (chunk_size_u64 < 16U) {
                return invalid_report("A WAVE format chunk is shorter than the required fields.");
            }
            const auto current_format = source.substr(static_cast<std::size_t>(payload_begin_u64),
                                                       static_cast<std::size_t>(chunk_size_u64));
            if (have_format && current_format != first_format_data) {
                return unsupported("Repeated WAVE format chunks have conflicting descriptions.");
            }
            if (!have_format) first_format_data = current_format;
            have_format = true;
        }
        cursor = static_cast<std::size_t>(padded_end_u64);
    }
    if (!have_format || data_chunks.empty() || total_data_size != report.sample_data_bytes) {
        return invalid_report("The WAVE data chunk does not match the analyzed sample data.");
    }

    const bool supported_format =
        (report.sample_encoding == diagnostics::AudioSampleEncoding::pcm_unsigned_8 &&
         report.bits_per_sample == 8U) ||
        (report.sample_encoding == diagnostics::AudioSampleEncoding::pcm_signed &&
         (report.bits_per_sample == 16U || report.bits_per_sample == 24U ||
          report.bits_per_sample == 32U)) ||
        (report.sample_encoding == diagnostics::AudioSampleEncoding::ieee_float &&
         (report.bits_per_sample == 32U || report.bits_per_sample == 64U));
    if (!supported_format || report.channels == 0U || report.channels > 32U) {
        return invalid_report("The analysis report contains an unsupported WAVE sample format.");
    }
    const std::uint64_t block_align = static_cast<std::uint64_t>(report.channels) *
                                      static_cast<std::uint64_t>(report.bits_per_sample / 8U);
    if (block_align == 0U || total_data_size % block_align != 0U ||
        total_data_size / block_align != report.frame_count) {
        return invalid_report("The WAVE sample data does not match the analyzed frame count.");
    }
    for (const auto& data_chunk : data_chunks) {
        if (data_chunk.size % block_align != 0U) {
            return invalid_report("A WAVE data chunk ends in a partial interleaved frame.");
        }
    }

    const auto& trim = *report.trim_preview;
    if (trim.retained_start_frame >= trim.retained_end_frame ||
        trim.retained_end_frame > report.frame_count ||
        trim.retained_end_frame > std::numeric_limits<std::uint64_t>::max() / block_align) {
        return invalid_report("The trim preview contains an invalid retained frame range.");
    }
    const std::uint64_t trim_begin_u64 = trim.retained_start_frame * block_align;
    const std::uint64_t trim_end_u64 = trim.retained_end_frame * block_align;
    if (trim_end_u64 > total_data_size || trim_begin_u64 > trim_end_u64) {
        return invalid_report("The trim preview extends beyond the bounded WAVE sample data.");
    }
    const std::uint64_t retained_size_u64 = trim_end_u64 - trim_begin_u64;
    if (retained_size_u64 > std::numeric_limits<std::size_t>::max()) {
        return unsupported("The retained WAVE sample data exceeds the addressable output size.");
    }
    const auto retained_size = static_cast<std::size_t>(retained_size_u64);
    if (total_data_size > source.size() || total_old_padding > source.size() - total_data_size) {
        return invalid_report("The resulting WAVE container size cannot be represented safely.");
    }
    std::size_t total_new_padding{};
    for (auto& data_chunk : data_chunks) {
        const std::uint64_t chunk_end = data_chunk.logical_begin + data_chunk.size;
        const std::uint64_t retained_begin = std::max(trim_begin_u64, data_chunk.logical_begin);
        const std::uint64_t retained_end = std::min(trim_end_u64, chunk_end);
        data_chunk.retained_size = retained_end > retained_begin
            ? static_cast<std::size_t>(retained_end - retained_begin)
            : 0U;
        if ((data_chunk.retained_size & 1U) >
            std::numeric_limits<std::size_t>::max() - total_new_padding) {
            return unsupported("The resulting WAVE padding exceeds the addressable output size.");
        }
        total_new_padding += data_chunk.retained_size & 1U;
    }
    const std::size_t total_data_size_size = static_cast<std::size_t>(total_data_size);
    const std::size_t base_size = source.size() - total_data_size_size - total_old_padding;
    if (retained_size > std::numeric_limits<std::size_t>::max() - base_size ||
        total_new_padding > std::numeric_limits<std::size_t>::max() - base_size - retained_size) {
        return unsupported("The resulting WAVE container exceeds the addressable output size.");
    }
    const std::size_t output_size = base_size + retained_size + total_new_padding;
    if (!rf64 && (output_size < 8U || output_size - 8U > kRiffSizeSentinel ||
                  std::any_of(data_chunks.begin(), data_chunks.end(), [](const auto& chunk) {
                      return chunk.retained_size > kRiffSizeSentinel;
                  }))) {
        return unsupported("The trimmed RIFF-family WAVE exceeds its 32-bit size limit.");
    }

    std::string trimmed(source.data(), 12U);
    trimmed.reserve(output_size);
    std::size_t source_cursor = 12U;
    for (auto& data_chunk : data_chunks) {
        trimmed.append(source.data() + source_cursor, data_chunk.payload - source_cursor);
        data_chunk.output_header = trimmed.size() - 8U;
        const std::uint64_t retained_begin = std::max(trim_begin_u64, data_chunk.logical_begin);
        const std::size_t within_chunk = data_chunk.retained_size == 0U
            ? 0U : static_cast<std::size_t>(retained_begin - data_chunk.logical_begin);
        trimmed.append(source.data() + data_chunk.payload + within_chunk,
                       data_chunk.retained_size);
        if ((data_chunk.retained_size & 1U) != 0U) trimmed.push_back('\0');
        source_cursor = data_chunk.padded_end;
    }
    trimmed.append(source.data() + source_cursor, source.size() - source_cursor);
    if (trimmed.size() != output_size) {
        return OperationError{OperationErrorCode::internal_error,
                              "The trimmed WAVE output size did not match its checked layout."};
    }

    if (rf64) {
        write_u64_le(trimmed, ds64_payload, static_cast<std::uint64_t>(trimmed.size() - 8U));
        write_u64_le(trimmed, ds64_payload + 8U, retained_size_u64);
        write_u64_le(trimmed, ds64_payload + 16U,
                     trim.retained_end_frame - trim.retained_start_frame);
    } else {
        for (const auto& data_chunk : data_chunks) {
            write_u32_ordered(trimmed, data_chunk.output_header + 4U,
                              static_cast<std::uint32_t>(data_chunk.retained_size), big_endian);
        }
        write_u32_ordered(trimmed, 4U, static_cast<std::uint32_t>(trimmed.size() - 8U), big_endian);
    }
    return trimmed;
}

} // namespace nudglet::desktop
