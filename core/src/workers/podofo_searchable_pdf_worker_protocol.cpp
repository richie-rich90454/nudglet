// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/podofo_searchable_pdf_worker_protocol.h"
#include "nudglet/workers/worker_protocol.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace nudglet::workers {
namespace {

using Json = nlohmann::json;

[[nodiscard]] OperationError invalid(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError unsupported(std::string message) {
    return {OperationErrorCode::unsupported, std::move(message)};
}

[[nodiscard]] bool utf8_valid(std::string_view text) noexcept {
    std::size_t index = 0U;
    while (index < text.size()) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7FU) {
            ++index;
            continue;
        }
        std::uint32_t code_point = 0U;
        std::size_t trailing = 0U;
        if (first >= 0xC2U && first <= 0xDFU) {
            code_point = first & 0x1FU;
            trailing = 1U;
        } else if (first >= 0xE0U && first <= 0xEFU) {
            code_point = first & 0x0FU;
            trailing = 2U;
        } else if (first >= 0xF0U && first <= 0xF4U) {
            code_point = first & 0x07U;
            trailing = 3U;
        } else {
            return false;
        }
        if (trailing > text.size() - index - 1U) return false;
        for (std::size_t offset = 1U; offset <= trailing; ++offset) {
            const auto next = static_cast<unsigned char>(text[index + offset]);
            if ((next & 0xC0U) != 0x80U) return false;
            code_point = (code_point << 6U) | (next & 0x3FU);
        }
        if ((trailing == 1U && code_point < 0x80U) ||
            (trailing == 2U && code_point < 0x800U) ||
            (trailing == 3U && code_point < 0x10000U) ||
            (code_point >= 0xD800U && code_point <= 0xDFFFU) || code_point > 0x10FFFFU) {
            return false;
        }
        index += trailing + 1U;
    }
    return true;
}

[[nodiscard]] bool has_control_codepoint(std::string_view text) noexcept {
    std::size_t index = 0U;
    while (index < text.size()) {
        const auto first = static_cast<unsigned char>(text[index]);
        std::uint32_t code_point = 0U;
        std::size_t trailing = 0U;
        if (first <= 0x7FU) {
            code_point = first;
        } else if (first <= 0xDFU) {
            code_point = first & 0x1FU;
            trailing = 1U;
        } else if (first <= 0xEFU) {
            code_point = first & 0x0FU;
            trailing = 2U;
        } else {
            code_point = first & 0x07U;
            trailing = 3U;
        }
        for (std::size_t offset = 1U; offset <= trailing; ++offset) {
            code_point = (code_point << 6U) |
                         (static_cast<unsigned char>(text[index + offset]) & 0x3FU);
        }
        if (code_point < 0x20U || (code_point >= 0x7FU && code_point <= 0x9FU)) return true;
        index += trailing + 1U;
    }
    return false;
}

[[nodiscard]] bool has_exact_keys(const Json& value, std::initializer_list<std::string_view> keys) {
    if (!value.is_object() || value.size() != keys.size()) return false;
    for (const auto key : keys) {
        if (!value.contains(std::string(key))) return false;
    }
    return true;
}

[[nodiscard]] bool get_unsigned(const Json& value, std::uint64_t& result) {
    if (value.is_number_unsigned()) {
        result = value.get<std::uint64_t>();
        return true;
    }
    if (!value.is_number_integer()) return false;
    const auto signed_value = value.get<std::int64_t>();
    if (signed_value < 0) return false;
    result = static_cast<std::uint64_t>(signed_value);
    return true;
}

[[nodiscard]] bool get_finite_number(const Json& value, double& result) {
    if (!value.is_number()) return false;
    result = value.get<double>();
    return std::isfinite(result);
}

[[nodiscard]] bool valid_path_string(const Json& value, std::string& result) {
    if (!value.is_string()) return false;
    result = value.get<std::string>();
    if (result.empty() || result.size() > kPodofoSearchablePdfWorkerMaximumPathBytes ||
        result.find('\0') != std::string::npos || !utf8_valid(result)) {
        return false;
    }
    try {
        std::u8string encoded;
        encoded.reserve(result.size());
        for (const auto character : result) encoded.push_back(static_cast<char8_t>(static_cast<unsigned char>(character)));
        return std::filesystem::path(encoded).is_absolute();
    } catch (const std::filesystem::filesystem_error&) {
        return false;
    }
}

