// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kUniversalCodeReaderMaximumImageBytes = 64U << 20U;
inline constexpr std::size_t kUniversalCodeReaderMaximumPixels = 16'000'000U;
inline constexpr std::uint32_t kUniversalCodeReaderMaximumDimension = 16'384U;
inline constexpr std::size_t kUniversalCodeReaderMaximumSymbols = 64U;
inline constexpr std::size_t kUniversalCodeReaderMaximumPayloadBytes = 1U << 20U;
inline constexpr std::size_t kUniversalCodeReaderMaximumParsedFields = 128U;

enum class CodeImagePixelFormat { luminance8, rgb24, bgr24, rgba32, bgra32 };

enum class DecodedPayloadKind { binary, text, url, wifi_network, contact, gs1 };

struct CodeImageView {
    // Non-owning, caller-owned pixels. The buffer must remain alive for the duration of decode.
    std::span<const std::uint8_t> pixels;
    std::uint32_t width{};
    std::uint32_t height{};
    // Bytes between rows. Zero means tightly packed.
    std::size_t row_stride{};
    CodeImagePixelFormat pixel_format{CodeImagePixelFormat::luminance8};
};

struct UniversalCodeReaderOptions {
    std::size_t maximum_symbols{16U};
    std::size_t maximum_payload_bytes{kUniversalCodeReaderMaximumPayloadBytes};
    bool try_harder{true};
    bool try_rotate{true};
    bool try_invert{true};
    bool try_downscale{true};
};

struct DecodedWifiPayload {
    std::string ssid;
    std::string authentication;
    std::optional<std::string> password;
    bool hidden{};
};

struct ContactCodePayload {
    std::vector<std::string> names;
    std::vector<std::string> phone_numbers;
    std::vector<std::string> email_addresses;
    std::vector<std::string> organizations;
};

struct CodePayloadInterpretation {
    DecodedPayloadKind kind{DecodedPayloadKind::binary};
    // UTF-8 display text. Empty when the payload is binary or has invalid UTF-8.
    std::string text;
    // Present for recognized URI payloads. The reader never opens or fetches this URI.
    std::optional<std::string> url;
    std::optional<DecodedWifiPayload> wifi;
    std::optional<ContactCodePayload> contact;
    // GS1 data is returned as decoder-rendered text here; raw bytes remain on DecodedCode.
    bool gs1{};
};

struct CodeImagePoint {
    std::int32_t x{};
    std::int32_t y{};
};

struct DecodedCode {
    // Canonical ZXing enum name (for example "QRCode" or "EAN13") and display name.
    std::string format;
    std::string format_name;
    std::vector<std::uint8_t> raw_payload;
    // Empty when the decoder cannot render the payload as UTF-8 text.
    std::string text;
    std::string symbology_identifier;
    CodePayloadInterpretation interpretation;
    std::array<CodeImagePoint, 4U> corners{};
    int rotation_degrees{};
    int structured_append_index{-1};
    int structured_append_size{-1};
    bool gs1{};
    bool payload_truncated{};
    bool mirrored{};
    bool inverted{};
};

struct UniversalCodeReaderReport {
    std::uint32_t image_width{};
    std::uint32_t image_height{};
    std::vector<DecodedCode> codes;
    bool results_truncated{};
};

// Interprets already-decoded UTF-8 text without opening links or performing external actions.
// GS1 is identified by ZXing metadata and is deliberately not reparsed into application
// identifiers here; consumers receive both decoder text and the original raw payload.
[[nodiscard]] CodePayloadInterpretation interpret_code_payload(std::string_view text,
                                                                bool is_gs1 = false);

// Decodes caller-supplied, already-decoded image pixels only. Supported symbologies include QR,
// Micro QR, Data Matrix, Aztec, PDF417, Code 128/39, and EAN/UPC where enabled by the pinned
// ZXing-C++ build. The input buffer, dimensions, stride, result count, and copied payloads are
// bounded. This API does not load image files, PDFs, camera streams, or URLs.
//
// ZXing-C++ 3.2.0 performs a synchronous scan and has no stop-token callback in ReadBarcodes.
// Cancellation is checked before and after that call; a running native decode cannot be
// preempted. Cancellation after the call discards results and returns cancelled.
[[nodiscard]] OperationResult<UniversalCodeReaderReport>
decode_universal_codes(const CodeImageView& image, const UniversalCodeReaderOptions& options = {},
                       std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(CodeImagePixelFormat format) noexcept;
[[nodiscard]] std::string_view to_string(DecodedPayloadKind kind) noexcept;

} // namespace nudglet::diagnostics
