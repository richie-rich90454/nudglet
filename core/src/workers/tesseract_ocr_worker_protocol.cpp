// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/tesseract_ocr_worker_protocol.h"

#include "nudglet/workers/worker_protocol.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::workers {
namespace {

using Json = nlohmann::json;

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] bool valid_language(std::string_view value) noexcept {
    if (value.empty() || value.size() > kTesseractOcrWorkerMaximumLanguageBytes) return false;
    for (const char character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
              (byte >= '0' && byte <= '9') || byte == '_' || byte == '-')) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool valid_utf8_text(std::string_view text) noexcept {
    for (std::size_t index = 0U; index < text.size();) {
        const auto lead = static_cast<unsigned char>(text[index]);
        std::uint32_t code_point{};
        std::size_t continuation_count{};
        if (lead <= 0x7FU) {
            code_point = lead;
        } else if ((lead & 0xE0U) == 0xC0U) {
            code_point = lead & 0x1FU;
            continuation_count = 1U;
        } else if ((lead & 0xF0U) == 0xE0U) {
            code_point = lead & 0x0FU;
            continuation_count = 2U;
        } else if ((lead & 0xF8U) == 0xF0U) {
            code_point = lead & 0x07U;
            continuation_count = 3U;
        } else {
            return false;
        }
        if (continuation_count > text.size() - index - 1U) return false;
        for (std::size_t offset = 1U; offset <= continuation_count; ++offset) {
            const auto continuation = static_cast<unsigned char>(text[index + offset]);
            if ((continuation & 0xC0U) != 0x80U) return false;
            code_point = (code_point << 6U) | (continuation & 0x3FU);
        }
        if ((continuation_count == 1U && code_point < 0x80U) ||
            (continuation_count == 2U && code_point < 0x800U) ||
            (continuation_count == 3U && code_point < 0x10000U) ||
            (code_point >= 0xD800U && code_point <= 0xDFFFU) || code_point > 0x10FFFFU ||
            code_point < 0x20U || (code_point >= 0x7FU && code_point <= 0x9FU)) {
            return false;
        }
        index += continuation_count + 1U;
    }
    return true;
}

[[nodiscard]] bool unsigned_member(const Json& object, std::string_view name,
                                   std::uint64_t& output) noexcept {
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

[[nodiscard]] OperationResult<Json> parse_payload(std::string_view payload) {
    if (payload.empty() || payload.size() > kWorkerProtocolMaximumJsonBytes) {
        return invalid("OCR worker payload is empty or exceeds the framed JSON size limit.");
    }
    try {
        auto value = Json::parse(payload.begin(), payload.end(), nullptr, true, false);
        if (!value.is_object()) return invalid("OCR worker payload must be a JSON object.");
        return value;
    } catch (const Json::exception&) {
        return invalid("OCR worker payload is not valid UTF-8 JSON.");
    }
}

} // namespace

