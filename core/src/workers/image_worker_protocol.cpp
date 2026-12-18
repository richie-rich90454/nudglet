// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/image_worker_protocol.h"

#include "nudglet/workers/worker_protocol.h"

#include <nlohmann/json.hpp>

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

static_assert(kImageWorkerMaximumReportBytes <= kWorkerProtocolMaximumJsonBytes,
              "The image worker report budget must fit the framed JSON limit.");
static_assert(kImageWorkerMaximumRequestBytes <= kWorkerProtocolMaximumJsonBytes,
              "The image worker request budget must fit the framed JSON limit.");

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
        if (duplicate_member) return invalid("Image worker message contains a duplicate object member.");
        if (!value.is_object()) return invalid("Image worker message must be a JSON object.");
        return value;
    } catch (const Json::exception&) {
        return invalid("Image worker message is not valid UTF-8 JSON.");
    }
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

[[nodiscard]] std::size_t channel_count(ImageWorkerPixelFormat format) noexcept {
    return format == ImageWorkerPixelFormat::rgb24 ? 3U : 4U;
}

} // namespace

std::string_view to_string(ImageWorkerPixelFormat format) noexcept {
    switch (format) {
    case ImageWorkerPixelFormat::rgb24: return "rgb24";
    case ImageWorkerPixelFormat::rgba8: return "rgba8";
    }
    return "rgba8";
}

OperationResult<ImageWorkerPixelFormat> image_pixel_format_from_string(std::string_view value) {
    if (value == "rgb24") return ImageWorkerPixelFormat::rgb24;
    if (value == "rgba8") return ImageWorkerPixelFormat::rgba8;
    return invalid("Image worker pixel format is unsupported.");
}

bool image_path_within_bounds(std::string_view path) noexcept {
    return !path.empty() && path.size() <= kImageWorkerMaximumPathBytes &&
           path.find('\0') == std::string_view::npos && !has_remote_or_pseudo_prefix(path);
}

