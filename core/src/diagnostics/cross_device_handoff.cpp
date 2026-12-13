// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/cross_device_handoff.h"

#include <nlohmann/json.hpp>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

using Json = nlohmann::ordered_json;
constexpr std::string_view kManifestFormat{"nudglet-cross-device-handoff-v1"};
constexpr std::size_t kMaximumIdentifierBytes = 128U;
constexpr std::size_t kMaximumDisplayNameBytes = 512U;
constexpr std::size_t kMaximumMediaTypeBytes = 256U;
constexpr std::size_t kMaximumTextBytes = 8U << 20U;
constexpr std::size_t kMaximumLinkBytes = 8U << 10U;
constexpr std::size_t kMaximumOperationResultBytes = 8U << 20U;

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] bool valid_utf8(std::string_view text) noexcept {
    std::size_t index = 0U;
    while (index < text.size()) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7fU) {
            ++index;
            continue;
        }
        std::size_t width = 0U;
        unsigned char minimum_second = 0x80U;
        unsigned char maximum_second = 0xbfU;
        if (first >= 0xc2U && first <= 0xdfU) {
            width = 2U;
        } else if (first == 0xe0U) {
            width = 3U;
            minimum_second = 0xa0U;
        } else if ((first >= 0xe1U && first <= 0xecU) || (first >= 0xeeU && first <= 0xefU)) {
            width = 3U;
        } else if (first == 0xedU) {
            width = 3U;
            maximum_second = 0x9fU;
        } else if (first == 0xf0U) {
            width = 4U;
            minimum_second = 0x90U;
        } else if (first >= 0xf1U && first <= 0xf3U) {
            width = 4U;
        } else if (first == 0xf4U) {
            width = 4U;
            maximum_second = 0x8fU;
        } else {
            return false;
        }
        if (width > text.size() - index) {
            return false;
        }
        const auto second = static_cast<unsigned char>(text[index + 1U]);
        if (second < minimum_second || second > maximum_second) {
            return false;
        }
        for (std::size_t offset = 2U; offset < width; ++offset) {
            const auto byte = static_cast<unsigned char>(text[index + offset]);
            if (byte < 0x80U || byte > 0xbfU) {
                return false;
            }
        }
        index += width;
    }
    return true;
}

[[nodiscard]] bool valid_identifier(std::string_view value) noexcept {
    if (value.empty() || value.size() > kMaximumIdentifierBytes ||
        !((value.front() >= 'a' && value.front() <= 'z') || (value.front() >= 'A' && value.front() <= 'Z') ||
          (value.front() >= '0' && value.front() <= '9'))) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char byte) {
        return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
               (byte >= '0' && byte <= '9') || byte == '_' || byte == '-' || byte == '.';
    });
}

[[nodiscard]] bool valid_safe_filename(std::string_view value) {
    if (value.empty() || value.size() > kMaximumDisplayNameBytes || value == "." || value == ".." ||
        !valid_utf8(value) || value.back() == '.' || value.back() == ' ') {
        return false;
    }
    for (const unsigned char byte : value) {
        if (byte < 0x20U || byte == 0x7fU || byte == '/' || byte == '\\' || byte == ':' || byte == '<' ||
            byte == '>' || byte == '"' || byte == '|' || byte == '?' || byte == '*') {
            return false;
        }
    }
    auto stem = value.substr(0U, value.find('.'));
    std::string upper_stem;
    upper_stem.reserve(stem.size());
    for (const unsigned char byte : stem) {
        upper_stem.push_back(static_cast<char>(std::toupper(byte)));
    }
    static constexpr std::array<std::string_view, 22U> reserved{
        "CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7",
        "COM8", "COM9", "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
    return std::find(reserved.begin(), reserved.end(), upper_stem) == reserved.end();
}

[[nodiscard]] bool valid_display_name(std::string_view value) noexcept {
    if (value.empty() || value.size() > kMaximumDisplayNameBytes || !valid_utf8(value)) {
        return false;
    }
    return std::none_of(value.begin(), value.end(), [](unsigned char byte) {
        return byte < 0x20U || byte == 0x7fU || byte == '/' || byte == '\\';
    });
}

[[nodiscard]] bool valid_media_type(std::string_view value) noexcept {
    if (value.empty() || value.size() > kMaximumMediaTypeBytes || !valid_utf8(value)) {
        return false;
    }
    const auto separator = value.find('/');
    if (separator == std::string_view::npos || separator == 0U || separator + 1U == value.size() ||
        value.find('/', separator + 1U) != std::string_view::npos) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](unsigned char byte) {
        return byte >= 0x21U && byte <= 0x7eU && byte != '"' && byte != '\\';
    });
}

[[nodiscard]] bool valid_sha256(std::string_view value) noexcept {
    return value.size() == 64U &&
           std::all_of(value.begin(), value.end(), [](char byte) {
               return (byte >= '0' && byte <= '9') || (byte >= 'a' && byte <= 'f');
           });
}

[[nodiscard]] std::string lower_ascii(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char byte) {
        return static_cast<char>(byte >= 'A' && byte <= 'Z' ? byte + ('a' - 'A') : byte);
    });
    return result;
}

[[nodiscard]] std::string sha256(std::span<const std::uint8_t> bytes) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0U;
    constexpr unsigned char empty_input{};
    const auto* input = bytes.empty() ? &empty_input : bytes.data();
    if (EVP_Digest(input, bytes.size(), digest.data(), &digest_size, EVP_sha256(), nullptr) != 1 ||
        digest_size != 32U) {
        return {};
    }
    constexpr char alphabet[] = "0123456789abcdef";
    std::string result(64U, '0');
    for (std::size_t index = 0U; index < 32U; ++index) {
        result[index * 2U] = alphabet[digest[index] >> 4U];
        result[index * 2U + 1U] = alphabet[digest[index] & 0x0fU];
    }
    return result;
}

