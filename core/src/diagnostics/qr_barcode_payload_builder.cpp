// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/qr_barcode_payload_builder.h"

#include "nudglet/diagnostics/universal_code_reader.h"

#include <ZXing/ZXingCpp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <exception>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kMaximumExportDimensionMm = 1'000U;
constexpr std::size_t kMaximumSheetGridSide = 16U;
constexpr std::size_t kMaximumFieldList = kQrBarcodeBuilderMaximumContactItems;
constexpr int kWriterPixelsPerModule = 4;

struct SerializedPayload {
    CodePayloadKind kind{CodePayloadKind::plain_text};
    std::string text;
};

bool valid_utf8(std::string_view value) {
    std::size_t i = 0U;
    while (i < value.size()) {
        const auto lead = static_cast<unsigned char>(value[i]);
        if (lead <= 0x7FU) {
            ++i;
            continue;
        }
        std::size_t length{};
        std::uint32_t scalar{};
        if ((lead & 0xE0U) == 0xC0U) {
            length = 2U;
            scalar = lead & 0x1FU;
            if (scalar < 2U) return false;
        } else if ((lead & 0xF0U) == 0xE0U) {
            length = 3U;
            scalar = lead & 0x0FU;
        } else if ((lead & 0xF8U) == 0xF0U) {
            length = 4U;
            scalar = lead & 0x07U;
            if (scalar > 4U) return false;
        } else {
            return false;
        }
        if (i + length > value.size()) return false;
        for (std::size_t j = 1U; j < length; ++j) {
            const auto byte = static_cast<unsigned char>(value[i + j]);
            if ((byte & 0xC0U) != 0x80U) return false;
            scalar = (scalar << 6U) | (byte & 0x3FU);
        }
        if ((length == 3U && scalar < 0x800U) || (length == 4U && scalar < 0x10000U) || scalar > 0x10FFFFU ||
            (scalar >= 0xD800U && scalar <= 0xDFFFU)) {
            return false;
        }
        i += length;
    }
    return true;
}

bool has_disallowed_control(std::string_view value, bool allow_newline) {
    for (const unsigned char c : value) {
        if (c == 0U || c == 0x7FU) return true;
        if (c < 0x20U && c != '\t' && !(allow_newline && (c == '\r' || c == '\n'))) return true;
    }
    return false;
}

bool valid_text(std::string_view value, std::size_t maximum, bool allow_newline = true) {
    return value.size() <= maximum && valid_utf8(value) && !has_disallowed_control(value, allow_newline);
}