OperationResult<ImageWorkerRequest> decode_image_worker_request(std::string_view payload_json) {
    if (payload_json.empty() || payload_json.size() > kImageWorkerMaximumRequestBytes) {
        return invalid("Image worker request is empty or exceeds its bounded JSON size.");
    }
    auto parsed = parse_document(payload_json);
    if (const auto* error = std::get_if<OperationError>(&parsed)) return *error;
    const auto& object = std::get<Json>(parsed);
    std::uint64_t protocol_version{};
    if (!unsigned_member(object, "protocol_version", protocol_version) ||
        protocol_version != kImageWorkerProtocolVersion) {
        return invalid("Image worker request protocol version is unsupported.");
    }
    if (!object.contains("operation") || !object.at("operation").is_string()) {
        return invalid("Image worker request has an unsupported shape.");
    }
    const auto& operation = object.at("operation").get_ref<const std::string&>();

    if (operation == "decode_rgb24") {
        if (object.size() != 6U || !object.contains("image_path") || !object.contains("maximum_input_bytes") ||
            !object.contains("maximum_pixels") || !object.contains("maximum_dimension") ||
            !object.at("image_path").is_string()) {
            return invalid("Image decode request has an unsupported shape.");
        }
        const auto& image_path = object.at("image_path").get_ref<const std::string&>();
        if (!image_path_within_bounds(image_path)) {
            return invalid("Image input path is empty, over-long, or names a remote or pseudo protocol.");
        }
        std::uint64_t maximum_input_bytes{};
        std::uint64_t maximum_pixels{};
        std::uint64_t maximum_dimension{};
        if (!unsigned_member(object, "maximum_input_bytes", maximum_input_bytes) ||
            maximum_input_bytes == 0U || maximum_input_bytes > kImageWorkerMaximumInputBytes ||
            !unsigned_member(object, "maximum_pixels", maximum_pixels) || maximum_pixels == 0U ||
            maximum_pixels > kImageWorkerMaximumPixels ||
            !unsigned_member(object, "maximum_dimension", maximum_dimension) ||
            maximum_dimension == 0U || maximum_dimension > kImageWorkerMaximumDimension) {
            return invalid("Image decode limits are outside their supported bounds.");
        }
        return ImageWorkerDecodeRequest{image_path, static_cast<std::size_t>(maximum_input_bytes),
                                        static_cast<std::size_t>(maximum_pixels),
                                        static_cast<std::uint32_t>(maximum_dimension)};
    }

    if (operation == "encode_png") {
        if (object.size() != 9U || !object.contains("pixel_path") || !object.contains("output_path") ||
            !object.contains("pixel_format") || !object.contains("width") || !object.contains("height") ||
            !object.contains("row_stride") || !object.contains("maximum_output_bytes") ||
            !object.at("pixel_path").is_string() || !object.at("output_path").is_string() ||
            !object.at("pixel_format").is_string()) {
            return invalid("Image encode request has an unsupported shape.");
        }
        const auto& pixel_path = object.at("pixel_path").get_ref<const std::string&>();
        const auto& output_path = object.at("output_path").get_ref<const std::string&>();
        if (!image_path_within_bounds(pixel_path) || !image_path_within_bounds(output_path) ||
            pixel_path == output_path) {
            return invalid("Image encode paths are empty, over-long, equal, or name a remote or pseudo protocol.");
        }
        auto pixel_format = image_pixel_format_from_string(object.at("pixel_format").get_ref<const std::string&>());
        if (const auto* error = std::get_if<OperationError>(&pixel_format)) return *error;
        const auto format = std::get<ImageWorkerPixelFormat>(pixel_format);
        std::uint64_t width{};
        std::uint64_t height{};
        std::uint64_t row_stride{};
        std::uint64_t maximum_output_bytes{};
        if (!unsigned_member(object, "width", width) || width == 0U || width > kImageWorkerMaximumDimension ||
            !unsigned_member(object, "height", height) || height == 0U || height > kImageWorkerMaximumDimension ||
            width > kImageWorkerMaximumPixels / height) {
            return invalid("Image encode dimensions are outside their supported bounds.");
        }
        const auto minimum_row_bytes = width * channel_count(format);
        if (!unsigned_member(object, "row_stride", row_stride) || row_stride < minimum_row_bytes ||
            row_stride > kImageWorkerMaximumPixelBytes) {
            return invalid("Image encode row stride is outside its supported bounds.");
        }
        const auto required_bytes = (height - 1U) * row_stride + minimum_row_bytes;
        if (required_bytes > kImageWorkerMaximumPixelBytes) {
            return invalid("Image encode pixel buffer exceeds its supported bounds.");
        }
        if (!unsigned_member(object, "maximum_output_bytes", maximum_output_bytes) ||
            maximum_output_bytes == 0U || maximum_output_bytes > kImageWorkerMaximumOutputBytes) {
            return invalid("Image encode output budget is outside its supported bounds.");
        }
        return ImageWorkerEncodeRequest{pixel_path,
                                        output_path,
                                        format,
                                        static_cast<std::uint32_t>(width),
                                        static_cast<std::uint32_t>(height),
                                        static_cast<std::size_t>(row_stride),
                                        static_cast<std::size_t>(maximum_output_bytes)};
    }

    return invalid("Image worker operation is unsupported.");
}

