// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/raster_pdf_encoder.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

namespace nudglet::diagnostics {
namespace {

[[nodiscard]] OperationError fail(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return fail(OperationErrorCode::cancelled, "Raster PDF encoding was cancelled.");
}

[[nodiscard]] bool append(std::vector<std::uint8_t>& output, std::string_view bytes,
                          std::size_t maximum_bytes) {
    if (output.size() > maximum_bytes || bytes.size() > maximum_bytes - output.size()) return false;
    output.insert(output.end(), bytes.begin(), bytes.end());
    return true;
}

[[nodiscard]] bool append_pdf_number(std::string& output, double value) {
    if (!std::isfinite(value) || std::abs(value) > 20'000.0) return false;
    std::array<char, 64U> buffer{};
    const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value,
                                         std::chars_format::fixed, 6);
    if (converted.ec != std::errc{}) return false;
    std::string_view digits(buffer.data(), static_cast<std::size_t>(converted.ptr - buffer.data()));
    while (digits.size() > 1U && digits.back() == '0') digits.remove_suffix(1U);
    if (!digits.empty() && digits.back() == '.') digits.remove_suffix(1U);
    if (digits.empty() || digits == "-0") digits = "0";
    output.append(digits);
    return true;
}

struct ZlibStream final {
    z_stream value{};
    bool initialized{};
    ~ZlibStream() { if (initialized) deflateEnd(&value); }
    ZlibStream() = default;
    ZlibStream(const ZlibStream&) = delete;
    ZlibStream& operator=(const ZlibStream&) = delete;
};

[[nodiscard]] OperationResult<std::size_t> compress_page_to_pdf(
    const RasterPdfPageView& page, const RasterPdfEncoderOptions& options,
    std::vector<std::uint8_t>& output, std::size_t maximum_output_bytes,
    std::stop_token cancellation) {
    const auto rgb_row_bytes = static_cast<std::size_t>(page.source_width) * 3U;
    std::vector<std::uint8_t> rgb_row(rgb_row_bytes);
    std::size_t compressed_bytes = 0U;
    ZlibStream stream;
    if (deflateInit(&stream.value, Z_DEFAULT_COMPRESSION) != Z_OK) {
        return fail(OperationErrorCode::internal_error, "The PDF image compressor could not be initialized.");
    }
    stream.initialized = true;
    std::array<std::uint8_t, 64U << 10U> output_chunk{};
    const auto drain = [&](int flush) -> bool {
        int status = Z_OK;
        do {
            if (cancellation.stop_requested()) return false;
            stream.value.next_out = output_chunk.data();
            stream.value.avail_out = static_cast<uInt>(output_chunk.size());
            status = deflate(&stream.value, flush);
            if (status != Z_OK && status != Z_STREAM_END) return false;
            if (cancellation.stop_requested()) return false;
            const auto produced = output_chunk.size() - stream.value.avail_out;
            if (output.size() > maximum_output_bytes || produced > maximum_output_bytes - output.size()) return false;
            output.insert(output.end(), output_chunk.begin(),
                          output_chunk.begin() + static_cast<std::ptrdiff_t>(produced));
            compressed_bytes += produced;
        } while (flush == Z_FINISH ? status != Z_STREAM_END
                                   : (stream.value.avail_out == 0U || stream.value.avail_in != 0U));
        return flush != Z_FINISH || status == Z_STREAM_END;
    };

    for (std::uint32_t row = 0U; row < page.source_height; ++row) {
        if (cancellation.stop_requested()) return cancelled();
        const auto source_row = static_cast<std::size_t>(page.source_y + row) * page.row_stride +
                                static_cast<std::size_t>(page.source_x) * 4U;
        for (std::uint32_t column = 0U; column < page.source_width; ++column) {
            if ((column & 0x0fffU) == 0U && cancellation.stop_requested()) return cancelled();
            const auto source_offset = source_row + static_cast<std::size_t>(column) * 4U;
            const auto destination_offset = static_cast<std::size_t>(column) * 3U;
            const auto alpha = static_cast<std::uint32_t>(page.rgba8[source_offset + 3U]);
            const auto inverse_alpha = 255U - alpha;
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                const auto foreground = static_cast<std::uint32_t>(page.rgba8[source_offset + channel]);
                const auto background = static_cast<std::uint32_t>(options.opaque_background[channel]);
                rgb_row[destination_offset + channel] = static_cast<std::uint8_t>(
                    (foreground * alpha + background * inverse_alpha + 127U) / 255U);
            }
        }
        stream.value.next_in = rgb_row.data();
        stream.value.avail_in = static_cast<uInt>(rgb_row.size());
        if (!drain(Z_NO_FLUSH)) {
            if (cancellation.stop_requested()) return cancelled();
            return fail(OperationErrorCode::io_error, "A compressed PDF image exceeds the output byte limit.");
        }
    }
    if (cancellation.stop_requested()) return cancelled();
    if (!drain(Z_FINISH)) {
        if (cancellation.stop_requested()) return cancelled();
        return fail(OperationErrorCode::io_error, "A compressed PDF image exceeds the output byte limit.");
    }
    return compressed_bytes;
}

} // namespace