bool valid_url(std::string_view url) {
    if (url.empty() || url.size() > kQrBarcodeBuilderMaximumFieldBytes || !valid_utf8(url)) return false;
    for (const unsigned char c : url) {
        if (c <= 0x20U || c == 0x7FU) return false;
    }
    const auto colon = url.find(':');
    if (colon == std::string_view::npos || colon == 0U) return false;
    for (std::size_t i = 0U; i < colon; ++i) {
        const auto c = static_cast<unsigned char>(url[i]);
        const bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        const bool valid_after_first = letter || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
        if ((i == 0U && !letter) || (i > 0U && !valid_after_first)) return false;
    }
    std::string scheme(url.substr(0U, colon));
    std::transform(scheme.begin(), scheme.end(), scheme.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    if (scheme == "http" || scheme == "https") {
        if (url.substr(colon, 3U) != "://" || colon + 3U >= url.size()) return false;
        const auto authority_begin = colon + 3U;
        const auto authority_end = url.find_first_of("/?#", authority_begin);
        const auto authority = url.substr(authority_begin, authority_end == std::string_view::npos
                                                               ? std::string_view::npos
                                                               : authority_end - authority_begin);
        return !authority.empty();
    }
    if (scheme != "mailto" && scheme != "tel") return false;
    return colon + 1U < url.size();
}

bool valid_symbology(CodeSymbology symbology) {
    return symbology == CodeSymbology::qr_code || symbology == CodeSymbology::code_128 ||
           symbology == CodeSymbology::ean_13 || symbology == CodeSymbology::upc_a;
}

bool valid_error_correction(QrErrorCorrection level) {
    return level == QrErrorCorrection::low || level == QrErrorCorrection::medium ||
           level == QrErrorCorrection::quartile || level == QrErrorCorrection::high;
}

std::string escape_vcard(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (const char c : value) {
        switch (c) {
        case '\\': result += "\\\\"; break;
        case ';': result += "\\;"; break;
        case ',': result += "\\,"; break;
        case '\r': break;
        case '\n': result += "\\n"; break;
        default: result.push_back(c); break;
        }
    }
    return result;
}

std::string escape_calendar(std::string_view value) { return escape_vcard(value); }

std::string escape_wifi(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    for (const char c : value) {
        if (c == '\\' || c == ';' || c == ',' || c == ':') result.push_back('\\');
        result.push_back(c);
    }
    return result;
}

bool append_folded_line(std::string& target, std::string_view line, std::size_t maximum) {
    std::size_t position = 0U;
    bool first = true;
    while (position < line.size()) {
        const auto prefix = first ? 0U : 1U;
        const auto available = 75U - prefix;
        auto end = std::min(line.size(), position + available);
        while (end > position && end < line.size() &&
               (static_cast<unsigned char>(line[end]) & 0xC0U) == 0x80U) {
            --end;
        }
        if (end == position) return false;
        if (!first) target.push_back(' ');
        target.append(line.substr(position, end - position));
        target += "\r\n";
        if (target.size() > maximum) return false;
        position = end;
        first = false;
    }
    if (line.empty()) target += "\r\n";
    return target.size() <= maximum;
}

bool valid_utc_datetime(std::string_view value) {
    if (value.size() != 16U || value[8U] != 'T' || value[15U] != 'Z') return false;
    for (std::size_t i = 0U; i < value.size(); ++i) {
        if (i != 8U && i != 15U && (value[i] < '0' || value[i] > '9')) return false;
    }
    const auto number = [&](std::size_t start, std::size_t count) {
        unsigned int parsed = 0U;
        for (std::size_t i = 0U; i < count; ++i) parsed = parsed * 10U + static_cast<unsigned int>(value[start + i] - '0');
        return parsed;
    };
    const auto year = number(0U, 4U);
    const auto month = number(4U, 2U);
    const auto day = number(6U, 2U);
    const auto hour = number(9U, 2U);
    const auto minute = number(11U, 2U);
    const auto second = number(13U, 2U);
    if (year == 0U || month == 0U || month > 12U || hour > 23U || minute > 59U || second > 60U) return false;
    constexpr std::array<unsigned int, 12U> days{31U, 28U, 31U, 30U, 31U, 30U, 31U, 31U, 30U, 31U, 30U, 31U};
    auto maximum_day = days[month - 1U];
    if (month == 2U && ((year % 4U == 0U && year % 100U != 0U) || year % 400U == 0U)) ++maximum_day;
    return day != 0U && day <= maximum_day;
}

bool valid_gtin(std::string_view value, std::size_t digits) {
    if (value.size() != digits) return false;
    unsigned int sum = 0U;
    bool weight_three = true;
    for (std::size_t i = digits - 1U; i-- > 0U;) {
        const char c = value[i];
        if (c < '0' || c > '9') return false;
        sum += static_cast<unsigned int>(c - '0') * (weight_three ? 3U : 1U);
        weight_three = !weight_three;
    }
    const char check = value[digits - 1U];
    if (check < '0' || check > '9') return false;
    return static_cast<unsigned int>(check - '0') == (10U - (sum % 10U)) % 10U;
}

bool valid_code128_text(std::string_view value) {
    if (value.empty() || value.size() > 80U) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char character) {
        return character >= 0x20U && character <= 0x7EU;
    });
}

