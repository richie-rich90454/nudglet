// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/media_worker_protocol.h"

#include "nudglet/workers/worker_protocol.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::workers {

static_assert(kMediaWorkerMaximumReportBytes <= kWorkerProtocolMaximumJsonBytes,
              "The media probe report budget must fit the framed JSON limit.");
static_assert(kMediaWorkerMaximumRequestBytes <= kWorkerProtocolMaximumJsonBytes,
              "The media probe request budget must fit the framed JSON limit.");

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
        if (duplicate_member) return invalid("Media worker message contains a duplicate object member.");
        if (!value.is_object()) return invalid("Media worker message must be a JSON object.");
        return value;
    } catch (const Json::exception&) {
        return invalid("Media worker message is not valid UTF-8 JSON.");
    }
}

// Metadata names come from libavformat and must stay safe to embed in a JSON string.
[[nodiscard]] bool bounded_printable_ascii(std::string_view value) noexcept {
    return value.size() <= kMediaWorkerMaximumStringBytes &&
           std::all_of(value.begin(), value.end(), [](char character) {
               const auto byte = static_cast<unsigned char>(character);
               return byte >= 0x20U && byte <= 0x7EU;
           });
}

[[nodiscard]] bool has_remote_or_pseudo_prefix(std::string_view path) noexcept {
    const auto starts_with_ignore_case = [&](std::string_view prefix) {
        if (path.size() < prefix.size()) return false;
        for (std::size_t index = 0U; index < prefix.size(); ++index) {
            auto byte = static_cast<unsigned char>(path[index]);
            if (byte >= 'A' && byte <= 'Z') byte = static_cast<unsigned char>(byte + ('a' - 'A'));
            if (byte != static_cast<unsigned char>(prefix[index])) return false;
        }
        return true;
    };
    if (path.find("://") != std::string_view::npos) return true;
    return starts_with_ignore_case("file:") || starts_with_ignore_case("concat:") ||
           starts_with_ignore_case("pipe:") || starts_with_ignore_case("data:");
}

} // namespace

std::string_view to_string(MediaWorkerStreamType type) noexcept {
    switch (type) {
    case MediaWorkerStreamType::video: return "video";
    case MediaWorkerStreamType::audio: return "audio";
    case MediaWorkerStreamType::subtitle: return "subtitle";
    case MediaWorkerStreamType::data: return "data";
    case MediaWorkerStreamType::attachment: return "attachment";
    case MediaWorkerStreamType::other: return "other";
    }
    return "other";
}

OperationResult<MediaWorkerStreamType> media_stream_type_from_string(std::string_view value) {
    if (value == "video") return MediaWorkerStreamType::video;
    if (value == "audio") return MediaWorkerStreamType::audio;
    if (value == "subtitle") return MediaWorkerStreamType::subtitle;
    if (value == "data") return MediaWorkerStreamType::data;
    if (value == "attachment") return MediaWorkerStreamType::attachment;
    if (value == "other") return MediaWorkerStreamType::other;
    return invalid("Media worker stream type is unsupported.");
}

bool media_path_within_bounds(std::string_view path) noexcept {
    return !path.empty() && path.size() <= kMediaWorkerMaximumMediaPathBytes &&
           path.find('\0') == std::string_view::npos && !has_remote_or_pseudo_prefix(path);
}

OperationResult<MediaWorkerProbeRequest> decode_media_worker_probe_request(std::string_view payload_json) {
    if (payload_json.empty() || payload_json.size() > kMediaWorkerMaximumRequestBytes) {
        return invalid("Media probe request is empty or exceeds its bounded JSON size.");
    }
    auto parsed = parse_document(payload_json);
    if (const auto* error = std::get_if<OperationError>(&parsed)) return *error;
    const auto& object = std::get<Json>(parsed);
    if (object.size() != 4U || !object.contains("protocol_version") || !object.contains("operation") ||
        !object.contains("media_path") || !object.contains("maximum_probe_bytes") ||
        !object.at("operation").is_string() || !object.at("media_path").is_string()) {
        return invalid("Media probe request has an unsupported shape.");
    }
    std::uint64_t protocol_version{};
    std::uint64_t maximum_probe_bytes{};
    if (!unsigned_member(object, "protocol_version", protocol_version) ||
        protocol_version != kMediaWorkerProtocolVersion) {
        return invalid("Media probe request protocol version is unsupported.");
    }
    if (object.at("operation").get_ref<const std::string&>() != "probe") {
        return invalid("Media probe request operation is unsupported.");
    }
    const auto& media_path = object.at("media_path").get_ref<const std::string&>();
    if (!media_path_within_bounds(media_path)) {
        return invalid("Media input path is empty, over-long, or names a remote or pseudo protocol.");
    }
    if (!unsigned_member(object, "maximum_probe_bytes", maximum_probe_bytes) || maximum_probe_bytes == 0U ||
        maximum_probe_bytes > kMediaWorkerMaximumProbeBytes) {
        return invalid("Media probe read budget is outside its supported bounds.");
    }
    return MediaWorkerProbeRequest{media_path, static_cast<std::size_t>(maximum_probe_bytes)};
}