OperationResult<ImageWorkerDecodedImage> decode_image_worker_decoded_image(std::string_view payload_json) {
    if (payload_json.empty() || payload_json.size() > kImageWorkerMaximumReportBytes) {
        return invalid("Image worker decode report is empty or exceeds its bounded JSON size.");
    }
    auto parsed = parse_document(payload_json);
    if (const auto* error = std::get_if<OperationError>(&parsed)) return *error;
    const auto& object = std::get<Json>(parsed);
    if (object.size() != 7U || !object.contains("protocol_version") || !object.contains("operation") ||
        !object.contains("width") || !object.contains("height") || !object.contains("row_stride") ||
        !object.contains("rgb24_bytes") || !object.contains("alpha_opaque") ||
        !object.at("operation").is_string() || !object.at("alpha_opaque").is_boolean()) {
        return invalid("Image worker decode report has an unsupported shape.");
    }
    if (object.at("operation").get_ref<const std::string&>() != "decode_rgb24") {
        return invalid("Image worker decode report operation is unsupported.");
    }
    std::uint64_t protocol_version{};
    std::uint64_t width{};
    std::uint64_t height{};
    std::uint64_t row_stride{};
    std::uint64_t rgb24_bytes{};
    if (!unsigned_member(object, "protocol_version", protocol_version) ||
        protocol_version != kImageWorkerProtocolVersion) {
        return invalid("Image worker decode report protocol version is unsupported.");
    }
    if (!unsigned_member(object, "width", width) || width == 0U || width > kImageWorkerMaximumDimension ||
        !unsigned_member(object, "height", height) || height == 0U || height > kImageWorkerMaximumDimension ||
        width > kImageWorkerMaximumPixels / height) {
        return invalid("Image worker decode report dimensions are outside their supported bounds.");
    }
    if (!unsigned_member(object, "row_stride", row_stride) || row_stride != width * 3U ||
        !unsigned_member(object, "rgb24_bytes", rgb24_bytes) || rgb24_bytes != row_stride * height ||
        rgb24_bytes > kImageWorkerMaximumPixelBytes) {
        return invalid("Image worker decode report buffer facts are inconsistent or outside bounds.");
    }
    return ImageWorkerDecodedImage{static_cast<std::uint32_t>(width),
                                   static_cast<std::uint32_t>(height),
                                   static_cast<std::size_t>(row_stride),
                                   static_cast<std::size_t>(rgb24_bytes),
                                   object.at("alpha_opaque").get<bool>()};
}

OperationResult<ImageWorkerEncodedImage> decode_image_worker_encoded_image(std::string_view payload_json) {
    if (payload_json.empty() || payload_json.size() > kImageWorkerMaximumReportBytes) {
        return invalid("Image worker encode report is empty or exceeds its bounded JSON size.");
    }
    auto parsed = parse_document(payload_json);
    if (const auto* error = std::get_if<OperationError>(&parsed)) return *error;
    const auto& object = std::get<Json>(parsed);
    if (object.size() != 5U || !object.contains("protocol_version") || !object.contains("operation") ||
        !object.contains("width") || !object.contains("height") || !object.contains("output_bytes") ||
        !object.at("operation").is_string()) {
        return invalid("Image worker encode report has an unsupported shape.");
    }
    if (object.at("operation").get_ref<const std::string&>() != "encode_png") {
        return invalid("Image worker encode report operation is unsupported.");
    }
    std::uint64_t protocol_version{};
    std::uint64_t width{};
    std::uint64_t height{};
    std::uint64_t output_bytes{};
    if (!unsigned_member(object, "protocol_version", protocol_version) ||
        protocol_version != kImageWorkerProtocolVersion) {
        return invalid("Image worker encode report protocol version is unsupported.");
    }
    if (!unsigned_member(object, "width", width) || width == 0U || width > kImageWorkerMaximumDimension ||
        !unsigned_member(object, "height", height) || height == 0U || height > kImageWorkerMaximumDimension ||
        width > kImageWorkerMaximumPixels / height) {
        return invalid("Image worker encode report dimensions are outside their supported bounds.");
    }
    if (!unsigned_member(object, "output_bytes", output_bytes) || output_bytes == 0U ||
        output_bytes > kImageWorkerMaximumOutputBytes) {
        return invalid("Image worker encode report output size is outside its supported bounds.");
    }
    return ImageWorkerEncodedImage{static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height),
                                   static_cast<std::size_t>(output_bytes)};
}

} // namespace nudglet::workers