OperationResult<SerializedPayload> serialize_payload(const CodeBuildRequest& request, std::size_t maximum_bytes) {
    SerializedPayload output;
    bool valid = std::visit([&](const auto& payload) -> bool {
        using Payload = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<Payload, PlainTextCodePayload>) {
            output.kind = CodePayloadKind::plain_text;
            if (request.symbology == CodeSymbology::code_128) {
                if (!valid_code128_text(payload.text)) return false;
            } else if (!valid_text(payload.text, maximum_bytes)) {
                return false;
            }
            output.text = payload.text;
            return !output.text.empty();
        } else if constexpr (std::is_same_v<Payload, UrlCodePayload>) {
            output.kind = CodePayloadKind::url;
            if (!valid_url(payload.url) || payload.url.size() > maximum_bytes) return false;
            output.text = payload.url;
            return true;
        } else if constexpr (std::is_same_v<Payload, ContactCardCodePayload>) {
            output.kind = CodePayloadKind::contact_card;
            if (!valid_text(payload.formatted_name, kQrBarcodeBuilderMaximumFieldBytes, false) ||
                payload.formatted_name.empty() || !valid_text(payload.family_name, kQrBarcodeBuilderMaximumFieldBytes, false) ||
                !valid_text(payload.given_name, kQrBarcodeBuilderMaximumFieldBytes, false) ||
                !valid_text(payload.additional_name, kQrBarcodeBuilderMaximumFieldBytes, false) ||
                !valid_text(payload.prefix, kQrBarcodeBuilderMaximumFieldBytes, false) ||
                !valid_text(payload.suffix, kQrBarcodeBuilderMaximumFieldBytes, false) ||
                !valid_text(payload.organization, kQrBarcodeBuilderMaximumFieldBytes, false) ||
                payload.phone_numbers.size() > kMaximumFieldList || payload.email_addresses.size() > kMaximumFieldList ||
                (!payload.url.empty() && !valid_url(payload.url))) {
                return false;
            }
            output.text = "BEGIN:VCARD\r\nVERSION:3.0\r\n";
            if (!append_folded_line(output.text, "FN:" + escape_vcard(payload.formatted_name), maximum_bytes)) return false;
            std::string name = "N:" + escape_vcard(payload.family_name) + ";" + escape_vcard(payload.given_name) + ";" +
                               escape_vcard(payload.additional_name) + ";" + escape_vcard(payload.prefix) + ";" +
                               escape_vcard(payload.suffix);
            if (!append_folded_line(output.text, name, maximum_bytes)) return false;
            if (!payload.organization.empty() &&
                !append_folded_line(output.text, "ORG:" + escape_vcard(payload.organization), maximum_bytes)) return false;
            for (const auto& phone : payload.phone_numbers) {
                if (!valid_text(phone, kQrBarcodeBuilderMaximumFieldBytes, false) || phone.empty() ||
                    !append_folded_line(output.text, "TEL;TYPE=VOICE:" + escape_vcard(phone), maximum_bytes)) return false;
            }
            for (const auto& email : payload.email_addresses) {
                if (!valid_text(email, kQrBarcodeBuilderMaximumFieldBytes, false) || email.empty() ||
                    email.find('@') == std::string::npos || email.find_first_of(" \t") != std::string::npos ||
                    !append_folded_line(output.text, "EMAIL;TYPE=INTERNET:" + escape_vcard(email), maximum_bytes)) return false;
            }
            if (!payload.url.empty() && !append_folded_line(output.text, "URL:" + payload.url, maximum_bytes)) return false;
            output.text += "END:VCARD\r\n";
            return output.text.size() <= maximum_bytes;
        } else if constexpr (std::is_same_v<Payload, WifiCodePayload>) {
            output.kind = CodePayloadKind::wifi;
            if (!valid_text(payload.ssid, 32U, false) || payload.ssid.empty() ||
                !valid_text(payload.password, kQrBarcodeBuilderMaximumFieldBytes, false)) return false;
            if (payload.authentication != WifiAuthentication::open && payload.authentication != WifiAuthentication::wpa &&
                payload.authentication != WifiAuthentication::wep) return false;
            if ((payload.authentication == WifiAuthentication::open && !payload.password.empty()) ||
                (payload.authentication != WifiAuthentication::open && payload.password.empty())) return false;
            output.text = "WIFI:T:";
            switch (payload.authentication) {
            case WifiAuthentication::open: output.text += "nopass"; break;
            case WifiAuthentication::wpa: output.text += "WPA"; break;
            case WifiAuthentication::wep: output.text += "WEP"; break;
            }
            output.text += ";S:" + escape_wifi(payload.ssid) + ";";
            if (payload.authentication != WifiAuthentication::open) output.text += "P:" + escape_wifi(payload.password) + ";";
            if (payload.hidden) output.text += "H:true;";
            output.text += ";";
            return output.text.size() <= maximum_bytes;
        } else if constexpr (std::is_same_v<Payload, CalendarEventCodePayload>) {
            output.kind = CodePayloadKind::calendar_event;
            if (!valid_utc_datetime(payload.dtstamp_utc) || !valid_text(payload.uid, kQrBarcodeBuilderMaximumFieldBytes, false) ||
                payload.uid.empty() || !valid_utc_datetime(payload.start_utc) || !valid_utc_datetime(payload.end_utc) ||
                payload.start_utc >= payload.end_utc || !valid_text(payload.summary, kQrBarcodeBuilderMaximumFieldBytes) ||
                payload.summary.empty() || !valid_text(payload.location, kQrBarcodeBuilderMaximumFieldBytes) ||
                !valid_text(payload.description, kQrBarcodeBuilderMaximumFieldBytes)) return false;
            output.text = "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//Nudglet//Code Builder//EN\r\nBEGIN:VEVENT\r\n";
            if (!append_folded_line(output.text, "UID:" + escape_calendar(payload.uid), maximum_bytes) ||
                !append_folded_line(output.text, "DTSTAMP:" + payload.dtstamp_utc, maximum_bytes) ||
                !append_folded_line(output.text, "DTSTART:" + payload.start_utc, maximum_bytes) ||
                !append_folded_line(output.text, "DTEND:" + payload.end_utc, maximum_bytes) ||
                !append_folded_line(output.text, "SUMMARY:" + escape_calendar(payload.summary), maximum_bytes)) return false;
            if (!payload.location.empty() &&
                !append_folded_line(output.text, "LOCATION:" + escape_calendar(payload.location), maximum_bytes)) return false;
            if (!payload.description.empty() &&
                !append_folded_line(output.text, "DESCRIPTION:" + escape_calendar(payload.description), maximum_bytes)) return false;
            output.text += "END:VEVENT\r\nEND:VCALENDAR\r\n";
            return output.text.size() <= maximum_bytes;
        } else {
            output.kind = CodePayloadKind::product_identifier;
            if (!valid_text(payload.identifier, kQrBarcodeBuilderMaximumFieldBytes, false) || payload.identifier.empty()) {
                return false;
            }
            if (request.symbology == CodeSymbology::ean_13 && !valid_gtin(payload.identifier, 13U)) return false;
            if (request.symbology == CodeSymbology::upc_a && !valid_gtin(payload.identifier, 12U)) return false;
            if (request.symbology == CodeSymbology::code_128) {
                if (!valid_code128_text(payload.identifier)) return false;
            }
            output.text = payload.identifier;
            return output.text.size() <= maximum_bytes;
        }
    }, request.payload);

    if (!valid) return OperationError{OperationErrorCode::invalid_input, "Payload is invalid or exceeds its limit."};
    const bool supported_linear_payload =
        (request.symbology == CodeSymbology::code_128 &&
         (output.kind == CodePayloadKind::plain_text || output.kind == CodePayloadKind::product_identifier)) ||
        ((request.symbology == CodeSymbology::ean_13 || request.symbology == CodeSymbology::upc_a) &&
         output.kind == CodePayloadKind::product_identifier);
    if (request.symbology != CodeSymbology::qr_code && !supported_linear_payload) {
        return OperationError{OperationErrorCode::invalid_input,
                              "EAN-13 and UPC-A require product identifiers; Code 128 accepts printable ASCII text or identifiers."};
    }
    if (output.text.empty() || output.text.size() > maximum_bytes) {
        return OperationError{OperationErrorCode::invalid_input, "Payload is empty or exceeds its limit."};
    }
    return output;
}

