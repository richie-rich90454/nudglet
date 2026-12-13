// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/local_network_drop.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <string>
#include <utility>

namespace nudglet::diagnostics {
namespace {

using Digest = std::array<std::uint8_t, 32>;
using Key32 = std::array<std::uint8_t, 32>;
using Id16 = std::array<std::uint8_t, 16>;
using Bytes = LocalDropBytes;

constexpr std::string_view kQrPrefix = "nudglet-drop://pair/";
constexpr std::size_t kPairingHeaderBytes = 8U;
constexpr std::size_t kEncryptedHeaderBytes = 34U;
constexpr std::size_t kGcmTagBytes = 16U;

enum class PairRecordKind : std::uint8_t { request = 1U, approve = 2U, reject = 3U, commit = 4U, acknowledge = 5U };
enum class InnerMessageKind : std::uint8_t {
    offer = 1U,
    chunk = 2U,
    complete = 3U,
    cancel = 4U,
    receipt = 5U,
    handoff_offer = 6U,
    handoff_accept = 7U,
    handoff_reject = 8U
};

enum class HostState { inviting, waiting_for_confirmation, waiting_for_commit, acknowledgement_pending, established, cancelled, expired, failed };
enum class JoinState { request_created, waiting_for_approval, waiting_for_confirmation, commit_pending, waiting_for_acknowledgement, established, cancelled, expired, failed };

[[nodiscard]] OperationError invalid(std::string message = "Local drop request is invalid.") {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError denied(std::string message = "Local drop session is not authorized.") {
    return {OperationErrorCode::permission_denied, std::move(message)};
}

[[nodiscard]] OperationError expired_error() {
    return {OperationErrorCode::cancelled, "Local drop session has expired or was cancelled."};
}

[[nodiscard]] OperationError crypto_error() {
    return {OperationErrorCode::internal_error, "Local drop cryptographic operation failed."};
}

[[nodiscard]] bool valid_utf8_text(std::string_view value, std::size_t maximum, bool permit_empty = false) noexcept {
    if (value.size() > maximum || (!permit_empty && value.empty()) || value.find('\0') != std::string_view::npos)
        return false;
    std::size_t i = 0U;
    while (i < value.size()) {
        const auto first = static_cast<unsigned char>(value[i]);
        std::uint32_t point = 0U;
        std::size_t continuation = 0U;
        if (first <= 0x7FU) {
            point = first;
        } else if (first >= 0xC2U && first <= 0xDFU) {
            point = static_cast<std::uint32_t>(first & 0x1FU);
            continuation = 1U;
        } else if (first >= 0xE0U && first <= 0xEFU) {
            point = static_cast<std::uint32_t>(first & 0x0FU);
            continuation = 2U;
        } else if (first >= 0xF0U && first <= 0xF4U) {
            point = static_cast<std::uint32_t>(first & 0x07U);
            continuation = 3U;
        } else {
            return false;
        }
        if (continuation > value.size() - i - 1U) return false;
        for (std::size_t j = 1U; j <= continuation; ++j) {
            const auto next = static_cast<unsigned char>(value[i + j]);
            if ((next & 0xC0U) != 0x80U) return false;
            point = (point << 6U) | static_cast<std::uint32_t>(next & 0x3FU);
        }
        if ((continuation == 1U && point < 0x80U) || (continuation == 2U && point < 0x800U) ||
            (continuation == 3U && point < 0x10000U) || point > 0x10FFFFU ||
            (point >= 0xD800U && point <= 0xDFFFU) || point < 0x20U || (point >= 0x7FU && point <= 0x9FU))
            return false;
        i += continuation + 1U;
    }
    return true;
}

[[nodiscard]] bool valid_device_name(std::string_view name) noexcept {
    return valid_utf8_text(name, kLocalDropMaximumDeviceNameBytes);
}

[[nodiscard]] bool valid_ipv4(std::string_view value) noexcept {
    unsigned components = 0U;
    std::size_t start = 0U;
    while (start < value.size()) {
        const auto end = value.find('.', start);
        const auto part = value.substr(start, end == std::string_view::npos ? value.size() - start : end - start);
        if (part.empty() || part.size() > 3U || (part.size() > 1U && part.front() == '0')) return false;
        unsigned octet = 0U;
        const auto [ptr, error] = std::from_chars(part.data(), part.data() + part.size(), octet);
        if (error != std::errc{} || ptr != part.data() + part.size() || octet > 255U) return false;
        ++components;
        if (end == std::string_view::npos) {
            start = value.size();
        } else {
            start = end + 1U;
        }
    }
    return components == 4U && value.find(':') == std::string_view::npos;
}

[[nodiscard]] bool valid_ipv6(std::string_view value) noexcept {
    if (value.find(':') == std::string_view::npos) return false;
    const auto zone_at = value.find('%');
    auto address = value.substr(0U, zone_at);
    if (zone_at != std::string_view::npos) {
        const auto zone = value.substr(zone_at + 1U);
        if (zone.empty() || zone.size() > 32U) return false;
        for (const auto ch : zone) {
            const auto u = static_cast<unsigned char>(ch);
            if (!((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') ||
                  u == '_' || u == '-' || u == '.'))
                return false;
        }
    }
    if (address.empty() || address.find('%') != std::string_view::npos) return false;
    if (address.find(":::") != std::string_view::npos) return false;
    const auto compression = address.find("::");
    if (compression != std::string_view::npos && address.find("::", compression + 2U) != std::string_view::npos)
        return false;
    const auto count_groups = [](std::string_view side, bool allow_ipv4_tail, unsigned& groups) noexcept {
        if (side.empty()) return true;
        if (side.front() == ':' || side.back() == ':') return false;
        std::size_t start = 0U;
        while (start < side.size()) {
            const auto end = side.find(':', start);
            const auto part = side.substr(start, end == std::string_view::npos ? side.size() - start : end - start);
            if (part.empty()) return false;
            if (part.find('.') != std::string_view::npos) {
                if (!allow_ipv4_tail || end != std::string_view::npos || !valid_ipv4(part)) return false;
                groups += 2U;
            } else {
                if (part.size() > 4U) return false;
                for (const auto ch : part) {
                    if (!std::isxdigit(static_cast<unsigned char>(ch))) return false;
                }
                ++groups;
            }
            if (end == std::string_view::npos) break;
            start = end + 1U;
        }
        return true;
    };

    unsigned groups = 0U;
    if (compression == std::string_view::npos)
        return count_groups(address, true, groups) && groups == 8U;
    const auto left = address.substr(0U, compression);
    const auto right = address.substr(compression + 2U);
    return count_groups(left, false, groups) && count_groups(right, true, groups) && groups < 8U;
}

[[nodiscard]] bool valid_numeric_address(std::string_view address) noexcept {
    return address.size() <= kLocalDropMaximumEndpointBytes &&
           (valid_ipv4(address) || valid_ipv6(address));
}

[[nodiscard]] bool valid_media_type(std::string_view value) noexcept {
    if (value.empty() || value.size() > 128U) return false;
    const auto slash = value.find('/');
    if (slash == std::string_view::npos || slash == 0U || slash + 1U == value.size() ||
        value.find('/', slash + 1U) != std::string_view::npos)
        return false;
    for (const auto ch : value) {
        const auto u = static_cast<unsigned char>(ch);
        const bool alphanumeric = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9');
        if (!alphanumeric && ch != '/' && ch != '!' && ch != '#' && ch != '$' && ch != '&' && ch != '^' &&
            ch != '_' && ch != '.' && ch != '+' && ch != '-')
            return false;
    }
    return true;
}

[[nodiscard]] bool valid_file_name(std::string_view value) noexcept {
    if (!valid_utf8_text(value, 255U) || value == "." || value == ".." || value.find('/') != std::string_view::npos ||
        value.find('\\') != std::string_view::npos || value.find(':') != std::string_view::npos)
        return false;
    return true;
}

[[nodiscard]] bool digest_sha256(std::span<const std::uint8_t> bytes, Digest& digest) noexcept;

[[nodiscard]] bool valid_reference_id(std::string_view value) noexcept {
    if (value.size() > 128U) return false;
    for (const auto ch : value) {
        const auto u = static_cast<unsigned char>(ch);
        if (!((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') ||
              ch == '.' || ch == '_' || ch == '-'))
            return false;
    }
    return true;
}

[[nodiscard]] bool valid_payload_kind(LocalDropManifest::PayloadKind kind) noexcept {
    switch (kind) {
    case LocalDropManifest::PayloadKind::file:
    case LocalDropManifest::PayloadKind::text:
    case LocalDropManifest::PayloadKind::link:
    case LocalDropManifest::PayloadKind::image:
    case LocalDropManifest::PayloadKind::operation_result:
        return true;
    }
    return false;
}

[[nodiscard]] std::string public_key_fingerprint(std::span<const std::uint8_t> public_key) {
    Digest digest{};
    if (!digest_sha256(public_key, digest)) return {};
    constexpr char hex[] = "0123456789abcdef";
    std::string output(digest.size() * 2U, '0');
    for (std::size_t i = 0U; i < digest.size(); ++i) {
        output[i * 2U] = hex[(digest[i] >> 4U) & 0x0FU];
        output[i * 2U + 1U] = hex[digest[i] & 0x0FU];
    }
    OPENSSL_cleanse(digest.data(), digest.size());
    return output;
}

[[nodiscard]] std::uint32_t chunk_count(std::uint64_t size, std::uint32_t chunk_bytes) noexcept {
    if (chunk_bytes == 0U) return 0U;
    const auto divisor = static_cast<std::uint64_t>(chunk_bytes);
    const auto count = size / divisor + ((size % divisor) == 0U ? 0U : 1U);
    return count > std::numeric_limits<std::uint32_t>::max() ? 0U : static_cast<std::uint32_t>(count);
}

[[nodiscard]] bool valid_manifest(const LocalDropManifest& manifest) noexcept {
    const auto count = chunk_count(manifest.total_bytes, manifest.chunk_bytes);
    return valid_reference_id(manifest.reference_id) && valid_payload_kind(manifest.payload_kind) &&
           valid_file_name(manifest.display_name) && valid_media_type(manifest.media_type) &&
           manifest.total_bytes <= kLocalDropMaximumTransferBytes && manifest.chunk_bytes > 0U &&
           manifest.chunk_bytes <= kLocalDropMaximumChunkBytes && count <= kLocalDropMaximumChunks;
}

struct HandoffPayloadState {
    LocalDropHandoffPayloadDescriptor descriptor;
    bool started{};
    bool completed{};
};

void wipe_handoff_descriptor(LocalDropHandoffPayloadDescriptor& descriptor) noexcept {
    if (!descriptor.reference_id.empty()) OPENSSL_cleanse(descriptor.reference_id.data(), descriptor.reference_id.size());
    if (!descriptor.display_name.empty()) OPENSSL_cleanse(descriptor.display_name.data(), descriptor.display_name.size());
    if (!descriptor.media_type.empty()) OPENSSL_cleanse(descriptor.media_type.data(), descriptor.media_type.size());
    descriptor.reference_id.clear();
    descriptor.display_name.clear();
    descriptor.media_type.clear();
    OPENSSL_cleanse(descriptor.sha256.data(), descriptor.sha256.size());
}

[[nodiscard]] bool valid_handoff_privacy(LocalDropHandoffPrivacy privacy) noexcept {
    switch (privacy) {
    case LocalDropHandoffPrivacy::public_content:
    case LocalDropHandoffPrivacy::personal_data:
    case LocalDropHandoffPrivacy::sensitive_data:
        return true;
    }
    return false;
}

[[nodiscard]] bool valid_handoff_offer(const LocalDropHandoffOffer& offer,
                                       std::chrono::system_clock::time_point now,
                                       std::chrono::system_clock::time_point session_expires) noexcept {
    if (offer.payloads.empty() || offer.payloads.size() > kLocalDropMaximumHandoffPayloads ||
        offer.expires_at <= now || offer.expires_at > session_expires)
        return false;
    std::uint64_t total = 0U;
    for (std::size_t index = 0U; index < offer.payloads.size(); ++index) {
        const auto& item = offer.payloads[index];
        if (!valid_reference_id(item.reference_id) || !valid_payload_kind(item.payload_kind) ||
            !valid_file_name(item.display_name) || !valid_media_type(item.media_type) ||
            !valid_handoff_privacy(item.privacy) || item.total_bytes > kLocalDropMaximumHandoffPayloadBytes ||
            total > kLocalDropMaximumHandoffTotalBytes - item.total_bytes)
            return false;
        for (std::size_t earlier = 0U; earlier < index; ++earlier) {
            if (offer.payloads[earlier].reference_id == item.reference_id) return false;
        }
        total += item.total_bytes;
    }
    return true;
}

[[nodiscard]] bool same_handoff_descriptor(const LocalDropHandoffPayloadDescriptor& expected,
                                           const LocalDropManifest& actual) noexcept {
    return expected.reference_id == actual.reference_id && expected.payload_kind == actual.payload_kind &&
           expected.display_name == actual.display_name && expected.media_type == actual.media_type &&
           expected.total_bytes == actual.total_bytes &&
           CRYPTO_memcmp(expected.sha256.data(), actual.sha256.data(), expected.sha256.size()) == 0;
}

void wipe(Bytes& bytes) noexcept {
    if (!bytes.empty()) OPENSSL_cleanse(bytes.data(), bytes.size());
    bytes.clear();
}

void wipe_string(std::string& value) noexcept {
    if (!value.empty()) OPENSSL_cleanse(value.data(), value.size());
    value.clear();
}

void wipe_manifest(LocalDropManifest& manifest) noexcept {
    OPENSSL_cleanse(manifest.sha256.data(), manifest.sha256.size());
    wipe_string(manifest.reference_id);
    wipe_string(manifest.display_name);
    wipe_string(manifest.media_type);
}

[[nodiscard]] bool random_fill(std::span<std::uint8_t> bytes) noexcept {
    if (bytes.empty()) return true;
    if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) return false;
    return RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) == 1;
}

[[nodiscard]] bool digest_sha256(std::span<const std::uint8_t> bytes, Digest& digest) noexcept {
    unsigned int written = 0U;
    return EVP_Digest(bytes.data(), bytes.size(), digest.data(), &written, EVP_sha256(), nullptr) == 1 &&
           written == digest.size();
}

[[nodiscard]] bool hmac_sha256(std::span<const std::uint8_t> key, std::span<const std::uint8_t> message,
                               Digest& digest) noexcept {
    unsigned int written = 0U;
    if (key.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) return false;
    return HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), message.data(), message.size(), digest.data(),
                &written) != nullptr &&
           written == digest.size();
}

[[nodiscard]] bool hkdf_sha256(std::span<const std::uint8_t> key, std::span<const std::uint8_t> salt,
                               std::string_view info, std::span<std::uint8_t> output) noexcept {
    using Context = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
    Context context(EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, nullptr), EVP_PKEY_CTX_free);
    if (!context || EVP_PKEY_derive_init(context.get()) <= 0 ||
        EVP_PKEY_CTX_set_hkdf_md(context.get(), EVP_sha256()) <= 0 ||
        EVP_PKEY_CTX_set1_hkdf_salt(context.get(), salt.data(), static_cast<int>(salt.size())) <= 0 ||
        EVP_PKEY_CTX_set1_hkdf_key(context.get(), key.data(), static_cast<int>(key.size())) <= 0 ||
        EVP_PKEY_CTX_add1_hkdf_info(context.get(), reinterpret_cast<const unsigned char*>(info.data()),
                                    static_cast<int>(info.size())) <= 0)
        return false;
    std::size_t output_size = output.size();
    return EVP_PKEY_derive(context.get(), output.data(), &output_size) > 0 && output_size == output.size();
}