OperationResult<std::vector<std::uint8_t>> encode_raster_pdf(
    std::span<const RasterPdfPageView> pages, const RasterPdfEncoderOptions& options,
    std::stop_token cancellation) {
    if (cancellation.stop_requested()) return cancelled();
    if (pages.empty() || pages.size() > kRasterPdfEncoderMaximumPages || options.maximum_pages == 0U ||
        options.maximum_pages > kRasterPdfEncoderMaximumPages || pages.size() > options.maximum_pages ||
        options.maximum_output_bytes == 0U ||
        options.maximum_output_bytes > kRasterPdfEncoderMaximumOutputBytes ||
        options.maximum_total_pixels == 0U ||
        options.maximum_total_pixels > kRasterPdfEncoderMaximumTotalPixels) {
        return fail(OperationErrorCode::invalid_input, "Raster PDF pages or encoding limits are outside supported bounds.");
    }

    std::size_t total_pixels = 0U;
    for (const auto& page : pages) {
        if (cancellation.stop_requested()) return cancelled();
        if (page.image_width == 0U || page.image_height == 0U ||
            page.image_width > kRasterPdfEncoderMaximumDimension ||
            page.image_height > kRasterPdfEncoderMaximumDimension ||
            page.source_width == 0U || page.source_height == 0U ||
            page.source_width > kRasterPdfEncoderMaximumPageDimension ||
            page.source_height > kRasterPdfEncoderMaximumPageDimension ||
            page.source_width > page.image_width || page.source_height > page.image_height ||
            page.source_x > page.image_width - page.source_width ||
            page.source_y > page.image_height - page.source_height) {
            return fail(OperationErrorCode::invalid_input, "A raster PDF page slice is outside image bounds.");
        }
        const auto image_width = static_cast<std::size_t>(page.image_width);
        const auto image_height = static_cast<std::size_t>(page.image_height);
        if (image_width > std::numeric_limits<std::size_t>::max() / 4U ||
            page.row_stride < image_width * 4U ||
            image_height > std::numeric_limits<std::size_t>::max() / page.row_stride ||
            page.rgba8.size() < page.row_stride * image_height) {
            return fail(OperationErrorCode::invalid_input, "A raster PDF page has an invalid RGBA8 buffer or row stride.");
        }
        if (image_width > kRasterPdfEncoderMaximumTotalPixels / image_height) {
            return fail(OperationErrorCode::invalid_input, "Raster PDF source image exceeds the pixel limit.");
        }
        const auto image_pixels = image_width * image_height;
        const auto page_pixels = static_cast<std::size_t>(page.source_width) * page.source_height;
        if (image_pixels > kRasterPdfEncoderMaximumTotalPixels ||
            page_pixels > kRasterPdfEncoderMaximumPagePixels ||
            page_pixels > options.maximum_total_pixels - std::min(total_pixels, options.maximum_total_pixels)) {
            return fail(OperationErrorCode::invalid_input, "Raster PDF image pixels exceed the configured work limit.");
        }
        total_pixels += page_pixels;
        const double page_width = page.page_width_points;
        const double page_height = page.page_height_points;
        const double content_x = page.content_x_points;
        const double content_y = page.content_y_points;
        const double content_width = page.content_width_points;
        const double content_height = page.content_height_points;
        if (!std::isfinite(page_width) || !std::isfinite(page_height) ||
            !std::isfinite(content_x) || !std::isfinite(content_y) ||
            !std::isfinite(content_width) || !std::isfinite(content_height) ||
            page_width <= 0.0 || page_height <= 0.0 ||
            page_width > 20'000.0 || page_height > 20'000.0 ||
            content_x < 0.0 || content_y < 0.0 || content_width <= 0.0 || content_height <= 0.0 ||
            content_x > page_width || content_width > page_width - content_x ||
            content_y > page_height || content_height > page_height - content_y) {
            return fail(OperationErrorCode::invalid_input, "Raster PDF page geometry is invalid or outside its page.");
        }
    }

    const auto object_count = 2U + pages.size() * 4U;
    std::vector<std::size_t> offsets(object_count + 1U, 0U);
    std::vector<std::uint8_t> output;
    output.reserve(std::min<std::size_t>(options.maximum_output_bytes, 64U << 10U));
    constexpr std::array<std::uint8_t, 15U> header{
        '%', 'P', 'D', 'F', '-', '1', '.', '7', '\n', '%', 0xe2U, 0xe3U, 0xcfU, 0xd3U, '\n'};
    if (!append(output, std::string_view(reinterpret_cast<const char*>(header.data()), header.size()),
                options.maximum_output_bytes)) {
        return fail(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
    }
    const auto begin_object = [&](std::size_t number) {
        offsets[number] = output.size();
        return append(output, std::to_string(number) + " 0 obj\n", options.maximum_output_bytes);
    };
    if (!begin_object(1U) || !append(output, "<< /Type /Catalog /Pages 2 0 R >>\nendobj\n", options.maximum_output_bytes)) {
        return fail(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
    }
    if (!begin_object(2U) ||
        !append(output, "<< /Type /Pages /Count " + std::to_string(pages.size()) + " /Kids [",
                options.maximum_output_bytes)) {
        return fail(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
    }
    for (std::size_t index = 0U; index < pages.size(); ++index) {
        if (cancellation.stop_requested()) return cancelled();
        const auto page_object = 3U + index * 4U;
        if (!append(output, std::to_string(page_object) + " 0 R ", options.maximum_output_bytes)) {
            return fail(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
        }
    }
    if (!append(output, "] >>\nendobj\n", options.maximum_output_bytes)) {
        return fail(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
    }

    for (std::size_t index = 0U; index < pages.size(); ++index) {
        if (cancellation.stop_requested()) return cancelled();
        const auto& page = pages[index];
        const auto page_object = 3U + index * 4U;
        const auto image_object = page_object + 1U;
        const auto content_object = page_object + 2U;
        const auto image_length_object = page_object + 3U;
        std::string page_dictionary = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 ";
        if (!append_pdf_number(page_dictionary, page.page_width_points)) {
            return fail(OperationErrorCode::invalid_input, "A PDF page width is not representable.");
        }
        page_dictionary.push_back(' ');
        if (!append_pdf_number(page_dictionary, page.page_height_points)) {
            return fail(OperationErrorCode::invalid_input, "A PDF page height is not representable.");
        }
        page_dictionary += "] /Resources << /XObject << /Im0 " + std::to_string(image_object) +
                           " 0 R >> >> /Contents " + std::to_string(content_object) + " 0 R >>\nendobj\n";
        if (!begin_object(page_object) || !append(output, page_dictionary, options.maximum_output_bytes)) {
            return fail(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
        }
        const std::string image_dictionary = "<< /Type /XObject /Subtype /Image /Width " +
            std::to_string(page.source_width) + " /Height " + std::to_string(page.source_height) +
            " /ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /FlateDecode /Length " +
            std::to_string(image_length_object) + " 0 R >>\nstream\n";
        if (!begin_object(image_object) || !append(output, image_dictionary, options.maximum_output_bytes)) {
            return fail(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
        }
        const auto compressed_result = compress_page_to_pdf(
            page, options, output, options.maximum_output_bytes, cancellation);
        if (const auto* error = std::get_if<OperationError>(&compressed_result)) return *error;
        const auto compressed_bytes = std::get<std::size_t>(compressed_result);
        if (!append(output, "\nendstream\nendobj\n", options.maximum_output_bytes) ||
            !begin_object(image_length_object) ||
            !append(output, std::to_string(compressed_bytes) + "\nendobj\n", options.maximum_output_bytes)) {
            return fail(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
        }

        std::string content = "q\n";
        if (!append_pdf_number(content, page.content_width_points)) {
            return fail(OperationErrorCode::invalid_input, "A PDF content width is not representable.");
        }
        content += " 0 0 ";
        if (!append_pdf_number(content, page.content_height_points)) {
            return fail(OperationErrorCode::invalid_input, "A PDF content height is not representable.");
        }
        content.push_back(' ');
        if (!append_pdf_number(content, page.content_x_points)) {
            return fail(OperationErrorCode::invalid_input, "A PDF content X position is not representable.");
        }
        content.push_back(' ');
        if (!append_pdf_number(content, page.content_y_points)) {
            return fail(OperationErrorCode::invalid_input, "A PDF content Y position is not representable.");
        }
        content += " cm\n/Im0 Do\nQ\n";
        const std::string content_dictionary = "<< /Length " + std::to_string(content.size()) + " >>\nstream\n";
        if (!begin_object(content_object) || !append(output, content_dictionary, options.maximum_output_bytes) ||
            !append(output, content, options.maximum_output_bytes) ||
            !append(output, "endstream\nendobj\n", options.maximum_output_bytes)) {
            return fail(OperationErrorCode::io_error, "PDF output exceeds the configured byte limit.");
        }
    }

    if (cancellation.stop_requested()) return cancelled();
    const auto xref_offset = output.size();
    if (!append(output, "xref\n0 " + std::to_string(object_count + 1U) + "\n0000000000 65535 f \n",
                options.maximum_output_bytes)) {
        return fail(OperationErrorCode::io_error, "PDF cross-reference exceeds the configured byte limit.");
    }
    for (std::size_t object = 1U; object <= object_count; ++object) {
        if (cancellation.stop_requested()) return cancelled();
        const auto offset = offsets[object];
        if (offset > 9'999'999'999ULL) {
            return fail(OperationErrorCode::io_error, "PDF cross-reference offsets exceed the classic table limit.");
        }
        std::string entry = std::to_string(offset);
        if (entry.size() > 10U) {
            return fail(OperationErrorCode::io_error, "PDF cross-reference offsets exceed the classic table limit.");
        }
        entry.insert(entry.begin(), 10U - entry.size(), '0');
        entry += " 00000 n \n";
        if (!append(output, entry, options.maximum_output_bytes)) {
            return fail(OperationErrorCode::io_error, "PDF cross-reference exceeds the configured byte limit.");
        }
    }
    const std::string trailer = "trailer\n<< /Size " + std::to_string(object_count + 1U) +
        " /Root 1 0 R >>\nstartxref\n" + std::to_string(xref_offset) + "\n%%EOF\n";
    if (!append(output, trailer, options.maximum_output_bytes)) {
        return fail(OperationErrorCode::io_error, "PDF trailer exceeds the configured byte limit.");
    }
    return output;
}

} // namespace nudglet::diagnostics