ZXing::BarcodeFormat zxing_format(CodeSymbology symbology) {
    switch (symbology) {
    case CodeSymbology::qr_code: return ZXing::BarcodeFormat::QRCode;
    case CodeSymbology::code_128: return ZXing::BarcodeFormat::Code128;
    case CodeSymbology::ean_13: return ZXing::BarcodeFormat::EAN13;
    case CodeSymbology::upc_a: return ZXing::BarcodeFormat::UPCA;
    }
    return ZXing::BarcodeFormat::QRCode;
}

std::string_view ecc_option(QrErrorCorrection level) {
    switch (level) {
    case QrErrorCorrection::low: return "ecLevel=7%";
    case QrErrorCorrection::medium: return "ecLevel=15%";
    case QrErrorCorrection::quartile: return "ecLevel=25%";
    case QrErrorCorrection::high: return "ecLevel=30%";
    }
    return "ecLevel=15%";
}

OperationResult<CodeBuilderArtifact> build_serialized(const CodeBuildRequest& request,
                                                       const SerializedPayload& payload,
                                                       const CodeBuilderOptions& options,
                                                       std::stop_token cancellation) {
    if (cancellation.stop_requested()) return OperationError{OperationErrorCode::cancelled, "Operation cancelled."};
    try {
        std::string creator_options;
        if (request.symbology == CodeSymbology::qr_code) creator_options = std::string(ecc_option(request.error_correction));
        auto barcode = ZXing::CreateBarcodeFromText(payload.text,
                                                     ZXing::CreatorOptions(zxing_format(request.symbology), creator_options));
        if (!barcode.isValid()) return OperationError{OperationErrorCode::invalid_input, "Payload cannot be encoded."};
        if (cancellation.stop_requested()) return OperationError{OperationErrorCode::cancelled, "Operation cancelled."};

        auto image = ZXing::WriteBarcodeToImage(
            barcode, ZXing::WriterOptions().scale(kWriterPixelsPerModule).addQuietZones(true).addHRT(false));
        if (image.width() <= 0 || image.height() <= 0 || image.format() != ZXing::ImageFormat::Lum ||
            image.rowStride() < image.width()) {
            return OperationError{OperationErrorCode::internal_error, "Barcode raster format is unavailable."};
        }
        const auto width = static_cast<std::size_t>(image.width());
        const auto height = static_cast<std::size_t>(image.height());
        const auto row_stride = static_cast<std::size_t>(image.rowStride());
        if (width > kQrBarcodeBuilderMaximumDimension || height > kQrBarcodeBuilderMaximumDimension ||
            width > std::numeric_limits<std::size_t>::max() / height ||
            width * height > std::min(options.maximum_pixels_per_symbol, kQrBarcodeBuilderMaximumPixelsPerSymbol) ||
            row_stride > std::numeric_limits<std::size_t>::max() / height) {
            return OperationError{OperationErrorCode::invalid_input, "Generated symbol exceeds the pixel limit."};
        }
        const auto source_bytes = row_stride * height;
        const auto pixel_count = width * height;
        CodeBuilderArtifact artifact;
        artifact.payload_kind = payload.kind;
        artifact.symbology = request.symbology;
        artifact.error_correction = request.error_correction;
        artifact.error_correction_applied = request.symbology == CodeSymbology::qr_code;
        artifact.encoded_payload_bytes = payload.text.size();
        artifact.width = static_cast<std::uint32_t>(width);
        artifact.height = static_cast<std::uint32_t>(height);
        artifact.luminance_pixels.resize(pixel_count);
        const auto* source = image.data();
        if (source == nullptr || source_bytes < (height - 1U) * row_stride + width) {
            return OperationError{OperationErrorCode::internal_error, "Generated barcode raster is incomplete."};
        }
        for (std::size_t y = 0U; y < height; ++y) {
            if (cancellation.stop_requested()) return OperationError{OperationErrorCode::cancelled, "Operation cancelled."};
            std::copy_n(source + y * row_stride, width, artifact.luminance_pixels.data() + y * width);
        }

        CodeImageView view{artifact.luminance_pixels, artifact.width, artifact.height,
                           static_cast<std::size_t>(artifact.width), CodeImagePixelFormat::luminance8};
        UniversalCodeReaderOptions reader_options;
        reader_options.maximum_symbols = 2U;
        // One extra byte lets a UPC-A symbol be reported in its equivalent 13-digit EAN-13 form.
        reader_options.maximum_payload_bytes = std::max<std::size_t>(payload.text.size() + 1U, 1U);
        auto decoded = decode_universal_codes(view, reader_options, cancellation);
        if (const auto* error = std::get_if<OperationError>(&decoded)) {
            return OperationError{error->code, error->code == OperationErrorCode::cancelled
                                                   ? "Operation cancelled."
                                                   : "Generated symbol could not be verified."};
        }
        const auto& report = std::get<UniversalCodeReaderReport>(decoded);
        const auto matches_payload = [&](const DecodedCode& code) {
            if (code.text == payload.text) return true;
            // A UPC-A symbol is an EAN-13 symbol with a leading zero; readers may report either form.
            if (request.symbology == CodeSymbology::upc_a && code.text.size() == payload.text.size() + 1U &&
                code.text.front() == '0' && code.text.substr(1U) == payload.text) {
                return true;
            }
            if (code.raw_payload.size() != payload.text.size()) return false;
            return std::equal(code.raw_payload.begin(), code.raw_payload.end(), payload.text.begin(),
                              [](std::uint8_t left, char right) {
                                  return left == static_cast<std::uint8_t>(static_cast<unsigned char>(right));
                              });
        };
        artifact.decode_verified = std::any_of(report.codes.begin(), report.codes.end(), matches_payload);
        if (!artifact.decode_verified) {
            return OperationError{OperationErrorCode::internal_error, "Generated symbol did not decode to its payload."};
        }
        if (cancellation.stop_requested()) return OperationError{OperationErrorCode::cancelled, "Operation cancelled."};
        return artifact;
    } catch (const std::exception&) {
        // Encoder exceptions can include encoded content. Never forward those strings to diagnostics.
        return OperationError{OperationErrorCode::invalid_input, "Payload cannot be encoded by this symbology."};
    } catch (...) {
        return OperationError{OperationErrorCode::internal_error, "Barcode generation failed."};
    }
}

