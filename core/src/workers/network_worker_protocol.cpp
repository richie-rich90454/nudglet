// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/network_worker_protocol.h"

#include "nudglet/workers/worker_protocol.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>

namespace nudglet::workers {

static_assert(kNetworkWorkerMaximumRequestBytes <= kWorkerProtocolMaximumJsonBytes,
              "The network hop request budget must fit the framed JSON limit.");
static_assert(kNetworkWorkerMaximumReportBytes <= kWorkerProtocolMaximumJsonBytes,
              "The network hop response budget must fit the framed JSON limit.");

namespace {

using Json = nlohmann::json;

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError consent_required() {
    return {OperationErrorCode::permission_denied,
            "The network hop request requires explicit network consent."};
}

[[nodiscard]] bool unsigned_member(const Json& object, std::string_view name, std::uint64_t& output) {
    const auto key = std::string(name);
    if (!object.is_object() || !object.contains(key)) return false;
    const auto& value = object.at(key);
    if (value.is_number_unsigned()) {
        output = value.get<std::uint64_t>();
        return true;
    }
    if (value.is_number_integer()) {
        const auto signed_value = value.get<std::int64_t>();
        if (signed_value < 0) return false;
        output = static_cast<std::uint64_t>(signed_value);
        return true;
    }
    return false;
}

[[nodiscard]] bool has_control_byte(std::string_view text) noexcept {
    return std::any_of(text.begin(), text.end(), [](char character) {
        const auto byte = static_cast<unsigned char>(character);
        return byte < 0x20U || byte == 0x7FU;
    });
}

// Rejects duplicate object members anywhere in the document before the shape checks trust sizes.
[[nodiscard]] OperationResult<Json> parse_document(std::string_view payload) {
    bool duplicate_member = false;
    std::unordered_map<int, std::unordered_set<std::string>> object_members;
    const Json::parser_callback_t callback = [&duplicate_member, &object_members](int depth,
                                                                                 Json::parse_event_t event,
                                                                                 Json& parsed) {
        if (event == Json::parse_event_t::object_start) {
            object_members[depth].clear();
        } else if (event == Json::parse_event_t::key) {
            if (!object_members[depth].insert(parsed.get<std::string>()).second) duplicate_member = true;
        } else if (event == Json::parse_event_t::object_end) {
            object_members.erase(depth);
        }
        return true;
    };
    try {
        auto value = Json::parse(payload.begin(), payload.end(), callback, true, false);
        if (duplicate_member) return invalid("Network worker payload contains a duplicate object member.");
        if (!value.is_object()) return invalid("Network worker payload must be a JSON object.");
        return value;
    } catch (const Json::exception&) {
        return invalid("Network worker payload is not valid UTF-8 JSON.");
    }
}

} // namespace

OperationResult<NetworkWorkerHopRequest> decode_network_worker_hop_request(std::string_view payload_json) {
    if (payload_json.empty() || payload_json.size() > kNetworkWorkerMaximumRequestBytes) {
        return invalid("Network hop request is empty or exceeds its bounded JSON size.");
    }
    auto parsed = parse_document(payload_json);
    if (const auto* error = std::get_if<OperationError>(&parsed)) return *error;
    const auto& object = std::get<Json>(parsed);

    // Consent is checked from the value itself: absent, non-boolean, and false are all rejected.
    const auto consent = object.find("network_consent");
    if (consent == object.end() || !consent->is_boolean() || consent->get<bool>() != true) {
        return consent_required();
    }
    if (object.size() != 4U || !object.contains("protocol_version") || !object.contains("operation") ||
        !object.contains("url") || !object.at("operation").is_string() ||
        object.at("operation") != "public_http_hop" || !object.at("url").is_string()) {
        return invalid("Network hop request has an unsupported shape or operation.");
    }
    std::uint64_t protocol_version{};
    if (!unsigned_member(object, "protocol_version", protocol_version) ||
        protocol_version != kNetworkWorkerProtocolVersion) {
        return invalid("Network hop request protocol version is unsupported.");
    }
    const auto& url = object.at("url").get_ref<const std::string&>();
    if (!network_hop_url_within_bounds(url)) {
        return invalid("Network hop request URL is empty, over-long, or contains a NUL byte.");
    }
    return NetworkWorkerHopRequest{url};
}

OperationResult<NetworkWorkerHop> decode_network_worker_hop(std::string_view payload_json) {
    if (payload_json.empty() || payload_json.size() > kNetworkWorkerMaximumReportBytes) {
        return invalid("Network hop response is empty or exceeds its bounded JSON size.");
    }
    auto parsed = parse_document(payload_json);
    if (const auto* error = std::get_if<OperationError>(&parsed)) return *error;
    const auto& object = std::get<Json>(parsed);
    if (object.size() != 3U || !object.contains("protocol_version") || !object.contains("status_code") ||
        !object.contains("location") ||
        !(object.at("location").is_string() || object.at("location").is_null())) {
        return invalid("Network hop response has an unsupported shape.");
    }
    std::uint64_t protocol_version{};
    std::uint64_t status_code{};
    if (!unsigned_member(object, "protocol_version", protocol_version) ||
        protocol_version != kNetworkWorkerProtocolVersion ||
        !unsigned_member(object, "status_code", status_code) ||
        (status_code != 0U && (status_code < 100U || status_code > 599U))) {
        return invalid("Network hop response version or HTTP status is unsupported.");
    }
    NetworkWorkerHop hop;
    hop.status_code = static_cast<int>(status_code);
    if (object.at("location").is_string()) {
        const auto& location = object.at("location").get_ref<const std::string&>();
        if (location.empty() || location.size() > kNetworkWorkerMaximumLocationBytes ||
            has_control_byte(location)) {
            return invalid("Network hop response location is empty, over-long, or contains a control byte.");
        }
        hop.location = location;
    }
    return hop;
}

} // namespace nudglet::workers
