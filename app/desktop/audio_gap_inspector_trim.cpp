// SPDX-License-Identifier: GPL-3.0-only
#include "audio_gap_inspector_trim.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace nudglet::desktop {
namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;

[[nodiscard]] OperationError invalid_report(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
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

void write_u32_le(std::string& bytes, std::size_t offset, std::uint32_t value) noexcept {
    for (std::size_t index = 0U; index < 4U; ++index) {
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
    if (source.size() != report.input_bytes || source.size() < 12U ||
        !has_fourcc(source, 0U, "RIFF") || !has_fourcc(source, 8U, "WAVE")) {
        return invalid_report("The selected bytes do not match the analyzed RIFF/WAVE input.");
    }
    if (!diagnostics::audio_gap_inspector_report_matches_source(source, report)) {
        return invalid_report("The selected bytes differ from the source used for the trim analysis.");
    }

    const std::uint64_t declared_end_u64 = static_cast<std::uint64_t>(read_u32_le(source, 4U)) + 8ULL;
    if (declared_end_u64 < 12ULL || declared_end_u64 != source.size()) {
        return invalid_report("The RIFF/WAVE container size is invalid.");
    }
    const auto declared_end = static_cast<std::size_t>(declared_end_u64);
    std::size_t cursor = 12U;
    std::size_t data_header = std::string::npos;
    std::size_t data_begin = std::string::npos;
    std::size_t data_padded_end = std::string::npos;
    std::size_t data_size{};
    std::size_t chunk_count{};
    while (cursor < declared_end) {
        if (declared_end - cursor < 8U || ++chunk_count > 1'024U) {
            return invalid_report("The RIFF/WAVE chunk layout is truncated or exceeds the supported limit.");
        }
        const std::uint32_t chunk_size_u32 = read_u32_le(source, cursor + 4U);
        const std::uint64_t payload_begin_u64 = static_cast<std::uint64_t>(cursor) + 8ULL;
        const std::uint64_t payload_end_u64 = payload_begin_u64 + chunk_size_u32;
        const std::uint64_t padded_end_u64 = payload_end_u64 + (chunk_size_u32 & 1U);
        if (payload_end_u64 > declared_end || padded_end_u64 > declared_end) {
            return invalid_report("A RIFF/WAVE chunk extends beyond the declared container size.");
        }
        if (has_fourcc(source, cursor, "data")) {
            if (data_header != std::string::npos) {
                return invalid_report("Multiple WAVE data chunks cannot be safely trimmed.");
            }
            data_header = cursor;
            data_begin = static_cast<std::size_t>(payload_begin_u64);
            data_padded_end = static_cast<std::size_t>(padded_end_u64);
            data_size = static_cast<std::size_t>(chunk_size_u32);
        }
        cursor = static_cast<std::size_t>(padded_end_u64);
    }
    if (data_header == std::string::npos || data_size != report.sample_data_bytes) {
        return invalid_report("The WAVE data chunk does not match the analyzed sample data.");
    }

    const std::uint64_t block_align = static_cast<std::uint64_t>(report.channels) *
                                      static_cast<std::uint64_t>(report.bits_per_sample / 8U);
    const auto& trim = *report.trim_preview;
    if (block_align == 0U || trim.retained_start_frame >= trim.retained_end_frame ||
        trim.retained_end_frame > report.frame_count ||
        trim.retained_end_frame > std::numeric_limits<std::uint64_t>::max() / block_align) {
        return invalid_report("The trim preview contains an invalid retained frame range.");
    }
    const std::uint64_t trim_begin_u64 = trim.retained_start_frame * block_align;
    const std::uint64_t trim_end_u64 = trim.retained_end_frame * block_align;
    if (trim_end_u64 > data_size || trim_begin_u64 > trim_end_u64 ||
        trim_end_u64 - trim_begin_u64 > std::numeric_limits<std::uint32_t>::max()) {
        return invalid_report("The trim preview extends beyond the bounded WAVE sample data.");
    }

    const auto trim_begin = static_cast<std::size_t>(trim_begin_u64);
    const auto retained_size = static_cast<std::size_t>(trim_end_u64 - trim_begin_u64);
    const std::size_t old_padding = data_size & 1U;
    if (source.size() < data_padded_end || data_padded_end > source.size() ||
        source.size() - data_size < retained_size ||
        source.size() - data_size > std::numeric_limits<std::size_t>::max() - (retained_size & 1U)) {
        return invalid_report("The resulting WAVE container size cannot be represented safely.");
    }
    const std::size_t output_size = source.size() - data_size - old_padding + retained_size +
                                    (retained_size & 1U);
    if (output_size < 8U || output_size - 8U > std::numeric_limits<std::uint32_t>::max()) {
        return OperationError{OperationErrorCode::unsupported,
                              "The trimmed WAVE container exceeds the RIFF 32-bit size limit."};
    }

    std::string trimmed;
    trimmed.reserve(output_size);
    trimmed.append(source.data(), data_begin);
    trimmed.append(source.data() + data_begin + trim_begin, retained_size);
    if ((retained_size & 1U) != 0U) trimmed.push_back('\0');
    trimmed.append(source.data() + data_padded_end, source.size() - data_padded_end);
    if (trimmed.size() != output_size) {
        return OperationError{OperationErrorCode::internal_error,
                              "The trimmed WAVE output size did not match its checked layout."};
    }
    write_u32_le(trimmed, data_header + 4U, static_cast<std::uint32_t>(retained_size));
    write_u32_le(trimmed, 4U, static_cast<std::uint32_t>(trimmed.size() - 8U));
    return trimmed;
}

} // namespace nudglet::desktop