bool artifact_is_valid(const CodeBuilderArtifact& artifact) {
    if (!artifact.decode_verified || artifact.width == 0U || artifact.height == 0U ||
        artifact.width > kQrBarcodeBuilderMaximumDimension || artifact.height > kQrBarcodeBuilderMaximumDimension) {
        return false;
    }
    const auto pixels = static_cast<std::uint64_t>(artifact.width) * artifact.height;
    return pixels <= kQrBarcodeBuilderMaximumPixelsPerSymbol && pixels == artifact.luminance_pixels.size();
}

bool append_limited(std::string& output, std::string_view text, std::size_t maximum) {
    if (text.size() > maximum - std::min(maximum, output.size())) return false;
    output.append(text);
    return true;
}

bool append_matrix_path(std::string& output, const CodeBuilderArtifact& artifact, std::size_t maximum) {
    if (!append_limited(output, "<path fill=\"#000000\" d=\"", maximum)) return false;
    for (std::size_t y = 0U; y < artifact.height; ++y) {
        std::size_t x = 0U;
        while (x < artifact.width) {
            while (x < artifact.width && artifact.luminance_pixels[y * artifact.width + x] >= 128U) ++x;
            if (x == artifact.width) break;
            const auto begin = x;
            while (x < artifact.width && artifact.luminance_pixels[y * artifact.width + x] < 128U) ++x;
            std::string run = "M" + std::to_string(begin) + " " + std::to_string(y) + "h" +
                              std::to_string(x - begin) + "v1h-" + std::to_string(x - begin) + "z";
            if (!append_limited(output, run, maximum)) return false;
        }
    }
    return append_limited(output, "\"/>", maximum);
}