[[nodiscard]] std::string sha256(std::string_view text) {
    return sha256(std::span<const std::uint8_t>{reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
}

[[nodiscard]] bool known_kind(CrossDeviceHandoffKind kind) noexcept {
    return kind == CrossDeviceHandoffKind::file || kind == CrossDeviceHandoffKind::text ||
           kind == CrossDeviceHandoffKind::link || kind == CrossDeviceHandoffKind::image ||
           kind == CrossDeviceHandoffKind::operation_result;
}

[[nodiscard]] bool known_privacy(CrossDeviceHandoffPrivacy privacy) noexcept {
    return privacy == CrossDeviceHandoffPrivacy::public_content ||
           privacy == CrossDeviceHandoffPrivacy::personal_data ||
           privacy == CrossDeviceHandoffPrivacy::sensitive_data ||
           privacy == CrossDeviceHandoffPrivacy::restricted;
}

[[nodiscard]] bool parse_kind(std::string_view value, CrossDeviceHandoffKind& result) noexcept {
    if (value == "file") {
        result = CrossDeviceHandoffKind::file;
    } else if (value == "text") {
        result = CrossDeviceHandoffKind::text;
    } else if (value == "link") {
        result = CrossDeviceHandoffKind::link;
    } else if (value == "image") {
        result = CrossDeviceHandoffKind::image;
    } else if (value == "operation_result") {
        result = CrossDeviceHandoffKind::operation_result;
    } else {
        return false;
    }
    return true;
}

[[nodiscard]] bool parse_privacy(std::string_view value, CrossDeviceHandoffPrivacy& result) noexcept {
    if (value == "public") {
        result = CrossDeviceHandoffPrivacy::public_content;
    } else if (value == "personal") {
        result = CrossDeviceHandoffPrivacy::personal_data;
    } else if (value == "sensitive") {
        result = CrossDeviceHandoffPrivacy::sensitive_data;
    } else if (value == "restricted") {
        result = CrossDeviceHandoffPrivacy::restricted;
    } else {
        return false;
    }
    return true;
}

[[nodiscard]] Json descriptor_json(const CrossDeviceHandoffPayloadDescriptor& descriptor) {
    Json result = Json::object();
    result["id"] = descriptor.id;
    result["kind"] = std::string(to_string(descriptor.kind));
    result["display_name"] = descriptor.display_name;
    result["media_type"] = descriptor.media_type;
    result["privacy"] = std::string(to_string(descriptor.privacy));
    result["byte_count"] = descriptor.byte_count;
    result["sha256"] = descriptor.sha256;
    return result;
}

[[nodiscard]] Json manifest_json(const CrossDeviceHandoffManifest& manifest, bool include_sha256) {
    Json root = Json::object();
    root["format"] = std::string(kManifestFormat);
    root["version"] = manifest.version;
    root["session_id"] = manifest.session_id;
    root["created_at_unix_ms"] = manifest.created_at_unix_ms;
    root["expires_at_unix_ms"] = manifest.expires_at_unix_ms;
    root["payloads"] = Json::array();
    for (const auto& descriptor : manifest.payloads) {
        root["payloads"].push_back(descriptor_json(descriptor));
    }
    if (include_sha256) {
        root["manifest_sha256"] = manifest.sha256;
    }
    return root;
}

[[nodiscard]] bool keys_are(const Json& object, std::initializer_list<std::string_view> keys) {
    if (!object.is_object() || object.size() != keys.size()) {
        return false;
    }
    for (const auto key : keys) {
        if (!object.contains(std::string(key))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool descriptor_valid(const CrossDeviceHandoffPayloadDescriptor& descriptor) {
    if (!valid_identifier(descriptor.id) || !known_kind(descriptor.kind) || !known_privacy(descriptor.privacy) ||
        !valid_display_name(descriptor.display_name) || !valid_media_type(descriptor.media_type) ||
        !valid_sha256(descriptor.sha256) || descriptor.byte_count > kCrossDeviceHandoffMaximumPayloadBytes) {
        return false;
    }
    if ((descriptor.kind == CrossDeviceHandoffKind::file || descriptor.kind == CrossDeviceHandoffKind::image) &&
        !valid_safe_filename(descriptor.display_name)) {
        return false;
    }
    if (descriptor.kind == CrossDeviceHandoffKind::operation_result && !valid_identifier(descriptor.display_name)) {
        return false;
    }
    if (descriptor.kind == CrossDeviceHandoffKind::text && descriptor.display_name != "Text") {
        return false;
    }
    if (descriptor.kind == CrossDeviceHandoffKind::link && descriptor.display_name != "Link") {
        return false;
    }
    if (descriptor.kind == CrossDeviceHandoffKind::image && !lower_ascii(descriptor.media_type).starts_with("image/")) {
        return false;
    }
    if (descriptor.kind == CrossDeviceHandoffKind::text && descriptor.media_type != "text/plain") {
        return false;
    }
    if (descriptor.kind == CrossDeviceHandoffKind::link && descriptor.media_type != "text/uri-list") {
        return false;
    }
    if (descriptor.kind == CrossDeviceHandoffKind::operation_result && descriptor.media_type != "application/json") {
        return false;
    }
    return true;
}

[[nodiscard]] OperationResult<bool> validate_manifest_structure(const CrossDeviceHandoffManifest& manifest,
                                                                  std::size_t maximum_payloads,
                                                                  bool require_sha) {
    if (manifest.version != kCrossDeviceHandoffManifestVersion || !valid_identifier(manifest.session_id) ||
        manifest.created_at_unix_ms < 0 || manifest.expires_at_unix_ms <= manifest.created_at_unix_ms ||
        manifest.expires_at_unix_ms - manifest.created_at_unix_ms > kCrossDeviceHandoffMaximumLifetimeMs ||
        manifest.payloads.empty() || manifest.payloads.size() > maximum_payloads ||
        (require_sha && !valid_sha256(manifest.sha256))) {
        return failure(OperationErrorCode::invalid_input, "The handoff manifest header or limits are invalid.");
    }
    std::set<std::string> ids;
    std::uint64_t total_bytes = 0U;
    for (const auto& descriptor : manifest.payloads) {
        if (!descriptor_valid(descriptor) || !ids.insert(descriptor.id).second ||
            descriptor.byte_count > kCrossDeviceHandoffMaximumTotalBytes - total_bytes) {
            return failure(OperationErrorCode::invalid_input,
                           "The handoff manifest contains an invalid, duplicate, or oversized payload.");
        }
        total_bytes += descriptor.byte_count;
    }
    if (total_bytes > kCrossDeviceHandoffMaximumTotalBytes) {
        return failure(OperationErrorCode::invalid_input, "The handoff payload total exceeds its transfer limit.");
    }
    return true;
}

[[nodiscard]] std::span<const std::uint8_t> content_bytes(const CrossDeviceHandoffContent& content) noexcept {
    return std::visit(
        [](const auto& value) -> std::span<const std::uint8_t> {
            using Value = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<Value, CrossDeviceHandoffFile> ||
                          std::is_same_v<Value, CrossDeviceHandoffImage>) {
                return value.bytes;
            } else if constexpr (std::is_same_v<Value, CrossDeviceHandoffText>) {
                return {reinterpret_cast<const std::uint8_t*>(value.text.data()), value.text.size()};
            } else if constexpr (std::is_same_v<Value, CrossDeviceHandoffLink>) {
                return {reinterpret_cast<const std::uint8_t*>(value.uri.data()), value.uri.size()};
            } else {
                return {reinterpret_cast<const std::uint8_t*>(value.json_result.data()), value.json_result.size()};
            }
        },
        content);
}

[[nodiscard]] OperationResult<CrossDeviceHandoffPayloadDescriptor>
describe_payload(const CrossDeviceHandoffPayload& payload) {
    if (!valid_identifier(payload.id)) {
        return failure(OperationErrorCode::invalid_input, "A handoff payload identifier is invalid.");
    }
    CrossDeviceHandoffPayloadDescriptor descriptor;
    descriptor.id = payload.id;
    const auto bytes = content_bytes(payload.content);
    if (bytes.size() > kCrossDeviceHandoffMaximumPayloadBytes) {
        return failure(OperationErrorCode::invalid_input, "A handoff payload exceeds its byte limit.");
    }
    descriptor.byte_count = static_cast<std::uint64_t>(bytes.size());
    descriptor.sha256 = sha256(bytes);
    if (!valid_sha256(descriptor.sha256)) {
        return failure(OperationErrorCode::internal_error, "SHA-256 could not be calculated for a handoff payload.");
    }

    const auto result = std::visit(
        [&descriptor](const auto& value) -> OperationResult<bool> {
            using Value = std::decay_t<decltype(value)>;
            descriptor.privacy = value.privacy;
            if (!known_privacy(value.privacy)) {
                return failure(OperationErrorCode::invalid_input, "A handoff payload has an unknown privacy class.");
            }
            if constexpr (std::is_same_v<Value, CrossDeviceHandoffFile>) {
                descriptor.kind = CrossDeviceHandoffKind::file;
                descriptor.display_name = value.filename;
                descriptor.media_type = value.media_type;
                if (!valid_safe_filename(value.filename) || !valid_media_type(value.media_type)) {
                    return failure(OperationErrorCode::invalid_input,
                                   "A file payload needs a safe basename and valid media type.");
                }
            } else if constexpr (std::is_same_v<Value, CrossDeviceHandoffText>) {
                descriptor.kind = CrossDeviceHandoffKind::text;
                descriptor.display_name = "Text";
                descriptor.media_type = "text/plain";
                if (value.text.size() > kMaximumTextBytes || !valid_utf8(value.text)) {
                    return failure(OperationErrorCode::invalid_input, "A text payload is invalid or exceeds its limit.");
                }
            } else if constexpr (std::is_same_v<Value, CrossDeviceHandoffLink>) {
                descriptor.kind = CrossDeviceHandoffKind::link;
                descriptor.display_name = "Link";
                descriptor.media_type = "text/uri-list";
                if (value.uri.size() > kMaximumLinkBytes || !valid_utf8(value.uri)) {
                    return failure(OperationErrorCode::invalid_input,
                                   "A link payload must be bounded valid UTF-8.");
                }
                const auto normalized_uri = lower_ascii(value.uri);
                const bool supported_scheme = normalized_uri.starts_with("https://") ||
                                              normalized_uri.starts_with("http://");
                const auto authority_start = value.uri.find("://");
                const auto authority_end = authority_start == std::string::npos
                                               ? std::string::npos
                                               : value.uri.find_first_of("/?#", authority_start + 3U);
                const auto authority = authority_start == std::string::npos
                                           ? std::string_view{}
                                           : std::string_view(value.uri).substr(
                                                 authority_start + 3U,
                                                 (authority_end == std::string::npos ? value.uri.size() : authority_end) -
                                                     (authority_start + 3U));
                if (!supported_scheme || authority.empty() || authority.find('@') != std::string_view::npos ||
                    std::any_of(value.uri.begin(), value.uri.end(), [](unsigned char byte) {
                        return byte <= 0x20U || byte == 0x7fU || byte == '\\';
                    })) {
                    return failure(OperationErrorCode::invalid_input,
                                   "A link payload must be a bounded HTTP or HTTPS URL without credentials or controls.");
                }
            } else if constexpr (std::is_same_v<Value, CrossDeviceHandoffImage>) {
                descriptor.kind = CrossDeviceHandoffKind::image;
                descriptor.display_name = value.filename;
                descriptor.media_type = value.media_type;
                if (!valid_safe_filename(value.filename) || !valid_media_type(value.media_type) ||
                    !lower_ascii(value.media_type).starts_with("image/")) {
                    return failure(OperationErrorCode::invalid_input,
                                   "An image payload needs a safe basename and image media type.");
                }
            } else if constexpr (std::is_same_v<Value, CrossDeviceHandoffOperationResult>) {
                descriptor.kind = CrossDeviceHandoffKind::operation_result;
                descriptor.display_name = value.operation_id;
                descriptor.media_type = "application/json";
                if (!valid_identifier(value.operation_id) || value.json_result.size() > kMaximumOperationResultBytes ||
                    !valid_utf8(value.json_result)) {
                    return failure(OperationErrorCode::invalid_input,
                                   "An operation result needs a valid identifier and bounded UTF-8 JSON.");
                }
                try {
                    (void)Json::parse(value.json_result);
                } catch (const nlohmann::json::exception&) {
                    return failure(OperationErrorCode::invalid_input, "An operation result is not valid JSON.");
                }
            }
            return true;
        },
        payload.content);
    if (std::holds_alternative<OperationError>(result)) {
        return std::get<OperationError>(result);
    }
    if (!descriptor_valid(descriptor)) {
        return failure(OperationErrorCode::invalid_input, "A handoff payload descriptor failed validation.");
    }
    return descriptor;
}

[[nodiscard]] bool same_descriptor(const CrossDeviceHandoffPayloadDescriptor& left,
                                   const CrossDeviceHandoffPayloadDescriptor& right) noexcept {
    return left.id == right.id && left.kind == right.kind && left.display_name == right.display_name &&
           left.media_type == right.media_type && left.privacy == right.privacy && left.byte_count == right.byte_count &&
           left.sha256 == right.sha256;
}

[[nodiscard]] CrossDeviceHandoffPayloadResult& result_for(CrossDeviceHandoffTransferReport& report,
                                                            std::string_view id) {
    const auto found = std::find_if(report.payloads.begin(), report.payloads.end(),
                                    [id](const auto& result) { return result.payload_id == id; });
    return *found;
}

[[nodiscard]] std::vector<std::string> sorted_ids(std::span<const std::string> ids) {
    std::vector<std::string> result(ids.begin(), ids.end());
    std::sort(result.begin(), result.end());
    return result;
}

[[nodiscard]] bool add_elapsed_ms(std::int64_t base, std::chrono::steady_clock::time_point start,
                                  std::int64_t& result) noexcept {
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - start)
                             .count();
    if (elapsed < 0 || base > std::numeric_limits<std::int64_t>::max() - elapsed) {
        return false;
    }
    result = base + elapsed;
    return true;
}

} // namespace

std::string_view to_string(CrossDeviceHandoffKind kind) noexcept {
    switch (kind) {
    case CrossDeviceHandoffKind::file:
        return "file";
    case CrossDeviceHandoffKind::text:
        return "text";
    case CrossDeviceHandoffKind::link:
        return "link";
    case CrossDeviceHandoffKind::image:
        return "image";
    case CrossDeviceHandoffKind::operation_result:
        return "operation_result";
    }
    return "unknown";
}

std::string_view to_string(CrossDeviceHandoffPrivacy privacy) noexcept {
    switch (privacy) {
    case CrossDeviceHandoffPrivacy::public_content:
        return "public";
    case CrossDeviceHandoffPrivacy::personal_data:
        return "personal";
    case CrossDeviceHandoffPrivacy::sensitive_data:
        return "sensitive";
    case CrossDeviceHandoffPrivacy::restricted:
        return "restricted";
    }
    return "unknown";
}

std::string_view to_string(CrossDeviceHandoffPayloadStatus status) noexcept {
    switch (status) {
    case CrossDeviceHandoffPayloadStatus::sent:
        return "sent";
    case CrossDeviceHandoffPayloadStatus::failed:
        return "failed";
    case CrossDeviceHandoffPayloadStatus::cancelled:
        return "cancelled";
    case CrossDeviceHandoffPayloadStatus::not_sent:
        return "not_sent";
    }
    return "unknown";
}

std::string_view to_string(CrossDeviceHandoffTransferStatus status) noexcept {
    switch (status) {
    case CrossDeviceHandoffTransferStatus::completed:
        return "completed";
    case CrossDeviceHandoffTransferStatus::failed:
        return "failed";
    case CrossDeviceHandoffTransferStatus::partial_failure:
        return "partial_failure";
    case CrossDeviceHandoffTransferStatus::cancelled:
        return "cancelled";
    case CrossDeviceHandoffTransferStatus::expired:
        return "expired";
    }
    return "unknown";
}

OperationResult<CrossDeviceHandoffManifest>
create_cross_device_handoff_manifest(std::string session_id, std::int64_t created_at_unix_ms,
                                     std::int64_t expires_at_unix_ms,
                                     const std::vector<CrossDeviceHandoffPayload>& payloads) {
    CrossDeviceHandoffManifest manifest;
    manifest.session_id = std::move(session_id);
    manifest.created_at_unix_ms = created_at_unix_ms;
    manifest.expires_at_unix_ms = expires_at_unix_ms;
    if (payloads.size() > kCrossDeviceHandoffMaximumPayloads) {
        return failure(OperationErrorCode::invalid_input, "The handoff contains too many payloads.");
    }
    manifest.payloads.reserve(payloads.size());
    std::set<std::string> ids;
    for (const auto& payload : payloads) {
        if (!ids.insert(payload.id).second) {
            return failure(OperationErrorCode::invalid_input, "The handoff contains duplicate payload identifiers.");
        }
        auto descriptor = describe_payload(payload);
        if (std::holds_alternative<OperationError>(descriptor)) {
            return std::get<OperationError>(std::move(descriptor));
        }
        manifest.payloads.push_back(std::get<CrossDeviceHandoffPayloadDescriptor>(std::move(descriptor)));
    }
    auto serialized = serialize_cross_device_handoff_manifest(manifest);
    if (std::holds_alternative<OperationError>(serialized)) {
        return std::get<OperationError>(std::move(serialized));
    }
    return manifest;
}

OperationResult<std::string> serialize_cross_device_handoff_manifest(CrossDeviceHandoffManifest& manifest,
                                                                     std::size_t maximum_bytes) {
    if (maximum_bytes == 0U || maximum_bytes > kCrossDeviceHandoffMaximumManifestBytes) {
        return failure(OperationErrorCode::invalid_input, "The handoff manifest byte limit is invalid.");
    }
    auto valid = validate_manifest_structure(manifest, kCrossDeviceHandoffMaximumPayloads, false);
    if (std::holds_alternative<OperationError>(valid)) {
        return std::get<OperationError>(std::move(valid));
    }
    manifest.sha256.clear();
    const auto digest = sha256(manifest_json(manifest, false).dump());
    if (!valid_sha256(digest)) {
        return failure(OperationErrorCode::internal_error, "The handoff manifest checksum could not be calculated.");
    }
    manifest.sha256 = digest;
    const auto serialized = manifest_json(manifest, true).dump();
    if (serialized.size() > maximum_bytes) {
        return failure(OperationErrorCode::invalid_input, "The handoff manifest exceeds its serialized byte limit.");
    }
    return serialized;
}

OperationResult<CrossDeviceHandoffManifest>
parse_cross_device_handoff_manifest(std::string_view json, std::size_t maximum_payloads,
                                    std::size_t maximum_bytes) {
    if (maximum_payloads == 0U || maximum_payloads > kCrossDeviceHandoffMaximumPayloads || maximum_bytes == 0U ||
        maximum_bytes > kCrossDeviceHandoffMaximumManifestBytes || json.empty() || json.size() > maximum_bytes ||
        !valid_utf8(json)) {
        return failure(OperationErrorCode::invalid_input, "The handoff manifest is empty, invalid UTF-8, or too large.");
    }
    Json root;
    std::vector<std::set<std::string>> object_keys;
    bool duplicate_property = false;
    const auto reject_duplicate_keys = [&object_keys, &duplicate_property](int, Json::parse_event_t event,
                                                                           Json& parsed) {
        if (event == Json::parse_event_t::object_start) {
            object_keys.emplace_back();
        } else if (event == Json::parse_event_t::key) {
            if (object_keys.empty() || !object_keys.back().insert(parsed.get<std::string>()).second) {
                duplicate_property = true;
                return false;
            }
        } else if (event == Json::parse_event_t::object_end) {
            if (object_keys.empty()) {
                duplicate_property = true;
                return false;
            }
            object_keys.pop_back();
        }
        return true;
    };
    try {
        root = Json::parse(json.begin(), json.end(), reject_duplicate_keys);
    } catch (const nlohmann::json::exception&) {
        return failure(OperationErrorCode::invalid_input, "The handoff manifest is not valid JSON.");
    }
    if (duplicate_property || !object_keys.empty()) {
        return failure(OperationErrorCode::invalid_input, "The handoff manifest contains duplicate or malformed object keys.");
    }
    if (!keys_are(root, {"format", "version", "session_id", "created_at_unix_ms", "expires_at_unix_ms", "payloads",
                         "manifest_sha256"}) ||
        !root["format"].is_string() || root["format"].get<std::string>() != kManifestFormat ||
        !root["version"].is_number_unsigned() || !root["session_id"].is_string() ||
        !root["created_at_unix_ms"].is_number_integer() || !root["expires_at_unix_ms"].is_number_integer() ||
        !root["payloads"].is_array() || !root["manifest_sha256"].is_string()) {
        return failure(OperationErrorCode::invalid_input, "The handoff manifest does not match the supported schema.");
    }
    CrossDeviceHandoffManifest manifest;
    try {
        const auto version = root["version"].get<std::uint32_t>();
        manifest.version = version;
        manifest.session_id = root["session_id"].get<std::string>();
        manifest.created_at_unix_ms = root["created_at_unix_ms"].get<std::int64_t>();
        manifest.expires_at_unix_ms = root["expires_at_unix_ms"].get<std::int64_t>();
        manifest.sha256 = root["manifest_sha256"].get<std::string>();
        if (root["payloads"].size() > maximum_payloads) {
            return failure(OperationErrorCode::invalid_input, "The handoff manifest contains too many payloads.");
        }
        manifest.payloads.reserve(root["payloads"].size());
        for (const auto& item : root["payloads"]) {
            if (!keys_are(item, {"id", "kind", "display_name", "media_type", "privacy", "byte_count", "sha256"}) ||
                !item["id"].is_string() || !item["kind"].is_string() || !item["display_name"].is_string() ||
                !item["media_type"].is_string() || !item["privacy"].is_string() ||
                !item["byte_count"].is_number_unsigned() || !item["sha256"].is_string()) {
                return failure(OperationErrorCode::invalid_input, "The handoff manifest contains a malformed payload record.");
            }
            CrossDeviceHandoffPayloadDescriptor descriptor;
            descriptor.id = item["id"].get<std::string>();
            descriptor.display_name = item["display_name"].get<std::string>();
            descriptor.media_type = item["media_type"].get<std::string>();
            descriptor.byte_count = item["byte_count"].get<std::uint64_t>();
            descriptor.sha256 = item["sha256"].get<std::string>();
            if (!parse_kind(item["kind"].get<std::string>(), descriptor.kind) ||
                !parse_privacy(item["privacy"].get<std::string>(), descriptor.privacy)) {
                return failure(OperationErrorCode::invalid_input, "The handoff manifest contains an unknown payload type.");
            }
            manifest.payloads.push_back(std::move(descriptor));
        }
    } catch (const nlohmann::json::exception&) {
        return failure(OperationErrorCode::invalid_input, "The handoff manifest contains an out-of-range field.");
    }
    auto valid = validate_manifest_structure(manifest, maximum_payloads, true);
    if (std::holds_alternative<OperationError>(valid)) {
        return std::get<OperationError>(std::move(valid));
    }
    if (sha256(manifest_json(manifest, false).dump()) != manifest.sha256) {
        return failure(OperationErrorCode::invalid_input, "The handoff manifest checksum does not match its contents.");
    }
    return manifest;
}

OperationResult<bool> validate_cross_device_handoff_selection(const CrossDeviceHandoffManifest& manifest,
                                                               const CrossDeviceHandoffSelection& selection,
                                                               std::int64_t now_unix_ms) {
    auto valid = validate_manifest_structure(manifest, kCrossDeviceHandoffMaximumPayloads, true);
    if (std::holds_alternative<OperationError>(valid)) {
        return std::get<OperationError>(std::move(valid));
    }
    if (sha256(manifest_json(manifest, false).dump()) != manifest.sha256) {
        return failure(OperationErrorCode::invalid_input, "The handoff manifest checksum does not match its contents.");
    }
    if (now_unix_ms < 0 || now_unix_ms >= manifest.expires_at_unix_ms) {
        return failure(OperationErrorCode::invalid_input, "The temporary handoff session has expired.");
    }
    if (!selection.sender_confirmed || selection.payload_ids.empty() ||
        selection.payload_ids.size() > kCrossDeviceHandoffMaximumPayloads) {
        return failure(OperationErrorCode::permission_denied,
                       "The sender must explicitly confirm a nonempty content selection.");
    }
    std::set<std::string> selected;
    bool sensitive = false;
    for (const auto& id : selection.payload_ids) {
        if (!valid_identifier(id) || !selected.insert(id).second) {
            return failure(OperationErrorCode::invalid_input, "The selected handoff payload list is invalid.");
        }
        const auto descriptor = std::find_if(manifest.payloads.begin(), manifest.payloads.end(),
                                             [&id](const auto& item) { return item.id == id; });
        if (descriptor == manifest.payloads.end()) {
            return failure(OperationErrorCode::invalid_input, "The selection refers to an unknown handoff payload.");
        }
        if (descriptor->privacy == CrossDeviceHandoffPrivacy::restricted) {
            return failure(OperationErrorCode::permission_denied,
                           "Restricted content cannot be sent through a handoff session.");
        }
        sensitive = sensitive || descriptor->privacy == CrossDeviceHandoffPrivacy::sensitive_data;
    }
    if (sensitive && !selection.sensitive_content_confirmed) {
        return failure(OperationErrorCode::permission_denied,
                       "Sensitive content requires a separate explicit confirmation.");
    }
    return true;
}

OperationResult<bool> verify_cross_device_handoff_payloads(const CrossDeviceHandoffManifest& manifest,
                                                            const CrossDeviceHandoffSelection& selection,
                                                            const std::vector<CrossDeviceHandoffPayload>& payloads,
                                                            std::stop_token cancellation) {
    auto valid = validate_manifest_structure(manifest, kCrossDeviceHandoffMaximumPayloads, true);
    if (std::holds_alternative<OperationError>(valid)) {
        return std::get<OperationError>(std::move(valid));
    }
    if (sha256(manifest_json(manifest, false).dump()) != manifest.sha256) {
        return failure(OperationErrorCode::invalid_input, "The handoff manifest checksum does not match its contents.");
    }
    if (selection.payload_ids.empty() || selection.payload_ids.size() > kCrossDeviceHandoffMaximumPayloads) {
        return failure(OperationErrorCode::invalid_input, "The handoff payload selection exceeds its limit.");
    }
    if (payloads.size() != selection.payload_ids.size()) {
        return failure(OperationErrorCode::invalid_input, "The handoff data must contain exactly the selected payloads.");
    }
    std::set<std::string> selected_ids;
    for (const auto& id : selection.payload_ids) {
        if (!valid_identifier(id) || !selected_ids.insert(id).second ||
            std::none_of(manifest.payloads.begin(), manifest.payloads.end(),
                         [&id](const auto& descriptor) { return descriptor.id == id; })) {
            return failure(OperationErrorCode::invalid_input, "The handoff payload selection is invalid.");
        }
    }
    std::map<std::string, const CrossDeviceHandoffPayload*> by_id;
    for (const auto& payload : payloads) {
        if (!selected_ids.contains(payload.id) || !by_id.emplace(payload.id, &payload).second) {
            return failure(OperationErrorCode::invalid_input,
                           "The handoff data contains unselected or duplicate payload identifiers.");
        }
    }
    for (const auto& id : selection.payload_ids) {
        if (cancellation.stop_requested()) {
            return failure(OperationErrorCode::cancelled, "Handoff payload verification was cancelled.");
        }
        const auto descriptor = std::find_if(manifest.payloads.begin(), manifest.payloads.end(),
                                             [&id](const auto& item) { return item.id == id; });
        const auto found = by_id.find(id);
        if (descriptor == manifest.payloads.end() || found == by_id.end()) {
            return failure(OperationErrorCode::invalid_input, "A selected payload is missing from the handoff data.");
        }
        auto actual = describe_payload(*found->second);
        if (std::holds_alternative<OperationError>(actual)) {
            return std::get<OperationError>(std::move(actual));
        }
        if (!same_descriptor(*descriptor, std::get<CrossDeviceHandoffPayloadDescriptor>(actual))) {
            return failure(OperationErrorCode::invalid_input,
                           "A handoff payload does not match its declared type, privacy, size, or checksum.");
        }
    }
    return true;
}

CrossDeviceHandoffTransferReport transfer_cross_device_handoff(
    const CrossDeviceHandoffManifest& manifest, const CrossDeviceHandoffSelection& selection,
    const std::vector<CrossDeviceHandoffPayload>& payloads, std::int64_t now_unix_ms,
    CrossDeviceHandoffTransportAdapter& transport, std::stop_token cancellation) {
    CrossDeviceHandoffTransferReport report;
    if (selection.payload_ids.size() > kCrossDeviceHandoffMaximumPayloads) {
        report.status = CrossDeviceHandoffTransferStatus::failed;
        report.error = "The handoff selection exceeds its payload-count limit.";
        return report;
    }
    for (const auto& id : selection.payload_ids) {
        report.payloads.push_back(CrossDeviceHandoffPayloadResult{id});
    }
    if (now_unix_ms < 0 || now_unix_ms >= manifest.expires_at_unix_ms) {
        report.status = CrossDeviceHandoffTransferStatus::expired;
        report.error = "The temporary handoff session has expired.";
        return report;
    }
    auto selected = validate_cross_device_handoff_selection(manifest, selection, now_unix_ms);
    if (std::holds_alternative<OperationError>(selected)) {
        const auto& error = std::get<OperationError>(selected);
        report.status = error.code == OperationErrorCode::cancelled ? CrossDeviceHandoffTransferStatus::cancelled
                                                                    : CrossDeviceHandoffTransferStatus::failed;
        report.error = error.message;
        return report;
    }
    auto verified = verify_cross_device_handoff_payloads(manifest, selection, payloads, cancellation);
    if (std::holds_alternative<OperationError>(verified)) {
        const auto& error = std::get<OperationError>(verified);
        report.status = error.code == OperationErrorCode::cancelled ? CrossDeviceHandoffTransferStatus::cancelled
                                                                    : CrossDeviceHandoffTransferStatus::failed;
        report.error = error.message;
        for (auto& item : report.payloads) {
            item.status = error.code == OperationErrorCode::cancelled ? CrossDeviceHandoffPayloadStatus::cancelled
                                                                      : CrossDeviceHandoffPayloadStatus::not_sent;
        }
        return report;
    }
    if (cancellation.stop_requested()) {
        report.status = CrossDeviceHandoffTransferStatus::cancelled;
        report.error = "The handoff was cancelled before a transport session was opened.";
        for (auto& item : report.payloads) {
            item.status = CrossDeviceHandoffPayloadStatus::cancelled;
        }
        return report;
    }

    CrossDeviceHandoffManifest selected_manifest = manifest;
    selected_manifest.payloads.clear();
    selected_manifest.payloads.reserve(selection.payload_ids.size());
    for (const auto& id : selection.payload_ids) {
        const auto descriptor = std::find_if(manifest.payloads.begin(), manifest.payloads.end(),
                                             [&id](const auto& candidate) { return candidate.id == id; });
        if (descriptor == manifest.payloads.end()) {
            report.status = CrossDeviceHandoffTransferStatus::failed;
            report.error = "A selected payload disappeared while preparing the receiver offer.";
            return report;
        }
        selected_manifest.payloads.push_back(*descriptor);
    }
    auto serialized_offer = serialize_cross_device_handoff_manifest(selected_manifest);
    if (std::holds_alternative<OperationError>(serialized_offer)) {
        report.status = CrossDeviceHandoffTransferStatus::failed;
        report.error = "The selected payload offer could not be serialized safely.";
        return report;
    }

    const auto started = std::chrono::steady_clock::now();
    OperationResult<std::unique_ptr<CrossDeviceHandoffSession>> opened =
        failure(OperationErrorCode::internal_error, "The handoff transport failed.");
    try {
        opened = transport.open_session(selected_manifest, selection, cancellation);
    } catch (const std::exception&) {
        report.status = CrossDeviceHandoffTransferStatus::failed;
        report.error = "The paired transport could not open an authenticated handoff session.";
        return report;
    } catch (...) {
        report.status = CrossDeviceHandoffTransferStatus::failed;
        report.error = "The paired transport could not open an authenticated handoff session.";
        return report;
    }
    if (std::holds_alternative<OperationError>(opened)) {
        const auto& error = std::get<OperationError>(opened);
        report.status = (error.code == OperationErrorCode::cancelled || cancellation.stop_requested())
                            ? CrossDeviceHandoffTransferStatus::cancelled
                            : CrossDeviceHandoffTransferStatus::failed;
        report.error = report.status == CrossDeviceHandoffTransferStatus::cancelled
                           ? "The receiver declined or cancelled the handoff session."
                           : "The paired transport could not open an authenticated handoff session.";
        if (report.status == CrossDeviceHandoffTransferStatus::cancelled) {
            for (auto& item : report.payloads) {
                item.status = CrossDeviceHandoffPayloadStatus::cancelled;
            }
        }
        return report;
    }
    auto session = std::get<std::unique_ptr<CrossDeviceHandoffSession>>(std::move(opened));
    if (!session) {
        report.status = CrossDeviceHandoffTransferStatus::failed;
        report.error = "The paired transport returned no handoff session.";
        return report;
    }
    const auto& acceptance = session->acceptance();
    report.peer_device_id = acceptance.peer_device_id;
    std::int64_t elapsed_now = now_unix_ms;
    if (!add_elapsed_ms(now_unix_ms, started, elapsed_now) || elapsed_now >= manifest.expires_at_unix_ms ||
        elapsed_now >= acceptance.session_expires_at_unix_ms) {
        session->cancel();
        report.status = CrossDeviceHandoffTransferStatus::expired;
        report.error = "The temporary handoff session expired while opening the paired connection.";
        return report;
    }
    const auto received_ids = sorted_ids(acceptance.accepted_payload_ids);
    const auto requested_ids = sorted_ids(selection.payload_ids);
    if (!valid_identifier(acceptance.peer_device_id) || acceptance.manifest_sha256 != selected_manifest.sha256 ||
        !acceptance.paired_peer_verified || !acceptance.peer_explicitly_confirmed || !acceptance.encrypted_transport ||
        received_ids != requested_ids || acceptance.session_expires_at_unix_ms <= elapsed_now ||
        acceptance.session_expires_at_unix_ms > manifest.expires_at_unix_ms) {
        session->cancel();
        report.status = CrossDeviceHandoffTransferStatus::failed;
        report.error = "The receiver did not confirm the exact selection over a valid encrypted paired session.";
        return report;
    }

    std::map<std::string, const CrossDeviceHandoffPayload*> payload_by_id;
    for (const auto& payload : payloads) {
        payload_by_id.emplace(payload.id, &payload);
    }
    bool any_sent = false;
    for (const auto& id : selection.payload_ids) {
        auto& item_result = result_for(report, id);
        if (cancellation.stop_requested() || !add_elapsed_ms(now_unix_ms, started, elapsed_now) ||
            elapsed_now >= manifest.expires_at_unix_ms || elapsed_now >= acceptance.session_expires_at_unix_ms) {
            session->cancel();
            item_result.status = CrossDeviceHandoffPayloadStatus::cancelled;
            item_result.error = "The temporary handoff session expired or was cancelled.";
            report.status = elapsed_now >= manifest.expires_at_unix_ms ||
                                    elapsed_now >= acceptance.session_expires_at_unix_ms
                                ? CrossDeviceHandoffTransferStatus::expired
                                : CrossDeviceHandoffTransferStatus::cancelled;
            report.error = report.status == CrossDeviceHandoffTransferStatus::expired
                               ? "The temporary handoff session expired before all selected content was sent."
                               : "The handoff was cancelled before all selected content was sent.";
            for (auto& pending : report.payloads) {
                if (pending.status == CrossDeviceHandoffPayloadStatus::not_sent) {
                    pending.status = CrossDeviceHandoffPayloadStatus::cancelled;
                }
            }
            return report;
        }
        const auto descriptor = std::find_if(selected_manifest.payloads.begin(), selected_manifest.payloads.end(),
                                             [&id](const auto& candidate) { return candidate.id == id; });
        const auto data = payload_by_id.find(id);
        if (descriptor == selected_manifest.payloads.end() || data == payload_by_id.end()) {
            session->cancel();
            item_result.status = CrossDeviceHandoffPayloadStatus::failed;
            item_result.error = "A selected payload disappeared before transfer.";
            report.status = any_sent ? CrossDeviceHandoffTransferStatus::partial_failure
                                     : CrossDeviceHandoffTransferStatus::failed;
            report.error = item_result.error;
            return report;
        }
        OperationResult<CrossDeviceHandoffPayloadReceipt> sent =
            failure(OperationErrorCode::internal_error, "The paired transport failed.");
        try {
            sent = session->send_payload(*descriptor, content_bytes(data->second->content), cancellation);
        } catch (const std::exception&) {
            session->cancel();
            item_result.status = CrossDeviceHandoffPayloadStatus::failed;
            item_result.error = "The paired transport failed while sending selected content.";
            report.status = any_sent ? CrossDeviceHandoffTransferStatus::partial_failure
                                     : CrossDeviceHandoffTransferStatus::failed;
            report.error = item_result.error;
            return report;
        } catch (...) {
            session->cancel();
            item_result.status = CrossDeviceHandoffPayloadStatus::failed;
            item_result.error = "The paired transport failed while sending selected content.";
            report.status = any_sent ? CrossDeviceHandoffTransferStatus::partial_failure
                                     : CrossDeviceHandoffTransferStatus::failed;
            report.error = item_result.error;
            return report;
        }
        if (std::holds_alternative<OperationError>(sent)) {
            const auto& error = std::get<OperationError>(sent);
            session->cancel();
            if (error.code == OperationErrorCode::cancelled || cancellation.stop_requested()) {
                item_result.status = CrossDeviceHandoffPayloadStatus::cancelled;
                item_result.error = "The handoff was cancelled while sending selected content.";
                report.status = CrossDeviceHandoffTransferStatus::cancelled;
                report.error = item_result.error;
                for (auto& pending : report.payloads) {
                    if (pending.status == CrossDeviceHandoffPayloadStatus::not_sent) {
                        pending.status = CrossDeviceHandoffPayloadStatus::cancelled;
                    }
                }
                return report;
            }
            item_result.status = CrossDeviceHandoffPayloadStatus::failed;
            item_result.error = "The paired transport failed while sending selected content.";
            report.status = any_sent ? CrossDeviceHandoffTransferStatus::partial_failure
                                     : CrossDeviceHandoffTransferStatus::failed;
            report.error = item_result.error;
            return report;
        }
        if (!add_elapsed_ms(now_unix_ms, started, elapsed_now) || elapsed_now >= manifest.expires_at_unix_ms ||
            elapsed_now >= acceptance.session_expires_at_unix_ms) {
            session->cancel();
            item_result.status = CrossDeviceHandoffPayloadStatus::failed;
            item_result.error = "The temporary session expired before the receiver acknowledgment arrived.";
            report.status = CrossDeviceHandoffTransferStatus::expired;
            report.error = item_result.error;
            return report;
        }
        const auto& receipt = std::get<CrossDeviceHandoffPayloadReceipt>(sent);
        if (receipt.payload_id != descriptor->id || receipt.byte_count != descriptor->byte_count ||
            receipt.sha256 != descriptor->sha256 || !receipt.receiver_integrity_verified) {
            session->cancel();
            item_result.status = CrossDeviceHandoffPayloadStatus::failed;
            item_result.error = "The receiver did not verify the payload size and SHA-256 checksum.";
            report.status = any_sent ? CrossDeviceHandoffTransferStatus::partial_failure
                                     : CrossDeviceHandoffTransferStatus::failed;
            report.error = item_result.error;
            return report;
        }
        item_result.status = CrossDeviceHandoffPayloadStatus::sent;
        item_result.integrity_verified = true;
        any_sent = true;
    }
    report.status = CrossDeviceHandoffTransferStatus::completed;
    return report;
}

} // namespace nudglet::diagnostics