OperationResult<MediaWorkerProbe> decode_media_worker_probe(std::string_view payload_json) {
    if (payload_json.empty() || payload_json.size() > kMediaWorkerMaximumReportBytes) {
        return invalid("Media worker probe report is empty or exceeds its bounded JSON size.");
    }
    auto parsed = parse_document(payload_json);
    if (const auto* error = std::get_if<OperationError>(&parsed)) return *error;
    const auto& object = std::get<Json>(parsed);
    if (object.size() != 6U || !object.contains("protocol_version") || !object.contains("format_name") ||
        !object.contains("format_long_name") || !object.contains("duration_microseconds") ||
        !object.contains("stream_count") || !object.contains("streams") ||
        !object.at("format_name").is_string() || !object.at("format_long_name").is_string() ||
        !object.at("streams").is_array()) {
        return invalid("Media worker probe report has an unsupported shape.");
    }
    std::uint64_t protocol_version{};
    std::uint64_t stream_count{};
    if (!unsigned_member(object, "protocol_version", protocol_version) ||
        protocol_version != kMediaWorkerProtocolVersion) {
        return invalid("Media worker probe report protocol version is unsupported.");
    }
    if (!unsigned_member(object, "stream_count", stream_count) ||
        stream_count > kMediaWorkerMaximumStreams) {
        return invalid("Media worker probe report stream count is unsupported.");
    }
    const auto& format_name = object.at("format_name").get_ref<const std::string&>();
    const auto& format_long_name = object.at("format_long_name").get_ref<const std::string&>();
    if (format_name.empty() || !bounded_printable_ascii(format_name) ||
        !bounded_printable_ascii(format_long_name)) {
        return invalid("Media worker format names are empty, over-long, or not printable ASCII.");
    }

    MediaWorkerProbe probe;
    probe.format_name = format_name;
    probe.format_long_name = format_long_name;
    const auto& duration = object.at("duration_microseconds");
    if (duration.is_number_unsigned()) {
        probe.duration_microseconds = duration.get<std::uint64_t>();
    } else if (duration.is_number_integer()) {
        const auto signed_duration = duration.get<std::int64_t>();
        if (signed_duration < 0) return invalid("Media worker duration must not be negative.");
        probe.duration_microseconds = static_cast<std::uint64_t>(signed_duration);
    } else if (!duration.is_null()) {
        return invalid("Media worker duration must be null or an unsigned integer.");
    }

    const auto& streams_json = object.at("streams");
    if (static_cast<std::uint64_t>(streams_json.size()) != stream_count) {
        return invalid("Media worker stream count does not match the listed streams.");
    }
    probe.streams.reserve(streams_json.size());
    std::uint32_t expected_index = 0U;
    for (const auto& item : streams_json) {
        if (!item.is_object() || item.size() != 7U || !item.contains("index") || !item.contains("type") ||
            !item.contains("codec_name") || !item.contains("width") || !item.contains("height") ||
            !item.contains("sample_rate_hz") || !item.contains("channels") ||
            !item.at("type").is_string() || !item.at("codec_name").is_string()) {
            return invalid("Media worker returned a malformed stream entry.");
        }
        std::uint64_t index{};
        std::uint64_t width{};
        std::uint64_t height{};
        std::uint64_t sample_rate{};
        std::uint64_t channels{};
        if (!unsigned_member(item, "index", index) || index != expected_index ||
            index > kMediaWorkerMaximumStreams ||
            !unsigned_member(item, "width", width) || width > kMediaWorkerMaximumDimension ||
            !unsigned_member(item, "height", height) || height > kMediaWorkerMaximumDimension ||
            !unsigned_member(item, "sample_rate_hz", sample_rate) ||
            sample_rate > kMediaWorkerMaximumSampleRateHz ||
            !unsigned_member(item, "channels", channels) || channels > kMediaWorkerMaximumChannels) {
            return invalid("Media worker stream index or numeric field is outside its bounded range.");
        }
        const auto codec_name = item.at("codec_name").get_ref<const std::string&>();
        if (codec_name.empty() || !bounded_printable_ascii(codec_name)) {
            return invalid("Media worker codec name is empty, over-long, or not printable ASCII.");
        }
        auto type = media_stream_type_from_string(item.at("type").get_ref<const std::string&>());
        if (const auto* error = std::get_if<OperationError>(&type)) return *error;
        probe.streams.push_back(MediaWorkerStream{
            static_cast<std::uint32_t>(index), std::get<MediaWorkerStreamType>(type), codec_name,
            static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
            static_cast<std::uint32_t>(sample_rate), static_cast<std::uint32_t>(channels)});
        ++expected_index;
    }
    return probe;
}

} // namespace nudglet::workers
