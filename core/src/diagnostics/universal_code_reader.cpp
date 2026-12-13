// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/universal_code_reader.h"

#include <ZXing/BarcodeFormat.h>
#include <ZXing/ReadBarcode.h>
#include <ZXing/ReaderOptions.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

using Field = std::pair<std::string, std::string>;

[[nodiscard]] unsigned char uchar(char value) noexcept {
    return static_cast<unsigned char>(value);
}

[[nodiscard]] char ascii_lower(char value) noexcept {
    if (value >= 'A' && value <= 'Z') {
        return static_cast<char>(value - 'A' + 'a');
    }
    return value;
}

[[nodiscard]] char ascii_upper(char value) noexcept {
    if (value >= 'a' && value <= 'z') {
        return static_cast<char>(value - 'a' + 'A');
    }
    return value;
}

[[nodiscard]] bool starts_with_ascii_case_insensitive(std::string_view text,
                                                       std::string_view prefix) noexcept {
    if (text.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0U; i < prefix.size(); ++i) {
        if (ascii_lower(text[i]) != ascii_lower(prefix[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool is_valid_utf8(std::string_view text) noexcept {
    std::size_t i = 0U;
    while (i < text.size()) {
        const auto first = uchar(text[i]);
        if (first <= 0x7FU) {
            ++i;
            continue;
        }

        std::size_t continuation_count = 0U;
        std::uint32_t codepoint = 0U;
        if (first >= 0xC2U && first <= 0xDFU) {
            continuation_count = 1U;
            codepoint = first & 0x1FU;
        } else if (first >= 0xE0U && first <= 0xEFU) {
            continuation_count = 2U;
            codepoint = first & 0x0FU;
        } else if (first >= 0xF0U && first <= 0xF4U) {
            continuation_count = 3U;
            codepoint = first & 0x07U;
        } else {
            return false;
        }
        if (continuation_count > text.size() - i - 1U) {
            return false;
        }
        for (std::size_t j = 1U; j <= continuation_count; ++j) {
            const auto next = uchar(text[i + j]);
            if ((next & 0xC0U) != 0x80U) {
                return false;
            }
            codepoint = (codepoint << 6U) | (next & 0x3FU);
        }
        if ((continuation_count == 2U && codepoint < 0x800U) ||
            (continuation_count == 3U && codepoint < 0x10000U) ||
            (codepoint >= 0xD800U && codepoint <= 0xDFFFU) || codepoint > 0x10FFFFU) {
            return false;
        }
        i += continuation_count + 1U;
    }
    return true;
}

[[nodiscard]] std::string ascii_upper_copy(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (const char value : text) {
        result.push_back(ascii_upper(value));
    }
    return result;
}

// Parses escaped key:value; records used by Wi-Fi QR payloads and MECARD. A final double
// semicolon is required so incomplete payloads are not presented as complete contact/network data.
[[nodiscard]] std::optional<std::vector<Field>> parse_semicolon_record(std::string_view text,
                                                                       std::size_t offset) {
    if (text.size() > kUniversalCodeReaderMaximumPayloadBytes || offset > text.size()) {
        return std::nullopt;
    }

    std::vector<Field> fields;
    fields.reserve(8U);
    std::size_t cursor = offset;
    bool terminated = false;
    while (cursor < text.size() && fields.size() < kUniversalCodeReaderMaximumParsedFields) {
        if (text[cursor] == ';') {
            if (cursor + 1U < text.size() && text[cursor + 1U] == ';') {
                cursor += 2U;
                terminated = true;
                break;
            }
            return std::nullopt;
        }

        const std::size_t key_start = cursor;
        while (cursor < text.size() && text[cursor] != ':' && text[cursor] != ';') {
            ++cursor;
        }
        if (cursor >= text.size() || text[cursor] != ':' || cursor == key_start ||
            cursor - key_start > 32U) {
            return std::nullopt;
        }
        std::string key = ascii_upper_copy(text.substr(key_start, cursor - key_start));
        ++cursor;

        std::string value;
        value.reserve(32U);
        bool value_terminated = false;
        while (cursor < text.size()) {
            const char current = text[cursor++];
            if (current == '\\') {
                if (cursor >= text.size()) {
                    return std::nullopt;
                }
                if (value.size() >= 65'536U) {
                    return std::nullopt;
                }
                value.push_back(text[cursor++]);
            } else if (current == ';') {
                value_terminated = true;
                break;
            } else {
                if (value.size() >= 65'536U) {
                    return std::nullopt;
                }
                value.push_back(current);
            }
        }
        if (!value_terminated) {
            return std::nullopt;
        }
        fields.emplace_back(std::move(key), std::move(value));

        if (cursor < text.size() && text[cursor] == ';') {
            ++cursor;
            terminated = true;
            break;
        }
    }
    if (!terminated || fields.size() >= kUniversalCodeReaderMaximumParsedFields) {
        return std::nullopt;
    }
    while (cursor < text.size() && (text[cursor] == '\r' || text[cursor] == '\n' || text[cursor] == ' ' ||
                                    text[cursor] == '\t')) {
        ++cursor;
    }
    if (cursor != text.size()) {
        return std::nullopt;
    }
    return fields;
}

[[nodiscard]] std::optional<DecodedWifiPayload> parse_wifi(std::string_view text) {
    constexpr std::string_view prefix = "WIFI:";
    if (!starts_with_ascii_case_insensitive(text, prefix)) {
        return std::nullopt;
    }
    const auto fields = parse_semicolon_record(text, prefix.size());
    if (!fields) {
        return std::nullopt;
    }

    DecodedWifiPayload wifi;
    bool has_ssid = false;
    bool has_authentication = false;
    bool has_password = false;
    bool has_hidden = false;
    for (const auto& [key, value] : *fields) {
        if (key == "S") {
            if (has_ssid) {
                return std::nullopt;
            }
            wifi.ssid = value;
            has_ssid = true;
        } else if (key == "T") {
            if (has_authentication) {
                return std::nullopt;
            }
            wifi.authentication = value;
            has_authentication = true;
        } else if (key == "P") {
            if (has_password) {
                return std::nullopt;
            }
            wifi.password = value;
            has_password = true;
        } else if (key == "H") {
            if (has_hidden || (value != "true" && value != "false" && value != "1" && value != "0")) {
                return std::nullopt;
            }
            wifi.hidden = value == "true" || value == "1";
            has_hidden = true;
        }
    }
    if (!has_ssid) {
        return std::nullopt;
    }
    return wifi;
}

[[nodiscard]] std::string unescape_vcard_value(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (std::size_t i = 0U; i < value.size(); ++i) {
        if (value[i] == '\\' && i + 1U < value.size()) {
            const char escaped = value[++i];
            if (escaped == 'n' || escaped == 'N') {
                result.push_back('\n');
            } else {
                result.push_back(escaped);
            }
        } else {
            result.push_back(value[i]);
        }
    }
    return result;
}

void add_contact_value(ContactCodePayload& contact, std::string_view field, std::string value) {
    if (value.empty()) {
        return;
    }
    if (field == "FN" || field == "N") {
        contact.names.push_back(std::move(value));
    } else if (field == "TEL") {
        contact.phone_numbers.push_back(std::move(value));
    } else if (field == "EMAIL") {
        contact.email_addresses.push_back(std::move(value));
    } else if (field == "ORG") {
        contact.organizations.push_back(std::move(value));
    }
}

[[nodiscard]] bool has_contact_fields(const ContactCodePayload& contact) noexcept {
    return !contact.names.empty() || !contact.phone_numbers.empty() || !contact.email_addresses.empty() ||
           !contact.organizations.empty();
}

[[nodiscard]] std::optional<ContactCodePayload> parse_vcard(std::string_view text) {
    if (text.size() > kUniversalCodeReaderMaximumPayloadBytes ||
        !starts_with_ascii_case_insensitive(text, "BEGIN:VCARD")) {
        return std::nullopt;
    }

    ContactCodePayload contact;
    std::string logical_line;
    logical_line.reserve(128U);
    std::size_t cursor = 0U;
    std::size_t line_count = 0U;
    bool began = false;
    bool ended = false;
    const auto process_line = [&](std::string_view line, ContactCodePayload& target, bool& line_began,
                                  bool& line_ended) {
        if (line.empty()) {
            return;
        }
        if (starts_with_ascii_case_insensitive(line, "BEGIN:VCARD")) {
            line_began = true;
            return;
        }
        if (starts_with_ascii_case_insensitive(line, "END:VCARD")) {
            line_ended = true;
            return;
        }
        if (!line_began || line_ended) {
            return;
        }
        const auto colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0U) {
            return;
        }
        auto property = line.substr(0U, colon);
        if (const auto parameter = property.find(';'); parameter != std::string_view::npos) {
            property = property.substr(0U, parameter);
        }
        if (const auto group = property.rfind('.'); group != std::string_view::npos) {
            property.remove_prefix(group + 1U);
        }
        add_contact_value(target, ascii_upper_copy(property), unescape_vcard_value(line.substr(colon + 1U)));
    };

    while (cursor <= text.size()) {
        const auto line_end = text.find('\n', cursor);
        const auto end = line_end == std::string_view::npos ? text.size() : line_end;
        auto physical_line = text.substr(cursor, end - cursor);
        if (!physical_line.empty() && physical_line.back() == '\r') {
            physical_line.remove_suffix(1U);
        }
        if (++line_count > kUniversalCodeReaderMaximumParsedFields * 8U) {
            return std::nullopt;
        }
        if (!physical_line.empty() && (physical_line.front() == ' ' || physical_line.front() == '\t')) {
            if (logical_line.empty() || logical_line.size() + physical_line.size() - 1U > 65'536U) {
                return std::nullopt;
            }
            logical_line.append(physical_line.substr(1U));
        } else {
            process_line(logical_line, contact, began, ended);
            logical_line.assign(physical_line);
        }
        if (line_end == std::string_view::npos) {
            break;
        }
        cursor = line_end + 1U;
    }
    process_line(logical_line, contact, began, ended);
    if (!began || !ended || !has_contact_fields(contact)) {
        return std::nullopt;
    }
    return contact;
}

[[nodiscard]] std::optional<ContactCodePayload> parse_mecard(std::string_view text) {
    constexpr std::string_view prefix = "MECARD:";
    if (!starts_with_ascii_case_insensitive(text, prefix)) {
        return std::nullopt;
    }
    const auto fields = parse_semicolon_record(text, prefix.size());
    if (!fields) {
        return std::nullopt;
    }
    ContactCodePayload contact;
    for (const auto& [key, value] : *fields) {
        add_contact_value(contact, key, value);
    }
    if (!has_contact_fields(contact)) {
        return std::nullopt;
    }
    return contact;
}

[[nodiscard]] bool has_uri_scheme(std::string_view text, std::string_view scheme) noexcept {
    if (text.size() <= scheme.size() || text.substr(scheme.size(), 1U) != ":") {
        return false;
    }
    for (std::size_t i = 0U; i < scheme.size(); ++i) {
        if (ascii_lower(text[i]) != scheme[i]) {
            return false;
        }
    }
    for (const char value : text) {
        if (uchar(value) <= 0x20U || uchar(value) == 0x7FU) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool is_recognized_uri(std::string_view text) noexcept {
    if (has_uri_scheme(text, "mailto")) {
        const auto address = text.substr(7U);
        const auto at = address.find('@');
        return at != std::string_view::npos && at != 0U && at + 1U < address.size();
    }
    if (has_uri_scheme(text, "tel")) {
        return text.size() > 4U;
    }
    for (const auto scheme : {std::string_view{"http"}, std::string_view{"https"}}) {
        if (!has_uri_scheme(text, scheme) || text.substr(scheme.size() + 1U, 2U) != "//") {
            continue;
        }
        const auto authority_start = scheme.size() + 3U;
        const auto authority_end = text.find_first_of("/?#", authority_start);
        const auto authority = text.substr(authority_start, authority_end == std::string_view::npos
                                                               ? std::string_view::npos
                                                               : authority_end - authority_start);
        if (!authority.empty() && authority.front() != ':' && authority.back() != ':') {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool is_gs1_content(const ZXing::Barcode& barcode) {
    return barcode.contentType() == ZXing::ContentType::GS1;
}

[[nodiscard]] ZXing::ImageFormat zxing_format(CodeImagePixelFormat format) noexcept {
    switch (format) {
    case CodeImagePixelFormat::luminance8:
        return ZXing::ImageFormat::Lum;
    case CodeImagePixelFormat::rgb24:
        return ZXing::ImageFormat::RGB;
    case CodeImagePixelFormat::bgr24:
        return ZXing::ImageFormat::BGR;
    case CodeImagePixelFormat::rgba32:
        return ZXing::ImageFormat::RGBA;
    case CodeImagePixelFormat::bgra32:
        return ZXing::ImageFormat::BGRA;
    }
    return ZXing::ImageFormat::None;
}

[[nodiscard]] std::size_t bytes_per_pixel(CodeImagePixelFormat format) noexcept {
    switch (format) {
    case CodeImagePixelFormat::luminance8:
        return 1U;
    case CodeImagePixelFormat::rgb24:
    case CodeImagePixelFormat::bgr24:
        return 3U;
    case CodeImagePixelFormat::rgba32:
    case CodeImagePixelFormat::bgra32:
        return 4U;
    }
    return 0U;
}

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] std::string bounded_utf8_prefix(std::string_view text, std::size_t maximum_bytes) {
    const auto count = std::min(text.size(), maximum_bytes);
    auto prefix = text.substr(0U, count);
    while (!prefix.empty() && !is_valid_utf8(prefix)) {
        prefix.remove_suffix(1U);
    }
    return std::string(prefix);
}

} // namespace

CodePayloadInterpretation interpret_code_payload(std::string_view text, bool is_gs1) {
    CodePayloadInterpretation interpretation;
    interpretation.gs1 = is_gs1;
    if (!is_valid_utf8(text)) {
        return interpretation;
    }
    interpretation.text.assign(text);

    if (is_gs1) {
        interpretation.kind = DecodedPayloadKind::gs1;
        return interpretation;
    }
    if (const auto wifi = parse_wifi(text)) {
        interpretation.kind = DecodedPayloadKind::wifi_network;
        interpretation.wifi = *wifi;
        return interpretation;
    }
    if (const auto contact = parse_vcard(text); contact) {
        interpretation.kind = DecodedPayloadKind::contact;
        interpretation.contact = *contact;
        return interpretation;
    }
    if (const auto contact = parse_mecard(text); contact) {
        interpretation.kind = DecodedPayloadKind::contact;
        interpretation.contact = *contact;
        return interpretation;
    }
    if (is_recognized_uri(text)) {
        interpretation.kind = DecodedPayloadKind::url;
        interpretation.url = std::string(text);
        return interpretation;
    }
    interpretation.kind = DecodedPayloadKind::text;
    return interpretation;
}

OperationResult<UniversalCodeReaderReport> decode_universal_codes(const CodeImageView& image,
                                                                   const UniversalCodeReaderOptions& options,
                                                                   std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Barcode decoding was cancelled before scanning."};
    }
    if (image.width == 0U || image.height == 0U || image.width > kUniversalCodeReaderMaximumDimension ||
        image.height > kUniversalCodeReaderMaximumDimension) {
        return invalid_input("Image width and height must be nonzero and within the configured dimension limit.");
    }
    const auto pixel_count = static_cast<std::uint64_t>(image.width) * image.height;
    if (pixel_count > kUniversalCodeReaderMaximumPixels) {
        return invalid_input("Image exceeds the configured pixel-count limit.");
    }
    if (options.maximum_symbols == 0U || options.maximum_symbols > kUniversalCodeReaderMaximumSymbols) {
        return invalid_input("Maximum symbol count must be between 1 and the configured limit of 64.");
    }
    if (options.maximum_payload_bytes == 0U ||
        options.maximum_payload_bytes > kUniversalCodeReaderMaximumPayloadBytes) {
        return invalid_input("Maximum copied payload size must be between 1 byte and the configured limit.");
    }

    const auto pixel_stride = bytes_per_pixel(image.pixel_format);
    if (pixel_stride == 0U) {
        return invalid_input("Unsupported pixel format.");
    }
    const auto minimum_row_stride = static_cast<std::size_t>(image.width) * pixel_stride;
    const auto row_stride = image.row_stride == 0U ? minimum_row_stride : image.row_stride;
    if (row_stride < minimum_row_stride || row_stride > kUniversalCodeReaderMaximumImageBytes ||
        row_stride > std::numeric_limits<std::size_t>::max() / image.height) {
        return invalid_input("Image row stride is inconsistent or exceeds the configured buffer limit.");
    }
    const auto required_bytes = row_stride * image.height;
    if (required_bytes > kUniversalCodeReaderMaximumImageBytes || image.pixels.size() < required_bytes ||
        image.pixels.size() > kUniversalCodeReaderMaximumImageBytes) {
        return invalid_input("Pixel buffer size does not cover every row or exceeds the configured limit.");
    }
    if (image.width > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
        image.height > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
        image.pixels.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        row_stride > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        return invalid_input("Image parameters exceed the decoder API's integer range.");
    }

    try {
        const ZXing::ImageView view(image.pixels.data(), static_cast<int>(image.pixels.size()),
                                    static_cast<int>(image.width), static_cast<int>(image.height),
                                    zxing_format(image.pixel_format), static_cast<int>(row_stride));
        ZXing::ReaderOptions decoder_options;
        decoder_options.formats(ZXing::BarcodeFormat::QRCode | ZXing::BarcodeFormat::MicroQRCode |
                                 ZXing::BarcodeFormat::DataMatrix | ZXing::BarcodeFormat::Aztec |
                                 ZXing::BarcodeFormat::PDF417 | ZXing::BarcodeFormat::Code128 |
                                 ZXing::BarcodeFormat::Code39 | ZXing::BarcodeFormat::EANUPC);
        decoder_options.setTryHarder(options.try_harder)
            .setTryRotate(options.try_rotate)
            .setTryInvert(options.try_invert)
            .setTryDownscale(options.try_downscale)
            .setMaxNumberOfSymbols(static_cast<std::uint8_t>(options.maximum_symbols + 1U))
            .setTextMode(ZXing::TextMode::Plain);

        const auto barcodes = ZXing::ReadBarcodes(view, decoder_options);
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled,
                                  "Barcode decoding was cancelled after the synchronous scan completed."};
        }

        UniversalCodeReaderReport report;
        report.image_width = image.width;
        report.image_height = image.height;
        report.results_truncated = barcodes.size() > options.maximum_symbols;
        const auto code_count = std::min(barcodes.size(), options.maximum_symbols);
        report.codes.reserve(code_count);
        for (std::size_t i = 0U; i < code_count; ++i) {
            const auto& barcode = barcodes[i];
            if (!barcode.isValid()) {
                continue;
            }

            DecodedCode code;
            code.format = std::string(ZXing::ToString(barcode.format()));
            code.format_name = std::string(ZXing::Name(barcode.format()));
            code.symbology_identifier = barcode.symbologyIdentifier();
            code.gs1 = is_gs1_content(barcode);
            code.structured_append_index = barcode.sequenceIndex();
            code.structured_append_size = barcode.sequenceSize();
            code.rotation_degrees = barcode.orientation();
            code.mirrored = barcode.isMirrored();
            code.inverted = barcode.isInverted();

            const auto& raw = barcode.bytes();
            const auto copied_bytes = std::min(raw.size(), options.maximum_payload_bytes);
            code.raw_payload.assign(raw.begin(), raw.begin() + static_cast<std::ptrdiff_t>(copied_bytes));
            code.payload_truncated = copied_bytes < raw.size();

            auto decoded_text = barcode.text(ZXing::TextMode::Plain);
            if (is_valid_utf8(decoded_text)) {
                code.text = bounded_utf8_prefix(decoded_text, options.maximum_payload_bytes);
                code.payload_truncated = code.payload_truncated || code.text.size() < decoded_text.size();
                code.interpretation = interpret_code_payload(code.text, code.gs1);
            }

            const auto& position = barcode.position();
            for (std::size_t corner = 0U; corner < code.corners.size(); ++corner) {
                code.corners[corner] = {position[corner].x, position[corner].y};
            }
            report.codes.push_back(std::move(code));
        }
        return report;
    } catch (const std::exception& error) {
        return OperationError{OperationErrorCode::internal_error,
                              std::string("ZXing-C++ failed to decode the bounded pixel image: ") + error.what()};
    } catch (...) {
        return OperationError{OperationErrorCode::internal_error,
                              "ZXing-C++ failed to decode the bounded pixel image."};
    }
}

std::string_view to_string(CodeImagePixelFormat format) noexcept {
    switch (format) {
    case CodeImagePixelFormat::luminance8:
        return "luminance8";
    case CodeImagePixelFormat::rgb24:
        return "rgb24";
    case CodeImagePixelFormat::bgr24:
        return "bgr24";
    case CodeImagePixelFormat::rgba32:
        return "rgba32";
    case CodeImagePixelFormat::bgra32:
        return "bgra32";
    }
    return "unknown";
}

std::string_view to_string(DecodedPayloadKind kind) noexcept {
    switch (kind) {
    case DecodedPayloadKind::binary:
        return "binary";
    case DecodedPayloadKind::text:
        return "text";
    case DecodedPayloadKind::url:
        return "url";
    case DecodedPayloadKind::wifi_network:
        return "wifi_network";
    case DecodedPayloadKind::contact:
        return "contact";
    case DecodedPayloadKind::gs1:
        return "gs1";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
