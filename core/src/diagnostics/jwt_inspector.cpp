// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/jwt_inspector.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

using Json = nlohmann::json;

struct Cancelled final {};

struct SegmentInput {
    JwtSegmentKind kind{JwtSegmentKind::token};
    std::string_view encoded;
    std::size_t token_offset{};
    std::size_t maximum_encoded_bytes{};
    std::size_t maximum_decoded_bytes{};
    bool allow_empty{};
};

struct DecodeResult {
    bool valid{};
    bool too_large{};
    std::size_t error_offset{};
    std::string bytes;
};

enum class JsonParseFailure { none, invalid_json, duplicate_key, resource_limit };

struct JsonParseResult {
    std::optional<Json> value;
    JsonParseFailure failure{JsonParseFailure::none};
};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

void add_finding(JwtInspectorReport& report, JwtInspectorFindingKind kind, JwtSegmentKind segment,
                 std::size_t token_offset, std::size_t token_length, std::string message) {
    report.findings.push_back(
        JwtInspectorFinding{kind, segment, token_offset, token_length, std::move(message)});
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
            const auto continuation = static_cast<unsigned char>(text[offset + index]);
            if (continuation < 0x80U || continuation > 0xBFU) {
                return offset + index;
            }
        }
        offset += width;
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::uint32_t> base64url_value(char value) noexcept {
    if (value >= 'A' && value <= 'Z') {
        return static_cast<std::uint32_t>(value - 'A');
    }
    if (value >= 'a' && value <= 'z') {
        return static_cast<std::uint32_t>(value - 'a' + 26);
    }
    if (value >= '0' && value <= '9') {
        return static_cast<std::uint32_t>(value - '0' + 52);
    }
    if (value == '-') {
        return 62U;
    }
    if (value == '_') {
        return 63U;
    }
    return std::nullopt;
}