[[nodiscard]] bool x25519_public(const Key32& private_key, Key32& public_key) noexcept {
    using Pkey = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    Pkey key(EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, nullptr, private_key.data(), private_key.size()),
             EVP_PKEY_free);
    if (!key) return false;
    std::size_t size = public_key.size();
    return EVP_PKEY_get_raw_public_key(key.get(), public_key.data(), &size) == 1 && size == public_key.size();
}

[[nodiscard]] bool x25519_shared(const Key32& private_key, const Key32& peer_public, Key32& shared) noexcept {
    using Pkey = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using Context = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
    Pkey local(EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, nullptr, private_key.data(), private_key.size()),
               EVP_PKEY_free);
    Pkey remote(EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr, peer_public.data(), peer_public.size()),
                EVP_PKEY_free);
    Context context(local ? EVP_PKEY_CTX_new(local.get(), nullptr) : nullptr, EVP_PKEY_CTX_free);
    if (!local || !remote || !context || EVP_PKEY_derive_init(context.get()) <= 0 ||
        EVP_PKEY_derive_set_peer(context.get(), remote.get()) <= 0)
        return false;
    std::size_t size = shared.size();
    if (EVP_PKEY_derive(context.get(), shared.data(), &size) <= 0 || size != shared.size()) return false;
    std::uint8_t any = 0U;
    for (const auto byte : shared) any |= byte;
    return any != 0U;
}

void append_u16(Bytes& output, std::uint16_t value) {
    output.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    output.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

void append_u32(Bytes& output, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8)
        output.push_back(static_cast<std::uint8_t>((value >> static_cast<unsigned>(shift)) & 0xFFU));
}

void append_u64(Bytes& output, std::uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8)
        output.push_back(static_cast<std::uint8_t>((value >> static_cast<unsigned>(shift)) & 0xFFU));
}

class Reader {
  public:
    explicit Reader(std::span<const std::uint8_t> bytes) : bytes_(bytes) {}
    [[nodiscard]] bool take(std::size_t count, std::span<const std::uint8_t>& result) noexcept {
        if (count > bytes_.size() - position_) return false;
        result = bytes_.subspan(position_, count);
        position_ += count;
        return true;
    }
    [[nodiscard]] bool u8(std::uint8_t& result) noexcept {
        std::span<const std::uint8_t> part;
        if (!take(1U, part)) return false;
        result = part[0];
        return true;
    }
    [[nodiscard]] bool u16(std::uint16_t& result) noexcept {
        std::span<const std::uint8_t> part;
        if (!take(2U, part)) return false;
        result = static_cast<std::uint16_t>((static_cast<std::uint16_t>(part[0]) << 8U) | part[1]);
        return true;
    }
    [[nodiscard]] bool u32(std::uint32_t& result) noexcept {
        std::span<const std::uint8_t> part;
        if (!take(4U, part)) return false;
        result = (static_cast<std::uint32_t>(part[0]) << 24U) | (static_cast<std::uint32_t>(part[1]) << 16U) |
                 (static_cast<std::uint32_t>(part[2]) << 8U) | static_cast<std::uint32_t>(part[3]);
        return true;
    }
    [[nodiscard]] bool u64(std::uint64_t& result) noexcept {
        std::span<const std::uint8_t> part;
        if (!take(8U, part)) return false;
        result = 0U;
        for (const auto byte : part) result = (result << 8U) | byte;
        return true;
    }
    [[nodiscard]] std::size_t remaining() const noexcept { return bytes_.size() - position_; }
    [[nodiscard]] bool done() const noexcept { return position_ == bytes_.size(); }

  private:
    std::span<const std::uint8_t> bytes_;
    std::size_t position_{};
};

[[nodiscard]] bool starts_with(std::span<const std::uint8_t> value, std::string_view prefix) noexcept {
    return value.size() >= prefix.size() &&
           std::equal(prefix.begin(), prefix.end(), value.begin(),
                      [](char a, std::uint8_t b) { return static_cast<std::uint8_t>(a) == b; });
}

[[nodiscard]] std::string base64url_encode(std::span<const std::uint8_t> input) {
    constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string output;
    output.reserve((input.size() * 4U + 2U) / 3U);
    std::uint32_t accumulator = 0U;
    unsigned bits = 0U;
    for (const auto byte : input) {
        accumulator = (accumulator << 8U) | byte;
        bits += 8U;
        while (bits >= 6U) {
            bits -= 6U;
            output.push_back(alphabet[(accumulator >> bits) & 0x3FU]);
            accumulator &= bits == 0U ? 0U : (1U << bits) - 1U;
        }
    }
    if (bits != 0U) output.push_back(alphabet[(accumulator << (6U - bits)) & 0x3FU]);
    return output;
}

[[nodiscard]] bool base64url_decode(std::string_view input, Bytes& output) {
    if (input.empty() || input.size() > kLocalDropMaximumQrPayloadBytes || input.size() % 4U == 1U) return false;
    output.clear();
    output.reserve((input.size() * 3U) / 4U + 2U);
    std::uint32_t accumulator = 0U;
    unsigned bits = 0U;
    for (const auto ch : input) {
        unsigned value = 0U;
        if (ch >= 'A' && ch <= 'Z') value = static_cast<unsigned>(ch - 'A');
        else if (ch >= 'a' && ch <= 'z') value = static_cast<unsigned>(ch - 'a') + 26U;
        else if (ch >= '0' && ch <= '9') value = static_cast<unsigned>(ch - '0') + 52U;
        else if (ch == '-') value = 62U;
        else if (ch == '_') value = 63U;
        else return false;
        accumulator = (accumulator << 6U) | value;
        bits += 6U;
        if (bits >= 8U) {
            bits -= 8U;
            output.push_back(static_cast<std::uint8_t>((accumulator >> bits) & 0xFFU));
            accumulator &= bits == 0U ? 0U : (1U << bits) - 1U;
        }
    }
    if (bits != 0U && accumulator != 0U) return false;
    return base64url_encode(output) == input;
}

struct Invitation {
    Bytes binary;
    Id16 id{};
    std::uint64_t expires_unix_seconds{};
    std::uint16_t port{};
    std::string address;
    std::string device_name;
    Key32 x25519_public{};
    Key32 secret{};

    ~Invitation() {
        OPENSSL_cleanse(secret.data(), secret.size());
        OPENSSL_cleanse(x25519_public.data(), x25519_public.size());
        wipe(binary);
        wipe_string(address);
        wipe_string(device_name);
    }
};

[[nodiscard]] Bytes serialize_invitation(const Id16& id, std::uint64_t expiration, std::uint16_t port,
                                         std::string_view address, std::string_view device_name,
                                         const Key32& public_key, const Key32& secret) {
    Bytes output{'N', 'D', 'P', 'Q', 1U};
    output.insert(output.end(), id.begin(), id.end());
    append_u64(output, expiration);
    append_u16(output, port);
    output.push_back(static_cast<std::uint8_t>(address.size()));
    output.push_back(static_cast<std::uint8_t>(device_name.size()));
    output.insert(output.end(), address.begin(), address.end());
    output.insert(output.end(), device_name.begin(), device_name.end());
    output.insert(output.end(), public_key.begin(), public_key.end());
    output.insert(output.end(), secret.begin(), secret.end());
    return output;
}

[[nodiscard]] bool parse_invitation(std::string_view qr, Invitation& invitation) {
    if (qr.size() <= kQrPrefix.size() || qr.size() > kLocalDropMaximumQrPayloadBytes ||
        qr.substr(0U, kQrPrefix.size()) != kQrPrefix)
        return false;
    Bytes bytes;
    if (!base64url_decode(qr.substr(kQrPrefix.size()), bytes)) {
        wipe(bytes);
        return false;
    }
    invitation.binary = std::move(bytes);
    if (invitation.binary.size() < 5U + 16U + 8U + 2U + 2U + 64U) return false;
    const auto binary = std::span<const std::uint8_t>(invitation.binary);
    if (!starts_with(binary, "NDPQ") || binary[4] != 1U) return false;
    Reader reader(binary.subspan(5U));
    std::span<const std::uint8_t> part;
    if (!reader.take(invitation.id.size(), part)) return false;
    std::copy(part.begin(), part.end(), invitation.id.begin());
    if (!reader.u64(invitation.expires_unix_seconds) || !reader.u16(invitation.port)) return false;
    std::uint8_t address_size = 0U;
    std::uint8_t name_size = 0U;
    if (!reader.u8(address_size) || !reader.u8(name_size) || address_size == 0U || name_size == 0U ||
        address_size > kLocalDropMaximumEndpointBytes || name_size > kLocalDropMaximumDeviceNameBytes)
        return false;
    if (!reader.take(address_size, part)) return false;
    invitation.address.assign(reinterpret_cast<const char*>(part.data()), part.size());
    if (!reader.take(name_size, part)) return false;
    invitation.device_name.assign(reinterpret_cast<const char*>(part.data()), part.size());
    if (!reader.take(invitation.x25519_public.size(), part)) return false;
    std::copy(part.begin(), part.end(), invitation.x25519_public.begin());
    if (!reader.take(invitation.secret.size(), part)) return false;
    std::copy(part.begin(), part.end(), invitation.secret.begin());
    if (!reader.done() || invitation.port == 0U || !valid_numeric_address(invitation.address) ||
        !valid_device_name(invitation.device_name))
        return false;
    return true;
}

[[nodiscard]] std::uint64_t unix_seconds(std::chrono::system_clock::time_point time) noexcept {
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(time.time_since_epoch()).count();
    return seconds < 0 ? 0U : static_cast<std::uint64_t>(seconds);
}

[[nodiscard]] std::chrono::system_clock::time_point from_unix_seconds(std::uint64_t seconds) noexcept {
    using Duration = std::chrono::system_clock::duration;
    const auto max_seconds = std::chrono::duration_cast<std::chrono::seconds>(Duration::max()).count();
    if (seconds > static_cast<std::uint64_t>(max_seconds)) return std::chrono::system_clock::time_point::max();
    return std::chrono::system_clock::time_point(std::chrono::duration_cast<Duration>(std::chrono::seconds(seconds)));
}

[[nodiscard]] std::int64_t unix_milliseconds(std::chrono::system_clock::time_point time) noexcept {
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count();
    return milliseconds < 0 ? 0 : milliseconds;
}

[[nodiscard]] bool from_unix_milliseconds(std::uint64_t milliseconds,
                                          std::chrono::system_clock::time_point& time) noexcept {
    if (milliseconds > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) return false;
    const auto duration = std::chrono::milliseconds{static_cast<std::int64_t>(milliseconds)};
    if (duration > std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::time_point::max().time_since_epoch()))
        return false;
    time = std::chrono::system_clock::time_point(std::chrono::duration_cast<std::chrono::system_clock::duration>(duration));
    return true;
}

[[nodiscard]] Bytes make_pair_record(PairRecordKind kind, std::span<const std::uint8_t> body) {
    Bytes output{'N', 'D', 'P', 'H', 1U, static_cast<std::uint8_t>(kind)};
    append_u16(output, static_cast<std::uint16_t>(body.size()));
    output.insert(output.end(), body.begin(), body.end());
    return output;
}

struct ParsedPairRecord {
    PairRecordKind kind{PairRecordKind::request};
    std::span<const std::uint8_t> body;
};

[[nodiscard]] bool parse_pair_record(std::span<const std::uint8_t> record, ParsedPairRecord& parsed) noexcept {
    if (record.size() < kPairingHeaderBytes || record.size() > kLocalDropMaximumPairingRecordBytes ||
        !starts_with(record, "NDPH") || record[4] != 1U || record[5] < 1U || record[5] > 5U)
        return false;
    Reader reader(record.subspan(6U));
    std::uint16_t size = 0U;
    if (!reader.u16(size) || size != reader.remaining()) return false;
    std::span<const std::uint8_t> body;
    if (!reader.take(size, body) || !reader.done()) return false;
    parsed.kind = static_cast<PairRecordKind>(record[5]);
    parsed.body = body;
    return true;
}

[[nodiscard]] Bytes join_bytes(std::initializer_list<std::span<const std::uint8_t>> parts) {
    std::size_t total = 0U;
    for (const auto part : parts) total += part.size();
    Bytes output;
    output.reserve(total);
    for (const auto part : parts) output.insert(output.end(), part.begin(), part.end());
    return output;
}

