// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/archive_worker_protocol.h"

#include "nudglet/workers/worker_protocol.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::workers {

static_assert(kArchiveWorkerMaximumReportBytes <= kWorkerProtocolMaximumJsonBytes,
              "The archive listing budget must fit the framed JSON limit.");

namespace {

using Json = nlohmann::json;

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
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

[[nodiscard]] bool checked_add(std::uint64_t left, std::uint64_t right, std::uint64_t& result) noexcept {
    if (right > std::numeric_limits<std::uint64_t>::max() - left) return false;
    result = left + right;
    return true;
}

// Rejects duplicate object members anywhere in the document before the shape checks trust sizes.
[[nodiscard]] OperationResult<Json> parse_document(std::string_view payload) {
    bool duplicate_member = false;
    // Key events are reported one level deeper than their enclosing object's start/end events,
    // so track the innermost open object on a stack instead of indexing by depth.
    std::vector<std::unordered_set<std::string>> object_members;
    const Json::parser_callback_t callback = [&duplicate_member, &object_members](int,
                                                                                 Json::parse_event_t event,
                                                                                 Json& parsed) {
        if (event == Json::parse_event_t::object_start) {
            object_members.emplace_back();
        } else if (event == Json::parse_event_t::key) {
            if (!object_members.empty() &&
                !object_members.back().insert(parsed.get<std::string>()).second) duplicate_member = true;
        } else if (event == Json::parse_event_t::object_end) {
            if (!object_members.empty()) object_members.pop_back();
        }
        return true;
    };
    try {
        auto value = Json::parse(payload.begin(), payload.end(), callback, true, false);
        if (duplicate_member) return invalid("Archive worker response contains a duplicate object member.");
        if (!value.is_object()) return invalid("Archive worker response must be a JSON object.");
        return value;
    } catch (const Json::exception&) {
        return invalid("Archive worker response is not valid UTF-8 JSON.");
    }
}

} // namespace

OperationResult<ArchiveWorkerListing> decode_archive_worker_listing(std::string_view payload_json) {
    if (payload_json.empty() || payload_json.size() > kArchiveWorkerMaximumReportBytes) {
        return invalid("Archive worker listing is empty or exceeds its bounded JSON size.");
    }
    auto parsed = parse_document(payload_json);
    if (const auto* error = std::get_if<OperationError>(&parsed)) return *error;
    const auto& object = std::get<Json>(parsed);
    if (object.size() != 5U || !object.contains("protocol_version") || !object.contains("format_name") ||
        !object.contains("entry_count") || !object.contains("total_declared_bytes") ||
        !object.contains("entries") || !object.at("format_name").is_string() ||
        !object.at("entries").is_array()) {
        return invalid("Archive worker listing has an unsupported shape.");
    }
    std::uint64_t protocol_version{};
    std::uint64_t entry_count{};
    std::uint64_t total_declared{};
    if (!unsigned_member(object, "protocol_version", protocol_version) ||
        protocol_version != kArchiveWorkerProtocolVersion ||
        !unsigned_member(object, "entry_count", entry_count) ||
        entry_count > kArchiveWorkerMaximumEntries ||
        !unsigned_member(object, "total_declared_bytes", total_declared) ||
        total_declared > kArchiveWorkerMaximumTotalBytes) {
        return invalid("Archive worker listing version, entry count, or total size is unsupported.");
    }
    const auto& format_name = object.at("format_name").get_ref<const std::string&>();
    const bool format_has_control = std::any_of(format_name.begin(), format_name.end(), [](char character) {
        const auto byte = static_cast<unsigned char>(character);
        return byte < 0x20U || byte == 0x7FU;
    });
    if (format_name.empty() || format_name.size() > kArchiveWorkerMaximumFormatNameBytes ||
        format_has_control || !detail::archive_path_valid_utf8(format_name)) {
        return invalid("Archive worker format name is empty, over-long, or not valid UTF-8.");
    }
    const auto& entries_json = object.at("entries");
    if (static_cast<std::uint64_t>(entries_json.size()) != entry_count) {
        return invalid("Archive worker entry count does not match the listed entries.");
    }

    ArchiveWorkerListing listing;
    listing.format_name = format_name;
    listing.entries.reserve(entries_json.size());
    std::uint64_t summed_bytes = 0U;
    for (const auto& item : entries_json) {
        if (!item.is_object() || item.size() != 3U || !item.contains("path") || !item.contains("kind") ||
            !item.contains("size") || !item.at("path").is_string() || !item.at("kind").is_string()) {
            return invalid("Archive worker returned a malformed listing entry.");
        }
        const auto& stored_path = item.at("path").get_ref<const std::string&>();
        const auto normalized = normalized_archive_entry_path(stored_path);
        if (!normalized || *normalized != stored_path) {
            return invalid("Archive worker entry path is unsafe, non-canonical, or over-long.");
        }
        auto kind = archive_entry_kind_from_string(item.at("kind").get_ref<const std::string&>());
        if (const auto* error = std::get_if<OperationError>(&kind)) return *error;
        std::uint64_t declared_size{};
        std::uint64_t next_total{};
        if (!unsigned_member(item, "size", declared_size) || declared_size > kArchiveWorkerMaximumEntryBytes ||
            !checked_add(summed_bytes, declared_size, next_total) || next_total > kArchiveWorkerMaximumTotalBytes) {
            return invalid("Archive worker entry size is invalid or exceeds its bounded limit.");
        }
        summed_bytes = next_total;
        listing.entries.push_back(
            ArchiveWorkerEntry{*normalized, std::get<ArchiveWorkerEntryKind>(kind), declared_size});
    }
    if (summed_bytes != total_declared) {
        return invalid("Archive worker total declared bytes does not match the listed entries.");
    }
    listing.total_declared_bytes = total_declared;
    return listing;
}

} // namespace nudglet::workers
