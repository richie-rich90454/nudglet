// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pem_bundle_inspector.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

struct Cancelled final {};

struct Tlv {
    unsigned char tag{};
    std::string_view value;
};

struct CertificateParseResult {
    std::optional<PemCertificateMetadata> metadata;
    PemBundleFindingKind failure{PemBundleFindingKind::invalid_certificate};
    std::string message;
};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] bool is_space(char value) noexcept {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n';
}

[[nodiscard]] std::string_view trim_ascii(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1U);
    }
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
        value.remove_suffix(1U);
    }
    return value;
}

[[nodiscard]] std::optional<std::size_t> invalid_utf8_offset(std::string_view text,
                                                             std::stop_token cancellation) {
    for (std::size_t offset = 0U; offset < text.size();) {
        if ((offset & 0xFFFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const auto first = static_cast<unsigned char>(text[offset]);
        if (first <= 0x7FU) {
            ++offset;
            continue;
        }
        std::size_t width = 0U;
        if (first >= 0xC2U && first <= 0xDFU) {
            width = 2U;
        } else if (first >= 0xE0U && first <= 0xEFU) {
            width = 3U;
        } else if (first >= 0xF0U && first <= 0xF4U) {
            width = 4U;
        } else {
            return offset;
        }
        if (width > text.size() - offset) {
            return offset;
        }
        const auto second = static_cast<unsigned char>(text[offset + 1U]);
        if (second < 0x80U || second > 0xBFU || (first == 0xE0U && second < 0xA0U) ||
            (first == 0xEDU && second > 0x9FU) || (first == 0xF0U && second < 0x90U) ||
            (first == 0xF4U && second > 0x8FU)) {
            return offset;
        }
        for (std::size_t index = 2U; index < width; ++index) {
            const auto byte = static_cast<unsigned char>(text[offset + index]);
            if (byte < 0x80U || byte > 0xBFU) {
                return offset + index;
            }
        }
        offset += width;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<Tlv> read_tlv(std::string_view bytes, std::size_t& offset) noexcept {
    if (offset >= bytes.size()) {
        return std::nullopt;
    }
    const auto tag = static_cast<unsigned char>(bytes[offset++]);
    if ((tag & 0x1FU) == 0x1FU || offset >= bytes.size()) {
        return std::nullopt;
    }
    auto length = static_cast<unsigned char>(bytes[offset++]);
    std::size_t content_length = 0U;
    if ((length & 0x80U) == 0U) {
        content_length = length;
    } else {
        const auto length_octets = static_cast<std::size_t>(length & 0x7FU);
        if (length_octets == 0U || length_octets > sizeof(std::size_t) ||
            length_octets > bytes.size() - offset || bytes[offset] == '\0') {
            return std::nullopt;
        }
        for (std::size_t index = 0U; index < length_octets; ++index) {
            if (content_length > (std::numeric_limits<std::size_t>::max() >> 8U)) {
                return std::nullopt;
            }
            content_length = (content_length << 8U) | static_cast<unsigned char>(bytes[offset++]);
        }
        if (content_length < 128U) {
            return std::nullopt;
        }
    }
    if (content_length > bytes.size() - offset) {
        return std::nullopt;
    }
    const auto content = bytes.substr(offset, content_length);
    offset += content_length;
    return Tlv{tag, content};
}

[[nodiscard]] bool is_single_tlv(std::string_view bytes, unsigned char expected_tag, Tlv& result) noexcept {
    std::size_t offset = 0U;
    const auto item = read_tlv(bytes, offset);
    if (!item || item->tag != expected_tag || offset != bytes.size()) {
        return false;
    }
    result = *item;
    return true;
}

[[nodiscard]] bool valid_bit_string(std::string_view contents) noexcept {
    if (contents.empty()) {
        return false;
    }
    const auto unused_bits = static_cast<unsigned char>(contents.front());
    if (unused_bits > 7U || (contents.size() == 1U && unused_bits != 0U)) {
        return false;
    }
    if (unused_bits != 0U) {
        const auto mask = static_cast<unsigned char>((1U << unused_bits) - 1U);
        if ((static_cast<unsigned char>(contents.back()) & mask) != 0U) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::optional<std::string> decode_base64(std::string_view encoded,
                                                       std::stop_token cancellation) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string output;
    output.reserve((encoded.size() / 4U) * 3U + 2U);
    std::uint32_t accumulator = 0U;
    std::size_t bit_count = 0U;
    std::size_t padding = 0U;
    bool saw_padding = false;
    std::size_t symbols = 0U;
    for (const char character : encoded) {
        if ((symbols & 0xFFFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        if (is_space(character)) {
            continue;
        }
        ++symbols;
        if (character == '=') {
            saw_padding = true;
            ++padding;
            if (padding > 2U) {
                return std::nullopt;
            }
            continue;
        }
        const auto value = alphabet.find(character);
        if (value == std::string_view::npos || saw_padding) {
            return std::nullopt;
        }
        accumulator = (accumulator << 6U) | static_cast<std::uint32_t>(value);
        bit_count += 6U;
        if (bit_count >= 8U) {
            bit_count -= 8U;
            output.push_back(static_cast<char>((accumulator >> bit_count) & 0xFFU));
            accumulator &= bit_count == 0U ? 0U : (1U << bit_count) - 1U;
        }
    }
    const auto data_symbols = symbols - padding;
    const auto remainder = data_symbols % 4U;
    if (remainder == 1U || (padding != 0U && symbols % 4U != 0U) || (padding == 1U && remainder != 3U) ||
        (padding == 2U && remainder != 2U) || (bit_count != 0U && accumulator != 0U)) {
        return std::nullopt;
    }
    return output;
}

[[nodiscard]] std::string hex_encode(std::string_view bytes, std::size_t maximum_bytes = 128U) {
    constexpr char digits[] = "0123456789ABCDEF";
    const auto count = std::min(bytes.size(), maximum_bytes);
    std::string result;
    result.reserve(count * 2U + (bytes.size() > count ? 3U : 0U));
    for (std::size_t index = 0U; index < count; ++index) {
        const auto byte = static_cast<unsigned char>(bytes[index]);
        result.push_back(digits[byte >> 4U]);
        result.push_back(digits[byte & 0x0FU]);
    }
    if (bytes.size() > count) {
        result += "...";
    }
    return result;
}

[[nodiscard]] std::optional<std::string> decode_oid(std::string_view bytes) {
    if (bytes.empty()) {
        return std::nullopt;
    }
    std::vector<std::uint64_t> arcs;
    std::uint64_t value = 0U;
    bool first_component = true;
    bool continuation = false;
    for (const unsigned char byte : bytes) {
        if (value > (std::numeric_limits<std::uint64_t>::max() >> 7U)) {
            return std::nullopt;
        }
        value = (value << 7U) | static_cast<std::uint64_t>(byte & 0x7FU);
        continuation = (byte & 0x80U) != 0U;
        if (continuation) {
            continue;
        }
        if (first_component) {
            const auto first = std::min<std::uint64_t>(value / 40U, 2U);
            arcs.push_back(first);
            arcs.push_back(value - first * 40U);
            first_component = false;
        } else {
            arcs.push_back(value);
        }
        value = 0U;
    }
    if (continuation || arcs.size() < 2U) {
        return std::nullopt;
    }
    std::string result;
    for (const auto arc : arcs) {
        if (!result.empty()) {
            result.push_back('.');
        }
        result += std::to_string(arc);
    }
    return result;
}

[[nodiscard]] std::string oid_name(std::string_view oid) {
    if (oid == "2.5.4.3")
        return "CN";
    if (oid == "2.5.4.6")
        return "C";
    if (oid == "2.5.4.7")
        return "L";
    if (oid == "2.5.4.8")
        return "ST";
    if (oid == "2.5.4.10")
        return "O";
    if (oid == "2.5.4.11")
        return "OU";
    if (oid == "2.5.4.5")
        return "serialNumber";
    if (oid == "1.2.840.113549.1.9.1")
        return "emailAddress";
    return std::string(oid);
}

void append_utf8(std::string& output, std::uint32_t codepoint) {
    if (codepoint <= 0x7FU) {
        output.push_back(static_cast<char>(codepoint));
    } else if (codepoint <= 0x7FFU) {
        output.push_back(static_cast<char>(0xC0U | (codepoint >> 6U)));
        output.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
    } else if (codepoint <= 0xFFFFU) {
        output.push_back(static_cast<char>(0xE0U | (codepoint >> 12U)));
        output.push_back(static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3FU)));
        output.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
    } else {
        output.push_back(static_cast<char>(0xF0U | (codepoint >> 18U)));
        output.push_back(static_cast<char>(0x80U | ((codepoint >> 12U) & 0x3FU)));
        output.push_back(static_cast<char>(0x80U | ((codepoint >> 6U) & 0x3FU)));
        output.push_back(static_cast<char>(0x80U | (codepoint & 0x3FU)));
    }
}

[[nodiscard]] std::optional<std::string> decode_asn1_string(const Tlv& item) {
    if (item.value.size() > kPemBundleInspectorMaximumNameBytes) {
        return std::nullopt;
    }
    if (item.tag == 0x0CU) {
        if (invalid_utf8_offset(item.value, {})) {
            return std::nullopt;
        }
        return std::string(item.value);
    }
    if (item.tag == 0x13U || item.tag == 0x16U || item.tag == 0x14U) {
        std::string result;
        result.reserve(item.value.size());
        for (const unsigned char byte : item.value) {
            if ((item.tag != 0x14U && byte > 0x7FU) || byte == 0U) {
                return std::nullopt;
            }
            if (item.tag == 0x14U && byte >= 0x80U) {
                append_utf8(result, byte);
            } else {
                result.push_back(static_cast<char>(byte));
            }
        }
        return result;
    }
    if (item.tag == 0x1EU) {
        if ((item.value.size() & 1U) != 0U) {
            return std::nullopt;
        }
        std::string result;
        for (std::size_t offset = 0U; offset < item.value.size(); offset += 2U) {
            const auto high = static_cast<unsigned char>(item.value[offset]);
            const auto low = static_cast<unsigned char>(item.value[offset + 1U]);
            const auto codepoint = (static_cast<std::uint32_t>(high) << 8U) | low;
            if (codepoint >= 0xD800U && codepoint <= 0xDFFFU) {
                return std::nullopt;
            }
            append_utf8(result, codepoint);
        }
        return result;
    }
    return std::nullopt;
}

[[nodiscard]] std::string escape_name_value(std::string_view value) {
    std::string result;
    result.reserve(value.size() + 8U);
    for (std::size_t index = 0U; index < value.size(); ++index) {
        const auto character = value[index];
        if (character == ',' || character == '+' || character == '"' || character == '\\' ||
            character == '<' || character == '>' || character == ';' || character == '=') {
            result.push_back('\\');
        }
        if ((index == 0U && (character == ' ' || character == '#')) ||
            (index + 1U == value.size() && character == ' ')) {
            result.push_back('\\');
        }
        result.push_back(character);
    }
    return result;
}

[[nodiscard]] std::optional<std::string> parse_name(std::string_view name_content) {
    std::vector<std::vector<std::string>> rdns;
    std::size_t rdn_offset = 0U;
    while (rdn_offset < name_content.size()) {
        const auto set_item = read_tlv(name_content, rdn_offset);
        if (!set_item || set_item->tag != 0x31U) {
            return std::nullopt;
        }
        const auto& set = *set_item;
        std::vector<std::string> attributes;
        std::size_t attribute_offset = 0U;
        while (attribute_offset < set.value.size()) {
            const auto attribute_item = read_tlv(set.value, attribute_offset);
            if (!attribute_item || attribute_item->tag != 0x30U) {
                return std::nullopt;
            }
            std::size_t field_offset = 0U;
            const auto oid_item = read_tlv(attribute_item->value, field_offset);
            const auto value_item = read_tlv(attribute_item->value, field_offset);
            if (!oid_item || oid_item->tag != 0x06U || !value_item ||
                field_offset != attribute_item->value.size()) {
                return std::nullopt;
            }
            const auto oid = decode_oid(oid_item->value);
            const auto value = decode_asn1_string(*value_item);
            if (!oid || !value) {
                return std::nullopt;
            }
            attributes.push_back(oid_name(*oid) + "=" + escape_name_value(*value));
        }
        rdns.push_back(std::move(attributes));
    }
    std::string result;
    for (auto rdn = rdns.rbegin(); rdn != rdns.rend(); ++rdn) {
        if (!result.empty()) {
            result.push_back(',');
        }
        for (std::size_t index = 0U; index < rdn->size(); ++index) {
            if (index != 0U) {
                result.push_back('+');
            }
            result += (*rdn)[index];
        }
        if (result.size() > kPemBundleInspectorMaximumNameBytes) {
            return std::nullopt;
        }
    }
    return result;
}

[[nodiscard]] std::string algorithm_name(std::string_view oid) {
    if (oid == "1.2.840.113549.1.1.1")
        return "RSA";
    if (oid == "1.2.840.10045.2.1")
        return "EC";
    if (oid == "1.3.101.112")
        return "Ed25519";
    if (oid == "1.3.101.110")
        return "X25519";
    if (oid == "1.2.840.10040.4.1")
        return "DSA";
    return std::string(oid);
}

[[nodiscard]] std::optional<std::string> parse_algorithm_oid(std::string_view algorithm_content) {
    std::size_t offset = 0U;
    const auto oid = read_tlv(algorithm_content, offset);
    if (!oid || oid->tag != 0x06U) {
        return std::nullopt;
    }
    if (offset < algorithm_content.size()) {
        const auto parameters = read_tlv(algorithm_content, offset);
        if (!parameters || offset != algorithm_content.size()) {
            return std::nullopt;
        }
    }
    return decode_oid(oid->value);
}

[[nodiscard]] std::optional<std::size_t> rsa_modulus_bits(std::string_view public_key_der) {
    Tlv sequence;
    if (!is_single_tlv(public_key_der, 0x30U, sequence)) {
        return std::nullopt;
    }
    std::size_t offset = 0U;
    const auto modulus = read_tlv(sequence.value, offset);
    if (!modulus || modulus->tag != 0x02U || modulus->value.empty()) {
        return std::nullopt;
    }
    auto bytes = modulus->value;
    while (bytes.size() > 1U && static_cast<unsigned char>(bytes.front()) == 0U) {
        bytes.remove_prefix(1U);
    }
    auto first = static_cast<unsigned char>(bytes.front());
    std::size_t leading_zero_bits = 0U;
    for (unsigned char mask = 0x80U; mask != 0U && (first & mask) == 0U; mask >>= 1U) {
        ++leading_zero_bits;
    }
    return bytes.size() * 8U - leading_zero_bits;
}

class SecureDecodedBuffer final {
public:
    explicit SecureDecodedBuffer(std::size_t capacity)
        : bytes_(capacity == 0U ? nullptr : std::unique_ptr<char[]>(new char[capacity])),
          capacity_(capacity) {}

    SecureDecodedBuffer(const SecureDecodedBuffer&) = delete;
    SecureDecodedBuffer& operator=(const SecureDecodedBuffer&) = delete;
    SecureDecodedBuffer(SecureDecodedBuffer&&) noexcept = default;
    SecureDecodedBuffer& operator=(SecureDecodedBuffer&&) = delete;

    ~SecureDecodedBuffer() {
        if (!bytes_) return;
        volatile unsigned char* cursor = reinterpret_cast<volatile unsigned char*>(bytes_.get());
        for (std::size_t index = 0U; index < capacity_; ++index) cursor[index] = 0U;
    }

    [[nodiscard]] bool push_back(char value) noexcept {
        if (size_ >= capacity_) return false;
        bytes_[size_++] = value;
        return true;
    }

    [[nodiscard]] std::string_view view() const noexcept {
        return {bytes_.get(), size_};
    }

private:
    std::unique_ptr<char[]> bytes_;
    std::size_t capacity_{};
    std::size_t size_{};
};

template <typename T> class VolatileScalarWiper final {
public:
    explicit VolatileScalarWiper(T& value) noexcept : value_(value) {}
    VolatileScalarWiper(const VolatileScalarWiper&) = delete;
    VolatileScalarWiper& operator=(const VolatileScalarWiper&) = delete;
    ~VolatileScalarWiper() noexcept {
        volatile T* value = &value_;
        *value = T{};
    }

private:
    T& value_;
};

[[nodiscard]] std::optional<SecureDecodedBuffer> decode_private_payload(
    std::string_view encoded, std::stop_token cancellation) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::size_t symbols{};
    std::size_t padding{};
    bool saw_padding{};
    for (const char character : encoded) {
        if ((symbols & 0xFFFU) == 0U && cancellation.stop_requested()) throw Cancelled{};
        if (is_space(character)) continue;
        if (character == '=') {
            saw_padding = true;
            ++padding;
            ++symbols;
            if (padding > 2U) return std::nullopt;
        } else {
            if (saw_padding || alphabet.find(character) == std::string_view::npos) return std::nullopt;
            ++symbols;
        }
    }
    const auto data_symbols = symbols - padding;
    const auto remainder = data_symbols % 4U;
    if (symbols == 0U || remainder == 1U ||
        (padding != 0U && (symbols % 4U != 0U ||
                           (padding == 1U && remainder != 3U) ||
                           (padding == 2U && remainder != 2U)))) {
        return std::nullopt;
    }
    const auto capacity = (data_symbols / 4U) * 3U + ((data_symbols % 4U) * 6U) / 8U;
    SecureDecodedBuffer decoded(capacity);
    std::uint32_t accumulator{};
    [[maybe_unused]] VolatileScalarWiper wipe_accumulator{accumulator};
    std::size_t bit_count{};
    std::size_t processed{};
    std::size_t actual_padding{};
    bool decoding_padding{};
    for (const char character : encoded) {
        if ((processed & 0xFFFU) == 0U && cancellation.stop_requested()) throw Cancelled{};
        if (is_space(character)) continue;
        ++processed;
        if (character == '=') {
            decoding_padding = true;
            ++actual_padding;
            continue;
        }
        if (decoding_padding) return std::nullopt;
        auto value = alphabet.find(character);
        if (value == std::string_view::npos) return std::nullopt;
        [[maybe_unused]] VolatileScalarWiper wipe_value{value};
        accumulator = (accumulator << 6U) | static_cast<std::uint32_t>(value);
        bit_count += 6U;
        if (bit_count >= 8U) {
            bit_count -= 8U;
            if (!decoded.push_back(static_cast<char>((accumulator >> bit_count) & 0xFFU))) {
                return std::nullopt;
            }
            accumulator &= bit_count == 0U ? 0U : (1U << bit_count) - 1U;
        }
    }
    if (actual_padding != padding || decoded.view().size() != capacity ||
        (bit_count != 0U && accumulator != 0U)) {
        return std::nullopt;
    }
    return std::optional<SecureDecodedBuffer>{std::move(decoded)};
}

[[nodiscard]] std::optional<std::size_t> positive_integer_bits(
    const Tlv& integer, std::stop_token cancellation) {
    if (integer.tag != 0x02U || integer.value.empty() ||
        (static_cast<unsigned char>(integer.value.front()) & 0x80U) != 0U) return std::nullopt;
    auto bytes = integer.value;
    while (bytes.size() > 1U && static_cast<unsigned char>(bytes.front()) == 0U) {
        if (((integer.value.size() - bytes.size()) & 0xFFFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        if ((static_cast<unsigned char>(bytes[1U]) & 0x80U) == 0U) return std::nullopt;
        bytes.remove_prefix(1U);
    }
    const auto first = static_cast<unsigned char>(bytes.front());
    if (first == 0U) return std::nullopt;
    std::size_t leading_zero_bits{};
    for (unsigned char mask = 0x80U; mask != 0U && (first & mask) == 0U; mask >>= 1U) {
        ++leading_zero_bits;
    }
    return bytes.size() * 8U - leading_zero_bits;
}

[[nodiscard]] bool is_nonempty_positive_integer(const Tlv& item) noexcept {
    return item.tag == 0x02U && !item.value.empty() &&
           (static_cast<unsigned char>(item.value.front()) & 0x80U) == 0U;
}

struct PrivateKeyParseResult {
    std::optional<PemPrivateKeyMetadata> metadata;
    PemBundleFindingKind finding{PemBundleFindingKind::invalid_der};
    std::string_view message{"Private-key payload is not a supported DER key structure."};
};

[[nodiscard]] PrivateKeyParseResult unsupported_private_key(std::string_view message) {
    return {std::nullopt, PemBundleFindingKind::unsupported_private_key, message};
}

[[nodiscard]] PrivateKeyParseResult invalid_private_key(std::string_view message) {
    return {std::nullopt, PemBundleFindingKind::invalid_der, message};
}

[[nodiscard]] std::optional<std::size_t> known_curve_bits(std::string_view oid) noexcept {
    if (oid == "1.2.840.10045.3.1.7" || oid == "1.3.132.0.10") return 256U;
    if (oid == "1.3.132.0.34") return 384U;
    if (oid == "1.3.132.0.35") return 521U;
    if (oid == "1.3.132.0.33") return 224U;
    if (oid == "1.2.840.10045.3.1.1") return 192U;
    return std::nullopt;
}

[[nodiscard]] std::optional<std::string> named_curve_oid(const Tlv& parameters) {
    if (parameters.tag != 0x06U || parameters.value.size() > 128U) return std::nullopt;
    return decode_oid(parameters.value);
}

[[nodiscard]] PrivateKeyParseResult parse_rsa_private(std::string_view der,
                                                       std::stop_token cancellation) {
    Tlv sequence;
    if (!is_single_tlv(der, 0x30U, sequence)) return invalid_private_key("RSA private key is not one complete DER sequence.");
    std::size_t offset{};
    const auto version = read_tlv(sequence.value, offset);
    if (!version || version->tag != 0x02U || version->value.size() != 1U ||
        static_cast<unsigned char>(version->value.front()) > 1U) {
        return invalid_private_key("RSA private-key version is malformed.");
    }
    if (static_cast<unsigned char>(version->value.front()) == 1U) {
        return unsupported_private_key("Multi-prime RSA private keys are not structurally inspected.");
    }
    std::optional<std::size_t> modulus_bits;
    for (std::size_t index = 0U; index < 8U; ++index) {
        if ((index & 0x3U) == 0U && cancellation.stop_requested()) throw Cancelled{};
        const auto integer = read_tlv(sequence.value, offset);
        if (!integer || !is_nonempty_positive_integer(*integer)) {
            return invalid_private_key("RSA private-key integer fields are malformed.");
        }
        if (index == 0U) modulus_bits = positive_integer_bits(*integer, cancellation);
    }
    if (offset != sequence.value.size() || !modulus_bits.has_value()) {
        return invalid_private_key("RSA private-key fields are incomplete or malformed.");
    }
    PemPrivateKeyMetadata metadata;
    metadata.algorithm = "RSA";
    metadata.key_bits = modulus_bits;
    return {std::move(metadata), PemBundleFindingKind::invalid_der, {}};
}

[[nodiscard]] PrivateKeyParseResult parse_dsa_private(std::string_view der,
                                                       std::stop_token cancellation) {
    Tlv sequence;
    if (!is_single_tlv(der, 0x30U, sequence)) return invalid_private_key("DSA private key is not one complete DER sequence.");
    std::size_t offset{};
    const auto version = read_tlv(sequence.value, offset);
    if (!version || version->tag != 0x02U || version->value.size() != 1U ||
        static_cast<unsigned char>(version->value.front()) != 0U) {
        return invalid_private_key("DSA private-key version is malformed or unsupported.");
    }
    std::optional<std::size_t> p_bits;
    for (std::size_t index = 0U; index < 5U; ++index) {
        if ((index & 0x3U) == 0U && cancellation.stop_requested()) throw Cancelled{};
        const auto integer = read_tlv(sequence.value, offset);
        if (!integer || !is_nonempty_positive_integer(*integer)) {
            return invalid_private_key("DSA private-key integer fields are malformed.");
        }
        if (index == 0U) p_bits = positive_integer_bits(*integer, cancellation);
    }
    if (offset != sequence.value.size() || !p_bits.has_value()) {
        return invalid_private_key("DSA private-key fields are incomplete or malformed.");
    }
    PemPrivateKeyMetadata metadata;
    metadata.algorithm = "DSA";
    metadata.key_bits = p_bits;
    return {std::move(metadata), PemBundleFindingKind::invalid_der, {}};
}

[[nodiscard]] PrivateKeyParseResult parse_ec_private(std::string_view der,
                                                      std::optional<std::string> outer_curve,
                                                      std::stop_token cancellation) {
    Tlv sequence;
    if (!is_single_tlv(der, 0x30U, sequence)) return invalid_private_key("EC private key is not one complete DER sequence.");
    std::size_t offset{};
    const auto version = read_tlv(sequence.value, offset);
    const auto scalar = read_tlv(sequence.value, offset);
    if (!version || version->tag != 0x02U || version->value.size() != 1U ||
        static_cast<unsigned char>(version->value.front()) != 1U || !scalar || scalar->tag != 0x04U ||
        scalar->value.empty()) {
        return invalid_private_key("EC private-key version or scalar field is malformed.");
    }
    std::optional<std::string> inner_curve;
    bool saw_public_key{};
    while (offset < sequence.value.size()) {
        if (cancellation.stop_requested()) throw Cancelled{};
        const auto optional = read_tlv(sequence.value, offset);
        if (!optional) return invalid_private_key("EC private-key optional fields are malformed.");
        if (optional->tag == 0xA0U && !inner_curve.has_value()) {
            Tlv curve;
            if (!is_single_tlv(optional->value, 0x06U, curve)) {
                return invalid_private_key("EC private-key curve parameters are malformed.");
            }
            inner_curve = named_curve_oid(curve);
            if (!inner_curve.has_value()) return invalid_private_key("EC private-key curve identifier is malformed.");
        } else if (optional->tag == 0xA1U && !saw_public_key) {
            Tlv public_key;
            if (!is_single_tlv(optional->value, 0x03U, public_key) || !valid_bit_string(public_key.value)) {
                return invalid_private_key("EC private-key public point field is malformed.");
            }
            saw_public_key = true;
        } else {
            return invalid_private_key("EC private-key optional fields are duplicated or unsupported.");
        }
    }
    if (inner_curve && outer_curve && *inner_curve != *outer_curve) {
        return invalid_private_key("PKCS#8 and EC private-key curve identifiers disagree.");
    }
    auto curve = inner_curve ? std::move(inner_curve) : std::move(outer_curve);
    if (!curve.has_value()) {
        return unsupported_private_key("EC private key has no supported named-curve identifier.");
    }
    PemPrivateKeyMetadata metadata;
    metadata.algorithm = "EC";
    metadata.key_bits = known_curve_bits(*curve);
    metadata.curve_identifier = std::move(curve);
    return {std::move(metadata), PemBundleFindingKind::invalid_der, {}};
}

[[nodiscard]] PrivateKeyParseResult parse_pkcs8_private(std::string_view der,
                                                         std::stop_token cancellation) {
    Tlv sequence;
    if (!is_single_tlv(der, 0x30U, sequence)) return invalid_private_key("PKCS#8 key is not one complete DER sequence.");
    std::size_t offset{};
    const auto version = read_tlv(sequence.value, offset);
    const auto algorithm = read_tlv(sequence.value, offset);
    const auto private_octets = read_tlv(sequence.value, offset);
    if (!version || version->tag != 0x02U || version->value.size() != 1U ||
        static_cast<unsigned char>(version->value.front()) > 1U || !algorithm || algorithm->tag != 0x30U ||
        !private_octets || private_octets->tag != 0x04U || private_octets->value.empty()) {
        return invalid_private_key("PKCS#8 version, algorithm, or private-key field is malformed.");
    }
    bool saw_attributes{};
    bool saw_public_key{};
    while (offset < sequence.value.size()) {
        const auto optional = read_tlv(sequence.value, offset);
        if (!optional) return invalid_private_key("PKCS#8 optional fields are malformed.");
        if (optional->tag == 0xA0U && !saw_attributes) {
            saw_attributes = true;
        } else if (optional->tag == 0x81U && !saw_public_key && valid_bit_string(optional->value)) {
            saw_public_key = true;
        } else {
            return invalid_private_key("PKCS#8 optional fields are duplicated or unsupported.");
        }
    }
    if (cancellation.stop_requested()) throw Cancelled{};
    std::size_t algorithm_offset{};
    const auto oid = read_tlv(algorithm->value, algorithm_offset);
    if (!oid || oid->tag != 0x06U || oid->value.size() > 128U) {
        return invalid_private_key("PKCS#8 algorithm identifier is malformed.");
    }
    const auto algorithm_oid = decode_oid(oid->value);
    if (!algorithm_oid) return invalid_private_key("PKCS#8 algorithm OID is malformed.");
    std::optional<Tlv> parameters;
    if (algorithm_offset < algorithm->value.size()) {
        parameters = read_tlv(algorithm->value, algorithm_offset);
        if (!parameters || algorithm_offset != algorithm->value.size()) {
            return invalid_private_key("PKCS#8 algorithm parameters are malformed.");
        }
    }
    if (*algorithm_oid == "1.2.840.113549.1.1.1") {
        return parse_rsa_private(private_octets->value, cancellation);
    }
    if (*algorithm_oid == "1.2.840.10045.2.1") {
        if (!parameters.has_value()) return unsupported_private_key("PKCS#8 EC key does not identify a named curve.");
        const auto curve = named_curve_oid(*parameters);
        if (!curve.has_value()) return unsupported_private_key("PKCS#8 EC key uses unsupported curve parameters.");
        return parse_ec_private(private_octets->value, curve, cancellation);
    }
    if (*algorithm_oid == "1.2.840.10040.4.1") {
        if (!parameters.has_value() || parameters->tag != 0x30U) {
            return unsupported_private_key("PKCS#8 DSA key does not include supported DSA parameters.");
        }
        std::size_t parameter_offset{};
        const auto p = read_tlv(parameters->value, parameter_offset);
        const auto q = read_tlv(parameters->value, parameter_offset);
        const auto g = read_tlv(parameters->value, parameter_offset);
        if (!p || !q || !g || parameter_offset != parameters->value.size() ||
            !is_nonempty_positive_integer(*p) || !is_nonempty_positive_integer(*q) ||
            !is_nonempty_positive_integer(*g)) {
            return invalid_private_key("PKCS#8 DSA parameters are malformed.");
        }
        Tlv x;
        if (!is_single_tlv(private_octets->value, 0x02U, x) || !is_nonempty_positive_integer(x)) {
            return invalid_private_key("PKCS#8 DSA private value is malformed.");
        }
        const auto bits = positive_integer_bits(*p, cancellation);
        if (!bits.has_value()) return invalid_private_key("PKCS#8 DSA parameter size is malformed.");
        PemPrivateKeyMetadata metadata;
        metadata.algorithm = "DSA";
        metadata.key_bits = bits;
        return {std::move(metadata), PemBundleFindingKind::invalid_der, {}};
    }
    return unsupported_private_key("PKCS#8 private-key algorithm is not supported for structural inspection.");
}

[[nodiscard]] PrivateKeyParseResult parse_private_key(std::string_view label, std::string_view der,
                                                       std::stop_token cancellation) {
    if (label == "PRIVATE KEY") return parse_pkcs8_private(der, cancellation);
    if (label == "RSA PRIVATE KEY") return parse_rsa_private(der, cancellation);
    if (label == "DSA PRIVATE KEY") return parse_dsa_private(der, cancellation);
    if (label == "EC PRIVATE KEY") return parse_ec_private(der, std::nullopt, cancellation);
    return unsupported_private_key("This private-key PEM label is not supported for structural inspection.");
}

[[nodiscard]] std::optional<std::size_t> public_key_bits(std::string_view algorithm_oid,
                                                         std::string_view bit_string) {
    if (bit_string.empty() || static_cast<unsigned char>(bit_string.front()) != 0U) {
        return std::nullopt;
    }
    const auto key_bytes = bit_string.substr(1U);
    if (algorithm_oid == "1.2.840.113549.1.1.1") {
        return rsa_modulus_bits(key_bytes);
    }
    if (algorithm_oid == "1.3.101.112")
        return 256U;
    if (algorithm_oid == "1.3.101.110")
        return 256U;
    if (algorithm_oid == "1.2.840.10045.2.1" && !key_bytes.empty() &&
        static_cast<unsigned char>(key_bytes.front()) == 0x04U && ((key_bytes.size() - 1U) & 1U) == 0U) {
        return ((key_bytes.size() - 1U) / 2U) * 8U;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::string> format_x509_time(const Tlv& item) {
    const bool utc_time = item.tag == 0x17U;
    const bool generalized_time = item.tag == 0x18U;
    if ((!utc_time && !generalized_time) || item.value.empty() || item.value.back() != 'Z') {
        return std::nullopt;
    }
    const auto digits_length = item.value.size() - 1U;
    if (digits_length != (utc_time ? 12U : 14U)) {
        return std::nullopt;
    }
    for (std::size_t index = 0U; index < digits_length; ++index) {
        if (item.value[index] < '0' || item.value[index] > '9') {
            return std::nullopt;
        }
    }
    auto read_number = [&item](std::size_t offset, std::size_t count) {
        unsigned value = 0U;
        for (std::size_t index = 0U; index < count; ++index) {
            value = value * 10U + static_cast<unsigned>(item.value[offset + index] - '0');
        }
        return value;
    };
    unsigned year = 0U;
    std::size_t field = 0U;
    if (utc_time) {
        const auto short_year = read_number(0U, 2U);
        year = short_year >= 50U ? 1900U + short_year : 2000U + short_year;
        field = 2U;
    } else {
        year = read_number(0U, 4U);
        field = 4U;
    }
    const auto month = read_number(field, 2U);
    const auto day = read_number(field + 2U, 2U);
    const auto hour = read_number(field + 4U, 2U);
    const auto minute = read_number(field + 6U, 2U);
    const auto second = read_number(field + 8U, 2U);
    using namespace std::chrono;
    const year_month_day date{std::chrono::year{static_cast<int>(year)}, std::chrono::month{month},
                              std::chrono::day{day}};
    if (!date.ok() || hour > 23U || minute > 59U || second > 59U) {
        return std::nullopt;
    }
    char output[21]{};
    const auto written = std::snprintf(output, sizeof(output), "%04u-%02u-%02uT%02u:%02u:%02uZ", year, month,
                                       day, hour, minute, second);
    if (written != 20) {
        return std::nullopt;
    }
    return std::string(output, 20U);
}

[[nodiscard]] std::optional<bool> is_expired(std::string_view not_after) {
    if (not_after.size() != 20U) {
        return std::nullopt;
    }
    unsigned year = 0U, month = 0U, day = 0U, hour = 0U, minute = 0U, second = 0U;
    if (std::sscanf(std::string(not_after).c_str(), "%4u-%2u-%2uT%2u:%2u:%2uZ", &year, &month, &day, &hour,
                    &minute, &second) != 6) {
        return std::nullopt;
    }
    using namespace std::chrono;
    const auto expiry = sys_days{year_month_day{std::chrono::year{static_cast<int>(year)},
                                                std::chrono::month{month}, std::chrono::day{day}}} +
                        hours{hour} + minutes{minute} + seconds{second};
    return system_clock::now() > expiry;
}

[[nodiscard]] std::string ip_address(std::string_view bytes) {
    if (bytes.size() == 4U) {
        return std::to_string(static_cast<unsigned char>(bytes[0])) + "." +
               std::to_string(static_cast<unsigned char>(bytes[1])) + "." +
               std::to_string(static_cast<unsigned char>(bytes[2])) + "." +
               std::to_string(static_cast<unsigned char>(bytes[3]));
    }
    if (bytes.size() != 16U) {
        return {};
    }
    std::array<std::uint16_t, 8U> groups{};
    for (std::size_t index = 0U; index < groups.size(); ++index) {
        groups[index] = static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[index * 2U])) << 8U) |
            static_cast<unsigned char>(bytes[index * 2U + 1U]));
    }
    std::size_t best_start = groups.size();
    std::size_t best_length = 1U;
    for (std::size_t index = 0U; index < groups.size();) {
        if (groups[index] != 0U) {
            ++index;
            continue;
        }
        auto end = index;
        while (end < groups.size() && groups[end] == 0U)
            ++end;
        if (end - index > best_length) {
            best_start = index;
            best_length = end - index;
        }
        index = end;
    }
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    for (std::size_t index = 0U; index < groups.size();) {
        if (index == best_start) {
            result += "::";
            index += best_length;
            if (index == groups.size())
                break;
            continue;
        }
        if (!result.empty() && result.back() != ':')
            result.push_back(':');
        const auto value = groups[index];
        bool emitted = false;
        for (int shift = 12; shift >= 0; shift -= 4) {
            const auto nibble = static_cast<std::size_t>((value >> static_cast<unsigned>(shift)) & 0x0FU);
            if (nibble != 0U || emitted || shift == 0) {
                result.push_back(digits[nibble]);
                emitted = true;
            }
        }
        ++index;
    }
    return result;
}

[[nodiscard]] bool parse_san_extension(std::string_view encoded, PemCertificateMetadata& metadata,
                                       std::stop_token cancellation) {
    Tlv sequence;
    if (!is_single_tlv(encoded, 0x30U, sequence)) {
        return false;
    }
    std::size_t offset = 0U;
    while (offset < sequence.value.size()) {
        if ((offset & 0x3FFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const auto name = read_tlv(sequence.value, offset);
        if (!name)
            return false;
        std::string formatted;
        if (name->tag == 0x82U || name->tag == 0x81U || name->tag == 0x86U) {
            for (const unsigned char byte : name->value) {
                if (byte < 0x20U || byte > 0x7EU)
                    return false;
            }
            const auto prefix = name->tag == 0x82U ? "DNS:" : name->tag == 0x81U ? "email:" : "URI:";
            formatted = prefix + std::string(name->value);
        } else if (name->tag == 0x87U) {
            const auto address = ip_address(name->value);
            if (address.empty())
                return false;
            formatted = "IP:" + address;
        } else {
            ++metadata.unsupported_subject_alt_name_count;
            continue;
        }
        if (metadata.subject_alt_names.size() < kPemBundleInspectorMaximumSubjectAltNames) {
            metadata.subject_alt_names.push_back(std::move(formatted));
        } else {
            metadata.san_list_truncated = true;
        }
    }
    return true;
}

[[nodiscard]] bool parse_extensions(std::string_view explicit_extensions, PemCertificateMetadata& metadata,
                                    std::stop_token cancellation) {
    Tlv sequence;
    if (!is_single_tlv(explicit_extensions, 0x30U, sequence))
        return false;
    std::size_t offset = 0U;
    while (offset < sequence.value.size()) {
        if ((offset & 0x3FFU) == 0U && cancellation.stop_requested())
            throw Cancelled{};
        const auto extension = read_tlv(sequence.value, offset);
        if (!extension || extension->tag != 0x30U)
            return false;
        std::size_t field = 0U;
        const auto oid_tlv = read_tlv(extension->value, field);
        if (!oid_tlv || oid_tlv->tag != 0x06U)
            return false;
        const auto oid = decode_oid(oid_tlv->value);
        if (!oid)
            return false;
        auto next = read_tlv(extension->value, field);
        if (!next)
            return false;
        if (next->tag == 0x01U) {
            if (next->value.size() != 1U || (static_cast<unsigned char>(next->value.front()) != 0U &&
                                             static_cast<unsigned char>(next->value.front()) != 0xFFU)) {
                return false;
            }
            next = read_tlv(extension->value, field);
            if (!next)
                return false;
        }
        if (next->tag != 0x04U || field != extension->value.size())
            return false;
        if (*oid == "2.5.29.17" && !parse_san_extension(next->value, metadata, cancellation))
            return false;
    }
    return true;
}

[[nodiscard]] CertificateParseResult parse_certificate(std::string_view der, std::stop_token cancellation) {
    CertificateParseResult failure;
    Tlv certificate;
    if (!is_single_tlv(der, 0x30U, certificate)) {
        failure.failure = PemBundleFindingKind::invalid_der;
        failure.message = "Certificate payload is not one complete DER sequence.";
        return failure;
    }
    std::size_t outer_offset = 0U;
    const auto tbs = read_tlv(certificate.value, outer_offset);
    const auto signature_algorithm = read_tlv(certificate.value, outer_offset);
    const auto signature = read_tlv(certificate.value, outer_offset);
    if (!tbs || tbs->tag != 0x30U || !signature_algorithm || signature_algorithm->tag != 0x30U ||
        !signature || signature->tag != 0x03U || outer_offset != certificate.value.size() ||
        !valid_bit_string(signature->value)) {
        failure.failure = PemBundleFindingKind::invalid_certificate;
        failure.message = "Certificate does not contain the required X.509 fields.";
        return failure;
    }
    std::size_t offset = 0U;
    auto field = read_tlv(tbs->value, offset);
    if (!field) {
        failure.failure = PemBundleFindingKind::invalid_certificate;
        failure.message = "Certificate is missing its serial number.";
        return failure;
    }
    if (field->tag == 0xA0U) {
        Tlv version;
        if (!is_single_tlv(field->value, 0x02U, version) || version.value.size() != 1U ||
            static_cast<unsigned char>(version.value.front()) > 2U) {
            failure.failure = PemBundleFindingKind::invalid_certificate;
            failure.message = "Certificate version field is malformed.";
            return failure;
        }
        field = read_tlv(tbs->value, offset);
    }
    if (!field || field->tag != 0x02U || field->value.empty() || field->value.size() > 64U) {
        failure.failure = PemBundleFindingKind::invalid_certificate;
        failure.message = "Certificate serial number is malformed or exceeds its limit.";
        return failure;
    }
    const auto serial = hex_encode(field->value);
    const auto tbs_signature = read_tlv(tbs->value, offset);
    const auto issuer_tlv = read_tlv(tbs->value, offset);
    const auto validity_tlv = read_tlv(tbs->value, offset);
    const auto subject_tlv = read_tlv(tbs->value, offset);
    const auto spki_tlv = read_tlv(tbs->value, offset);
    if (!tbs_signature || tbs_signature->tag != 0x30U || !issuer_tlv || issuer_tlv->tag != 0x30U ||
        !validity_tlv || validity_tlv->tag != 0x30U || !subject_tlv || subject_tlv->tag != 0x30U ||
        !spki_tlv || spki_tlv->tag != 0x30U) {
        failure.failure = PemBundleFindingKind::invalid_certificate;
        failure.message = "Certificate is missing issuer, validity, subject, or public-key metadata.";
        return failure;
    }
    const auto issuer = parse_name(issuer_tlv->value);
    const auto subject = parse_name(subject_tlv->value);
    if (!issuer || !subject) {
        failure.failure = PemBundleFindingKind::unsupported_certificate_field;
        failure.message = "Certificate issuer or subject uses an unsupported or malformed name encoding.";
        return failure;
    }
    std::size_t validity_offset = 0U;
    const auto not_before_tlv = read_tlv(validity_tlv->value, validity_offset);
    const auto not_after_tlv = read_tlv(validity_tlv->value, validity_offset);
    if (!not_before_tlv || !not_after_tlv || validity_offset != validity_tlv->value.size()) {
        failure.failure = PemBundleFindingKind::invalid_certificate;
        failure.message = "Certificate validity interval is incomplete.";
        return failure;
    }
    const auto not_before = format_x509_time(*not_before_tlv);
    const auto not_after = format_x509_time(*not_after_tlv);
    if (!not_before || !not_after) {
        failure.failure = PemBundleFindingKind::unsupported_certificate_field;
        failure.message = "Certificate validity uses an unsupported time encoding or invalid date.";
        return failure;
    }
    std::size_t spki_offset = 0U;
    const auto algorithm = read_tlv(spki_tlv->value, spki_offset);
    const auto key = read_tlv(spki_tlv->value, spki_offset);
    if (!algorithm || algorithm->tag != 0x30U || !key || key->tag != 0x03U || key->value.empty() ||
        spki_offset != spki_tlv->value.size()) {
        failure.failure = PemBundleFindingKind::invalid_certificate;
        failure.message = "Certificate public-key structure is malformed.";
        return failure;
    }
    const auto algorithm_oid = parse_algorithm_oid(algorithm->value);
    const auto tbs_signature_oid = parse_algorithm_oid(tbs_signature->value);
    const auto certificate_signature_oid = parse_algorithm_oid(signature_algorithm->value);
    if (!algorithm_oid || !tbs_signature_oid || !certificate_signature_oid ||
        *tbs_signature_oid != *certificate_signature_oid || !valid_bit_string(key->value)) {
        failure.failure = PemBundleFindingKind::invalid_certificate;
        failure.message = "Certificate public-key algorithm or bit string is malformed.";
        return failure;
    }

    PemCertificateMetadata metadata;
    metadata.subject = *subject;
    metadata.issuer = *issuer;
    metadata.serial_number_hex = serial;
    metadata.not_before = *not_before;
    metadata.not_after = *not_after;
    metadata.expired = is_expired(*not_after);
    metadata.public_key_algorithm = algorithm_name(*algorithm_oid);
    metadata.public_key_bits = public_key_bits(*algorithm_oid, key->value);

    while (offset < tbs->value.size()) {
        if (cancellation.stop_requested())
            throw Cancelled{};
        const auto optional = read_tlv(tbs->value, offset);
        if (!optional || (optional->tag != 0x81U && optional->tag != 0x82U && optional->tag != 0xA3U)) {
            failure.failure = PemBundleFindingKind::invalid_certificate;
            failure.message = "Certificate contains an invalid optional field.";
            return failure;
        }
        if (optional->tag == 0xA3U && !parse_extensions(optional->value, metadata, cancellation)) {
            failure.failure = PemBundleFindingKind::invalid_certificate;
            failure.message = "Certificate extension structure is malformed or exceeds the SAN limits.";
            return failure;
        }
    }
    failure.metadata = std::move(metadata);
    return failure;
}

[[nodiscard]] bool is_private_label(std::string_view label) noexcept {
    return label == "PRIVATE KEY" || label == "ENCRYPTED PRIVATE KEY" || label == "RSA PRIVATE KEY" ||
           label == "EC PRIVATE KEY" || label == "DSA PRIVATE KEY" || label == "OPENSSH PRIVATE KEY";
}

[[nodiscard]] PemBundleBlockKind classify_label(std::string_view label) noexcept {
    if (label == "CERTIFICATE" || label == "X509 CERTIFICATE" || label == "TRUSTED CERTIFICATE") {
        return PemBundleBlockKind::certificate;
    }
    if (label == "PUBLIC KEY" || label == "RSA PUBLIC KEY" || label == "EC PUBLIC KEY" ||
        label == "DSA PUBLIC KEY") {
        return PemBundleBlockKind::public_key;
    }
    if (is_private_label(label)) {
        return PemBundleBlockKind::private_key;
    }
    return PemBundleBlockKind::unknown;
}

[[nodiscard]] bool parse_boundary(std::string_view line, std::string_view word, std::string& label) {
    line = trim_ascii(line);
    const std::string prefix = "-----" + std::string(word) + " ";
    constexpr std::string_view suffix = "-----";
    if (!line.starts_with(prefix) || !line.ends_with(suffix) ||
        line.size() <= prefix.size() + suffix.size()) {
        return false;
    }
    const auto value = line.substr(prefix.size(), line.size() - prefix.size() - suffix.size());
    if (value.empty() || value.front() == ' ' || value.back() == ' ')
        return false;
    bool previous_space = false;
    for (const char character : value) {
        if (character == ' ') {
            if (previous_space)
                return false;
            previous_space = true;
        } else {
            previous_space = false;
            if (!((character >= 'A' && character <= 'Z') || (character >= '0' && character <= '9'))) {
                return false;
            }
        }
    }
    label.assign(value);
    return true;
}

struct ActiveBlock {
    PemBundleBlockPreview preview;
    std::size_t begin_offset{};
    std::size_t encoded_payload_begin{std::numeric_limits<std::size_t>::max()};
    std::size_t encoded_payload_end{};
    std::size_t base64_symbols{};
    std::size_t base64_padding{};
    unsigned char last_base64_value{};
    bool saw_padding{};
    bool payload_invalid{};
    std::string encoded;
};

void add_finding(PemBundleInspectorReport& report, PemBundleFindingKind kind, std::size_t byte_offset,
                 std::size_t byte_length, std::size_t line, std::string message) {
    if (report.findings.size() >= kPemBundleInspectorMaximumFindings) {
        report.findings_truncated = true;
        return;
    }
    report.findings.push_back(PemBundleFinding{kind, byte_offset, byte_length, line, std::move(message)});
}

void finish_block(PemBundleInspectorReport& report, ActiveBlock&& block, std::size_t end_offset,
                  std::string_view input, std::stop_token cancellation) {
    auto& preview = block.preview;
    preview.byte_length = end_offset >= block.begin_offset ? end_offset - block.begin_offset : 0U;
    preview.encoded_payload_bytes = block.base64_symbols;
    const auto data_symbols = block.base64_symbols - block.base64_padding;
    const auto remainder = data_symbols % 4U;
    const bool padding_valid =
        block.base64_padding == 0U || (block.base64_symbols % 4U == 0U && block.base64_padding <= 2U &&
                                       ((block.base64_padding == 1U && remainder == 3U) ||
                                        (block.base64_padding == 2U && remainder == 2U)));
    const bool tail_bits_valid = (remainder != 2U || (block.last_base64_value & 0x0FU) == 0U) &&
                                 (remainder != 3U || (block.last_base64_value & 0x03U) == 0U);
    preview.base64_valid = !block.payload_invalid && padding_valid && remainder != 1U &&
                           block.base64_symbols != 0U && tail_bits_valid;

    if (!preview.base64_valid) {
        add_finding(report, PemBundleFindingKind::invalid_base64, block.begin_offset, preview.byte_length,
                    preview.line_number, "PEM block contains invalid base64 formatting.");
    } else if (preview.kind != PemBundleBlockKind::private_key &&
               preview.kind != PemBundleBlockKind::unknown && preview.boundary_valid) {
        if (preview.kind == PemBundleBlockKind::certificate &&
            report.certificate_count >= kPemBundleInspectorMaximumCertificates) {
            add_finding(report, PemBundleFindingKind::resource_limit, block.begin_offset, preview.byte_length,
                        preview.line_number, "Certificate count exceeds the configured metadata limit.");
            report.blocks.push_back(std::move(preview));
            return;
        }
        const auto decoded = decode_base64(block.encoded, cancellation);
        if (!decoded) {
            preview.base64_valid = false;
            add_finding(report, PemBundleFindingKind::invalid_base64, block.begin_offset, preview.byte_length,
                        preview.line_number, "PEM block contains invalid base64 encoding.");
        } else {
            preview.decoded_payload_bytes = decoded->size();
            if (preview.kind == PemBundleBlockKind::certificate) {
                auto parsed = parse_certificate(*decoded, cancellation);
                if (parsed.metadata) {
                    preview.certificate = std::move(parsed.metadata);
                    ++report.certificate_count;
                } else {
                    add_finding(report, parsed.failure, block.begin_offset, preview.byte_length,
                                preview.line_number, std::move(parsed.message));
                }
            } else {
                PemPublicKeyMetadata public_key;
                if (preview.label == "RSA PUBLIC KEY") {
                    public_key.algorithm = "RSA";
                    public_key.key_bits = rsa_modulus_bits(*decoded);
                } else {
                    Tlv sequence;
                    if (is_single_tlv(*decoded, 0x30U, sequence)) {
                        std::size_t offset = 0U;
                        const auto algorithm = read_tlv(sequence.value, offset);
                        const auto bits = read_tlv(sequence.value, offset);
                        if (algorithm && algorithm->tag == 0x30U && bits && bits->tag == 0x03U &&
                            valid_bit_string(bits->value) && offset == sequence.value.size()) {
                            const auto oid = parse_algorithm_oid(algorithm->value);
                            if (oid) {
                                public_key.algorithm = algorithm_name(*oid);
                                public_key.key_bits = public_key_bits(*oid, bits->value);
                            }
                        }
                    }
                }
                if (public_key.algorithm.empty()) {
                    add_finding(report, PemBundleFindingKind::invalid_der, block.begin_offset,
                                preview.byte_length, preview.line_number,
                                "Public-key payload is not a supported DER public-key structure.");
                } else {
                    preview.public_key = std::move(public_key);
                    ++report.public_key_count;
                }
            }
        }
    }

    if (preview.kind == PemBundleBlockKind::private_key) {
        ++report.private_key_count;
        if (preview.base64_valid && preview.boundary_valid) {
            if (preview.encrypted_private_key) {
                add_finding(report, PemBundleFindingKind::unsupported_private_key, block.begin_offset,
                            preview.byte_length, preview.line_number,
                            "Encrypted private-key payloads are not decoded or structurally inspected.");
            } else if (preview.label == "OPENSSH PRIVATE KEY") {
                add_finding(report, PemBundleFindingKind::unsupported_private_key, block.begin_offset,
                            preview.byte_length, preview.line_number,
                            "OpenSSH private-key payloads are not decoded or structurally inspected.");
            } else if (block.encoded_payload_begin == std::numeric_limits<std::size_t>::max() ||
                       block.encoded_payload_end < block.encoded_payload_begin ||
                       block.encoded_payload_end > input.size()) {
                add_finding(report, PemBundleFindingKind::invalid_base64, block.begin_offset,
                            preview.byte_length, preview.line_number,
                            "Private-key payload has no bounded base64 data lines.");
            } else {
                const auto encoded = input.substr(block.encoded_payload_begin,
                                                  block.encoded_payload_end - block.encoded_payload_begin);
                auto decoded = decode_private_payload(encoded, cancellation);
                if (!decoded) {
                    preview.base64_valid = false;
                    add_finding(report, PemBundleFindingKind::invalid_base64, block.begin_offset,
                                preview.byte_length, preview.line_number,
                                "Private-key payload could not be decoded as valid base64.");
                } else {
                    const auto parsed = parse_private_key(preview.label, decoded->view(), cancellation);
                    if (parsed.metadata.has_value()) {
                        preview.private_key = std::move(parsed.metadata);
                    } else {
                        add_finding(report, parsed.finding, block.begin_offset, preview.byte_length,
                                    preview.line_number, std::string(parsed.message));
                    }
                }
            }
        }
    }
    report.blocks.push_back(std::move(preview));
}

} // namespace

OperationResult<PemBundleInspectorReport> inspect_pem_bundle(std::string_view input,
                                                             std::stop_token cancellation) {
    if (input.size() > kPemBundleInspectorMaximumInputBytes) {
        return invalid_input("PEM input exceeds the configured byte limit.");
    }
    PemBundleInspectorReport report;
    report.input_bytes = input.size();
    try {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "PEM inspection was cancelled."};
        }
        if (const auto invalid = invalid_utf8_offset(input, cancellation)) {
            const auto line =
                static_cast<std::size_t>(
                    std::count(input.begin(), input.begin() + static_cast<std::ptrdiff_t>(*invalid), '\n')) +
                1U;
            add_finding(report, PemBundleFindingKind::invalid_utf8, *invalid, 1U, line,
                        "Input contains invalid UTF-8; PEM metadata parsing stopped at the invalid byte.");
            return report;
        }

        std::optional<ActiveBlock> active;
        std::size_t line_offset = 0U;
        std::size_t line_number = 1U;
        while (line_offset < input.size()) {
            if ((line_number & 0x3FFU) == 0U && cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "PEM inspection was cancelled."};
            }
            const auto newline = input.find('\n', line_offset);
            const auto raw_end = newline == std::string_view::npos ? input.size() : newline + 1U;
            auto line_end = newline == std::string_view::npos ? input.size() : newline;
            if (line_end > line_offset && input[line_end - 1U] == '\r')
                --line_end;
            const auto line = input.substr(line_offset, line_end - line_offset);
            const auto whole_line = trim_ascii(line);
            std::string boundary_label;

            if (raw_end - line_offset > kPemBundleInspectorMaximumLineBytes) {
                add_finding(report, PemBundleFindingKind::resource_limit, line_offset, raw_end - line_offset,
                            line_number, "Input line exceeds the configured byte limit.");
                if (active) {
                    active->payload_invalid = true;
                    active->preview.boundary_valid = false;
                }
                line_offset = raw_end;
                ++line_number;
                continue;
            }

            const bool is_begin = parse_boundary(line, "BEGIN", boundary_label);
            const bool is_end = !is_begin && parse_boundary(line, "END", boundary_label);
            const bool boundary_like = whole_line.find("-----BEGIN") != std::string_view::npos ||
                                       whole_line.find("-----END") != std::string_view::npos;

            if (is_begin) {
                if (active) {
                    add_finding(report, PemBundleFindingKind::unterminated_block, active->begin_offset,
                                line_offset - active->begin_offset, active->preview.line_number,
                                "PEM block ended when another BEGIN boundary was encountered.");
                    active->preview.boundary_valid = false;
                    finish_block(report, std::move(*active), line_offset, input, cancellation);
                    active.reset();
                }
                if (report.blocks.size() >= kPemBundleInspectorMaximumBlocks) {
                    report.blocks_truncated = true;
                    add_finding(report, PemBundleFindingKind::resource_limit, line_offset,
                                raw_end - line_offset, line_number,
                                "PEM block count exceeds the configured limit; later blocks were skipped.");
                } else {
                    ActiveBlock block;
                    block.begin_offset = line_offset;
                    block.preview.block_index = report.blocks.size();
                    block.preview.line_number = line_number;
                    block.preview.byte_offset = line_offset;
                    block.preview.label = boundary_label;
                    block.preview.kind = classify_label(boundary_label);
                    block.preview.boundary_valid = true;
                    block.preview.encrypted_private_key = boundary_label == "ENCRYPTED PRIVATE KEY";
                    if (block.preview.kind == PemBundleBlockKind::unknown) {
                        add_finding(report, PemBundleFindingKind::unsupported_label, line_offset,
                                    raw_end - line_offset, line_number,
                                    "PEM label is not recognized; its payload was not decoded.");
                    }
                    active = std::move(block);
                }
            } else if (is_end) {
                if (!active) {
                    add_finding(report, PemBundleFindingKind::malformed_boundary, line_offset,
                                raw_end - line_offset, line_number,
                                "PEM END boundary has no matching BEGIN boundary.");
                } else {
                    const bool matches = active->preview.label == boundary_label;
                    if (!matches) {
                        active->preview.boundary_valid = false;
                        add_finding(report, PemBundleFindingKind::mismatched_boundary, line_offset,
                                    raw_end - line_offset, line_number,
                                    "PEM END label does not match its BEGIN label.");
                    }
                    finish_block(report, std::move(*active), raw_end, input, cancellation);
                    active.reset();
                }
            } else if (boundary_like) {
                add_finding(report, PemBundleFindingKind::malformed_boundary, line_offset,
                            raw_end - line_offset, line_number,
                            "PEM boundary line does not use the expected format.");
            } else if (active) {
                if (raw_end - active->begin_offset > kPemBundleInspectorMaximumBlockBytes) {
                    active->payload_invalid = true;
                    active->preview.boundary_valid = false;
                    add_finding(report, PemBundleFindingKind::resource_limit, active->begin_offset,
                                raw_end - active->begin_offset, active->preview.line_number,
                                "PEM block exceeds the configured byte limit.");
                } else if (!whole_line.empty() && active->preview.kind == PemBundleBlockKind::private_key &&
                           whole_line.starts_with("Proc-Type:")) {
                    if (whole_line.find("ENCRYPTED") != std::string_view::npos) {
                        active->preview.encrypted_private_key = true;
                    }
                } else if (!whole_line.empty() && active->preview.kind == PemBundleBlockKind::private_key &&
                           whole_line.starts_with("DEK-Info:")) {
                    active->preview.encrypted_private_key = true;
                } else {
                    if (active->preview.kind == PemBundleBlockKind::private_key && !whole_line.empty()) {
                        if (active->encoded_payload_begin == std::numeric_limits<std::size_t>::max()) {
                            active->encoded_payload_begin = line_offset;
                        }
                        active->encoded_payload_end = line_end;
                    }
                    std::size_t character_index = 0U;
                    for (const char character : line) {
                        if ((character_index++ & 0xFFFU) == 0U && cancellation.stop_requested()) {
                            return OperationError{OperationErrorCode::cancelled,
                                                  "PEM inspection was cancelled."};
                        }
                        if (character == ' ' || character == '\t' || character == '\r')
                            continue;
                        if (character == '=') {
                            active->saw_padding = true;
                            ++active->base64_padding;
                            ++active->base64_symbols;
                            if (active->base64_padding > 2U)
                                active->payload_invalid = true;
                        } else {
                            std::optional<unsigned char> value;
                            if (character >= 'A' && character <= 'Z') {
                                value = static_cast<unsigned char>(character - 'A');
                            } else if (character >= 'a' && character <= 'z') {
                                value = static_cast<unsigned char>(character - 'a' + 26);
                            } else if (character >= '0' && character <= '9') {
                                value = static_cast<unsigned char>(character - '0' + 52);
                            } else if (character == '+') {
                                value = static_cast<unsigned char>(62U);
                            } else if (character == '/') {
                                value = static_cast<unsigned char>(63U);
                            }
                            if (!value || active->saw_padding) {
                                active->payload_invalid = true;
                            } else {
                                active->last_base64_value = *value;
                                ++active->base64_symbols;
                            }
                        }
                        if (active->preview.kind != PemBundleBlockKind::private_key &&
                            active->preview.kind != PemBundleBlockKind::unknown &&
                            active->encoded.size() < kPemBundleInspectorMaximumBlockBytes) {
                            active->encoded.push_back(character);
                        }
                    }
                }
            } else if (!whole_line.empty()) {
                add_finding(report, PemBundleFindingKind::non_pem_data, line_offset, raw_end - line_offset,
                            line_number, "Non-PEM text appears outside a PEM block.");
            }
            line_offset = raw_end;
            ++line_number;
        }
        if (active) {
            add_finding(report, PemBundleFindingKind::unterminated_block, active->begin_offset,
                        input.size() - active->begin_offset, active->preview.line_number,
                        "PEM block has no matching END boundary.");
            active->preview.boundary_valid = false;
            finish_block(report, std::move(*active), input.size(), input, cancellation);
        }

        std::vector<std::pair<std::size_t, const PemCertificateMetadata*>> certificates;
        for (const auto& block : report.blocks) {
            if (block.certificate) {
                certificates.emplace_back(block.block_index, &*block.certificate);
            }
        }
        if (certificates.size() > kPemBundleInspectorMaximumCertificates) {
            certificates.resize(kPemBundleInspectorMaximumCertificates);
        }
        for (std::size_t issuer = 0U; issuer < certificates.size(); ++issuer) {
            if ((issuer & 0x3FU) == 0U && cancellation.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "PEM inspection was cancelled."};
            }
            for (std::size_t subject = 0U; subject < certificates.size(); ++subject) {
                if (issuer == subject)
                    continue;
                const auto& issuer_metadata = *certificates[issuer].second;
                const auto& subject_metadata = *certificates[subject].second;
                if (subject_metadata.issuer == issuer_metadata.subject) {
                    report.certificate_name_links.push_back(PemCertificateLinkPreview{
                        certificates[issuer].first, certificates[subject].first, true,
                        "Rendered issuer and subject names match exactly; signature and trust were not "
                        "checked."});
                }
            }
        }
        return report;
    } catch (const Cancelled&) {
        return OperationError{OperationErrorCode::cancelled, "PEM inspection was cancelled."};
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error, "PEM inspection ran out of memory."};
    } catch (...) {
        return OperationError{OperationErrorCode::internal_error, "PEM inspection failed safely."};
    }
}