[[nodiscard]] bool derive_pair_material(const Invitation& invitation, const Key32& local_private,
                                        const Key32& remote_public, std::span<const std::uint8_t> request_record,
                                        Key32& handshake_key, Key32& shared_key, Digest& transcript_hash) noexcept {
    if (!x25519_shared(local_private, remote_public, shared_key)) return false;
    auto transcript = join_bytes({invitation.binary, request_record});
    const bool transcript_ok = digest_sha256(transcript, transcript_hash);
    wipe(transcript);
    if (!transcript_ok) return false;
    std::array<std::uint8_t, 64> input{};
    std::copy(shared_key.begin(), shared_key.end(), input.begin());
    std::copy(invitation.secret.begin(), invitation.secret.end(), input.begin() + 32);
    const bool ok = hkdf_sha256(input, transcript_hash, "Nudglet Local Network Drop pairing v1", handshake_key);
    OPENSSL_cleanse(input.data(), input.size());
    return ok;
}

[[nodiscard]] std::string confirmation_code(const Key32& handshake_key, const Digest& transcript_hash) {
    Bytes message;
    constexpr std::string_view label = "Nudglet Local Network Drop SAS v1";
    message.insert(message.end(), label.begin(), label.end());
    message.insert(message.end(), transcript_hash.begin(), transcript_hash.end());
    Digest digest{};
    if (!hmac_sha256(handshake_key, message, digest)) return {};
    const auto numeric = (static_cast<std::uint32_t>(digest[0]) << 24U) |
                         (static_cast<std::uint32_t>(digest[1]) << 16U) |
                         (static_cast<std::uint32_t>(digest[2]) << 8U) | digest[3];
    const auto six_digits = numeric % 1'000'000U;
    std::string output(6U, '0');
    auto value = six_digits;
    for (std::size_t i = output.size(); i > 0U; --i) {
        output[i - 1U] = static_cast<char>('0' + value % 10U);
        value /= 10U;
    }
    OPENSSL_cleanse(digest.data(), digest.size());
    wipe(message);
    return output;
}

[[nodiscard]] bool make_message_mac(PairRecordKind kind, const Id16& id, const Digest& transcript_hash,
                                    const Key32& key, Digest& tag) noexcept {
    Bytes message;
    constexpr std::string_view label = "Nudglet Local Network Drop pairing message v1";
    message.insert(message.end(), label.begin(), label.end());
    message.push_back(static_cast<std::uint8_t>(kind));
    message.insert(message.end(), id.begin(), id.end());
    message.insert(message.end(), transcript_hash.begin(), transcript_hash.end());
    const bool result = hmac_sha256(key, message, tag);
    wipe(message);
    return result;
}

[[nodiscard]] Bytes make_control_record(PairRecordKind kind, const Id16& id, const Digest& transcript,
                                        const Key32& key) {
    Digest tag{};
    if (!make_message_mac(kind, id, transcript, key, tag)) return {};
    Bytes body;
    body.insert(body.end(), id.begin(), id.end());
    body.insert(body.end(), transcript.begin(), transcript.end());
    body.insert(body.end(), tag.begin(), tag.end());
    OPENSSL_cleanse(tag.data(), tag.size());
    return make_pair_record(kind, body);
}

[[nodiscard]] bool validate_control_record(std::span<const std::uint8_t> record, PairRecordKind expected_kind,
                                           const Id16& id, const Digest& transcript,
                                           const Key32& key) noexcept {
    ParsedPairRecord parsed;
    if (!parse_pair_record(record, parsed) || parsed.kind != expected_kind || parsed.body.size() != 80U) return false;
    if (CRYPTO_memcmp(parsed.body.data(), id.data(), id.size()) != 0 ||
        CRYPTO_memcmp(parsed.body.data() + 16U, transcript.data(), transcript.size()) != 0)
        return false;
    Digest expected{};
    const bool made = make_message_mac(expected_kind, id, transcript, key, expected);
    const bool valid = made && CRYPTO_memcmp(parsed.body.data() + 48U, expected.data(), expected.size()) == 0;
    OPENSSL_cleanse(expected.data(), expected.size());
    return valid;
}

[[nodiscard]] bool derive_session_keys(const Key32& shared_key, const Invitation& invitation,
                                       const Digest& transcript_hash, Key32& host_to_joiner,
                                       Key32& joiner_to_host) noexcept {
    std::array<std::uint8_t, 64> input{};
    std::copy(shared_key.begin(), shared_key.end(), input.begin());
    std::copy(invitation.secret.begin(), invitation.secret.end(), input.begin() + 32);
    std::array<std::uint8_t, 64> output{};
    const bool ok = hkdf_sha256(input, transcript_hash, "Nudglet Local Network Drop AES-256-GCM keys v1", output);
    if (ok) {
        std::copy_n(output.begin(), host_to_joiner.size(), host_to_joiner.begin());
        std::copy_n(output.begin() + 32, joiner_to_host.size(), joiner_to_host.begin());
    }
    OPENSSL_cleanse(input.data(), input.size());
    OPENSSL_cleanse(output.data(), output.size());
    return ok;
}

[[nodiscard]] bool valid_state_time(std::chrono::system_clock::time_point expires,
                                    std::chrono::system_clock::time_point now) noexcept {
    return expires > now;
}

struct DecodedTransferMessage {
    InnerMessageKind kind{InnerMessageKind::offer};
    Id16 id{};
    LocalDropManifest manifest;
    std::uint32_t index{};
    Bytes data;
    std::uint64_t total_bytes{};

    ~DecodedTransferMessage() {
        OPENSSL_cleanse(id.data(), id.size());
        wipe_manifest(manifest);
        wipe(data);
    }
};

[[nodiscard]] Bytes encode_manifest(const LocalDropManifest& manifest, const Id16& id, std::uint32_t chunks) {
    Bytes message;
    message.reserve(1U + id.size() + 1U + 2U + 8U + 4U + 4U + 2U + 2U + manifest.sha256.size() +
                    manifest.reference_id.size() +
                    manifest.display_name.size() + manifest.media_type.size());
    message.push_back(static_cast<std::uint8_t>(InnerMessageKind::offer));
    message.insert(message.end(), id.begin(), id.end());
    message.push_back(static_cast<std::uint8_t>(manifest.payload_kind));
    append_u16(message, static_cast<std::uint16_t>(manifest.reference_id.size()));
    append_u64(message, manifest.total_bytes);
    append_u32(message, manifest.chunk_bytes);
    append_u32(message, chunks);
    append_u16(message, static_cast<std::uint16_t>(manifest.display_name.size()));
    append_u16(message, static_cast<std::uint16_t>(manifest.media_type.size()));
    message.insert(message.end(), manifest.sha256.begin(), manifest.sha256.end());
    message.insert(message.end(), manifest.reference_id.begin(), manifest.reference_id.end());
    message.insert(message.end(), manifest.display_name.begin(), manifest.display_name.end());
    message.insert(message.end(), manifest.media_type.begin(), manifest.media_type.end());
    return message;
}

[[nodiscard]] bool decode_transfer_message(std::span<const std::uint8_t> plaintext, DecodedTransferMessage& output) {
    Reader reader(plaintext);
    std::uint8_t kind = 0U;
    std::span<const std::uint8_t> part;
    if (!reader.u8(kind) || kind < 1U || kind > 5U || !reader.take(output.id.size(), part)) return false;
    std::copy(part.begin(), part.end(), output.id.begin());
    output.kind = static_cast<InnerMessageKind>(kind);
    if (output.kind == InnerMessageKind::offer) {
        std::uint8_t payload_kind = 0U;
        std::uint16_t reference_bytes = 0U;
        std::uint32_t advertised_chunks = 0U;
        std::uint16_t name_bytes = 0U;
        std::uint16_t media_bytes = 0U;
        if (!reader.u8(payload_kind) || payload_kind > 4U || !reader.u16(reference_bytes) ||
            !reader.u64(output.manifest.total_bytes) || !reader.u32(output.manifest.chunk_bytes) ||
            !reader.u32(advertised_chunks) || !reader.u16(name_bytes) || !reader.u16(media_bytes) ||
            !reader.take(output.manifest.sha256.size(), part))
            return false;
        std::copy(part.begin(), part.end(), output.manifest.sha256.begin());
        if (reference_bytes > 128U || name_bytes == 0U || name_bytes > 255U || media_bytes == 0U || media_bytes > 128U ||
            reader.remaining() != static_cast<std::size_t>(reference_bytes) + name_bytes + media_bytes)
            return false;
        output.manifest.payload_kind = static_cast<LocalDropManifest::PayloadKind>(payload_kind);
        if (!reader.take(reference_bytes, part)) return false;
        if (reference_bytes != 0U)
            output.manifest.reference_id.assign(reinterpret_cast<const char*>(part.data()), part.size());
        if (!reader.take(name_bytes, part)) return false;
        output.manifest.display_name.assign(reinterpret_cast<const char*>(part.data()), part.size());
        if (!reader.take(media_bytes, part)) return false;
        output.manifest.media_type.assign(reinterpret_cast<const char*>(part.data()), part.size());
        return reader.done() && valid_manifest(output.manifest) &&
               advertised_chunks == chunk_count(output.manifest.total_bytes, output.manifest.chunk_bytes);
    }
    if (output.kind == InnerMessageKind::chunk) {
        std::uint32_t size = 0U;
        if (!reader.u32(output.index) || !reader.u32(size) || size == 0U || size > kLocalDropMaximumChunkBytes ||
            reader.remaining() != size || !reader.take(size, part) || !reader.done())
            return false;
        output.data.assign(part.begin(), part.end());
        return true;
    }
    if (output.kind == InnerMessageKind::receipt) {
        if (!reader.u64(output.total_bytes) || !reader.take(output.manifest.sha256.size(), part) || !reader.done())
            return false;
        std::copy(part.begin(), part.end(), output.manifest.sha256.begin());
        return true;
    }
    return reader.done();
}

[[nodiscard]] Bytes encode_handoff_offer(const LocalDropHandoffOffer& offer) {
    Bytes message;
    message.push_back(static_cast<std::uint8_t>(InnerMessageKind::handoff_offer));
    message.insert(message.end(), offer.manifest_sha256.begin(), offer.manifest_sha256.end());
    append_u64(message, static_cast<std::uint64_t>(unix_milliseconds(offer.expires_at)));
    append_u16(message, static_cast<std::uint16_t>(offer.payloads.size()));
    for (const auto& item : offer.payloads) {
        message.push_back(static_cast<std::uint8_t>(item.reference_id.size()));
        message.insert(message.end(), item.reference_id.begin(), item.reference_id.end());
        message.push_back(static_cast<std::uint8_t>(item.payload_kind));
        message.push_back(static_cast<std::uint8_t>(item.privacy));
        append_u16(message, static_cast<std::uint16_t>(item.display_name.size()));
        append_u16(message, static_cast<std::uint16_t>(item.media_type.size()));
        append_u64(message, item.total_bytes);
        message.insert(message.end(), item.sha256.begin(), item.sha256.end());
        message.insert(message.end(), item.display_name.begin(), item.display_name.end());
        message.insert(message.end(), item.media_type.begin(), item.media_type.end());
    }
    return message;
}

[[nodiscard]] bool decode_handoff_offer(std::span<const std::uint8_t> plaintext,
                                        LocalDropHandoffOffer& offer) {
    Reader reader(plaintext);
    std::uint8_t kind = 0U;
    std::span<const std::uint8_t> part;
    std::uint64_t expires_ms = 0U;
    std::uint16_t count = 0U;
    if (!reader.u8(kind) || kind != static_cast<std::uint8_t>(InnerMessageKind::handoff_offer) ||
        !reader.take(offer.manifest_sha256.size(), part))
        return false;
    std::copy(part.begin(), part.end(), offer.manifest_sha256.begin());
    if (!reader.u64(expires_ms) || !from_unix_milliseconds(expires_ms, offer.expires_at) ||
        !reader.u16(count) || count == 0U || count > kLocalDropMaximumHandoffPayloads)
        return false;
    offer.payloads.reserve(count);
    for (std::uint16_t index = 0U; index < count; ++index) {
        LocalDropHandoffPayloadDescriptor item;
        std::uint8_t id_bytes = 0U;
        std::uint8_t payload_kind = 0U;
        std::uint8_t privacy = 0U;
        std::uint16_t name_bytes = 0U;
        std::uint16_t media_bytes = 0U;
        if (!reader.u8(id_bytes) || id_bytes == 0U || id_bytes > 128U || !reader.take(id_bytes, part))
            return false;
        item.reference_id.assign(reinterpret_cast<const char*>(part.data()), part.size());
        if (!reader.u8(payload_kind) || payload_kind > 4U || !reader.u8(privacy) || privacy > 2U ||
            !reader.u16(name_bytes) || name_bytes == 0U || name_bytes > 255U || !reader.u16(media_bytes) ||
            media_bytes == 0U || media_bytes > 128U || !reader.u64(item.total_bytes) ||
            !reader.take(item.sha256.size(), part))
            return false;
        item.payload_kind = static_cast<LocalDropManifest::PayloadKind>(payload_kind);
        item.privacy = static_cast<LocalDropHandoffPrivacy>(privacy);
        std::copy(part.begin(), part.end(), item.sha256.begin());
        if (!reader.take(name_bytes, part)) return false;
        item.display_name.assign(reinterpret_cast<const char*>(part.data()), part.size());
        if (!reader.take(media_bytes, part)) return false;
        item.media_type.assign(reinterpret_cast<const char*>(part.data()), part.size());
        offer.payloads.push_back(std::move(item));
    }
    return reader.done();
}

struct DecodedHandoffDecision {
    InnerMessageKind kind{InnerMessageKind::handoff_reject};
    Digest manifest_sha256{};
    std::chrono::system_clock::time_point expires_at{};
    std::vector<std::string> accepted_reference_ids;
};