[[nodiscard]] bool valid_language_tag(std::string_view tag) noexcept {
    if (tag.empty() || tag.size() > kPodofoSearchablePdfWorkerMaximumLanguageTagBytes || tag.front() == '-' ||
        tag.back() == '-') {
        return false;
    }
    bool component_has_letter = false;
    std::size_t component_length = 0U;
    bool first_component = true;
    for (const auto character : tag) {
        if (character == '-') {
            if (component_length == 0U || (first_component && !component_has_letter)) return false;
            first_component = false;
            component_has_letter = false;
            component_length = 0U;
            continue;
        }
        const auto byte = static_cast<unsigned char>(character);
        const bool letter = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z');
        const bool digit = byte >= '0' && byte <= '9';
        if (!letter && !digit) return false;
        component_has_letter = component_has_letter || letter;
        ++component_length;
        if (component_length > 8U) return false;
    }
    return component_length > 0U && (!first_component || component_has_letter);
}

[[nodiscard]] bool valid_block_id(std::string_view value) noexcept {
    if (value.empty() || value.size() > kPodofoSearchablePdfWorkerMaximumBlockIdBytes) return false;
    for (const auto character : value) {
        const auto byte = static_cast<unsigned char>(character);
        const bool letter = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z');
        const bool digit = byte >= '0' && byte <= '9';
        if (!letter && !digit && character != '_' && character != '-' && character != '.' && character != ':') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool valid_text(std::string_view value) noexcept {
    if (value.empty() || value.size() > kPodofoSearchablePdfWorkerMaximumTextBytesPerBlock ||
        !utf8_valid(value) || has_control_codepoint(value)) {
        return false;
    }
    return std::any_of(value.begin(), value.end(), [](unsigned char character) {
        return character > 0x20U || character >= 0x80U;
    });
}

[[nodiscard]] bool valid_box(const PodofoSearchablePdfOcrBlock& block, const PodofoSearchablePdfPage& page) {
    const auto max_coordinate = kPodofoSearchablePdfWorkerMaximumCoordinatePoints;
    if (!std::isfinite(block.x_points) || !std::isfinite(block.y_points) ||
        !std::isfinite(block.width_points) || !std::isfinite(block.height_points) || block.x_points < 0.0 ||
        block.y_points < 0.0 || block.width_points <= 0.0 || block.height_points <= 0.0 ||
        block.x_points > max_coordinate || block.y_points > max_coordinate || block.width_points > max_coordinate ||
        block.height_points > max_coordinate) {
        return false;
    }
    const auto right = block.x_points + block.width_points;
    const auto bottom = block.y_points + block.height_points;
    return std::isfinite(right) && std::isfinite(bottom) &&
           right <= page.display_width_points + kPodofoSearchablePdfWorkerGeometryTolerancePoints &&
           bottom <= page.display_height_points + kPodofoSearchablePdfWorkerGeometryTolerancePoints;
}

} // namespace

OperationResult<std::string>
encode_podofo_searchable_pdf_worker_request(const PodofoSearchablePdfWorkerRequest& request) {
    if (request.pages.empty() || request.pages.size() > kPodofoSearchablePdfWorkerMaximumPages ||
        request.maximum_output_bytes == 0U ||
        request.maximum_output_bytes > kPodofoSearchablePdfWorkerMaximumOutputBytes) {
        return invalid("The searchable-PDF worker request exceeds the page or output limits.");
    }
    try {
        Json pages = Json::array();
        pages.get_ref<Json::array_t&>().reserve(request.pages.size());
        std::size_t total_blocks = 0U;
        std::size_t total_text_bytes = 0U;
        for (const auto& page : request.pages) {
            if (page.blocks.size() > kPodofoSearchablePdfWorkerMaximumBlocksPerPage ||
                (page.state != PodofoSearchablePdfPageState::complete &&
                 page.state != PodofoSearchablePdfPageState::no_text)) {
                return invalid("A searchable-PDF page exceeds its block limit or has an invalid OCR state.");
            }
            total_blocks += page.blocks.size();
            if (total_blocks > kPodofoSearchablePdfWorkerMaximumBlocks) {
                return invalid("The searchable-PDF request exceeds the total text-block limit.");
            }
            Json blocks = Json::array();
            blocks.get_ref<Json::array_t&>().reserve(page.blocks.size());
            for (const auto& block : page.blocks) {
                if (block.text.size() > kPodofoSearchablePdfWorkerMaximumTextBytesPerBlock ||
                    block.text.size() > kPodofoSearchablePdfWorkerMaximumTotalTextBytes - total_text_bytes) {
                    return invalid("The searchable-PDF request exceeds the OCR text-byte limit.");
                }
                total_text_bytes += block.text.size();
                blocks.push_back(Json{{"block_id", block.block_id}, {"text", block.text},
                                      {"x_points", block.x_points}, {"y_points", block.y_points},
                                      {"width_points", block.width_points}, {"height_points", block.height_points},
                                      {"reading_order", block.reading_order}, {"confidence", block.confidence},
                                      {"language_tag", block.language_tag}});
            }
            pages.push_back(Json{{"page_index", page.page_index},
                                 {"display_width_points", page.display_width_points},
                                 {"display_height_points", page.display_height_points},
                                 {"rotation_degrees", page.rotation_degrees},
                                 {"state", page.state == PodofoSearchablePdfPageState::complete ? "complete" : "no_text"},
                                 {"blocks", std::move(blocks)}});
        }
        const Json payload{{"operation", "add_searchable_text"},
                           {"input_path", request.input_path_utf8},
                           {"output_path", request.output_path_utf8},
                           {"font_path", request.font_path_utf8},
                           {"maximum_output_bytes", request.maximum_output_bytes},
                           {"pages", std::move(pages)}};
        auto result = payload.dump(-1, ' ', false, Json::error_handler_t::strict);
        const auto validation = decode_podofo_searchable_pdf_worker_request(result);
        if (const auto* issue = std::get_if<OperationError>(&validation)) return *issue;
        return result;
    } catch (const Json::exception&) {
        return invalid("The searchable-PDF worker request could not be encoded as strict UTF-8 JSON.");
    }
}

OperationResult<PodofoSearchablePdfWorkerRequest>
decode_podofo_searchable_pdf_worker_request(std::string_view payload_json) {
    if (payload_json.empty() || payload_json.size() > kWorkerProtocolMaximumJsonBytes) {
        return invalid("The searchable-PDF worker request is empty or exceeds the frame limit.");
    }
    try {
        const auto json = Json::parse(payload_json.begin(), payload_json.end(), nullptr, true, false);
        if (!has_exact_keys(json, {"operation", "input_path", "output_path", "font_path", "maximum_output_bytes", "pages"}) ||
            !json.at("operation").is_string() || json.at("operation").get<std::string>() != "add_searchable_text") {
            return invalid("The searchable-PDF worker request has an unsupported operation or shape.");
        }

        PodofoSearchablePdfWorkerRequest request;
        if (!valid_path_string(json.at("input_path"), request.input_path_utf8) ||
            !valid_path_string(json.at("output_path"), request.output_path_utf8) ||
            !valid_path_string(json.at("font_path"), request.font_path_utf8)) {
            return invalid("The searchable-PDF worker paths must be nonempty bounded UTF-8 strings.");
        }
        std::uint64_t maximum_output_bytes = 0U;
        if (!get_unsigned(json.at("maximum_output_bytes"), maximum_output_bytes) || maximum_output_bytes == 0U ||
            maximum_output_bytes > kPodofoSearchablePdfWorkerMaximumOutputBytes ||
            maximum_output_bytes > std::numeric_limits<std::size_t>::max()) {
            return invalid("The searchable-PDF output limit is outside the supported range.");
        }
        request.maximum_output_bytes = static_cast<std::size_t>(maximum_output_bytes);

        const auto& page_values = json.at("pages");
        if (!page_values.is_array() || page_values.empty() ||
            page_values.size() > kPodofoSearchablePdfWorkerMaximumPages) {
            return invalid("The searchable-PDF request must include 1 to 1,000 ordered page results.");
        }
        request.pages.reserve(page_values.size());
        std::set<std::string> block_ids;
        std::size_t total_blocks = 0U;
        std::size_t total_text_bytes = 0U;
        for (std::size_t page_index = 0U; page_index < page_values.size(); ++page_index) {
            const auto& page_value = page_values.at(page_index);
            if (!has_exact_keys(page_value, {"page_index", "display_width_points", "display_height_points",
                                             "rotation_degrees", "state", "blocks"})) {
                return invalid("A searchable-PDF page result has an unsupported shape.");
            }
            std::uint64_t declared_index = 0U;
            std::uint64_t rotation = 0U;
            PodofoSearchablePdfPage page;
            if (!get_unsigned(page_value.at("page_index"), declared_index) || declared_index != page_index ||
                declared_index > std::numeric_limits<std::uint32_t>::max() ||
                !get_unsigned(page_value.at("rotation_degrees"), rotation) || rotation > 270U ||
                (rotation % 90U) != 0U ||
                !get_finite_number(page_value.at("display_width_points"), page.display_width_points) ||
                !get_finite_number(page_value.at("display_height_points"), page.display_height_points)) {
                return invalid("Searchable-PDF page indexes, rotations, or dimensions are invalid.");
            }
            if (rotation != 0U) {
                return unsupported("Rotated PDF pages are not supported by the PoDoFo writer; no text was written.");
            }
            if (page.display_width_points <= 0.0 || page.display_height_points <= 0.0 ||
                page.display_width_points > kPodofoSearchablePdfWorkerMaximumPageDimensionPoints ||
                page.display_height_points > kPodofoSearchablePdfWorkerMaximumPageDimensionPoints) {
                return unsupported("PDF page geometry exceeds the writer's supported point-coordinate bounds.");
            }
            page.page_index = static_cast<std::uint32_t>(declared_index);
            page.rotation_degrees = static_cast<std::uint16_t>(rotation);
            if (!page_value.at("state").is_string()) {
                return invalid("A searchable-PDF page result has an invalid OCR state.");
            }
            const auto state = page_value.at("state").get<std::string>();
            if (state == "complete") page.state = PodofoSearchablePdfPageState::complete;
            else if (state == "no_text") page.state = PodofoSearchablePdfPageState::no_text;
            else return unsupported("Only complete or explicit no-text OCR page results can be written.");

            const auto& block_values = page_value.at("blocks");
            if (!block_values.is_array() || block_values.size() > kPodofoSearchablePdfWorkerMaximumBlocksPerPage ||
                (page.state == PodofoSearchablePdfPageState::no_text && !block_values.empty()) ||
                (page.state == PodofoSearchablePdfPageState::complete && block_values.empty())) {
                return invalid("A searchable-PDF page has inconsistent OCR state or too many text blocks.");
            }
            total_blocks += block_values.size();
            if (total_blocks > kPodofoSearchablePdfWorkerMaximumBlocks) {
                return invalid("The searchable-PDF request exceeds the total text-block limit.");
            }
            std::set<std::uint32_t> reading_orders;
            page.blocks.reserve(block_values.size());
            for (const auto& block_value : block_values) {
                if (!has_exact_keys(block_value, {"block_id", "text", "x_points", "y_points", "width_points",
                                                  "height_points", "reading_order", "confidence", "language_tag"})) {
                    return invalid("A searchable-PDF OCR block has an unsupported shape.");
                }
                PodofoSearchablePdfOcrBlock block;
                if (!block_value.at("block_id").is_string() || !block_value.at("text").is_string() ||
                    !block_value.at("language_tag").is_string()) {
                    return invalid("A searchable-PDF OCR block has an invalid text or identifier type.");
                }
                block.block_id = block_value.at("block_id").get<std::string>();
                block.text = block_value.at("text").get<std::string>();
                block.language_tag = block_value.at("language_tag").get<std::string>();
                std::uint64_t reading_order = 0U;
                if (!valid_block_id(block.block_id) || !block_ids.insert(block.block_id).second ||
                    !valid_text(block.text) || !valid_language_tag(block.language_tag) ||
                    !get_unsigned(block_value.at("reading_order"), reading_order) ||
                    reading_order > std::numeric_limits<std::uint32_t>::max() ||
                    !get_finite_number(block_value.at("confidence"), block.confidence) ||
                    block.confidence < 0.0 || block.confidence > 1.0 ||
                    !get_finite_number(block_value.at("x_points"), block.x_points) ||
                    !get_finite_number(block_value.at("y_points"), block.y_points) ||
                    !get_finite_number(block_value.at("width_points"), block.width_points) ||
                    !get_finite_number(block_value.at("height_points"), block.height_points)) {
                    return invalid("A searchable-PDF OCR block has invalid text, language, order, confidence, or coordinates.");
                }
                block.reading_order = static_cast<std::uint32_t>(reading_order);
                if (!reading_orders.insert(block.reading_order).second) {
                    return invalid("OCR blocks on a page must have unique reading-order indexes.");
                }
                if (!valid_box(block, page)) {
                    return unsupported("An OCR text box is outside the supported page geometry or coordinate range.");
                }
                if (block.text.size() > kPodofoSearchablePdfWorkerMaximumTotalTextBytes - total_text_bytes) {
                    return invalid("The searchable-PDF request exceeds the total OCR text limit.");
                }
                total_text_bytes += block.text.size();
                page.blocks.push_back(std::move(block));
            }
            std::stable_sort(page.blocks.begin(), page.blocks.end(), [](const auto& lhs, const auto& rhs) {
                return lhs.reading_order < rhs.reading_order;
            });
            request.pages.push_back(std::move(page));
        }
        return request;
    } catch (const Json::exception&) {
        return invalid("The searchable-PDF worker request is not valid UTF-8 JSON.");
    }
}

} // namespace nudglet::workers