OperationResult<TesseractOcrWorkerResult>
decode_tesseract_ocr_worker_result(std::string_view payload_json, std::uint32_t expected_width,
                                   std::uint32_t expected_height,
                                   const std::vector<std::string>& selected_languages) {
    if (expected_width == 0U || expected_height == 0U ||
        expected_width > kTesseractOcrWorkerMaximumDimension ||
        expected_height > kTesseractOcrWorkerMaximumDimension ||
        static_cast<std::uint64_t>(expected_width) * expected_height > kTesseractOcrWorkerMaximumPixels ||
        selected_languages.empty() || selected_languages.size() > kTesseractOcrWorkerMaximumLanguages) {
        return invalid("OCR worker response validation received invalid request bounds.");
    }
    std::set<std::string> allowed_languages;
    for (const auto& language : selected_languages) {
        if (!valid_language(language) || !allowed_languages.insert(language).second) {
            return invalid("OCR language tags must be unique, bounded local identifiers.");
        }
    }

    auto parsed = parse_payload(payload_json);
    if (const auto* error = std::get_if<OperationError>(&parsed)) return *error;
    const auto& object = std::get<Json>(parsed);
    if (object.size() != 5U || !object.contains("protocol_version") || !object.contains("width") ||
        !object.contains("height") || !object.contains("status") || !object.contains("blocks") ||
        !object.at("status").is_string() ||
        !object.at("blocks").is_array()) {
        return invalid("OCR worker result has an unsupported shape.");
    }
    std::uint64_t protocol_version{};
    std::uint64_t width{};
    std::uint64_t height{};
    if (!unsigned_member(object, "protocol_version", protocol_version) ||
        protocol_version != kTesseractOcrWorkerProtocolVersion ||
        !unsigned_member(object, "width", width) || !unsigned_member(object, "height", height) ||
        width != expected_width || height != expected_height) {
        return invalid("OCR worker result version or dimensions do not match the request.");
    }
    const auto& status = object.at("status").get_ref<const std::string&>();
    if (status != "complete" && status != "no_text") {
        return invalid("OCR worker result state is unsupported.");
    }
    const auto& blocks_json = object.at("blocks");
    if (blocks_json.size() > kTesseractOcrWorkerMaximumBlocks) {
        return invalid("OCR worker returned more text blocks than the supported limit.");
    }

    TesseractOcrWorkerResult result;
    result.width_pixels = expected_width;
    result.height_pixels = expected_height;
    result.no_text = status == "no_text";
    if ((result.no_text && !blocks_json.empty()) || (!result.no_text && blocks_json.empty())) {
        return invalid("OCR worker result state does not match its text blocks.");
    }

    std::size_t total_text_bytes{};
    result.blocks.reserve(blocks_json.size());
    for (std::size_t index = 0U; index < blocks_json.size(); ++index) {
        const auto& block = blocks_json[index];
        if (!block.is_object() || block.size() != 8U || !block.contains("text") ||
            !block.contains("left") || !block.contains("top") || !block.contains("right") ||
            !block.contains("bottom") || !block.contains("order") || !block.contains("confidence") ||
            !block.contains("language") || !block.at("text").is_string() ||
            !block.at("language").is_string() || !block.at("confidence").is_number()) {
            return invalid("OCR worker returned a malformed text block.");
        }
        TesseractOcrWorkerRawBlock parsed_block;
        parsed_block.text = block.at("text").get<std::string>();
        parsed_block.language_tag = block.at("language").get<std::string>();
        std::uint64_t left{};
        std::uint64_t top{};
        std::uint64_t right{};
        std::uint64_t bottom{};
        std::uint64_t order{};
        if (!unsigned_member(block, "left", left) || !unsigned_member(block, "top", top) ||
            !unsigned_member(block, "right", right) || !unsigned_member(block, "bottom", bottom) ||
            !unsigned_member(block, "order", order) || left >= right || top >= bottom ||
            right > expected_width || bottom > expected_height || order != index ||
            order > std::numeric_limits<std::uint32_t>::max() || !valid_language(parsed_block.language_tag) ||
            !allowed_languages.contains(parsed_block.language_tag)) {
            return invalid("OCR worker returned out-of-bounds coordinates, reading order, or language metadata.");
        }
        parsed_block.left_pixels = static_cast<std::uint32_t>(left);
        parsed_block.top_pixels = static_cast<std::uint32_t>(top);
        parsed_block.right_pixels = static_cast<std::uint32_t>(right);
        parsed_block.bottom_pixels = static_cast<std::uint32_t>(bottom);
        parsed_block.reading_order = static_cast<std::uint32_t>(order);
        parsed_block.confidence = block.at("confidence").get<double>();
        if (!std::isfinite(parsed_block.confidence) || parsed_block.confidence < 0.0 ||
            parsed_block.confidence > 1.0 || parsed_block.text.empty() ||
            parsed_block.text.size() > kTesseractOcrWorkerMaximumTextBytes ||
            parsed_block.text.size() > kTesseractOcrWorkerMaximumTextBytes - total_text_bytes ||
            !valid_utf8_text(parsed_block.text)) {
            return invalid("OCR worker text or confidence is invalid or exceeds the supported limit.");
        }
        total_text_bytes += parsed_block.text.size();
        result.blocks.push_back(std::move(parsed_block));
    }
    return result;
}

OperationResult<TesseractOcrWorkerAvailability>
decode_tesseract_ocr_worker_availability(std::string_view payload_json) {
    auto parsed = parse_payload(payload_json);
    if (const auto* error = std::get_if<OperationError>(&parsed)) return *error;
    const auto& object = std::get<Json>(parsed);
    if (object.size() != 4U || !object.contains("protocol_version") ||
        !object.contains("tessdata_directory_available") || !object.contains("tesseract_version") ||
        !object.contains("installed_languages") ||
        !object.at("tessdata_directory_available").is_boolean() ||
        !object.at("tesseract_version").is_string() || !object.at("installed_languages").is_array()) {
        return invalid("OCR worker availability response has an unsupported shape.");
    }
    std::uint64_t protocol_version{};
    if (!unsigned_member(object, "protocol_version", protocol_version) ||
        protocol_version != kTesseractOcrWorkerProtocolVersion) {
        return invalid("OCR worker availability protocol version is unsupported.");
    }
    TesseractOcrWorkerAvailability result;
    result.tessdata_directory_available = object.at("tessdata_directory_available").get<bool>();
    result.tesseract_version = object.at("tesseract_version").get<std::string>();
    if (result.tesseract_version.empty() || result.tesseract_version.size() > 128U ||
        object.at("installed_languages").size() > 256U ||
        (!result.tessdata_directory_available && !object.at("installed_languages").empty())) {
        return invalid("OCR worker availability metadata is outside supported bounds.");
    }
    std::set<std::string> languages;
    for (const auto& value : object.at("installed_languages")) {
        if (!value.is_string()) return invalid("OCR worker returned an invalid installed-language entry.");
        auto language = value.get<std::string>();
        if (!valid_language(language) || !languages.insert(language).second) {
            return invalid("OCR worker returned duplicate or invalid installed-language entries.");
        }
        result.installed_languages.push_back(std::move(language));
    }
    if (!std::is_sorted(result.installed_languages.begin(), result.installed_languages.end())) {
        return invalid("OCR worker installed-language entries are not in canonical order.");
    }
    return result;
}

} // namespace nudglet::workers
