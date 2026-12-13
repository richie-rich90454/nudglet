// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kQrBarcodeBuilderMaximumPayloadBytes = 2U << 10U;
inline constexpr std::size_t kQrBarcodeBuilderMaximumBatchItems = 128U;
inline constexpr std::size_t kQrBarcodeBuilderMaximumBatchPayloadBytes = 64U << 10U;
inline constexpr std::size_t kQrBarcodeBuilderMaximumPixelsPerSymbol = 4U << 20U;
inline constexpr std::size_t kQrBarcodeBuilderMaximumBatchPixels = 16U << 20U;
inline constexpr std::size_t kQrBarcodeBuilderMaximumDimension = 8'192U;
inline constexpr std::size_t kQrBarcodeBuilderMaximumSvgBytes = 8U << 20U;
inline constexpr std::size_t kQrBarcodeBuilderMaximumBatchSvgBytes = 32U << 20U;
inline constexpr std::size_t kQrBarcodeBuilderMaximumContactItems = 8U;
inline constexpr std::size_t kQrBarcodeBuilderMaximumFieldBytes = 512U;

enum class CodePayloadKind { plain_text, url, contact_card, wifi, calendar_event, product_identifier };
enum class CodeSymbology { qr_code, code_128, ean_13, upc_a };
enum class QrErrorCorrection { low, medium, quartile, high };

struct PlainTextCodePayload {
    std::string text;
};

struct UrlCodePayload {
    std::string url;
};

struct ContactCardCodePayload {
    std::string formatted_name;
    std::string family_name;
    std::string given_name;
    std::string additional_name;
    std::string prefix;
    std::string suffix;
    std::string organization;
    std::vector<std::string> phone_numbers;
    std::vector<std::string> email_addresses;
    std::string url;
};

enum class WifiAuthentication { open, wpa, wep };

struct WifiCodePayload {
    std::string ssid;
    WifiAuthentication authentication{WifiAuthentication::wpa};
    std::string password;
    bool hidden{};
};

struct CalendarEventCodePayload {
    // One standards-compliant VEVENT requires these explicit UTC values; local timezones and
    // recurrence rules are outside this generator's supported scope.
    // RFC 5545 UTC date-time form: YYYYMMDDTHHMMSSZ.
    std::string dtstamp_utc;
    std::string uid;
    std::string start_utc;
    std::string end_utc;
    std::string summary;
    std::string location;
    std::string description;
};

struct ProductIdentifierCodePayload {
    std::string identifier;
};

using CodeBuilderPayload = std::variant<PlainTextCodePayload, UrlCodePayload, ContactCardCodePayload,
                                       WifiCodePayload, CalendarEventCodePayload, ProductIdentifierCodePayload>;

struct CodeBuildRequest {
    CodeBuilderPayload payload;
    // EAN-13 and UPC-A are restricted to product identifiers with a supplied valid check digit.
    // Code 128 accepts product identifiers or plain text, limited to printable ASCII.
    CodeSymbology symbology{CodeSymbology::qr_code};
    QrErrorCorrection error_correction{QrErrorCorrection::medium};
};

struct CodeBuilderOptions {
    std::size_t maximum_payload_bytes{kQrBarcodeBuilderMaximumPayloadBytes};
    std::size_t maximum_pixels_per_symbol{kQrBarcodeBuilderMaximumPixelsPerSymbol};
    std::size_t maximum_batch_payload_bytes{kQrBarcodeBuilderMaximumBatchPayloadBytes};
    std::size_t maximum_batch_pixels{kQrBarcodeBuilderMaximumBatchPixels};
    std::size_t maximum_batch_items{kQrBarcodeBuilderMaximumBatchItems};
};

struct CodeBuilderArtifact {
    CodePayloadKind payload_kind{CodePayloadKind::plain_text};
    CodeSymbology symbology{CodeSymbology::qr_code};
    QrErrorCorrection error_correction{QrErrorCorrection::medium};
    std::size_t encoded_payload_bytes{};
    std::uint32_t width{};
    std::uint32_t height{};
    // Luminance raster from ZXing: black is 0 and white is 255. The payload itself is not retained.
    std::vector<std::uint8_t> luminance_pixels;
    bool decode_verified{};
    bool error_correction_applied{}; // False for linear symbologies.
};

struct CodeBuilderBatchReport {
    std::vector<CodeBuilderArtifact> artifacts;
    std::size_t total_payload_bytes{};
    std::size_t total_pixels{};
};

struct CodeSvgOptions {
    std::uint32_t width_mm{40U};
    std::uint32_t height_mm{40U};
    std::size_t maximum_svg_bytes{kQrBarcodeBuilderMaximumSvgBytes};
};

struct PrintableCodeSheetOptions {
    std::uint32_t page_width_mm{210U};
    std::uint32_t page_height_mm{297U};
    std::uint32_t margin_mm{8U};
    std::uint32_t gap_mm{5U};
    std::size_t columns{3U};
    std::size_t rows{5U};
    std::size_t maximum_svg_bytes{kQrBarcodeBuilderMaximumBatchSvgBytes};
};

// The generator serializes user-provided data locally, encodes it, rasterizes it at four pixels per
// module, and verifies the raster using the local code-reader API. The artifact stores pixels but
// not the input payload. It never opens URLs, contacts services, or includes payload text in SVG.
[[nodiscard]] OperationResult<CodeBuilderArtifact>
build_code(const CodeBuildRequest& request, const CodeBuilderOptions& options = {},
           std::stop_token cancellation = {});

[[nodiscard]] OperationResult<CodeBuilderBatchReport>
build_code_batch(std::span<const CodeBuildRequest> requests, const CodeBuilderOptions& options = {},
                 std::stop_token cancellation = {});

[[nodiscard]] OperationResult<std::string> export_code_svg(const CodeBuilderArtifact& artifact,
                                                           const CodeSvgOptions& options = {});

[[nodiscard]] OperationResult<std::string>
export_printable_code_sheet(std::span<const CodeBuilderArtifact> artifacts,
                            const PrintableCodeSheetOptions& options = {},
                            std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(CodePayloadKind kind) noexcept;
[[nodiscard]] std::string_view to_string(CodeSymbology symbology) noexcept;
[[nodiscard]] std::string_view to_string(QrErrorCorrection level) noexcept;

} // namespace nudglet::diagnostics