OperationResult<std::string> render_svg(const CodeBuilderArtifact& artifact, std::string_view placement,
                                        std::size_t maximum) {
    if (!artifact_is_valid(artifact)) {
        return OperationError{OperationErrorCode::invalid_input, "Artifact is incomplete or exceeds the SVG export limits."};
    }
    std::string output;
    output.reserve(std::min<std::size_t>(maximum, 256U << 10U));
    if (!append_limited(output, placement, maximum) ||
        !append_limited(output, "<rect width=\"100%\" height=\"100%\" fill=\"#ffffff\"/>", maximum) ||
        !append_matrix_path(output, artifact, maximum) || !append_limited(output, "</svg>", maximum)) {
        return OperationError{OperationErrorCode::invalid_input, "SVG output exceeds its configured byte limit."};
    }
    return output;
}

} // namespace

OperationResult<CodeBuilderArtifact> build_code(const CodeBuildRequest& request, const CodeBuilderOptions& options,
                                                std::stop_token cancellation) {
    if (!valid_symbology(request.symbology) || !valid_error_correction(request.error_correction)) {
        return OperationError{OperationErrorCode::invalid_input, "Barcode format or error-correction level is invalid."};
    }
    const auto payload_limit = std::min(options.maximum_payload_bytes, kQrBarcodeBuilderMaximumPayloadBytes);
    if (payload_limit == 0U) return OperationError{OperationErrorCode::invalid_input, "Payload limit is zero."};
    auto serialized = serialize_payload(request, payload_limit);
    if (const auto* error = std::get_if<OperationError>(&serialized)) return *error;
    return build_serialized(request, std::get<SerializedPayload>(serialized), options, cancellation);
}