[[nodiscard]] Bytes encode_handoff_decision(InnerMessageKind kind, const LocalDropHandoffOffer& offer,
                                            bool accept) {
    Bytes message;
    message.push_back(static_cast<std::uint8_t>(kind));
    message.insert(message.end(), offer.manifest_sha256.begin(), offer.manifest_sha256.end());
    append_u64(message, static_cast<std::uint64_t>(unix_milliseconds(offer.expires_at)));
    append_u16(message, accept ? static_cast<std::uint16_t>(offer.payloads.size()) : 0U);
    if (accept) {
        for (const auto& item : offer.payloads) {
            message.push_back(static_cast<std::uint8_t>(item.reference_id.size()));
            message.insert(message.end(), item.reference_id.begin(), item.reference_id.end());
        }
    }
    return message;
}

[[nodiscard]] bool decode_handoff_decision(std::span<const std::uint8_t> plaintext,
                                           DecodedHandoffDecision& decision) {
    Reader reader(plaintext);
    std::uint8_t kind = 0U;
    std::uint64_t expires_ms = 0U;
    std::uint16_t count = 0U;
    std::span<const std::uint8_t> part;
    if (!reader.u8(kind) || (kind != static_cast<std::uint8_t>(InnerMessageKind::handoff_accept) &&
                             kind != static_cast<std::uint8_t>(InnerMessageKind::handoff_reject)) ||
        !reader.take(decision.manifest_sha256.size(), part))
        return false;
    decision.kind = static_cast<InnerMessageKind>(kind);
    std::copy(part.begin(), part.end(), decision.manifest_sha256.begin());
    if (!reader.u64(expires_ms) || !from_unix_milliseconds(expires_ms, decision.expires_at) ||
        !reader.u16(count) || count > kLocalDropMaximumHandoffPayloads ||
        (decision.kind == InnerMessageKind::handoff_reject && count != 0U) ||
        (decision.kind == InnerMessageKind::handoff_accept && count == 0U))
        return false;
    decision.accepted_reference_ids.reserve(count);
    for (std::uint16_t index = 0U; index < count; ++index) {
        std::uint8_t id_bytes = 0U;
        if (!reader.u8(id_bytes) || id_bytes == 0U || id_bytes > 128U || !reader.take(id_bytes, part))
            return false;
        decision.accepted_reference_ids.emplace_back(reinterpret_cast<const char*>(part.data()), part.size());
    }
    return reader.done();
}

void wipe_handoff_offer(LocalDropHandoffOffer& offer) noexcept {
    OPENSSL_cleanse(offer.manifest_sha256.data(), offer.manifest_sha256.size());
    for (auto& item : offer.payloads) wipe_handoff_descriptor(item);
    offer.payloads.clear();
}

void wipe_handoff_states(std::vector<HandoffPayloadState>& states) noexcept {
    for (auto& item : states) wipe_handoff_descriptor(item.descriptor);
    states.clear();
}

[[nodiscard]] std::array<std::uint8_t, 12> nonce_for(std::uint64_t sequence) noexcept {
    std::array<std::uint8_t, 12> nonce{'N', 'D', 'P', '1'};
    for (std::size_t i = 0U; i < 8U; ++i) {
        const auto shift = static_cast<unsigned>((7U - i) * 8U);
        nonce[4U + i] = static_cast<std::uint8_t>((sequence >> shift) & 0xFFU);
    }
    return nonce;
}

} // namespace

struct LocalDropHostPairing::Impl {
    HostState state{HostState::inviting};
    Invitation invitation;
    Key32 private_key{};
    std::string qr;
    std::string peer_name;
    std::string peer_device_id;
    std::string sas;
    Key32 shared_key{};
    Key32 handshake_key{};
    Digest transcript_hash{};
    Key32 host_to_joiner{};
    Key32 joiner_to_host{};
    Key32 pending_send_key{};
    Key32 pending_receive_key{};
    std::chrono::system_clock::time_point session_expires{};

    void erase_secrets() noexcept {
        OPENSSL_cleanse(private_key.data(), private_key.size());
        OPENSSL_cleanse(invitation.secret.data(), invitation.secret.size());
        wipe(invitation.binary);
        OPENSSL_cleanse(shared_key.data(), shared_key.size());
        OPENSSL_cleanse(handshake_key.data(), handshake_key.size());
        OPENSSL_cleanse(host_to_joiner.data(), host_to_joiner.size());
        OPENSSL_cleanse(joiner_to_host.data(), joiner_to_host.size());
        OPENSSL_cleanse(pending_send_key.data(), pending_send_key.size());
        OPENSSL_cleanse(pending_receive_key.data(), pending_receive_key.size());
        wipe_string(invitation.address);
        wipe_string(invitation.device_name);
        if (!qr.empty()) {
            OPENSSL_cleanse(qr.data(), qr.size());
            qr.clear();
        }
        OPENSSL_cleanse(transcript_hash.data(), transcript_hash.size());
        wipe_string(peer_name);
        wipe_string(peer_device_id);
        wipe_string(sas);
    }

    ~Impl() {
        OPENSSL_cleanse(transcript_hash.data(), transcript_hash.size());
        erase_secrets();
    }
};

struct LocalDropJoinPairing::Impl {
    JoinState state{JoinState::request_created};
    Invitation invitation;
    Key32 private_key{};
    Key32 public_key{};
    Key32 shared_key{};
    Key32 handshake_key{};
    Key32 host_to_joiner{};
    Key32 joiner_to_host{};
    Digest transcript_hash{};
    std::string host_device_id;
    std::string sas;
    Bytes request;
    std::chrono::system_clock::time_point session_expires{};

    void erase_secrets() noexcept {
        OPENSSL_cleanse(private_key.data(), private_key.size());
        OPENSSL_cleanse(public_key.data(), public_key.size());
        OPENSSL_cleanse(invitation.secret.data(), invitation.secret.size());
        wipe(invitation.binary);
        OPENSSL_cleanse(shared_key.data(), shared_key.size());
        OPENSSL_cleanse(handshake_key.data(), handshake_key.size());
        OPENSSL_cleanse(host_to_joiner.data(), host_to_joiner.size());
        OPENSSL_cleanse(joiner_to_host.data(), joiner_to_host.size());
        wipe(request);
        OPENSSL_cleanse(transcript_hash.data(), transcript_hash.size());
        wipe_string(host_device_id);
        wipe_string(sas);
        wipe_string(invitation.address);
        wipe_string(invitation.device_name);
    }

    ~Impl() {
        OPENSSL_cleanse(public_key.data(), public_key.size());
        OPENSSL_cleanse(transcript_hash.data(), transcript_hash.size());
        erase_secrets();
    }
};

struct SecureLocalDropSession::Impl {
    Id16 id{};
    Key32 send_key{};
    Key32 receive_key{};
    bool host{};
    bool cancelled{};
    bool pairing_verified{};
    bool explicit_confirmation{};
    bool encrypted{true};
    std::string peer_name;
    std::string peer_id;
    std::uint64_t send_sequence{};
    std::uint64_t receive_sequence{};
    std::chrono::system_clock::time_point expires{};
    bool outgoing_handoff_offer_pending{};
    bool outgoing_handoff_offer_accepted{};
    bool incoming_handoff_offer_pending{};
    bool incoming_handoff_offer_accepted{};
    Digest outgoing_handoff_manifest_sha256{};
    Digest incoming_handoff_manifest_sha256{};
    std::chrono::system_clock::time_point outgoing_handoff_expires{};
    std::chrono::system_clock::time_point incoming_handoff_expires{};
    std::vector<HandoffPayloadState> outgoing_handoff_payloads;
    std::vector<HandoffPayloadState> incoming_handoff_payloads;

    ~Impl() {
        OPENSSL_cleanse(send_key.data(), send_key.size());
        OPENSSL_cleanse(receive_key.data(), receive_key.size());
        OPENSSL_cleanse(id.data(), id.size());
        wipe_string(peer_name);
        wipe_string(peer_id);
        OPENSSL_cleanse(outgoing_handoff_manifest_sha256.data(), outgoing_handoff_manifest_sha256.size());
        OPENSSL_cleanse(incoming_handoff_manifest_sha256.data(), incoming_handoff_manifest_sha256.size());
        wipe_handoff_states(outgoing_handoff_payloads);
        wipe_handoff_states(incoming_handoff_payloads);
    }
};

void clear_session_handoff_state(SecureLocalDropSession::Impl& session) noexcept {
    session.outgoing_handoff_offer_pending = false;
    session.outgoing_handoff_offer_accepted = false;
    session.incoming_handoff_offer_pending = false;
    session.incoming_handoff_offer_accepted = false;
    session.outgoing_handoff_expires = {};
    session.incoming_handoff_expires = {};
    OPENSSL_cleanse(session.outgoing_handoff_manifest_sha256.data(), session.outgoing_handoff_manifest_sha256.size());
    OPENSSL_cleanse(session.incoming_handoff_manifest_sha256.data(), session.incoming_handoff_manifest_sha256.size());
    wipe_handoff_states(session.outgoing_handoff_payloads);
    wipe_handoff_states(session.incoming_handoff_payloads);
}

void clear_outgoing_handoff_state(SecureLocalDropSession::Impl& session) noexcept {
    session.outgoing_handoff_offer_pending = false;
    session.outgoing_handoff_offer_accepted = false;
    session.outgoing_handoff_expires = {};
    OPENSSL_cleanse(session.outgoing_handoff_manifest_sha256.data(), session.outgoing_handoff_manifest_sha256.size());
    wipe_handoff_states(session.outgoing_handoff_payloads);
}

void clear_incoming_handoff_state(SecureLocalDropSession::Impl& session) noexcept {
    session.incoming_handoff_offer_pending = false;
    session.incoming_handoff_offer_accepted = false;
    session.incoming_handoff_expires = {};
    OPENSSL_cleanse(session.incoming_handoff_manifest_sha256.data(), session.incoming_handoff_manifest_sha256.size());
    wipe_handoff_states(session.incoming_handoff_payloads);
}

struct LocalDropTransferSender::Impl {
    SecureLocalDropSession* session{};
    LocalDropManifest manifest;
    Id16 transfer_id{};
    std::uint32_t expected_chunks{};
    std::uint32_t next_chunk{};
    std::uint64_t bytes_sent{};
    EVP_MD_CTX* digest_context{};
    bool terminal{};
    bool awaiting_receipt{};

    void erase_transfer() noexcept {
        if (digest_context != nullptr) EVP_MD_CTX_free(digest_context);
        digest_context = nullptr;
        OPENSSL_cleanse(transfer_id.data(), transfer_id.size());
        wipe_manifest(manifest);
    }

    ~Impl() { erase_transfer(); }
};

struct LocalDropTransferReceiver::Impl {
    SecureLocalDropSession* session{};
    LocalDropStagingSink* sink{};
    LocalDropTransferProgress progress;
    LocalDropManifest manifest;
    Id16 transfer_id{};
    EVP_MD_CTX* digest_context{};
    bool has_manifest{};
    bool receipt_pending{};
    bool terminal{};

    ~Impl() {
        if (digest_context != nullptr) EVP_MD_CTX_free(digest_context);
        OPENSSL_cleanse(transfer_id.data(), transfer_id.size());
        wipe_manifest(manifest);
    }

    void discard() noexcept {
        if (has_manifest && sink != nullptr) sink->discard();
        has_manifest = false;
        receipt_pending = false;
        if (digest_context != nullptr) {
            EVP_MD_CTX_free(digest_context);
            digest_context = nullptr;
        }
        OPENSSL_cleanse(transfer_id.data(), transfer_id.size());
        wipe_manifest(manifest);
    }
};

namespace {

[[nodiscard]] bool session_active(const SecureLocalDropSession::Impl& session,
                                  std::chrono::system_clock::time_point now) noexcept {
    return !session.cancelled && session.expires > now;
}

[[nodiscard]] bool require_session_active(SecureLocalDropSession::Impl& session,
                                          std::chrono::system_clock::time_point now) noexcept {
    if (session.cancelled) return false;
    if (session.expires > now) return true;
    session.cancelled = true;
    OPENSSL_cleanse(session.send_key.data(), session.send_key.size());
    OPENSSL_cleanse(session.receive_key.data(), session.receive_key.size());
    clear_session_handoff_state(session);
    return false;
}

[[nodiscard]] OperationResult<Bytes> seal_plaintext(SecureLocalDropSession::Impl& session,
                                                    std::span<const std::uint8_t> plaintext,
                                                    std::chrono::system_clock::time_point now) {
    if (!require_session_active(session, now)) return expired_error();
    if (plaintext.empty() || plaintext.size() > kLocalDropMaximumEncryptedRecordBytes - kEncryptedHeaderBytes - kGcmTagBytes ||
        session.send_sequence == std::numeric_limits<std::uint64_t>::max())
        return invalid("Local drop message exceeds its limit or the session sequence is exhausted.");

    Bytes record;
    record.reserve(kEncryptedHeaderBytes + plaintext.size() + kGcmTagBytes);
    record.insert(record.end(), {'N', 'D', 'P', 'F', 1U});
    record.insert(record.end(), session.id.begin(), session.id.end());
    record.push_back(session.host ? 0U : 1U);
    append_u64(record, session.send_sequence);
    append_u32(record, static_cast<std::uint32_t>(plaintext.size()));
    const auto nonce = nonce_for(session.send_sequence);

    using Context = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;
    Context context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    if (!context || EVP_EncryptInit_ex(context.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
        EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(nonce.size()), nullptr) != 1 ||
        EVP_EncryptInit_ex(context.get(), nullptr, nullptr, session.send_key.data(), nonce.data()) != 1)
        return crypto_error();
    int written = 0;
    if (EVP_EncryptUpdate(context.get(), nullptr, &written, record.data(), static_cast<int>(record.size())) != 1)
        return crypto_error();
    const auto old_size = record.size();
    record.resize(old_size + plaintext.size() + kGcmTagBytes);
    int cipher_bytes = 0;
    if (EVP_EncryptUpdate(context.get(), record.data() + old_size, &cipher_bytes, plaintext.data(),
                          static_cast<int>(plaintext.size())) != 1)
        return crypto_error();
    int final_bytes = 0;
    if (EVP_EncryptFinal_ex(context.get(), record.data() + old_size + static_cast<std::size_t>(cipher_bytes),
                            &final_bytes) != 1 ||
        static_cast<std::size_t>(cipher_bytes + final_bytes) != plaintext.size() ||
        EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_GET_TAG, static_cast<int>(kGcmTagBytes),
                            record.data() + old_size + plaintext.size()) != 1) {
        wipe(record);
        return crypto_error();
    }
    ++session.send_sequence;
    return record;
}