std::string_view to_string(PemBundleBlockKind kind) noexcept {
    switch (kind) {
    case PemBundleBlockKind::certificate:
        return "certificate";
    case PemBundleBlockKind::public_key:
        return "public_key";
    case PemBundleBlockKind::private_key:
        return "private_key";
    case PemBundleBlockKind::unknown:
        return "unknown";
    }
    return "unknown";
}

std::string_view to_string(PemBundleFindingKind kind) noexcept {
    switch (kind) {
    case PemBundleFindingKind::non_pem_data:
        return "non_pem_data";
    case PemBundleFindingKind::malformed_boundary:
        return "malformed_boundary";
    case PemBundleFindingKind::mismatched_boundary:
        return "mismatched_boundary";
    case PemBundleFindingKind::unterminated_block:
        return "unterminated_block";
    case PemBundleFindingKind::unsupported_label:
        return "unsupported_label";
    case PemBundleFindingKind::invalid_base64:
        return "invalid_base64";
    case PemBundleFindingKind::invalid_der:
        return "invalid_der";
    case PemBundleFindingKind::invalid_certificate:
        return "invalid_certificate";
    case PemBundleFindingKind::unsupported_certificate_field:
        return "unsupported_certificate_field";
    case PemBundleFindingKind::unsupported_private_key:
        return "unsupported_private_key";
    case PemBundleFindingKind::invalid_utf8:
        return "invalid_utf8";
    case PemBundleFindingKind::resource_limit:
        return "resource_limit";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