OperationResult<CodeBuilderBatchReport> build_code_batch(std::span<const CodeBuildRequest> requests,
                                                         const CodeBuilderOptions& options,
                                                         std::stop_token cancellation) {
    const auto item_limit = std::min(options.maximum_batch_items, kQrBarcodeBuilderMaximumBatchItems);
    const auto payload_limit = std::min(options.maximum_payload_bytes, kQrBarcodeBuilderMaximumPayloadBytes);
    const auto batch_payload_limit = std::min(options.maximum_batch_payload_bytes,
                                              kQrBarcodeBuilderMaximumBatchPayloadBytes);
    const auto batch_pixel_limit = std::min(options.maximum_batch_pixels, kQrBarcodeBuilderMaximumBatchPixels);
    if (requests.empty() || requests.size() > item_limit) {
        return OperationError{OperationErrorCode::invalid_input, "Batch is empty or exceeds its item limit."};
    }
    CodeBuilderBatchReport report;
    report.artifacts.reserve(requests.size());
    for (const auto& request : requests) {
        if (cancellation.stop_requested()) return OperationError{OperationErrorCode::cancelled, "Operation cancelled."};
        if (!valid_symbology(request.symbology) || !valid_error_correction(request.error_correction)) {
            return OperationError{OperationErrorCode::invalid_input, "Barcode format or error-correction level is invalid."};
        }
        auto serialized = serialize_payload(request, payload_limit);
        if (const auto* error = std::get_if<OperationError>(&serialized)) return *error;
        const auto& payload = std::get<SerializedPayload>(serialized);
        if (payload.text.size() > batch_payload_limit - std::min(batch_payload_limit, report.total_payload_bytes)) {
            return OperationError{OperationErrorCode::invalid_input, "Batch payload bytes exceed their limit."};
        }
        report.total_payload_bytes += payload.text.size();
        auto artifact = build_serialized(request, payload, options, cancellation);
        if (const auto* error = std::get_if<OperationError>(&artifact)) return *error;
        auto value = std::get<CodeBuilderArtifact>(std::move(artifact));
        const auto pixels = static_cast<std::size_t>(value.width) * value.height;
        if (pixels > batch_pixel_limit - std::min(batch_pixel_limit, report.total_pixels)) {
            return OperationError{OperationErrorCode::invalid_input, "Batch raster bytes exceed their limit."};
        }
        report.total_pixels += pixels;
        report.artifacts.push_back(std::move(value));
    }
    return report;
}

OperationResult<std::string> export_code_svg(const CodeBuilderArtifact& artifact, const CodeSvgOptions& options) {
    const auto maximum = std::min(options.maximum_svg_bytes, kQrBarcodeBuilderMaximumSvgBytes);
    if (options.width_mm == 0U || options.height_mm == 0U || options.width_mm > kMaximumExportDimensionMm ||
        options.height_mm > kMaximumExportDimensionMm || maximum == 0U) {
        return OperationError{OperationErrorCode::invalid_input, "SVG dimensions or output limit are invalid."};
    }
    const auto placement = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" +
                          std::to_string(options.width_mm) + "mm\" height=\"" +
                          std::to_string(options.height_mm) + "mm\" viewBox=\"0 0 " +
                          std::to_string(artifact.width) + " " + std::to_string(artifact.height) +
                          "\" preserveAspectRatio=\"xMidYMid meet\" role=\"img\" aria-label=\"Barcode\">";
    return render_svg(artifact, placement, maximum);
}