[[nodiscard]] OperationResult<Bytes> open_plaintext(SecureLocalDropSession::Impl& session,
                                                    std::span<const std::uint8_t> record,
                                                    std::chrono::system_clock::time_point now) {
    if (!require_session_active(session, now)) return expired_error();
    if (record.size() < kEncryptedHeaderBytes + 1U + kGcmTagBytes ||
        record.size() > kLocalDropMaximumEncryptedRecordBytes || !starts_with(record, "NDPF") || record[4] != 1U)
        return invalid("Encrypted local drop record is malformed.");
    Reader reader(record.subspan(5U));
    std::span<const std::uint8_t> id;
    std::uint8_t direction = 0U;
    std::uint64_t sequence = 0U;
    std::uint32_t cipher_size = 0U;
    if (!reader.take(session.id.size(), id) || !reader.u8(direction) || !reader.u64(sequence) ||
        !reader.u32(cipher_size) || id.size() != session.id.size() ||
        CRYPTO_memcmp(id.data(), session.id.data(), session.id.size()) != 0 ||
        direction != (session.host ? 1U : 0U) || sequence != session.receive_sequence ||
        cipher_size == 0U || cipher_size > kLocalDropMaximumChunkBytes + 128U ||
        reader.remaining() != static_cast<std::size_t>(cipher_size) + kGcmTagBytes)
        return denied("Encrypted local drop record failed session, sequence, or size validation.");
    const auto header = record.first(kEncryptedHeaderBytes);
    std::span<const std::uint8_t> ciphertext;
    std::span<const std::uint8_t> tag;
    if (!reader.take(cipher_size, ciphertext) || !reader.take(kGcmTagBytes, tag) || !reader.done())
        return invalid("Encrypted local drop record is malformed.");
    const auto nonce = nonce_for(sequence);
    using Context = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;
    Context context(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    if (!context || EVP_DecryptInit_ex(context.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1 ||
        EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_SET_IVLEN, static_cast<int>(nonce.size()), nullptr) != 1 ||
        EVP_DecryptInit_ex(context.get(), nullptr, nullptr, session.receive_key.data(), nonce.data()) != 1)
        return crypto_error();
    int written = 0;
    if (EVP_DecryptUpdate(context.get(), nullptr, &written, header.data(), static_cast<int>(header.size())) != 1)
        return crypto_error();
    Bytes plaintext(cipher_size);
    int plain_bytes = 0;
    if (EVP_DecryptUpdate(context.get(), plaintext.data(), &plain_bytes, ciphertext.data(),
                          static_cast<int>(ciphertext.size())) != 1 ||
        EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_GCM_SET_TAG, static_cast<int>(tag.size()),
                            const_cast<std::uint8_t*>(tag.data())) != 1) {
        wipe(plaintext);
        return crypto_error();
    }
    int final_bytes = 0;
    if (EVP_DecryptFinal_ex(context.get(), plaintext.data() + static_cast<std::size_t>(plain_bytes), &final_bytes) != 1 ||
        static_cast<std::size_t>(plain_bytes + final_bytes) != cipher_size) {
        wipe(plaintext);
        return denied("Encrypted local drop record authentication failed.");
    }
    ++session.receive_sequence;
    return plaintext;
}

[[nodiscard]] bool digest_update(EVP_MD_CTX* context, std::span<const std::uint8_t> bytes) noexcept {
    return context != nullptr && EVP_DigestUpdate(context, bytes.data(), bytes.size()) == 1;
}

[[nodiscard]] bool digest_final_copy(EVP_MD_CTX* source, Digest& digest) noexcept {
    if (source == nullptr) return false;
    EVP_MD_CTX* clone = EVP_MD_CTX_new();
    if (clone == nullptr) return false;
    const bool ok = EVP_MD_CTX_copy_ex(clone, source) == 1;
    unsigned int written = 0U;
    const bool final_ok = ok && EVP_DigestFinal_ex(clone, digest.data(), &written) == 1 && written == digest.size();
    EVP_MD_CTX_free(clone);
    return final_ok;
}

[[nodiscard]] OperationError sink_error(const OperationResult<bool>& result, std::string_view fallback) {
    if (const auto* error = std::get_if<OperationError>(&result)) {
        return {error->code, std::string(fallback)};
    }
    return {OperationErrorCode::io_error, std::string(fallback)};
}

} // namespace

LocalDropHostPairing::LocalDropHostPairing(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
LocalDropHostPairing::LocalDropHostPairing(LocalDropHostPairing&&) noexcept = default;
LocalDropHostPairing& LocalDropHostPairing::operator=(LocalDropHostPairing&&) noexcept = default;
LocalDropHostPairing::~LocalDropHostPairing() = default;

OperationResult<std::unique_ptr<LocalDropHostPairing>> LocalDropHostPairing::create(
    std::string device_name, std::string numeric_address, std::uint16_t port, std::chrono::seconds invite_lifetime,
    std::chrono::system_clock::time_point now) {
    if (!valid_device_name(device_name) || !valid_numeric_address(numeric_address) || port == 0U ||
        invite_lifetime < kLocalDropMinimumInviteLifetime || invite_lifetime > kLocalDropMaximumInviteLifetime ||
        now < std::chrono::system_clock::time_point{} ||
        now > std::chrono::system_clock::time_point::max() - invite_lifetime)
        return invalid("Pairing invitation address, name, port, or expiration is invalid.");

    auto impl = std::make_unique<Impl>();
    if (!random_fill(impl->private_key) || !random_fill(impl->invitation.id) ||
        !random_fill(impl->invitation.secret) || !x25519_public(impl->private_key, impl->invitation.x25519_public))
        return crypto_error();
    impl->invitation.expires_unix_seconds = unix_seconds(now + invite_lifetime);
    impl->invitation.port = port;
    impl->invitation.address = std::move(numeric_address);
    impl->invitation.device_name = std::move(device_name);
    impl->invitation.binary = serialize_invitation(impl->invitation.id, impl->invitation.expires_unix_seconds,
                                                    port, impl->invitation.address, impl->invitation.device_name,
                                                    impl->invitation.x25519_public, impl->invitation.secret);
    impl->qr = std::string(kQrPrefix) + base64url_encode(impl->invitation.binary);
    if (impl->qr.size() > kLocalDropMaximumQrPayloadBytes) return invalid("Pairing invitation exceeds the QR size limit.");
    return std::unique_ptr<LocalDropHostPairing>(new LocalDropHostPairing(std::move(impl)));
}

std::string_view LocalDropHostPairing::qr_payload() const noexcept {
    return impl_ ? std::string_view(impl_->qr) : std::string_view{};
}

std::chrono::system_clock::time_point LocalDropHostPairing::expires_at() const noexcept {
    return impl_ ? from_unix_seconds(impl_->invitation.expires_unix_seconds)
                 : std::chrono::system_clock::time_point{};
}

OperationResult<LocalDropPeerConfirmation> LocalDropHostPairing::receive_request(
    std::span<const std::uint8_t> record, std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->state != HostState::inviting) return denied("Pairing invitation is no longer available.");
    if (!valid_state_time(expires_at(), now)) {
        impl_->state = HostState::expired;
        impl_->erase_secrets();
        return expired_error();
    }
    ParsedPairRecord parsed;
    if (!parse_pair_record(record, parsed) || parsed.kind != PairRecordKind::request) return invalid();
    Reader reader(parsed.body);
    std::span<const std::uint8_t> id;
    std::span<const std::uint8_t> nonce;
    std::span<const std::uint8_t> peer_public_span;
    std::uint8_t name_size = 0U;
    std::span<const std::uint8_t> peer_name;
    std::span<const std::uint8_t> supplied_mac;
    if (!reader.take(impl_->invitation.id.size(), id) || !reader.take(16U, nonce) ||
        !reader.take(impl_->invitation.x25519_public.size(), peer_public_span) || !reader.u8(name_size) ||
        name_size == 0U || name_size > kLocalDropMaximumDeviceNameBytes || !reader.take(name_size, peer_name) ||
        !reader.take(32U, supplied_mac) || !reader.done() ||
        CRYPTO_memcmp(id.data(), impl_->invitation.id.data(), impl_->invitation.id.size()) != 0)
        return invalid("Pairing request structure or invitation identifier is invalid.");
    const auto body_without_mac = parsed.body.first(parsed.body.size() - 32U);
    constexpr std::string_view label = "Nudglet Local Network Drop pair request v1";
    Bytes mac_input;
    mac_input.insert(mac_input.end(), label.begin(), label.end());
    mac_input.insert(mac_input.end(), body_without_mac.begin(), body_without_mac.end());
    Digest expected_mac{};
    const bool mac_ok = hmac_sha256(impl_->invitation.secret, mac_input, expected_mac) &&
                        CRYPTO_memcmp(expected_mac.data(), supplied_mac.data(), expected_mac.size()) == 0;
    OPENSSL_cleanse(expected_mac.data(), expected_mac.size());
    wipe(mac_input);
    if (!mac_ok) return denied("Pairing request authentication failed.");

    const std::string peer_text(reinterpret_cast<const char*>(peer_name.data()), peer_name.size());
    if (!valid_device_name(peer_text)) return invalid("Pairing request device name is invalid.");
    Key32 peer_public{};
    std::copy(peer_public_span.begin(), peer_public_span.end(), peer_public.begin());
    const auto derived = derive_pair_material(impl_->invitation, impl_->private_key, peer_public, record,
                                              impl_->handshake_key, impl_->shared_key, impl_->transcript_hash);
    OPENSSL_cleanse(peer_public.data(), peer_public.size());
    if (!derived) return crypto_error();
    impl_->sas = confirmation_code(impl_->handshake_key, impl_->transcript_hash);
    if (impl_->sas.empty()) return crypto_error();
    impl_->peer_name = peer_text;
    impl_->peer_device_id = public_key_fingerprint(peer_public_span);
    if (impl_->peer_device_id.empty()) return crypto_error();
    if (!derive_session_keys(impl_->shared_key, impl_->invitation, impl_->transcript_hash,
                             impl_->host_to_joiner, impl_->joiner_to_host))
        return crypto_error();
    impl_->state = HostState::waiting_for_confirmation;
    wipe(impl_->invitation.binary);
    if (!impl_->qr.empty()) {
        OPENSSL_cleanse(impl_->qr.data(), impl_->qr.size());
        impl_->qr.clear();
    }
    return LocalDropPeerConfirmation{impl_->peer_name, impl_->sas};
}

OperationResult<LocalDropBytes> LocalDropHostPairing::confirm_peer(
    std::string_view code, bool accept, std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->state != HostState::waiting_for_confirmation) return denied("No pairing request awaits confirmation.");
    if (!valid_state_time(expires_at(), now)) {
        impl_->state = HostState::expired;
        impl_->erase_secrets();
        return expired_error();
    }
    if (code.size() != impl_->sas.size() || CRYPTO_memcmp(code.data(), impl_->sas.data(), code.size()) != 0)
        return invalid("Pairing confirmation code does not match.");
    const auto kind = accept ? PairRecordKind::approve : PairRecordKind::reject;
    auto record = make_control_record(kind, impl_->invitation.id, impl_->transcript_hash, impl_->handshake_key);
    if (record.empty()) return crypto_error();
    impl_->state = accept ? HostState::waiting_for_commit : HostState::cancelled;
    if (!accept) impl_->erase_secrets();
    return record;
}

OperationResult<LocalDropBytes> LocalDropHostPairing::receive_commit(
    std::span<const std::uint8_t> record, std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->state != HostState::waiting_for_commit) return denied("No approved pairing is awaiting confirmation.");
    if (!valid_state_time(expires_at(), now)) {
        impl_->state = HostState::expired;
        impl_->erase_secrets();
        return expired_error();
    }
    ParsedPairRecord parsed;
    if (parse_pair_record(record, parsed) && parsed.kind == PairRecordKind::reject &&
        validate_control_record(record, PairRecordKind::reject, impl_->invitation.id,
                                impl_->transcript_hash, impl_->handshake_key)) {
        impl_->state = HostState::cancelled;
        impl_->erase_secrets();
        return denied("The other device declined pairing.");
    }
    if (!validate_control_record(record, PairRecordKind::commit, impl_->invitation.id,
                                 impl_->transcript_hash, impl_->handshake_key))
        return denied("Remote pairing confirmation failed.");
    auto acknowledgement = make_control_record(PairRecordKind::acknowledge, impl_->invitation.id,
                                               impl_->transcript_hash, impl_->handshake_key);
    if (acknowledgement.empty() || now > std::chrono::system_clock::time_point::max() - kLocalDropSessionLifetime)
        return crypto_error();
    impl_->session_expires = now + kLocalDropSessionLifetime;
    impl_->pending_send_key = impl_->host_to_joiner;
    impl_->pending_receive_key = impl_->joiner_to_host;
    impl_->state = HostState::acknowledgement_pending;
    return acknowledgement;
}