[[nodiscard]] DecodeResult decode_base64url(std::string_view encoded, std::size_t maximum_decoded_bytes,
                                            bool allow_empty, std::size_t token_offset,
                                            std::stop_token cancellation) {
    if (encoded.empty() && !allow_empty) {
        return DecodeResult{false, false, token_offset, {}};
    }
    const auto remainder = encoded.size() % 4U;
    if (remainder == 1U) {
        // A single leftover base64url character cannot carry a full byte. Report the
        // offending trailing character rather than a position past the segment end.
        return DecodeResult{false, false, token_offset + encoded.size() - 1U, {}};
    }
    const auto decoded_size = (encoded.size() / 4U) * 3U + (remainder == 2U ? 1U : remainder == 3U ? 2U : 0U);
    if (decoded_size > maximum_decoded_bytes) {
        return DecodeResult{false, true, token_offset, {}};
    }

    std::string decoded;
    decoded.reserve(decoded_size);
    std::uint32_t accumulator = 0U;
    std::size_t bits = 0U;
    for (std::size_t index = 0U; index < encoded.size(); ++index) {
        if ((index & 0xFFFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const auto value = base64url_value(encoded[index]);
        if (!value.has_value()) {
            return DecodeResult{false, false, token_offset + index, {}};
        }
        accumulator = (accumulator << 6U) | *value;
        bits += 6U;
        if (bits >= 8U) {
            bits -= 8U;
            decoded.push_back(static_cast<char>((accumulator >> bits) & 0xFFU));
            accumulator &= bits == 0U ? 0U : (1U << bits) - 1U;
        }
    }
    if (accumulator != 0U || decoded.size() != decoded_size) {
        return DecodeResult{false, false, token_offset + encoded.size() - (encoded.empty() ? 0U : 1U), {}};
    }
    return DecodeResult{true, false, token_offset, std::move(decoded)};
}

[[nodiscard]] bool exceeds_json_depth(std::string_view text, std::stop_token cancellation) {
    bool in_string = false;
    bool escaped = false;
    std::size_t depth = 0U;
    for (std::size_t index = 0U; index < text.size(); ++index) {
        if ((index & 0xFFFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const char value = text[index];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (value == '\\') {
                escaped = true;
            } else if (value == '"') {
                in_string = false;
            }
            continue;
        }
        if (value == '"') {
            in_string = true;
        } else if (value == '{' || value == '[') {
            ++depth;
            if (depth > kJwtInspectorMaximumJsonDepth) {
                return true;
            }
        } else if ((value == '}' || value == ']') && depth != 0U) {
            --depth;
        }
    }
    return false;
}

[[nodiscard]] JsonParseResult parse_json_strict(std::string_view text, std::stop_token cancellation) {
    if (exceeds_json_depth(text, cancellation)) {
        return JsonParseResult{std::nullopt, JsonParseFailure::resource_limit};
    }

    std::vector<std::set<std::string>> object_keys;
    std::size_t events = 0U;
    bool cancelled = false;
    bool resource_limit = false;
    bool duplicate_key = false;
    auto callback = [&](int, Json::parse_event_t event, Json& parsed) {
        if (cancelled || cancellation.stop_requested()) {
            cancelled = true;
            return false;
        }
        if (events >= kJwtInspectorMaximumJsonEvents) {
            resource_limit = true;
            return false;
        }
        ++events;
        if (event == Json::parse_event_t::object_start) {
            object_keys.emplace_back();
        } else if (event == Json::parse_event_t::key) {
            if (object_keys.empty()) {
                resource_limit = true;
                return false;
            }
            const auto& key = parsed.get_ref<const Json::string_t&>();
            if (!object_keys.back().insert(key).second) {
                duplicate_key = true;
                return false;
            }
        } else if (event == Json::parse_event_t::object_end) {
            if (!object_keys.empty()) {
                object_keys.pop_back();
            }
        }
        return true;
    };

    try {
        auto parsed = Json::parse(text.begin(), text.end(), callback, true, false);
        if (cancelled || cancellation.stop_requested()) {
            throw Cancelled{};
        }
        if (resource_limit) {
            return JsonParseResult{std::nullopt, JsonParseFailure::resource_limit};
        }
        if (duplicate_key) {
            return JsonParseResult{std::nullopt, JsonParseFailure::duplicate_key};
        }
        return JsonParseResult{std::move(parsed), JsonParseFailure::none};
    } catch (const Json::parse_error&) {
        return JsonParseResult{std::nullopt, JsonParseFailure::invalid_json};
    } catch (const Json::exception&) {
        return JsonParseResult{std::nullopt, JsonParseFailure::invalid_json};
    }
}

[[nodiscard]] std::string_view json_type_name(const Json& value) noexcept {
    if (value.is_object()) {
        return "object";
    }
    if (value.is_array()) {
        return "array";
    }
    if (value.is_string()) {
        return "string";
    }
    if (value.is_boolean()) {
        return "boolean";
    }
    if (value.is_number()) {
        return "number";
    }
    return "null";
}

[[nodiscard]] std::size_t utf8_prefix_size(std::string_view value, std::size_t maximum_bytes) noexcept {
    auto size = std::min(value.size(), maximum_bytes);
    while (size > 0U && size < value.size() && (static_cast<unsigned char>(value[size]) & 0xC0U) == 0x80U) {
        --size;
    }
    return size;
}

[[nodiscard]] std::string limited_utf8(std::string_view value, std::size_t maximum_bytes, bool& truncated) {
    if (value.size() <= maximum_bytes) {
        truncated = false;
        return std::string(value);
    }
    const auto prefix_limit = maximum_bytes >= 3U ? maximum_bytes - 3U : 0U;
    const auto prefix_size = utf8_prefix_size(value, prefix_limit);
    truncated = true;
    std::string result(value.substr(0U, prefix_size));
    if (maximum_bytes >= 3U) {
        result.append("…");
    }
    return result;
}

[[nodiscard]] bool append_claim(JwtInspectorReport& report, std::string_view name, const Json& value,
                                std::size_t& aggregate_bytes) {
    bool name_truncated = false;
    auto name_preview = limited_utf8(name, kJwtInspectorMaximumClaimNameBytes, name_truncated);
    const auto compact_value = value.dump(-1, ' ', false, Json::error_handler_t::strict);
    bool value_truncated = false;
    auto value_preview =
        limited_utf8(compact_value, kJwtInspectorMaximumClaimValuePreviewBytes, value_truncated);
    report.claims_truncated = report.claims_truncated || name_truncated || value_truncated;
    const auto byte_cost = name_preview.size() + value_preview.size();
    if (aggregate_bytes > kJwtInspectorMaximumClaimsPreviewBytes ||
        byte_cost > kJwtInspectorMaximumClaimsPreviewBytes - aggregate_bytes) {
        report.claims_truncated = true;
        return false;
    }
    aggregate_bytes += byte_cost;
    report.claims.push_back(JwtClaimPreview{std::move(name_preview), name_truncated,
                                            std::string(json_type_name(value)), std::move(value_preview),
                                            value_truncated});
    return true;
}

void extract_registered_claims(JwtInspectorReport& report, const Json& payload,
                               std::stop_token cancellation) {
    if (!payload.is_object()) {
        return;
    }
    report.payload_is_claim_set = true;
    report.claim_count = payload.size();
    std::size_t aggregate_bytes = 0U;
    for (auto iterator = payload.begin(); iterator != payload.end(); ++iterator) {
        if (cancellation.stop_requested()) {
            throw Cancelled{};
        }
        if (report.claims.size() >= kJwtInspectorMaximumClaims) {
            report.claims_truncated = true;
            break;
        }
        if (!append_claim(report, iterator.key(), iterator.value(), aggregate_bytes)) {
            break;
        }
    }
    if (payload.size() > report.claims.size()) {
        report.claims_truncated = true;
    }

    const auto issuer = payload.find("iss");
    if (issuer != payload.end()) {
        report.issuer_present = true;
        if (issuer->is_string()) {
            const auto value = issuer->get_ref<const Json::string_t&>();
            bool truncated = false;
            report.issuer = limited_utf8(value, kJwtInspectorMaximumClaimValuePreviewBytes, truncated);
            report.issuer_truncated = truncated;
            report.claims_truncated = report.claims_truncated || truncated;
        } else {
            report.issuer_claim_valid = false;
        }
    }

    const auto audience = payload.find("aud");
    if (audience != payload.end()) {
        report.audience_present = true;
        if (audience->is_string()) {
            bool truncated = false;
            report.audience.push_back(limited_utf8(audience->get_ref<const Json::string_t&>(),
                                                   kJwtInspectorMaximumClaimValuePreviewBytes, truncated));
            report.audience_truncated = truncated;
            report.claims_truncated = report.claims_truncated || truncated;
        } else if (audience->is_array()) {
            for (const auto& item : *audience) {
                if (cancellation.stop_requested()) {
                    throw Cancelled{};
                }
                if (!item.is_string()) {
                    report.audience_claim_valid = false;
                    report.audience.clear();
                    report.audience_truncated = false;
                    break;
                }
                if (report.audience.size() >= kJwtInspectorMaximumClaims) {
                    report.audience_truncated = true;
                    break;
                }
                bool truncated = false;
                report.audience.push_back(limited_utf8(item.get_ref<const Json::string_t&>(),
                                                       kJwtInspectorMaximumClaimValuePreviewBytes,
                                                       truncated));
                report.audience_truncated = report.audience_truncated || truncated;
                report.claims_truncated = report.claims_truncated || truncated;
            }
        } else {
            report.audience_claim_valid = false;
        }
    }

    const auto expiration = payload.find("exp");
    if (expiration != payload.end()) {
        report.expiration_present = true;
        if (expiration->is_number()) {
            report.expiration_value = expiration->dump();
            report.expiration_unix_seconds = expiration->get<double>();
        } else {
            report.expiration_claim_valid = false;
        }
    }
}

void inspect_protected_header(JwtInspectorReport& report, const Json& header,
                              const SegmentInput& header_segment) {
    const auto header_offset = header_segment.token_offset;
    const auto header_length = header_segment.encoded.size();
    if (!header.is_object()) {
        add_finding(report, JwtInspectorFindingKind::invalid_header_semantics,
                    JwtSegmentKind::protected_header, header_offset, header_length,
                    "The protected header must be a JSON object.");
        return;
    }

    bool header_semantics_valid = true;
    const auto algorithm = header.find("alg");
    if (algorithm == header.end() || !algorithm->is_string() ||
        algorithm->get_ref<const Json::string_t&>().empty()) {
        header_semantics_valid = false;
        add_finding(report, JwtInspectorFindingKind::invalid_header_semantics,
                    JwtSegmentKind::protected_header, header_offset, header_length,
                    "The protected header must contain a non-empty string alg parameter.");
    } else {
        report.algorithm = algorithm->get_ref<const Json::string_t&>();
    }

    bool b64_payload = true;
    const auto b64 = header.find("b64");
    if (b64 != header.end()) {
        if (!b64->is_boolean()) {
            header_semantics_valid = false;
            add_finding(report, JwtInspectorFindingKind::invalid_header_semantics,
                        JwtSegmentKind::protected_header, header_offset, header_length,
                        "The protected header b64 parameter must be a boolean.");
        } else {
            b64_payload = b64->get<bool>();
            if (!b64_payload) {
                header_semantics_valid = false;
                add_finding(report, JwtInspectorFindingKind::unsupported_payload_encoding,
                            JwtSegmentKind::payload, report.payload_segment.token_byte_offset,
                            report.payload_segment.encoded_bytes,
                            "Unencoded JWS payloads are not supported by this inspector.");
            }
        }
    }

    const auto critical = header.find("crit");
    if (critical != header.end()) {
        if (!critical->is_array() || critical->empty()) {
            header_semantics_valid = false;
            add_finding(report, JwtInspectorFindingKind::invalid_header_semantics,
                        JwtSegmentKind::protected_header, header_offset, header_length,
                        "The protected header crit parameter must be a non-empty array of names.");
        } else {
            std::set<std::string> names;
            for (const auto& name_value : *critical) {
                if (!name_value.is_string()) {
                    header_semantics_valid = false;
                    add_finding(report, JwtInspectorFindingKind::invalid_header_semantics,
                                JwtSegmentKind::protected_header, header_offset, header_length,
                                "Every protected header crit entry must be a string.");
                    break;
                }
                const auto& name = name_value.get_ref<const Json::string_t&>();
                if (name.empty() || !names.insert(name).second || header.find(name) == header.end()) {
                    header_semantics_valid = false;
                    add_finding(report, JwtInspectorFindingKind::invalid_header_semantics,
                                JwtSegmentKind::protected_header, header_offset, header_length,
                                "The protected header crit parameter contains an invalid or duplicate name.");
                    break;
                }
                if (name != "b64" || !b64_payload) {
                    header_semantics_valid = false;
                    add_finding(report, JwtInspectorFindingKind::unsupported_critical_header,
                                JwtSegmentKind::protected_header, header_offset, header_length,
                                "The protected header contains a critical extension this inspector does not "
                                "support.");
                    break;
                }
            }
        }
    }

    if (report.algorithm.has_value()) {
        const bool algorithm_is_none = *report.algorithm == "none";
        report.signature_structure_valid =
            algorithm_is_none ? !report.signature_present : report.signature_present;
        if (!report.signature_structure_valid) {
            add_finding(report, JwtInspectorFindingKind::invalid_signature_structure,
                        JwtSegmentKind::signature, report.signature_segment.token_byte_offset,
                        report.signature_segment.encoded_bytes,
                        algorithm_is_none ? "The none algorithm requires an empty signature segment."
                                          : "A non-none algorithm requires a non-empty signature segment.");
        }
    }

    report.header_valid = header_semantics_valid;
}

[[nodiscard]] std::string formatted_json(const Json& value) {
    return value.dump(2, ' ', false, Json::error_handler_t::strict) + "\n";
}

} // namespace

OperationResult<JwtInspectorReport> inspect_jwt_jws(std::string_view token, std::stop_token cancellation) {
    if (token.size() > kJwtInspectorMaximumTokenBytes) {
        return invalid_input("JWT/JWS token exceeds the 1 MiB inspection limit.");
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "JWT/JWS inspection was cancelled."};
    }

    try {
        if (const auto issue = invalid_utf8_offset(token, cancellation); issue.has_value()) {
            return invalid_input("JWT/JWS input is not valid UTF-8 at byte " + std::to_string(*issue) + ".");
        }
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "JWT/JWS inspection was cancelled."};
        }

        JwtInspectorReport report;
        report.token_bytes = token.size();
        const auto first_dot = token.find('.');
        const auto second_dot =
            first_dot == std::string_view::npos ? std::string_view::npos : token.find('.', first_dot + 1U);
        if (first_dot == std::string_view::npos || second_dot == std::string_view::npos ||
            token.find('.', second_dot + 1U) != std::string_view::npos) {
            add_finding(report, JwtInspectorFindingKind::invalid_compact_structure, JwtSegmentKind::token, 0U,
                        token.size(),
                        "A compact JWS must contain exactly three segments and two separators.");
            return report;
        }

        const std::array<SegmentInput, 3U> segments{{
            SegmentInput{JwtSegmentKind::protected_header, token.substr(0U, first_dot), 0U,
                         kJwtInspectorMaximumHeaderSegmentBytes, kJwtInspectorMaximumDecodedHeaderBytes,
                         false},
            SegmentInput{JwtSegmentKind::payload, token.substr(first_dot + 1U, second_dot - first_dot - 1U),
                         first_dot + 1U, kJwtInspectorMaximumPayloadSegmentBytes,
                         kJwtInspectorMaximumDecodedPayloadBytes, true},
            SegmentInput{JwtSegmentKind::signature, token.substr(second_dot + 1U), second_dot + 1U,
                         kJwtInspectorMaximumSignatureSegmentBytes, kJwtInspectorMaximumDecodedSignatureBytes,
                         true},
        }};

        report.protected_header_segment =
            JwtSegmentPreview{true, false, segments[0].token_offset, segments[0].encoded.size(), 0U};
        report.payload_segment =
            JwtSegmentPreview{true, false, segments[1].token_offset, segments[1].encoded.size(), 0U};
        report.signature_segment =
            JwtSegmentPreview{true, false, segments[2].token_offset, segments[2].encoded.size(), 0U};
        report.signature_present = !segments[2].encoded.empty();

        std::array<std::optional<std::string>, 3U> decoded;
        for (std::size_t index = 0U; index < segments.size(); ++index) {
            const auto& segment = segments[index];
            auto& preview = index == 0U   ? report.protected_header_segment
                            : index == 1U ? report.payload_segment
                                          : report.signature_segment;
            if (segment.encoded.size() > segment.maximum_encoded_bytes) {
                add_finding(report, JwtInspectorFindingKind::segment_too_large, segment.kind,
                            segment.token_offset, segment.encoded.size(),
                            "A compact JWS segment exceeds its encoded byte limit.");
                continue;
            }
            if (segment.encoded.empty() && !segment.allow_empty) {
                add_finding(report, JwtInspectorFindingKind::invalid_compact_structure, segment.kind,
                            segment.token_offset, 0U, "The protected header segment must not be empty.");
                continue;
            }
            const auto result = decode_base64url(segment.encoded, segment.maximum_decoded_bytes,
                                                 segment.allow_empty, segment.token_offset, cancellation);
            if (!result.valid) {
                if (result.too_large) {
                    add_finding(report, JwtInspectorFindingKind::segment_too_large, segment.kind,
                                segment.token_offset, segment.encoded.size(),
                                "A decoded compact JWS segment exceeds its byte limit.");
                } else {
                    const auto segment_end = segment.token_offset + segment.encoded.size();
                    const auto error_length = result.error_offset < segment_end ? 1U : 0U;
                    add_finding(report, JwtInspectorFindingKind::invalid_base64url, segment.kind,
                                result.error_offset, error_length,
                                "A compact JWS segment is not canonical unpadded base64url.");
                }
                continue;
            }
            preview.base64url_valid = true;
            preview.decoded_bytes = result.bytes.size();
            decoded[index] = result.bytes;
        }

        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "JWT/JWS inspection was cancelled."};
        }

        if (decoded[0].has_value()) {
            const auto header_text = std::string_view(*decoded[0]);
            if (const auto issue = invalid_utf8_offset(header_text, cancellation); issue.has_value()) {
                add_finding(report, JwtInspectorFindingKind::invalid_header_utf8,
                            JwtSegmentKind::protected_header, segments[0].token_offset,
                            segments[0].encoded.size(), "The protected header is not valid UTF-8 JSON.");
            } else {
                const auto parsed = parse_json_strict(header_text, cancellation);
                if (parsed.failure == JsonParseFailure::duplicate_key) {
                    add_finding(report, JwtInspectorFindingKind::duplicate_json_key,
                                JwtSegmentKind::protected_header, segments[0].token_offset,
                                segments[0].encoded.size(),
                                "The protected header contains a duplicate JSON object key.");
                } else if (parsed.failure == JsonParseFailure::resource_limit) {
                    add_finding(report, JwtInspectorFindingKind::json_resource_limit,
                                JwtSegmentKind::protected_header, segments[0].token_offset,
                                segments[0].encoded.size(),
                                "The protected header exceeds JSON depth or event limits.");
                } else if (parsed.failure != JsonParseFailure::none || !parsed.value.has_value()) {
                    add_finding(report, JwtInspectorFindingKind::invalid_header_json,
                                JwtSegmentKind::protected_header, segments[0].token_offset,
                                segments[0].encoded.size(), "The protected header is not valid strict JSON.");
                } else {
                    const auto formatted = formatted_json(*parsed.value);
                    if (formatted.size() > kJwtInspectorMaximumFormattedJsonBytes) {
                        add_finding(report, JwtInspectorFindingKind::formatted_output_limit,
                                    JwtSegmentKind::protected_header, segments[0].token_offset,
                                    segments[0].encoded.size(),
                                    "Formatted protected header output exceeds its display limit.");
                    } else {
                        report.header_json = formatted;
                    }
                    inspect_protected_header(report, *parsed.value, segments[0]);
                }
            }
        }

        if (decoded[1].has_value()) {
            const auto payload_text = std::string_view(*decoded[1]);
            report.payload_decoded = true;
            if (const auto issue = invalid_utf8_offset(payload_text, cancellation); issue.has_value()) {
                report.payload_utf8_valid = false;
                add_finding(report, JwtInspectorFindingKind::invalid_payload_utf8, JwtSegmentKind::payload,
                            segments[1].token_offset, segments[1].encoded.size(),
                            "The decoded payload is not valid UTF-8 and is retained only as a byte count.");
            } else {
                report.payload_utf8_valid = true;
                report.payload_text = *decoded[1];
                const auto parsed = parse_json_strict(payload_text, cancellation);
                if (parsed.failure == JsonParseFailure::duplicate_key) {
                    add_finding(
                        report, JwtInspectorFindingKind::duplicate_json_key, JwtSegmentKind::payload,
                        segments[1].token_offset, segments[1].encoded.size(),
                        "The payload contains a duplicate JSON object key; claims were not accepted.");
                } else if (parsed.failure == JsonParseFailure::resource_limit) {
                    add_finding(report, JwtInspectorFindingKind::json_resource_limit, JwtSegmentKind::payload,
                                segments[1].token_offset, segments[1].encoded.size(),
                                "The payload exceeds JSON depth or event limits.");
                } else if (parsed.failure == JsonParseFailure::invalid_json || !parsed.value.has_value()) {
                    add_finding(report, JwtInspectorFindingKind::payload_not_json, JwtSegmentKind::payload,
                                segments[1].token_offset, segments[1].encoded.size(),
                                "The decoded payload is not strict JSON; no claims were extracted.");
                } else {
                    report.payload_json_valid = true;
                    report.payload_is_claim_set = parsed.value->is_object();
                    const auto formatted = formatted_json(*parsed.value);
                    if (formatted.size() > kJwtInspectorMaximumFormattedJsonBytes) {
                        add_finding(report, JwtInspectorFindingKind::formatted_output_limit,
                                    JwtSegmentKind::payload, segments[1].token_offset,
                                    segments[1].encoded.size(),
                                    "Formatted payload output exceeds its display limit.");
                    } else {
                        report.payload_json = formatted;
                    }
                    extract_registered_claims(report, *parsed.value, cancellation);
                }
            }
        }

        report.compact_structure_valid =
            report.header_valid && report.protected_header_segment.base64url_valid &&
            report.payload_segment.base64url_valid && report.signature_segment.base64url_valid &&
            report.signature_structure_valid;
        return report;
    } catch (const Cancelled&) {
        return OperationError{OperationErrorCode::cancelled, "JWT/JWS inspection was cancelled."};
    }
}