OperationResult<std::string> export_printable_code_sheet(std::span<const CodeBuilderArtifact> artifacts,
                                                         const PrintableCodeSheetOptions& options,
                                                         std::stop_token cancellation) {
    const auto maximum = std::min(options.maximum_svg_bytes, kQrBarcodeBuilderMaximumBatchSvgBytes);
    if (artifacts.empty() || artifacts.size() > kQrBarcodeBuilderMaximumBatchItems || options.columns == 0U ||
        options.rows == 0U || options.columns > kMaximumSheetGridSide || options.rows > kMaximumSheetGridSide ||
        options.columns > std::numeric_limits<std::size_t>::max() / options.rows ||
        artifacts.size() > options.columns * options.rows || options.page_width_mm == 0U ||
        options.page_height_mm == 0U || options.page_width_mm > kMaximumExportDimensionMm ||
        options.page_height_mm > kMaximumExportDimensionMm || maximum == 0U ||
        options.margin_mm * 2U >= options.page_width_mm || options.margin_mm * 2U >= options.page_height_mm) {
        return OperationError{OperationErrorCode::invalid_input, "Printable sheet dimensions or item count are invalid."};
    }
    const std::uint64_t horizontal_gaps = static_cast<std::uint64_t>(options.gap_mm) * (options.columns - 1U);
    const std::uint64_t vertical_gaps = static_cast<std::uint64_t>(options.gap_mm) * (options.rows - 1U);
    const std::uint64_t horizontal_margins = static_cast<std::uint64_t>(options.margin_mm) * 2U;
    const std::uint64_t vertical_margins = static_cast<std::uint64_t>(options.margin_mm) * 2U;
    if (horizontal_gaps + horizontal_margins >= options.page_width_mm ||
        vertical_gaps + vertical_margins >= options.page_height_mm) {
        return OperationError{OperationErrorCode::invalid_input, "Printable sheet cells have no available area."};
    }
    const auto cell_width = static_cast<std::uint32_t>((options.page_width_mm - horizontal_margins - horizontal_gaps) /
                                                       options.columns);
    const auto cell_height = static_cast<std::uint32_t>((options.page_height_mm - vertical_margins - vertical_gaps) /
                                                        options.rows);
    std::string output;
    output.reserve(std::min<std::size_t>(maximum, 512U << 10U));
    const auto opening = "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"" +
                         std::to_string(options.page_width_mm) + "mm\" height=\"" +
                         std::to_string(options.page_height_mm) + "mm\" viewBox=\"0 0 " +
                         std::to_string(options.page_width_mm) + " " + std::to_string(options.page_height_mm) +
                         "\" role=\"img\" aria-label=\"Barcode sheet\"><rect width=\"100%\" height=\"100%\" fill=\"#ffffff\"/>";
    if (!append_limited(output, opening, maximum)) {
        return OperationError{OperationErrorCode::invalid_input, "SVG output exceeds its configured byte limit."};
    }
    for (std::size_t i = 0U; i < artifacts.size(); ++i) {
        if (cancellation.stop_requested()) return OperationError{OperationErrorCode::cancelled, "Operation cancelled."};
        const auto& artifact = artifacts[i];
        if (!artifact_is_valid(artifact)) {
            return OperationError{OperationErrorCode::invalid_input, "Printable sheet contains an incomplete artifact."};
        }
        const auto column = i % options.columns;
        const auto row = i / options.columns;
        const auto x = options.margin_mm + column * (static_cast<std::size_t>(cell_width) + options.gap_mm);
        const auto y = options.margin_mm + row * (static_cast<std::size_t>(cell_height) + options.gap_mm);
        const auto placement = "<svg x=\"" + std::to_string(x) + "\" y=\"" + std::to_string(y) +
                               "\" width=\"" + std::to_string(cell_width) + "\" height=\"" +
                               std::to_string(cell_height) + "\" viewBox=\"0 0 " +
                               std::to_string(artifact.width) + " " + std::to_string(artifact.height) +
                               "\" preserveAspectRatio=\"xMidYMid meet\">";
        if (!append_limited(output, placement, maximum) ||
            !append_limited(output, "<rect width=\"100%\" height=\"100%\" fill=\"#ffffff\"/>", maximum) ||
            !append_matrix_path(output, artifact, maximum) || !append_limited(output, "</svg>", maximum)) {
            return OperationError{OperationErrorCode::invalid_input, "SVG output exceeds its configured byte limit."};
        }
    }
    if (!append_limited(output, "</svg>", maximum)) {
        return OperationError{OperationErrorCode::invalid_input, "SVG output exceeds its configured byte limit."};
    }
    return output;
}

std::string_view to_string(CodePayloadKind kind) noexcept {
    switch (kind) {
    case CodePayloadKind::plain_text: return "plain_text";
    case CodePayloadKind::url: return "url";
    case CodePayloadKind::contact_card: return "contact_card";
    case CodePayloadKind::wifi: return "wifi";
    case CodePayloadKind::calendar_event: return "calendar_event";
    case CodePayloadKind::product_identifier: return "product_identifier";
    }
    return "plain_text";
}

std::string_view to_string(CodeSymbology symbology) noexcept {
    switch (symbology) {
    case CodeSymbology::qr_code: return "qr_code";
    case CodeSymbology::code_128: return "code_128";
    case CodeSymbology::ean_13: return "ean_13";
    case CodeSymbology::upc_a: return "upc_a";
    }
    return "qr_code";
}

std::string_view to_string(QrErrorCorrection level) noexcept {
    switch (level) {
    case QrErrorCorrection::low: return "low";
    case QrErrorCorrection::medium: return "medium";
    case QrErrorCorrection::quartile: return "quartile";
    case QrErrorCorrection::high: return "high";
    }
    return "medium";
}

} // namespace nudglet::diagnostics