OperationResult<std::unique_ptr<SecureLocalDropSession>> LocalDropHostPairing::acknowledgement_sent(
    std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->state != HostState::acknowledgement_pending)
        return denied("No pairing acknowledgement awaits transport delivery.");
    if (!valid_state_time(impl_->session_expires, now)) {
        impl_->state = HostState::expired;
        impl_->erase_secrets();
        return expired_error();
    }
    auto session_impl = std::make_unique<SecureLocalDropSession::Impl>();
    session_impl->id = impl_->invitation.id;
    session_impl->send_key = impl_->pending_send_key;
    session_impl->receive_key = impl_->pending_receive_key;
    session_impl->host = true;
    session_impl->pairing_verified = true;
    session_impl->explicit_confirmation = true;
    session_impl->peer_name = impl_->peer_name;
    session_impl->peer_id = impl_->peer_device_id;
    session_impl->expires = impl_->session_expires;
    auto session = std::unique_ptr<SecureLocalDropSession>(new SecureLocalDropSession(std::move(session_impl)));
    impl_->state = HostState::established;
    impl_->erase_secrets();
    return std::move(session);
}

void LocalDropHostPairing::cancel() noexcept {
    if (impl_ && impl_->state != HostState::established) impl_->state = HostState::cancelled;
    if (impl_) impl_->erase_secrets();
}

LocalDropJoinPairing::LocalDropJoinPairing(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
LocalDropJoinPairing::LocalDropJoinPairing(LocalDropJoinPairing&&) noexcept = default;
LocalDropJoinPairing& LocalDropJoinPairing::operator=(LocalDropJoinPairing&&) noexcept = default;
LocalDropJoinPairing::~LocalDropJoinPairing() = default;

OperationResult<std::unique_ptr<LocalDropJoinPairing>> LocalDropJoinPairing::begin(
    std::string_view qr_payload, std::string device_name, std::chrono::system_clock::time_point now) {
    if (!valid_device_name(device_name) || now < std::chrono::system_clock::time_point{})
        return invalid("Pairing device name or clock value is invalid.");
    auto impl = std::make_unique<Impl>();
    if (!parse_invitation(qr_payload, impl->invitation)) return invalid("Pairing QR payload is malformed or unsupported.");
    if (unix_seconds(now) >= impl->invitation.expires_unix_seconds) {
        impl->state = JoinState::expired;
        return expired_error();
    }
    if (!random_fill(impl->private_key)) return crypto_error();
    if (!x25519_public(impl->private_key, impl->public_key)) return crypto_error();
    impl->host_device_id = public_key_fingerprint(impl->invitation.x25519_public);
    if (impl->host_device_id.empty()) return crypto_error();
    Id16 request_nonce{};
    if (!random_fill(request_nonce)) return crypto_error();
    Bytes body;
    body.insert(body.end(), impl->invitation.id.begin(), impl->invitation.id.end());
    body.insert(body.end(), request_nonce.begin(), request_nonce.end());
    body.insert(body.end(), impl->public_key.begin(), impl->public_key.end());
    body.push_back(static_cast<std::uint8_t>(device_name.size()));
    body.insert(body.end(), device_name.begin(), device_name.end());
    constexpr std::string_view label = "Nudglet Local Network Drop pair request v1";
    Bytes mac_input;
    mac_input.insert(mac_input.end(), label.begin(), label.end());
    mac_input.insert(mac_input.end(), body.begin(), body.end());
    Digest mac{};
    if (!hmac_sha256(impl->invitation.secret, mac_input, mac)) {
        wipe(mac_input);
        wipe(body);
        return crypto_error();
    }
    body.insert(body.end(), mac.begin(), mac.end());
    impl->request = make_pair_record(PairRecordKind::request, body);
    wipe(mac_input);
    wipe(body);
    OPENSSL_cleanse(mac.data(), mac.size());
    OPENSSL_cleanse(request_nonce.data(), request_nonce.size());
    if (impl->request.size() > kLocalDropMaximumPairingRecordBytes) return invalid("Pairing request exceeds its size limit.");
    if (!derive_pair_material(impl->invitation, impl->private_key, impl->invitation.x25519_public, impl->request,
                              impl->handshake_key, impl->shared_key, impl->transcript_hash))
        return crypto_error();
    impl->sas = nudglet::diagnostics::confirmation_code(impl->handshake_key, impl->transcript_hash);
    if (impl->sas.empty() ||
        !derive_session_keys(impl->shared_key, impl->invitation, impl->transcript_hash,
                             impl->host_to_joiner, impl->joiner_to_host))
        return crypto_error();
    wipe(impl->invitation.binary);
    impl->state = JoinState::waiting_for_approval;
    return std::unique_ptr<LocalDropJoinPairing>(new LocalDropJoinPairing(std::move(impl)));
}

std::span<const std::uint8_t> LocalDropJoinPairing::request_record() const noexcept {
    return impl_ ? std::span<const std::uint8_t>(impl_->request) : std::span<const std::uint8_t>{};
}

std::string_view LocalDropJoinPairing::confirmation_code() const noexcept {
    return impl_ ? std::string_view(impl_->sas) : std::string_view{};
}

std::string_view LocalDropJoinPairing::host_device_name() const noexcept {
    return impl_ ? std::string_view(impl_->invitation.device_name) : std::string_view{};
}

std::string_view LocalDropJoinPairing::host_numeric_address() const noexcept {
    return impl_ ? std::string_view(impl_->invitation.address) : std::string_view{};
}

std::uint16_t LocalDropJoinPairing::host_port() const noexcept {
    return impl_ ? impl_->invitation.port : 0U;
}

std::chrono::system_clock::time_point LocalDropJoinPairing::expires_at() const noexcept {
    return impl_ ? from_unix_seconds(impl_->invitation.expires_unix_seconds)
                 : std::chrono::system_clock::time_point{};
}

OperationResult<LocalDropPeerConfirmation> LocalDropJoinPairing::receive_approval(
    std::span<const std::uint8_t> record, std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->state != JoinState::waiting_for_approval) return denied("No host approval is expected.");
    if (unix_seconds(now) >= impl_->invitation.expires_unix_seconds) {
        impl_->state = JoinState::expired;
        impl_->erase_secrets();
        return expired_error();
    }
    ParsedPairRecord parsed;
    if (!parse_pair_record(record, parsed)) return invalid("Pairing response is malformed.");
    if (parsed.kind == PairRecordKind::reject &&
        validate_control_record(record, PairRecordKind::reject, impl_->invitation.id,
                                impl_->transcript_hash, impl_->handshake_key)) {
        impl_->state = JoinState::cancelled;
        impl_->erase_secrets();
        return denied("The other device declined pairing.");
    }
    if (!validate_control_record(record, PairRecordKind::approve, impl_->invitation.id,
                                 impl_->transcript_hash, impl_->handshake_key))
        return denied("Host approval authentication failed.");
    impl_->state = JoinState::waiting_for_confirmation;
    return LocalDropPeerConfirmation{impl_->invitation.device_name, impl_->sas};
}

OperationResult<LocalDropBytes> LocalDropJoinPairing::confirm_peer(
    std::string_view code, bool accept, std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->state != JoinState::waiting_for_confirmation)
        return denied("No host identity awaits confirmation.");
    if (unix_seconds(now) >= impl_->invitation.expires_unix_seconds) {
        impl_->state = JoinState::expired;
        impl_->erase_secrets();
        return expired_error();
    }
    if (code.size() != impl_->sas.size() || CRYPTO_memcmp(code.data(), impl_->sas.data(), code.size()) != 0)
        return invalid("Pairing confirmation code does not match.");
    auto record = make_control_record(accept ? PairRecordKind::commit : PairRecordKind::reject,
                                      impl_->invitation.id, impl_->transcript_hash, impl_->handshake_key);
    if (record.empty()) return crypto_error();
    impl_->state = accept ? JoinState::commit_pending : JoinState::cancelled;
    if (!accept) impl_->erase_secrets();
    return record;
}

OperationResult<bool> LocalDropJoinPairing::mark_commit_sent(std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->state != JoinState::commit_pending) return denied("No pairing commit awaits transport delivery.");
    if (unix_seconds(now) >= impl_->invitation.expires_unix_seconds) {
        impl_->state = JoinState::expired;
        impl_->erase_secrets();
        return expired_error();
    }
    if (now > std::chrono::system_clock::time_point::max() - kLocalDropSessionLifetime) return invalid();
    impl_->session_expires = now + kLocalDropSessionLifetime;
    impl_->state = JoinState::waiting_for_acknowledgement;
    return true;
}

OperationResult<std::unique_ptr<SecureLocalDropSession>> LocalDropJoinPairing::receive_acknowledgement(
    std::span<const std::uint8_t> record, std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->state != JoinState::waiting_for_acknowledgement)
        return denied("Pairing acknowledgement is not expected yet.");
    if (!valid_state_time(impl_->session_expires, now)) {
        impl_->state = JoinState::expired;
        impl_->erase_secrets();
        return expired_error();
    }
    if (!validate_control_record(record, PairRecordKind::acknowledge, impl_->invitation.id,
                                 impl_->transcript_hash, impl_->handshake_key))
        return denied("Pairing acknowledgement authentication failed.");
    auto session_impl = std::make_unique<SecureLocalDropSession::Impl>();
    session_impl->id = impl_->invitation.id;
    session_impl->send_key = impl_->joiner_to_host;
    session_impl->receive_key = impl_->host_to_joiner;
    session_impl->host = false;
    session_impl->pairing_verified = true;
    session_impl->explicit_confirmation = true;
    session_impl->peer_name = impl_->invitation.device_name;
    session_impl->peer_id = impl_->host_device_id;
    session_impl->expires = impl_->session_expires;
    auto session = std::unique_ptr<SecureLocalDropSession>(new SecureLocalDropSession(std::move(session_impl)));
    impl_->state = JoinState::established;
    impl_->erase_secrets();
    return std::move(session);
}

void LocalDropJoinPairing::cancel() noexcept {
    if (impl_ && impl_->state != JoinState::established) impl_->state = JoinState::cancelled;
    if (impl_) impl_->erase_secrets();
}