std::string_view to_string(JwtSegmentKind kind) noexcept {
    switch (kind) {
    case JwtSegmentKind::token:
        return "token";
    case JwtSegmentKind::protected_header:
        return "protected_header";
    case JwtSegmentKind::payload:
        return "payload";
    case JwtSegmentKind::signature:
        return "signature";
    }
    return "unknown";
}

std::string_view to_string(JwtInspectorFindingKind kind) noexcept {
    switch (kind) {
    case JwtInspectorFindingKind::invalid_compact_structure:
        return "invalid_compact_structure";
    case JwtInspectorFindingKind::segment_too_large:
        return "segment_too_large";
    case JwtInspectorFindingKind::invalid_base64url:
        return "invalid_base64url";
    case JwtInspectorFindingKind::invalid_header_utf8:
        return "invalid_header_utf8";
    case JwtInspectorFindingKind::invalid_header_json:
        return "invalid_header_json";
    case JwtInspectorFindingKind::duplicate_json_key:
        return "duplicate_json_key";
    case JwtInspectorFindingKind::invalid_header_semantics:
        return "invalid_header_semantics";
    case JwtInspectorFindingKind::unsupported_critical_header:
        return "unsupported_critical_header";
    case JwtInspectorFindingKind::unsupported_payload_encoding:
        return "unsupported_payload_encoding";
    case JwtInspectorFindingKind::invalid_signature_structure:
        return "invalid_signature_structure";
    case JwtInspectorFindingKind::invalid_payload_utf8:
        return "invalid_payload_utf8";
    case JwtInspectorFindingKind::payload_not_json:
        return "payload_not_json";
    case JwtInspectorFindingKind::json_resource_limit:
        return "json_resource_limit";
    case JwtInspectorFindingKind::formatted_output_limit:
        return "formatted_output_limit";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