SecureLocalDropSession::SecureLocalDropSession(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
SecureLocalDropSession::SecureLocalDropSession(SecureLocalDropSession&&) noexcept = default;
SecureLocalDropSession& SecureLocalDropSession::operator=(SecureLocalDropSession&&) noexcept = default;
SecureLocalDropSession::~SecureLocalDropSession() = default;

bool SecureLocalDropSession::active(std::chrono::system_clock::time_point now) const noexcept {
    return impl_ && session_active(*impl_, now);
}

std::chrono::system_clock::time_point SecureLocalDropSession::expires_at() const noexcept {
    return impl_ ? impl_->expires : std::chrono::system_clock::time_point{};
}

bool SecureLocalDropSession::is_host() const noexcept { return impl_ && impl_->host; }

std::string_view SecureLocalDropSession::peer_device_name() const noexcept {
    return impl_ ? std::string_view(impl_->peer_name) : std::string_view{};
}

std::string_view SecureLocalDropSession::peer_device_id() const noexcept {
    return impl_ ? std::string_view(impl_->peer_id) : std::string_view{};
}

bool SecureLocalDropSession::paired_peer_verified() const noexcept {
    return impl_ && impl_->pairing_verified;
}

bool SecureLocalDropSession::peer_explicitly_confirmed() const noexcept {
    return impl_ && impl_->explicit_confirmation;
}

bool SecureLocalDropSession::encrypted_transport() const noexcept {
    return impl_ && impl_->encrypted;
}

void SecureLocalDropSession::cancel() noexcept {
    if (!impl_) return;
    impl_->cancelled = true;
    OPENSSL_cleanse(impl_->send_key.data(), impl_->send_key.size());
    OPENSSL_cleanse(impl_->receive_key.data(), impl_->receive_key.size());
    clear_session_handoff_state(*impl_);
}

struct LocalDropHandoffOfferSender::Impl {
    SecureLocalDropSession* session{};
    LocalDropHandoffOffer offer;
    bool armed{};
    bool terminal{};

    ~Impl() {
        if (armed && !terminal && session != nullptr) session->cancel();
        wipe_handoff_offer(offer);
    }
};

struct LocalDropHandoffOfferReceiver::Impl {
    SecureLocalDropSession* session{};
    LocalDropHandoffOffer offer;
    bool received{};
    bool armed{};
    bool terminal{};

    ~Impl() {
        if (armed && !terminal && session != nullptr) session->cancel();
        wipe_handoff_offer(offer);
    }
};

LocalDropHandoffOfferSender::LocalDropHandoffOfferSender(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
LocalDropHandoffOfferSender::LocalDropHandoffOfferSender(LocalDropHandoffOfferSender&&) noexcept = default;
LocalDropHandoffOfferSender& LocalDropHandoffOfferSender::operator=(LocalDropHandoffOfferSender&&) noexcept = default;
LocalDropHandoffOfferSender::~LocalDropHandoffOfferSender() = default;

OperationResult<std::unique_ptr<LocalDropHandoffOfferStart>> LocalDropHandoffOfferSender::begin(
    SecureLocalDropSession& session, LocalDropHandoffOffer offer, std::chrono::system_clock::time_point now) {
    if (!session.impl_ || !require_session_active(*session.impl_, now)) return expired_error();
    const auto expires_ms = unix_milliseconds(offer.expires_at);
    if (!from_unix_milliseconds(static_cast<std::uint64_t>(expires_ms), offer.expires_at))
        return invalid("The selected handoff expiration is outside the supported clock range.");
    if (!valid_handoff_offer(offer, now, session.impl_->expires))
        return invalid("The selected handoff offer is invalid or exceeds its bounded limits.");
    if (session.impl_->outgoing_handoff_offer_pending || session.impl_->outgoing_handoff_offer_accepted ||
        !session.impl_->outgoing_handoff_payloads.empty())
        return denied("A handoff offer is already active on this session.");

    auto impl = std::make_unique<Impl>();
    impl->session = &session;
    impl->offer = std::move(offer);
    auto plaintext = encode_handoff_offer(impl->offer);
    if (plaintext.empty() || plaintext.size() > kLocalDropMaximumEncryptedRecordBytes -
                                                    kEncryptedHeaderBytes - kGcmTagBytes) {
        wipe(plaintext);
        return invalid("The selected handoff offer exceeds the encrypted record limit.");
    }
    auto encrypted = seal_plaintext(*session.impl_, plaintext, now);
    wipe(plaintext);
    if (std::holds_alternative<OperationError>(encrypted))
        return std::get<OperationError>(std::move(encrypted));

    session.impl_->outgoing_handoff_manifest_sha256 = impl->offer.manifest_sha256;
    session.impl_->outgoing_handoff_expires = impl->offer.expires_at;
    session.impl_->outgoing_handoff_payloads.reserve(impl->offer.payloads.size());
    for (const auto& descriptor : impl->offer.payloads)
        session.impl_->outgoing_handoff_payloads.push_back({descriptor, false, false});
    session.impl_->outgoing_handoff_offer_pending = true;
    impl->armed = true;
    auto start = std::make_unique<LocalDropHandoffOfferStart>(
        LocalDropHandoffOfferStart{LocalDropHandoffOfferSender(std::move(impl)),
                                   std::get<LocalDropBytes>(std::move(encrypted))});
    return std::move(start);
}

OperationResult<LocalDropHandoffAcceptance> LocalDropHandoffOfferSender::receive_decision(
    std::span<const std::uint8_t> encrypted_record, std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->terminal || impl_->session == nullptr || !impl_->session->impl_ ||
        !impl_->session->impl_->outgoing_handoff_offer_pending)
        return denied("No receiver decision is pending for the selected handoff offer.");
    auto& session = *impl_->session->impl_;
    if (!require_session_active(session, now)) {
        impl_->terminal = true;
        wipe_handoff_offer(impl_->offer);
        return expired_error();
    }
    auto decrypted = open_plaintext(session, encrypted_record, now);
    if (std::holds_alternative<OperationError>(decrypted)) {
        impl_->terminal = true;
        impl_->session->cancel();
        wipe_handoff_offer(impl_->offer);
        return std::get<OperationError>(std::move(decrypted));
    }
    auto plaintext = std::get<Bytes>(std::move(decrypted));
    DecodedHandoffDecision decision;
    const bool parsed = decode_handoff_decision(plaintext, decision);
    wipe(plaintext);
    const bool matching_offer = parsed &&
                                CRYPTO_memcmp(decision.manifest_sha256.data(), impl_->offer.manifest_sha256.data(),
                                              impl_->offer.manifest_sha256.size()) == 0 &&
                                decision.expires_at == impl_->offer.expires_at && decision.expires_at > now;
    if (!matching_offer) {
        OPENSSL_cleanse(decision.manifest_sha256.data(), decision.manifest_sha256.size());
        impl_->terminal = true;
        impl_->session->cancel();
        wipe_handoff_offer(impl_->offer);
        return denied("The authenticated receiver decision did not match the selected offer.");
    }
    if (decision.kind == InnerMessageKind::handoff_reject) {
        clear_outgoing_handoff_state(session);
        impl_->terminal = true;
        wipe_handoff_offer(impl_->offer);
        return denied("The receiver declined the selected handoff content.");
    }
    std::vector<std::string> expected_ids;
    expected_ids.reserve(impl_->offer.payloads.size());
    for (const auto& item : impl_->offer.payloads) expected_ids.push_back(item.reference_id);
    if (decision.kind != InnerMessageKind::handoff_accept || decision.accepted_reference_ids != expected_ids) {
        OPENSSL_cleanse(decision.manifest_sha256.data(), decision.manifest_sha256.size());
        impl_->terminal = true;
        impl_->session->cancel();
        wipe_handoff_offer(impl_->offer);
        return denied("The receiver did not confirm the exact selected handoff content.");
    }
    session.outgoing_handoff_offer_pending = false;
    session.outgoing_handoff_offer_accepted = true;
    LocalDropHandoffAcceptance acceptance{impl_->offer.manifest_sha256, impl_->offer.expires_at,
                                          std::move(decision.accepted_reference_ids)};
    OPENSSL_cleanse(decision.manifest_sha256.data(), decision.manifest_sha256.size());
    impl_->terminal = true;
    wipe_handoff_offer(impl_->offer);
    return acceptance;
}

LocalDropHandoffOfferReceiver::LocalDropHandoffOfferReceiver(SecureLocalDropSession& session)
    : impl_(std::make_unique<Impl>()) {
    impl_->session = &session;
}
LocalDropHandoffOfferReceiver::LocalDropHandoffOfferReceiver(LocalDropHandoffOfferReceiver&&) noexcept = default;
LocalDropHandoffOfferReceiver& LocalDropHandoffOfferReceiver::operator=(LocalDropHandoffOfferReceiver&&) noexcept = default;
LocalDropHandoffOfferReceiver::~LocalDropHandoffOfferReceiver() = default;

OperationResult<LocalDropHandoffOffer> LocalDropHandoffOfferReceiver::receive_offer(
    std::span<const std::uint8_t> encrypted_record, std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->terminal || impl_->received || impl_->session == nullptr || !impl_->session->impl_)
        return denied("A selected handoff offer cannot be received in this state.");
    auto& session = *impl_->session->impl_;
    if (!require_session_active(session, now)) return expired_error();
    if (session.incoming_handoff_offer_pending || session.incoming_handoff_offer_accepted ||
        !session.incoming_handoff_payloads.empty())
        return denied("A handoff offer is already active on this session.");
    auto decrypted = open_plaintext(session, encrypted_record, now);
    if (std::holds_alternative<OperationError>(decrypted)) {
        impl_->session->cancel();
        return std::get<OperationError>(std::move(decrypted));
    }
    auto plaintext = std::get<Bytes>(std::move(decrypted));
    const bool parsed = decode_handoff_offer(plaintext, impl_->offer);
    wipe(plaintext);
    if (!parsed || !valid_handoff_offer(impl_->offer, now, session.expires)) {
        impl_->session->cancel();
        wipe_handoff_offer(impl_->offer);
        impl_->terminal = true;
        return denied("The authenticated handoff offer is malformed or exceeds its bounded limits.");
    }
    impl_->received = true;
    session.incoming_handoff_offer_pending = true;
    impl_->armed = true;
    return impl_->offer;
}

OperationResult<LocalDropBytes> LocalDropHandoffOfferReceiver::decide(
    bool accept, std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->terminal || !impl_->received || impl_->session == nullptr || !impl_->session->impl_)
        return denied("No selected handoff offer awaits a receiver decision.");
    auto& session = *impl_->session->impl_;
    if (!require_session_active(session, now) || impl_->offer.expires_at <= now) {
        session.incoming_handoff_offer_pending = false;
        impl_->terminal = true;
        wipe_handoff_offer(impl_->offer);
        return expired_error();
    }
    const auto kind = accept ? InnerMessageKind::handoff_accept : InnerMessageKind::handoff_reject;
    auto plaintext = encode_handoff_decision(kind, impl_->offer, accept);
    auto encrypted = seal_plaintext(session, plaintext, now);
    wipe(plaintext);
    if (std::holds_alternative<OperationError>(encrypted)) {
        impl_->terminal = true;
        session.incoming_handoff_offer_pending = false;
        return std::get<OperationError>(std::move(encrypted));
    }
    session.incoming_handoff_offer_pending = false;
    if (accept) {
        session.incoming_handoff_manifest_sha256 = impl_->offer.manifest_sha256;
        session.incoming_handoff_expires = impl_->offer.expires_at;
        session.incoming_handoff_payloads.reserve(impl_->offer.payloads.size());
        for (const auto& descriptor : impl_->offer.payloads)
            session.incoming_handoff_payloads.push_back({descriptor, false, false});
        session.incoming_handoff_offer_accepted = true;
    }
    impl_->terminal = true;
    wipe_handoff_offer(impl_->offer);
    return std::get<LocalDropBytes>(std::move(encrypted));
}

LocalDropTransferSender::LocalDropTransferSender(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
LocalDropTransferSender::LocalDropTransferSender(LocalDropTransferSender&&) noexcept = default;
LocalDropTransferSender& LocalDropTransferSender::operator=(LocalDropTransferSender&&) noexcept = default;
LocalDropTransferSender::~LocalDropTransferSender() = default;

OperationResult<std::unique_ptr<LocalDropTransferStart>> LocalDropTransferSender::begin(
    SecureLocalDropSession& session, LocalDropManifest manifest, std::chrono::system_clock::time_point now) {
    if (!session.impl_ || !require_session_active(*session.impl_, now)) return expired_error();
    if (!valid_manifest(manifest)) return invalid("Transfer manifest contains invalid metadata or exceeds transfer limits.");
    auto handoff_index = std::numeric_limits<std::size_t>::max();
    if (!session.impl_->outgoing_handoff_payloads.empty() || !manifest.reference_id.empty()) {
        if (!session.impl_->outgoing_handoff_offer_accepted ||
            session.impl_->outgoing_handoff_expires <= now)
            return denied("Cross-device content requires an accepted, unexpired receiver offer.");
        const auto found = std::find_if(session.impl_->outgoing_handoff_payloads.begin(),
                                        session.impl_->outgoing_handoff_payloads.end(),
                                        [&manifest](const auto& item) {
                                            return item.descriptor.reference_id == manifest.reference_id;
                                        });
        if (found == session.impl_->outgoing_handoff_payloads.end() || found->started || found->completed ||
            !same_handoff_descriptor(found->descriptor, manifest))
            return denied("The transfer metadata does not match an unconsumed receiver-approved payload.");
        handoff_index = static_cast<std::size_t>(
            std::distance(session.impl_->outgoing_handoff_payloads.begin(), found));
    }
    auto impl = std::make_unique<Impl>();
    impl->session = &session;
    impl->manifest = std::move(manifest);
    impl->expected_chunks = chunk_count(impl->manifest.total_bytes, impl->manifest.chunk_bytes);
    if (!random_fill(impl->transfer_id)) return crypto_error();
    impl->digest_context = EVP_MD_CTX_new();
    if (impl->digest_context == nullptr || EVP_DigestInit_ex(impl->digest_context, EVP_sha256(), nullptr) != 1)
        return crypto_error();
    auto plaintext = encode_manifest(impl->manifest, impl->transfer_id, impl->expected_chunks);
    auto encrypted = seal_plaintext(*session.impl_, plaintext, now);
    wipe(plaintext);
    if (std::holds_alternative<OperationError>(encrypted)) return std::get<OperationError>(std::move(encrypted));
    if (handoff_index != std::numeric_limits<std::size_t>::max())
        session.impl_->outgoing_handoff_payloads[handoff_index].started = true;
    auto start = std::make_unique<LocalDropTransferStart>(
        LocalDropTransferStart{LocalDropTransferSender(std::move(impl)),
                               std::get<Bytes>(std::move(encrypted))});
    return std::move(start);
}

OperationResult<LocalDropBytes> LocalDropTransferSender::push_chunk(
    std::span<const std::uint8_t> bytes, std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->terminal) return denied("Local drop sender is no longer active.");
    if (impl_->awaiting_receipt) return denied("Transfer is complete and awaiting its receiver receipt.");
    if (impl_->session == nullptr || !impl_->session->impl_ || !require_session_active(*impl_->session->impl_, now))
        return expired_error();
    if (impl_->next_chunk >= impl_->expected_chunks || bytes.empty() || bytes.size() > impl_->manifest.chunk_bytes)
        return invalid("Transfer chunk order or size is invalid.");
    const auto remaining = impl_->manifest.total_bytes - impl_->bytes_sent;
    const auto expected_size = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, impl_->manifest.chunk_bytes));
    if (bytes.size() != expected_size) return invalid("Transfer chunk length does not match the manifest.");
    Bytes plaintext;
    plaintext.reserve(1U + impl_->transfer_id.size() + 8U + bytes.size());
    plaintext.push_back(static_cast<std::uint8_t>(InnerMessageKind::chunk));
    plaintext.insert(plaintext.end(), impl_->transfer_id.begin(), impl_->transfer_id.end());
    append_u32(plaintext, impl_->next_chunk);
    append_u32(plaintext, static_cast<std::uint32_t>(bytes.size()));
    plaintext.insert(plaintext.end(), bytes.begin(), bytes.end());
    auto encrypted = seal_plaintext(*impl_->session->impl_, plaintext, now);
    wipe(plaintext);
    if (std::holds_alternative<OperationError>(encrypted)) return std::get<OperationError>(std::move(encrypted));
    if (!digest_update(impl_->digest_context, bytes)) {
        impl_->session->cancel();
        impl_->terminal = true;
        impl_->erase_transfer();
        return crypto_error();
    }
    ++impl_->next_chunk;
    impl_->bytes_sent += bytes.size();
    return std::get<Bytes>(std::move(encrypted));
}

OperationResult<LocalDropBytes> LocalDropTransferSender::finish(std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->terminal) return denied("Local drop sender is no longer active.");
    if (impl_->awaiting_receipt) return denied("Transfer is complete and awaiting its receiver receipt.");
    if (impl_->session == nullptr || !impl_->session->impl_ || !require_session_active(*impl_->session->impl_, now))
        return expired_error();
    if (impl_->next_chunk != impl_->expected_chunks || impl_->bytes_sent != impl_->manifest.total_bytes)
        return invalid("Transfer cannot finish before all declared bytes are sent.");
    Digest digest{};
    if (!digest_final_copy(impl_->digest_context, digest)) {
        OPENSSL_cleanse(digest.data(), digest.size());
        return crypto_error();
    }
    const bool matches = CRYPTO_memcmp(digest.data(), impl_->manifest.sha256.data(), digest.size()) == 0;
    OPENSSL_cleanse(digest.data(), digest.size());
    if (!matches)
        return invalid("Transferred bytes do not match the declared SHA-256 digest.");
    Bytes plaintext{static_cast<std::uint8_t>(InnerMessageKind::complete)};
    plaintext.insert(plaintext.end(), impl_->transfer_id.begin(), impl_->transfer_id.end());
    auto encrypted = seal_plaintext(*impl_->session->impl_, plaintext, now);
    wipe(plaintext);
    if (std::holds_alternative<OperationError>(encrypted)) return std::get<OperationError>(std::move(encrypted));
    impl_->awaiting_receipt = true;
    return std::get<Bytes>(std::move(encrypted));
}

OperationResult<bool> LocalDropTransferSender::receive_completion_receipt(
    std::span<const std::uint8_t> encrypted_record, std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->terminal || !impl_->awaiting_receipt || impl_->session == nullptr ||
        !impl_->session->impl_)
        return denied("No verified transfer receipt is expected.");
    if (!require_session_active(*impl_->session->impl_, now)) {
        impl_->terminal = true;
        impl_->awaiting_receipt = false;
        impl_->erase_transfer();
        return expired_error();
    }
    auto decrypted = open_plaintext(*impl_->session->impl_, encrypted_record, now);
    if (std::holds_alternative<OperationError>(decrypted)) {
        impl_->terminal = true;
        impl_->awaiting_receipt = false;
        impl_->session->cancel();
        impl_->erase_transfer();
        return std::get<OperationError>(std::move(decrypted));
    }
    auto plaintext = std::get<Bytes>(std::move(decrypted));
    DecodedTransferMessage message;
    const bool parsed = decode_transfer_message(plaintext, message);
    wipe(plaintext);
    const bool matches = parsed && message.kind == InnerMessageKind::receipt &&
                         CRYPTO_memcmp(message.id.data(), impl_->transfer_id.data(), impl_->transfer_id.size()) == 0 &&
                         message.total_bytes == impl_->manifest.total_bytes &&
                         CRYPTO_memcmp(message.manifest.sha256.data(), impl_->manifest.sha256.data(),
                                       impl_->manifest.sha256.size()) == 0;
    if (!matches) {
        impl_->terminal = true;
        impl_->awaiting_receipt = false;
        impl_->session->cancel();
        impl_->erase_transfer();
        return denied("Authenticated completion receipt did not match the transfer.");
    }
    if (!impl_->manifest.reference_id.empty()) {
        auto& states = impl_->session->impl_->outgoing_handoff_payloads;
        const auto approved = std::find_if(states.begin(), states.end(), [this](const auto& item) {
            return item.descriptor.reference_id == impl_->manifest.reference_id;
        });
        if (approved == states.end() || !approved->started || approved->completed) {
            impl_->terminal = true;
            impl_->awaiting_receipt = false;
            impl_->session->cancel();
            impl_->erase_transfer();
            return denied("The verified receipt did not match an active receiver-approved payload.");
        }
        approved->completed = true;
        if (std::all_of(states.begin(), states.end(), [](const auto& item) { return item.completed; }))
            clear_outgoing_handoff_state(*impl_->session->impl_);
    }
    impl_->awaiting_receipt = false;
    impl_->terminal = true;
    impl_->erase_transfer();
    return true;
}

OperationResult<LocalDropBytes> LocalDropTransferSender::cancel(std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->terminal) return denied("Local drop sender is no longer active.");
    if (impl_->awaiting_receipt) return denied("Transfer has completed; cancellation is no longer available.");
    if (impl_->session == nullptr || !impl_->session->impl_ || !require_session_active(*impl_->session->impl_, now))
        return expired_error();
    Bytes plaintext{static_cast<std::uint8_t>(InnerMessageKind::cancel)};
    plaintext.insert(plaintext.end(), impl_->transfer_id.begin(), impl_->transfer_id.end());
    auto encrypted = seal_plaintext(*impl_->session->impl_, plaintext, now);
    wipe(plaintext);
    if (std::holds_alternative<OperationError>(encrypted)) return std::get<OperationError>(std::move(encrypted));
    impl_->terminal = true;
    impl_->erase_transfer();
    return std::get<Bytes>(std::move(encrypted));
}

LocalDropTransferReceiver::LocalDropTransferReceiver(SecureLocalDropSession& session, LocalDropStagingSink& sink)
    : impl_(std::make_unique<Impl>()) {
    impl_->session = &session;
    impl_->sink = &sink;
}
LocalDropTransferReceiver::LocalDropTransferReceiver(LocalDropTransferReceiver&&) noexcept = default;
LocalDropTransferReceiver& LocalDropTransferReceiver::operator=(LocalDropTransferReceiver&&) noexcept = default;
LocalDropTransferReceiver::~LocalDropTransferReceiver() {
    if (impl_ && impl_->has_manifest && impl_->progress.state == LocalDropTransferState::receiving) impl_->discard();
}

OperationResult<LocalDropTransferProgress> LocalDropTransferReceiver::receive(
    std::span<const std::uint8_t> encrypted_record, std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->terminal || impl_->session == nullptr || impl_->session->impl_ == nullptr)
        return denied("Local drop receiver is no longer active.");
    if (!require_session_active(*impl_->session->impl_, now)) {
        impl_->discard();
        impl_->progress.state = LocalDropTransferState::expired;
        impl_->terminal = true;
        return expired_error();
    }
    auto decrypted = open_plaintext(*impl_->session->impl_, encrypted_record, now);
    if (std::holds_alternative<OperationError>(decrypted)) {
        impl_->discard();
        impl_->progress.state = LocalDropTransferState::failed;
        impl_->terminal = true;
        impl_->session->cancel();
        return std::get<OperationError>(std::move(decrypted));
    }
    auto plaintext = std::get<Bytes>(std::move(decrypted));
    DecodedTransferMessage message;
    const bool parsed = decode_transfer_message(plaintext, message);
    wipe(plaintext);
    auto fail_closed = [this, &message]() -> OperationResult<LocalDropTransferProgress> {
        wipe(message.data);
        impl_->discard();
        impl_->progress.state = LocalDropTransferState::failed;
        impl_->terminal = true;
        if (impl_->session != nullptr) impl_->session->cancel();
        return denied("Authenticated transfer message violated the local protocol.");
    };
    if (!parsed) return fail_closed();

    if (message.kind == InnerMessageKind::offer) {
        if (impl_->has_manifest || impl_->receipt_pending || !valid_manifest(message.manifest)) return fail_closed();
        auto approved_handoff = impl_->session->impl_->incoming_handoff_payloads.end();
        if (!impl_->session->impl_->incoming_handoff_payloads.empty() || !message.manifest.reference_id.empty()) {
            auto& session = *impl_->session->impl_;
            if (!session.incoming_handoff_offer_accepted || session.incoming_handoff_expires <= now)
                return fail_closed();
            approved_handoff = std::find_if(session.incoming_handoff_payloads.begin(),
                                            session.incoming_handoff_payloads.end(),
                                            [&message](const auto& item) {
                                                return item.descriptor.reference_id == message.manifest.reference_id;
                                            });
            if (approved_handoff == session.incoming_handoff_payloads.end() || approved_handoff->started ||
                approved_handoff->completed || !same_handoff_descriptor(approved_handoff->descriptor,
                                                                          message.manifest))
                return fail_closed();
        }
        const auto count = chunk_count(message.manifest.total_bytes, message.manifest.chunk_bytes);
        auto begun = impl_->sink->begin(message.manifest);
        if (std::holds_alternative<OperationError>(begun) || !std::get<bool>(begun)) {
            impl_->sink->discard();
            impl_->progress.state = LocalDropTransferState::failed;
            impl_->terminal = true;
            impl_->session->cancel();
            return sink_error(begun, "Could not create the private staging artifact.");
        }
        wipe_manifest(impl_->manifest);
        impl_->manifest = std::move(message.manifest);
        impl_->transfer_id = message.id;
        impl_->digest_context = EVP_MD_CTX_new();
        if (impl_->digest_context == nullptr || EVP_DigestInit_ex(impl_->digest_context, EVP_sha256(), nullptr) != 1) {
            impl_->sink->discard();
            impl_->progress.state = LocalDropTransferState::failed;
            impl_->terminal = true;
            impl_->session->cancel();
            return crypto_error();
        }
        impl_->has_manifest = true;
        if (approved_handoff != impl_->session->impl_->incoming_handoff_payloads.end())
            approved_handoff->started = true;
        impl_->progress = {LocalDropTransferState::receiving, 0U, impl_->manifest.total_bytes, 0U, count};
        return impl_->progress;
    }

    if (!impl_->has_manifest || CRYPTO_memcmp(message.id.data(), impl_->transfer_id.data(), impl_->transfer_id.size()) != 0)
        return fail_closed();
    if (message.kind == InnerMessageKind::chunk) {
        if (message.index != impl_->progress.chunks_received || message.index >= impl_->progress.total_chunks ||
            message.data.empty() || message.data.size() > impl_->manifest.chunk_bytes)
            return fail_closed();
        const auto remaining = impl_->manifest.total_bytes - impl_->progress.bytes_received;
        const auto expected_size = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, impl_->manifest.chunk_bytes));
        if (message.data.size() != expected_size ||
            !digest_update(impl_->digest_context, message.data))
            return fail_closed();
        auto written = impl_->sink->append(message.data);
        if (std::holds_alternative<OperationError>(written) || !std::get<bool>(written)) {
            wipe(message.data);
            impl_->discard();
            impl_->progress.state = LocalDropTransferState::failed;
            impl_->terminal = true;
            impl_->session->cancel();
            return sink_error(written, "Could not write the private staging artifact.");
        }
        impl_->progress.bytes_received += message.data.size();
        ++impl_->progress.chunks_received;
        wipe(message.data);
        return impl_->progress;
    }
    if (message.kind == InnerMessageKind::cancel) {
        impl_->discard();
        impl_->progress.state = LocalDropTransferState::cancelled;
        impl_->terminal = false;
        return impl_->progress;
    }
    if (message.kind == InnerMessageKind::complete) {
        if (impl_->progress.bytes_received != impl_->manifest.total_bytes ||
            impl_->progress.chunks_received != impl_->progress.total_chunks)
            return fail_closed();
        Digest digest{};
        if (!digest_final_copy(impl_->digest_context, digest)) {
            OPENSSL_cleanse(digest.data(), digest.size());
            return fail_closed();
        }
        const bool matches = CRYPTO_memcmp(digest.data(), impl_->manifest.sha256.data(), digest.size()) == 0;
        OPENSSL_cleanse(digest.data(), digest.size());
        if (!matches) return fail_closed();
        auto committed = impl_->sink->commit();
        if (std::holds_alternative<OperationError>(committed) || !std::get<bool>(committed)) {
            impl_->discard();
            impl_->progress.state = LocalDropTransferState::failed;
            impl_->terminal = true;
            impl_->session->cancel();
            return sink_error(committed, "Could not commit the verified staging artifact.");
        }
        if (!impl_->manifest.reference_id.empty()) {
            auto& states = impl_->session->impl_->incoming_handoff_payloads;
            const auto approved = std::find_if(states.begin(), states.end(), [this](const auto& item) {
                return item.descriptor.reference_id == impl_->manifest.reference_id;
            });
            if (approved == states.end() || !approved->started || approved->completed) {
                impl_->sink->discard();
                impl_->progress.state = LocalDropTransferState::failed;
                impl_->terminal = true;
                impl_->session->cancel();
                return denied("The committed payload did not match an active receiver-approved offer.");
            }
            approved->completed = true;
            if (std::all_of(states.begin(), states.end(), [](const auto& item) { return item.completed; }))
                clear_incoming_handoff_state(*impl_->session->impl_);
        }
        impl_->has_manifest = false;
        impl_->receipt_pending = true;
        if (impl_->digest_context != nullptr) {
            EVP_MD_CTX_free(impl_->digest_context);
            impl_->digest_context = nullptr;
        }
        impl_->progress.state = LocalDropTransferState::completed;
        return impl_->progress;
    }
    return fail_closed();
}

OperationResult<LocalDropBytes> LocalDropTransferReceiver::completion_receipt(
    std::chrono::system_clock::time_point now) {
    if (!impl_ || impl_->terminal || !impl_->receipt_pending ||
        impl_->progress.state != LocalDropTransferState::completed || impl_->session == nullptr ||
        impl_->session->impl_ == nullptr)
        return denied("No verified transfer completion awaits acknowledgement.");
    if (!require_session_active(*impl_->session->impl_, now)) {
        impl_->receipt_pending = false;
        impl_->terminal = true;
        impl_->progress.state = LocalDropTransferState::expired;
        return expired_error();
    }
    Bytes plaintext{static_cast<std::uint8_t>(InnerMessageKind::receipt)};
    plaintext.insert(plaintext.end(), impl_->transfer_id.begin(), impl_->transfer_id.end());
    append_u64(plaintext, impl_->manifest.total_bytes);
    plaintext.insert(plaintext.end(), impl_->manifest.sha256.begin(), impl_->manifest.sha256.end());
    auto encrypted = seal_plaintext(*impl_->session->impl_, plaintext, now);
    wipe(plaintext);
    if (std::holds_alternative<OperationError>(encrypted)) return std::get<OperationError>(std::move(encrypted));
    impl_->receipt_pending = false;
    OPENSSL_cleanse(impl_->transfer_id.data(), impl_->transfer_id.size());
    wipe_manifest(impl_->manifest);
    return std::get<Bytes>(std::move(encrypted));
}

LocalDropTransferProgress LocalDropTransferReceiver::progress() const noexcept {
    return impl_ ? impl_->progress : LocalDropTransferProgress{LocalDropTransferState::failed, 0U, 0U, 0U, 0U};
}

void LocalDropTransferReceiver::cancel() noexcept {
    if (!impl_) return;
    if (impl_->progress.state == LocalDropTransferState::completed) {
        impl_->receipt_pending = false;
        impl_->terminal = true;
        return;
    }
    impl_->discard();
    impl_->progress.state = LocalDropTransferState::cancelled;
    impl_->terminal = true;
}

std::string_view to_string(LocalDropTransferState state) noexcept {
    switch (state) {
    case LocalDropTransferState::idle: return "idle";
    case LocalDropTransferState::receiving: return "receiving";
    case LocalDropTransferState::completed: return "completed";
    case LocalDropTransferState::cancelled: return "cancelled";
    case LocalDropTransferState::expired: return "expired";
    case LocalDropTransferState::failed: return "failed";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
