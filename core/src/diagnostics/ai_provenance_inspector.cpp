// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/ai_provenance_inspector.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kCancellationStride = 64U << 10U;
constexpr std::size_t kMaximumXmlDepth = 256U;
constexpr std::string_view kJpegXmpPrefix{"http://ns.adobe.com/xap/1.0/\0", 29U};
constexpr std::string_view kJpegExtendedXmpPrefix{"http://ns.adobe.com/xmp/extension/", 34U};
constexpr std::size_t kJpegExtendedXmpHeaderBytes = kJpegExtendedXmpPrefix.size() + 32U + 8U;

struct XmpSourceLocation {
    std::size_t packet_offset{};
    std::size_t byte_count{};
    std::size_t source_offset{};
};

struct JpegExtendedXmpFragment {
    std::uint32_t total_length{};
    std::uint32_t packet_offset{};
    std::string_view bytes;
    std::size_t header_source_offset{};
    std::size_t data_source_offset{};
};

struct JpegExtendedXmpSet {
    std::uint32_t total_length{};
    bool inconsistent_length{};
    std::vector<JpegExtendedXmpFragment> fragments;
};

struct ScanState {
    std::span<const std::byte> input;
    const AiProvenanceInspectorOptions& options;
    std::stop_token cancellation;
    AiProvenanceInspectorReport report;
    std::size_t blocks_examined{};
    bool generation_seen{};
    bool editing_seen{};
    bool tools_seen{};
    bool provenance_reference_seen{};
    bool unsupported_generation{};
    bool unsupported_editing{};
    bool unsupported_tools{};
    bool stopped_on_finding_limit{};
    bool c2pa_scan_supported{true};
    const std::vector<XmpSourceLocation>* xmp_source_locations{};
};

[[nodiscard]] std::uint8_t u8(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    return std::to_integer<std::uint8_t>(bytes[offset]);
}

[[nodiscard]] bool fits(std::size_t total, std::size_t offset, std::size_t count) noexcept {
    return offset <= total && count <= total - offset;
}

[[nodiscard]] std::uint16_t be16(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(u8(bytes, offset)) << 8U) |
                                      static_cast<std::uint16_t>(u8(bytes, offset + 1U)));
}

[[nodiscard]] std::uint32_t be32(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    return (static_cast<std::uint32_t>(u8(bytes, offset)) << 24U) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 1U)) << 16U) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 2U)) << 8U) |
           static_cast<std::uint32_t>(u8(bytes, offset + 3U));
}

[[nodiscard]] std::string md5_hex(std::string_view input, std::stop_token cancellation) {
    constexpr std::array<std::uint32_t, 64U> shifts{
        7U, 12U, 17U, 22U, 7U, 12U, 17U, 22U, 7U, 12U, 17U, 22U, 7U, 12U, 17U, 22U,
        5U, 9U, 14U, 20U, 5U, 9U, 14U, 20U, 5U, 9U, 14U, 20U, 5U, 9U, 14U, 20U,
        4U, 11U, 16U, 23U, 4U, 11U, 16U, 23U, 4U, 11U, 16U, 23U, 4U, 11U, 16U, 23U,
        6U, 10U, 15U, 21U, 6U, 10U, 15U, 21U, 6U, 10U, 15U, 21U, 6U, 10U, 15U, 21U};
    constexpr std::array<std::uint32_t, 64U> constants{
        0xd76aa478U, 0xe8c7b756U, 0x242070dbU, 0xc1bdceeeU, 0xf57c0fafU, 0x4787c62aU,
        0xa8304613U, 0xfd469501U, 0x698098d8U, 0x8b44f7afU, 0xffff5bb1U, 0x895cd7beU,
        0x6b901122U, 0xfd987193U, 0xa679438eU, 0x49b40821U, 0xf61e2562U, 0xc040b340U,
        0x265e5a51U, 0xe9b6c7aaU, 0xd62f105dU, 0x02441453U, 0xd8a1e681U, 0xe7d3fbc8U,
        0x21e1cde6U, 0xc33707d6U, 0xf4d50d87U, 0x455a14edU, 0xa9e3e905U, 0xfcefa3f8U,
        0x676f02d9U, 0x8d2a4c8aU, 0xfffa3942U, 0x8771f681U, 0x6d9d6122U, 0xfde5380cU,
        0xa4beea44U, 0x4bdecfa9U, 0xf6bb4b60U, 0xbebfbc70U, 0x289b7ec6U, 0xeaa127faU,
        0xd4ef3085U, 0x04881d05U, 0xd9d4d039U, 0xe6db99e5U, 0x1fa27cf8U, 0xc4ac5665U,
        0xf4292244U, 0x432aff97U, 0xab9423a7U, 0xfc93a039U, 0x655b59c3U, 0x8f0ccc92U,
        0xffeff47dU, 0x85845dd1U, 0x6fa87e4fU, 0xfe2ce6e0U, 0xa3014314U, 0x4e0811a1U,
        0xf7537e82U, 0xbd3af235U, 0x2ad7d2bbU, 0xeb86d391U};

    const auto padded_size = ((input.size() + 8U) / 64U + 1U) * 64U;
    std::vector<std::uint8_t> message(padded_size, 0U);
    for (std::size_t index = 0U; index < input.size(); ++index) {
        message[index] = static_cast<std::uint8_t>(static_cast<unsigned char>(input[index]));
    }
    message[input.size()] = 0x80U;
    const auto bit_length = static_cast<std::uint64_t>(input.size()) * 8U;
    for (std::size_t index = 0U; index < 8U; ++index) {
        message[padded_size - 8U + index] = static_cast<std::uint8_t>(bit_length >> (index * 8U));
    }

    std::uint32_t a0 = 0x67452301U;
    std::uint32_t b0 = 0xefcdab89U;
    std::uint32_t c0 = 0x98badcfeU;
    std::uint32_t d0 = 0x10325476U;
    for (std::size_t block = 0U; block < message.size(); block += 64U) {
        if ((block % kCancellationStride) == 0U && cancellation.stop_requested()) return {};
        std::array<std::uint32_t, 16U> words{};
        for (std::size_t word = 0U; word < words.size(); ++word) {
            const auto base = block + word * 4U;
            words[word] = static_cast<std::uint32_t>(message[base]) |
                          (static_cast<std::uint32_t>(message[base + 1U]) << 8U) |
                          (static_cast<std::uint32_t>(message[base + 2U]) << 16U) |
                          (static_cast<std::uint32_t>(message[base + 3U]) << 24U);
        }
        auto a = a0;
        auto b = b0;
        auto c = c0;
        auto d = d0;
        for (std::size_t index = 0U; index < 64U; ++index) {
            std::uint32_t function{};
            std::size_t word_index{};
            if (index < 16U) {
                function = (b & c) | (~b & d);
                word_index = index;
            } else if (index < 32U) {
                function = (d & b) | (~d & c);
                word_index = (5U * index + 1U) % 16U;
            } else if (index < 48U) {
                function = b ^ c ^ d;
                word_index = (3U * index + 5U) % 16U;
            } else {
                function = c ^ (b | ~d);
                word_index = (7U * index) % 16U;
            }
            const auto next = d;
            d = c;
            c = b;
            b += std::rotl(a + function + constants[index] + words[word_index],
                           static_cast<int>(shifts[index]));
            a = next;
        }
        a0 += a;
        b0 += b;
        c0 += c;
        d0 += d;
    }
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(32U);
    for (const auto word : {a0, b0, c0, d0}) {
        for (std::size_t byte = 0U; byte < 4U; ++byte) {
            const auto value = static_cast<std::uint8_t>(word >> (byte * 8U));
            result.push_back(hex[value >> 4U]);
            result.push_back(hex[value & 0x0FU]);
        }
    }
    return result;
}

[[nodiscard]] std::uint32_t le32(std::span<const std::byte> bytes, std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(u8(bytes, offset)) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 1U)) << 8U) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 2U)) << 16U) |
           (static_cast<std::uint32_t>(u8(bytes, offset + 3U)) << 24U);
}

[[nodiscard]] std::uint64_t tiff_integer(std::span<const std::byte> bytes, std::size_t offset,
                                         std::size_t count, bool little_endian) noexcept {
    std::uint64_t result{};
    if (little_endian) {
        for (std::size_t index = 0U; index < count; ++index) {
            result |= static_cast<std::uint64_t>(u8(bytes, offset + index)) << (index * 8U);
        }
    } else {
        for (std::size_t index = 0U; index < count; ++index) {
            result = (result << 8U) | u8(bytes, offset + index);
        }
    }
    return result;
}

[[nodiscard]] bool equals(std::span<const std::byte> bytes, std::size_t offset,
                          std::string_view expected) noexcept {
    if (!fits(bytes.size(), offset, expected.size())) return false;
    for (std::size_t index = 0U; index < expected.size(); ++index) {
        if (u8(bytes, offset + index) != static_cast<std::uint8_t>(expected[index])) return false;
    }
    return true;
}

[[nodiscard]] bool xml_name_char(unsigned char value) noexcept;

[[nodiscard]] bool looks_like_svg(std::span<const std::byte> input) noexcept {
    if (input.empty()) return false;
    const auto length = std::min<std::size_t>(input.size(), 4'096U);
    const std::string_view document(reinterpret_cast<const char*>(input.data()), length);
    std::size_t cursor{};
    if (document.size() >= 3U && static_cast<unsigned char>(document[0]) == 0xEFU &&
        static_cast<unsigned char>(document[1]) == 0xBBU && static_cast<unsigned char>(document[2]) == 0xBFU) {
        cursor = 3U;
    }
    const auto skip_space = [&]() {
        while (cursor < document.size() && (document[cursor] == ' ' || document[cursor] == '\t' ||
                                             document[cursor] == '\r' || document[cursor] == '\n')) ++cursor;
    };
    for (unsigned int prologue = 0U; prologue < 16U; ++prologue) {
        skip_space();
        if (document.substr(cursor, 4U) == "<svg") {
            return cursor + 4U >= document.size() ||
                   !xml_name_char(static_cast<unsigned char>(document[cursor + 4U]));
        }
        std::string_view terminator;
        if (document.substr(cursor, 5U) == "<?xml") terminator = "?>";
        else if (document.substr(cursor, 4U) == "<!--") terminator = "-->";
        else if (document.substr(cursor, 9U) == "<!DOCTYPE") terminator = ">";
        else return false;
        const auto end = document.find(terminator, cursor);
        if (end == std::string_view::npos) return false;
        cursor = end + terminator.size();
    }
    return false;
}

[[nodiscard]] bool ascii_equal_fold(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) return false;
    for (std::size_t index = 0U; index < left.size(); ++index) {
        auto a = static_cast<unsigned char>(left[index]);
        auto b = static_cast<unsigned char>(right[index]);
        if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a + ('a' - 'A'));
        if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b + ('a' - 'A'));
        if (a != b) return false;
    }
    return true;
}

[[nodiscard]] bool contains_fold(std::span<const std::byte> bytes, std::size_t offset,
                                 std::size_t length, std::string_view needle) noexcept {
    if (!fits(bytes.size(), offset, length) || needle.empty() || needle.size() > length) return false;
    for (std::size_t start = 0U; start <= length - needle.size(); ++start) {
        bool matches = true;
        for (std::size_t index = 0U; index < needle.size(); ++index) {
            auto actual = u8(bytes, offset + start + index);
            auto expected = static_cast<unsigned char>(needle[index]);
            if (actual >= 'A' && actual <= 'Z') actual = static_cast<std::uint8_t>(actual + ('a' - 'A'));
            if (expected >= 'A' && expected <= 'Z') expected = static_cast<unsigned char>(expected + ('a' - 'A'));
            if (actual != expected) {
                matches = false;
                break;
            }
        }
        if (matches) return true;
    }
    return false;
}

[[nodiscard]] bool cancelled(const ScanState& state) noexcept {
    return state.cancellation.stop_requested();
}

void add_limitation(AiProvenanceInspectorReport& report, std::string text) {
    if (std::find(report.limitations.begin(), report.limitations.end(), text) == report.limitations.end()) {
        report.limitations.push_back(std::move(text));
    }
}

[[nodiscard]] bool xml_name_char(unsigned char value) noexcept {
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
           (value >= '0' && value <= '9') || value == ':' || value == '_' || value == '-' || value == '.';
}

[[nodiscard]] std::string_view local_name(std::string_view name) noexcept {
    const auto colon = name.rfind(':');
    return colon == std::string_view::npos ? name : name.substr(colon + 1U);
}

[[nodiscard]] std::string sanitize(std::string_view input, std::size_t maximum) {
    std::string output;
    output.reserve(std::min(input.size(), maximum));
    std::size_t index{};
    while (index < input.size() && output.size() < maximum) {
        const auto value = static_cast<unsigned char>(input[index]);
        if (value == '&') {
            const auto semicolon = input.find(';', index + 1U);
            if (semicolon != std::string_view::npos && semicolon - index <= 12U) {
                const auto entity = input.substr(index, semicolon - index + 1U);
                char decoded{};
                if (entity == "&amp;") decoded = '&';
                else if (entity == "&lt;") decoded = '<';
                else if (entity == "&gt;") decoded = '>';
                else if (entity == "&quot;") decoded = '"';
                else if (entity == "&apos;") decoded = '\'';
                if (decoded != '\0') {
                    output.push_back(decoded);
                    index = semicolon + 1U;
                    continue;
                }
                output.push_back('?');
                index = semicolon + 1U;
                continue;
            }
        }
        if (value < 0x20U || value == 0x7FU) {
            if (value == '\n' || value == '\r' || value == '\t') output.push_back(' ');
            else output.push_back('?');
            ++index;
            continue;
        }
        if (value < 0x80U) {
            output.push_back(static_cast<char>(value));
            ++index;
            continue;
        }
        std::size_t width{};
        if (value >= 0xC2U && value <= 0xDFU) width = 2U;
        else if (value >= 0xE0U && value <= 0xEFU) width = 3U;
        else if (value >= 0xF0U && value <= 0xF4U) width = 4U;
        bool valid = width != 0U && width <= input.size() - index;
        if (valid) {
            for (std::size_t byte = 1U; byte < width; ++byte) {
                const auto continuation = static_cast<unsigned char>(input[index + byte]);
                if (continuation < 0x80U || continuation > 0xBFU) valid = false;
            }
            if (width == 3U) {
                const auto second = static_cast<unsigned char>(input[index + 1U]);
                if ((value == 0xE0U && second < 0xA0U) || (value == 0xEDU && second >= 0xA0U)) valid = false;
            } else if (width == 4U) {
                const auto second = static_cast<unsigned char>(input[index + 1U]);
                if ((value == 0xF0U && second < 0x90U) || (value == 0xF4U && second >= 0x90U)) valid = false;
            }
        }
        if (!valid) {
            output.push_back('?');
            ++index;
            continue;
        }
        if (width > maximum - output.size()) break;
        output.append(input.substr(index, width));
        index += width;
    }
    while (!output.empty() && (output.back() == ' ' || output.back() == '\t')) output.pop_back();
    std::size_t begin{};
    while (begin < output.size() && (output[begin] == ' ' || output[begin] == '\t')) ++begin;
    if (begin != 0U) output.erase(0U, begin);
    return output;
}

[[nodiscard]] AiProvenanceFindingKind classify_property(std::string_view name) noexcept {
    const auto local = local_name(name);
    if (ascii_equal_fold(local, "DigitalSourceType") || ascii_equal_fold(local, "digitalSourceType")) {
        return AiProvenanceFindingKind::digital_source_type;
    }
    if (ascii_equal_fold(local, "CreatorTool") || ascii_equal_fold(local, "ProcessingSoftware") ||
        ascii_equal_fold(local, "Software") || ascii_equal_fold(local, "Application") ||
        ascii_equal_fold(local, "AppName") || ascii_equal_fold(local, "Generator") ||
        ascii_equal_fold(local, "claim_generator") || ascii_equal_fold(local, "claimGenerator")) {
        return AiProvenanceFindingKind::generation_tool;
    }
    if (ascii_equal_fold(local, "History") || ascii_equal_fold(local, "action") ||
        ascii_equal_fold(local, "softwareAgent") || ascii_equal_fold(local, "changed") ||
        ascii_equal_fold(local, "when")) {
        return AiProvenanceFindingKind::editing_history;
    }
    if (ascii_equal_fold(local, "Tool") || ascii_equal_fold(local, "AgentName") ||
        ascii_equal_fold(local, "GeneratorIdentifier") || ascii_equal_fold(local, "AppVersion") ||
        ascii_equal_fold(local, "SoftwareVersion")) {
        return AiProvenanceFindingKind::embedded_tool_identifier;
    }
    if (ascii_equal_fold(local, "provenance") || ascii_equal_fold(local, "manifest") ||
        ascii_equal_fold(local, "credential")) {
        return AiProvenanceFindingKind::provenance_reference;
    }
    return AiProvenanceFindingKind::unsupported_metadata;
}

void note_finding_limit(ScanState& state) {
    if (state.stopped_on_finding_limit) return;
    state.stopped_on_finding_limit = true;
    state.report.metadata_scan_complete = false;
    add_limitation(state.report, "The configured finding limit was reached; later metadata properties were not reported.");
}

void set_finding_location(AiProvenanceFinding& finding, const ScanState& state,
                          std::size_t offset, std::size_t count) {
    if (state.xmp_source_locations == nullptr) {
        finding.byte_offset = static_cast<std::uint64_t>(offset);
        finding.byte_count = static_cast<std::uint64_t>(count);
        finding.byte_spans.push_back({finding.byte_offset, finding.byte_count});
        return;
    }

    const auto& locations = *state.xmp_source_locations;
    if (count == 0U) {
        const auto first = std::lower_bound(locations.begin(), locations.end(), offset,
            [](const XmpSourceLocation& location, std::size_t position) {
                return location.packet_offset + location.byte_count <= position;
            });
        if (first != locations.end() && offset >= first->packet_offset &&
            offset < first->packet_offset + first->byte_count) {
            finding.byte_spans.push_back({static_cast<std::uint64_t>(first->source_offset +
                                                 (offset - first->packet_offset)), 0U});
        }
        if (finding.byte_spans.empty() && !locations.empty()) {
            const auto& last = locations.back();
            if (offset == last.packet_offset + last.byte_count) {
                finding.byte_spans.push_back({static_cast<std::uint64_t>(last.source_offset + last.byte_count), 0U});
            }
        }
    } else if (count <= std::numeric_limits<std::size_t>::max() - offset) {
        const auto requested_end = offset + count;
        const auto first = std::lower_bound(locations.begin(), locations.end(), offset,
            [](const XmpSourceLocation& location, std::size_t position) {
                return location.packet_offset + location.byte_count <= position;
            });
        for (auto current = first; current != locations.end() && current->packet_offset < requested_end; ++current) {
            const auto& location = *current;
            const auto location_end = location.packet_offset + location.byte_count;
            const auto begin = std::max(offset, location.packet_offset);
            const auto end = std::min(requested_end, location_end);
            if (begin >= end) continue;
            const auto source_begin = location.source_offset + (begin - location.packet_offset);
            const auto source_count = end - begin;
            if (!finding.byte_spans.empty() &&
                finding.byte_spans.back().byte_offset + finding.byte_spans.back().byte_count == source_begin) {
                finding.byte_spans.back().byte_count += static_cast<std::uint64_t>(source_count);
            } else {
                finding.byte_spans.push_back({static_cast<std::uint64_t>(source_begin),
                                              static_cast<std::uint64_t>(source_count)});
            }
        }
    }
    if (finding.byte_spans.size() == 1U) {
        finding.byte_offset = finding.byte_spans.front().byte_offset;
        finding.byte_count = finding.byte_spans.front().byte_count;
    } else {
        // A stitched property has no truthful contiguous physical range. Consumers must use spans.
        finding.byte_offset = 0U;
        finding.byte_count = 0U;
    }
}

void add_finding(ScanState& state, AiProvenanceFindingKind kind, AiProvenanceStatus status,
                 std::string_view source, std::string_view property, std::string_view value,
                 std::size_t offset, std::size_t count) {
    if (state.report.findings.size() >= state.options.maximum_findings) {
        note_finding_limit(state);
        return;
    }
    AiProvenanceFinding finding;
    finding.kind = kind;
    finding.status = status;
    finding.source.assign(source);
    finding.property = sanitize(property, 96U);
    finding.value = sanitize(value, state.options.maximum_value_bytes);
    if (!finding.value.empty() && kind != AiProvenanceFindingKind::c2pa_manifest &&
        kind != AiProvenanceFindingKind::authenticity_signature &&
        kind != AiProvenanceFindingKind::unsupported_metadata) {
        state.report.metadata_values_exposed = true;
    }
    set_finding_location(finding, state, offset, count);
    state.report.findings.push_back(std::move(finding));
    switch (kind) {
    case AiProvenanceFindingKind::digital_source_type:
        state.generation_seen = true;
        break;
    case AiProvenanceFindingKind::generation_tool:
        // A generator or software name is also an embedded tool identifier.
        state.generation_seen = true;
        state.tools_seen = true;
        break;
    case AiProvenanceFindingKind::editing_history:
        state.editing_seen = true;
        break;
    case AiProvenanceFindingKind::embedded_tool_identifier:
        state.tools_seen = true;
        break;
    case AiProvenanceFindingKind::provenance_reference:
        state.provenance_reference_seen = true;
        break;
    default:
        break;
    }
}

void add_unsupported(ScanState& state, std::string_view source, std::string_view property,
                     std::size_t offset, std::size_t count, bool generation = false,
                     bool editing = false, bool tools = false) {
    add_finding(state, AiProvenanceFindingKind::unsupported_metadata, AiProvenanceStatus::unsupported,
                source, property, {}, offset, count);
    state.unsupported_generation = state.unsupported_generation || generation;
    state.unsupported_editing = state.unsupported_editing || editing;
    state.unsupported_tools = state.unsupported_tools || tools;
}

void record_property(ScanState& state, std::string_view source, std::string_view name,
                     std::string_view value, std::size_t offset, std::size_t count) {
    const auto kind = classify_property(name);
    if (kind == AiProvenanceFindingKind::unsupported_metadata) return;
    add_finding(state, kind, AiProvenanceStatus::unverified, source, name, value, offset, count);
}

[[nodiscard]] bool parse_xmp(ScanState& state, std::string_view xml, std::size_t absolute_offset,
                             std::string_view source) {
    if (xml.size() > state.options.maximum_input_bytes) {
        add_unsupported(state, source, "XMP packet", absolute_offset, xml.size());
        state.report.metadata_scan_complete = false;
        return false;
    }
    bool saw_tag{};
    std::size_t cursor{};
    std::vector<std::string_view> open_elements;
    while (cursor < xml.size()) {
        if ((cursor % kCancellationStride) == 0U && cancelled(state)) return false;
        const auto open = xml.find('<', cursor);
        if (open == std::string_view::npos) break;
        if (xml.substr(open, 4U) == "<!--") {
            const auto close = xml.find("-->", open + 4U);
            if (close == std::string_view::npos) {
                add_unsupported(state, source, "malformed XMP comment", absolute_offset + open, xml.size() - open);
                state.report.metadata_scan_complete = false;
                return false;
            }
            cursor = close + 3U;
            continue;
        }
        if (xml.substr(open, 9U) == "<![CDATA[") {
            const auto close = xml.find("]]>", open + 9U);
            if (close == std::string_view::npos) {
                add_unsupported(state, source, "malformed XMP CDATA", absolute_offset + open, xml.size() - open);
                state.report.metadata_scan_complete = false;
                return false;
            }
            cursor = close + 3U;
            continue;
        }
        if (xml.substr(open, 2U) == "<?" || xml.substr(open, 2U) == "<!") {
            if (xml.substr(open, 9U) == "<!DOCTYPE") {
                add_unsupported(state, source, "XML document type declaration", absolute_offset + open,
                                xml.size() - open);
                state.report.metadata_scan_complete = false;
                return false;
            }
            const auto close = xml.find('>', open + 2U);
            if (close == std::string_view::npos) {
                add_unsupported(state, source, "malformed XMP declaration", absolute_offset + open, xml.size() - open);
                state.report.metadata_scan_complete = false;
                return false;
            }
            cursor = close + 1U;
            continue;
        }
        std::size_t name_begin = open + 1U;
        if (name_begin < xml.size() && xml[name_begin] == '/') {
            const auto closing_name_begin = name_begin + 1U;
            auto closing_name_end = closing_name_begin;
            while (closing_name_end < xml.size() &&
                   xml_name_char(static_cast<unsigned char>(xml[closing_name_end]))) {
                ++closing_name_end;
            }
            auto close = closing_name_end;
            while (close < xml.size() && (xml[close] == ' ' || xml[close] == '\t' ||
                                          xml[close] == '\r' || xml[close] == '\n')) {
                ++close;
            }
            if (closing_name_end == closing_name_begin || close >= xml.size() || xml[close] != '>' ||
                open_elements.empty() ||
                open_elements.back() != xml.substr(closing_name_begin, closing_name_end - closing_name_begin)) {
                add_unsupported(state, source, "malformed XMP closing tag", absolute_offset + open, xml.size() - open);
                state.report.metadata_scan_complete = false;
                return false;
            }
            open_elements.pop_back();
            cursor = close + 1U;
            continue;
        }
        std::size_t name_end = name_begin;
        while (name_end < xml.size() && xml_name_char(static_cast<unsigned char>(xml[name_end]))) ++name_end;
        const auto first_name_character = name_begin < xml.size()
                                             ? static_cast<unsigned char>(xml[name_begin])
                                             : 0U;
        if (name_end == name_begin ||
            !((first_name_character >= 'a' && first_name_character <= 'z') ||
              (first_name_character >= 'A' && first_name_character <= 'Z') ||
              first_name_character == '_' || first_name_character == ':')) {
            add_unsupported(state, source, "malformed XMP element name", absolute_offset + open,
                            xml.size() - open);
            state.report.metadata_scan_complete = false;
            return false;
        }
        const auto element_name = xml.substr(name_begin, name_end - name_begin);
        std::size_t close{};
        char quote{};
        for (close = name_end; close < xml.size(); ++close) {
            const auto value = xml[close];
            if (quote != '\0') {
                if (value == quote) quote = '\0';
            } else if (value == '"' || value == '\'') {
                quote = value;
            } else if (value == '>') {
                break;
            }
        }
        if (close >= xml.size() || quote != '\0') {
            add_unsupported(state, source, "malformed XMP tag", absolute_offset + open, xml.size() - open);
            state.report.metadata_scan_complete = false;
            return false;
        }
        saw_tag = true;
        auto last_tag_character = close;
        while (last_tag_character > name_end && (xml[last_tag_character - 1U] == ' ' ||
                                                 xml[last_tag_character - 1U] == '\t' ||
                                                 xml[last_tag_character - 1U] == '\r' ||
                                                 xml[last_tag_character - 1U] == '\n')) --last_tag_character;
        const bool self_closing = last_tag_character > name_end && xml[last_tag_character - 1U] == '/';
        const auto attributes_end = self_closing ? last_tag_character - 1U : close;
        std::size_t attribute = name_end;
        while (attribute < attributes_end) {
            const auto attribute_whitespace_begin = attribute;
            while (attribute < attributes_end && (xml[attribute] == ' ' || xml[attribute] == '\t' ||
                                                  xml[attribute] == '\r' || xml[attribute] == '\n')) {
                ++attribute;
            }
            if (attribute == attributes_end) break;
            if (attribute == attribute_whitespace_begin && attribute != name_end) {
                add_unsupported(state, source, "malformed XMP attribute spacing", absolute_offset + attribute,
                                attributes_end - attribute);
                state.report.metadata_scan_complete = false;
                return false;
            }
            const auto attribute_begin = attribute;
            while (attribute < attributes_end && xml_name_char(static_cast<unsigned char>(xml[attribute]))) {
                ++attribute;
            }
            const auto first_attribute_character = static_cast<unsigned char>(xml[attribute_begin]);
            if (attribute == attribute_begin ||
                !((first_attribute_character >= 'a' && first_attribute_character <= 'z') ||
                  (first_attribute_character >= 'A' && first_attribute_character <= 'Z') ||
                  first_attribute_character == '_' || first_attribute_character == ':')) {
                add_unsupported(state, source, "malformed XMP attribute name", absolute_offset + attribute_begin,
                                attributes_end - attribute_begin);
                state.report.metadata_scan_complete = false;
                return false;
            }
            const auto attribute_name = xml.substr(attribute_begin, attribute - attribute_begin);
            while (attribute < attributes_end && (xml[attribute] == ' ' || xml[attribute] == '\t' ||
                                                  xml[attribute] == '\r' || xml[attribute] == '\n')) ++attribute;
            if (attribute >= attributes_end || xml[attribute] != '=') {
                add_unsupported(state, source, "malformed XMP attribute assignment", absolute_offset + attribute_begin,
                                attributes_end - attribute_begin);
                state.report.metadata_scan_complete = false;
                return false;
            }
            ++attribute;
            while (attribute < attributes_end && (xml[attribute] == ' ' || xml[attribute] == '\t' ||
                                                  xml[attribute] == '\r' || xml[attribute] == '\n')) ++attribute;
            if (attribute >= attributes_end || (xml[attribute] != '"' && xml[attribute] != '\'')) {
                add_unsupported(state, source, "malformed XMP attribute value", absolute_offset + attribute_begin,
                                attributes_end - attribute_begin);
                state.report.metadata_scan_complete = false;
                return false;
            }
            const auto delimiter = xml[attribute++];
            const auto value_begin = attribute;
            while (attribute < attributes_end && xml[attribute] != delimiter) ++attribute;
            if (attribute >= attributes_end) {
                add_unsupported(state, source, "unterminated XMP attribute value", absolute_offset + value_begin,
                                attributes_end - value_begin);
                state.report.metadata_scan_complete = false;
                return false;
            }
            if (classify_property(attribute_name) != AiProvenanceFindingKind::unsupported_metadata) {
                record_property(state, source, attribute_name, xml.substr(value_begin, attribute - value_begin),
                                absolute_offset + value_begin, attribute - value_begin);
            } else if (ascii_equal_fold(local_name(attribute_name), "resource") &&
                       classify_property(element_name) != AiProvenanceFindingKind::unsupported_metadata) {
                record_property(state, source, element_name, xml.substr(value_begin, attribute - value_begin),
                                absolute_offset + value_begin, attribute - value_begin);
            }
            ++attribute;
        }
        const auto text_begin = close + 1U;
        const auto text_end = xml.find('<', text_begin);
        const auto element_kind = classify_property(element_name);
        if (!self_closing) {
            if (open_elements.size() >= kMaximumXmlDepth) {
                add_unsupported(state, source, "XML nesting depth limit", absolute_offset + open, close + 1U - open);
                state.report.metadata_scan_complete = false;
                return false;
            }
            open_elements.push_back(element_name);
        }
        if (text_end != std::string_view::npos && element_kind != AiProvenanceFindingKind::unsupported_metadata &&
            !self_closing && xml.substr(text_end, 2U) != "</") {
            std::size_t closing = text_end;
            bool found_close{};
            while (closing < xml.size()) {
                if ((closing % kCancellationStride) == 0U && cancelled(state)) return false;
                const auto comment = xml.find("<!--", closing);
                const auto cdata = xml.find("<![CDATA[", closing);
                const auto candidate = xml.find("</", closing);
                if (candidate == std::string_view::npos) break;
                if (comment != std::string_view::npos && comment < candidate &&
                    (cdata == std::string_view::npos || comment < cdata)) {
                    const auto comment_end = xml.find("-->", comment + 4U);
                    if (comment_end == std::string_view::npos) break;
                    closing = comment_end + 3U;
                    continue;
                }
                if (cdata != std::string_view::npos && cdata < candidate) {
                    const auto cdata_end = xml.find("]]>", cdata + 9U);
                    if (cdata_end == std::string_view::npos) break;
                    closing = cdata_end + 3U;
                    continue;
                }
                std::size_t candidate_end = candidate + 2U;
                while (candidate_end < xml.size() && xml_name_char(static_cast<unsigned char>(xml[candidate_end]))) {
                    ++candidate_end;
                }
                if (xml.substr(candidate + 2U, candidate_end - candidate - 2U) == element_name) {
                    closing = candidate;
                    found_close = true;
                    break;
                }
                closing = candidate + 2U;
            }
            if (!found_close) {
                add_unsupported(state, source, "unterminated XMP property", absolute_offset + open,
                                xml.size() - open);
                state.report.metadata_scan_complete = false;
                return false;
            }
            std::string nested_value;
            nested_value.reserve(std::min(closing - text_begin, state.options.maximum_value_bytes));
            bool in_tag{};
            for (std::size_t nested = text_begin;
                 nested < closing && nested_value.size() < state.options.maximum_value_bytes;) {
                if ((nested % kCancellationStride) == 0U && cancelled(state)) return false;
                if (xml.substr(nested, 9U) == "<![CDATA[") {
                    const auto cdata_end = xml.find("]]>", nested + 9U);
                    if (cdata_end == std::string_view::npos || cdata_end > closing) {
                        add_unsupported(state, source, "malformed XMP CDATA", absolute_offset + nested,
                                        closing - nested);
                        state.report.metadata_scan_complete = false;
                        return false;
                    }
                    const auto content_begin = nested + 9U;
                    const auto content_size = std::min(cdata_end - content_begin,
                                                       state.options.maximum_value_bytes - nested_value.size());
                    nested_value.append(xml.substr(content_begin, content_size));
                    nested = cdata_end + 3U;
                    continue;
                }
                if (xml.substr(nested, 4U) == "<!--") {
                    const auto comment_end = xml.find("-->", nested + 4U);
                    if (comment_end == std::string_view::npos || comment_end > closing) {
                        add_unsupported(state, source, "malformed XMP comment", absolute_offset + nested,
                                        closing - nested);
                        state.report.metadata_scan_complete = false;
                        return false;
                    }
                    nested = comment_end + 3U;
                    continue;
                }
                if (xml[nested] == '<') {
                    in_tag = true;
                    if (!nested_value.empty() && nested_value.back() != ' ') nested_value.push_back(' ');
                } else if (xml[nested] == '>') {
                    in_tag = false;
                } else if (!in_tag) {
                    nested_value.push_back(xml[nested]);
                }
                ++nested;
            }
            record_property(state, source, element_name, nested_value,
                            absolute_offset + text_begin, closing - text_begin);
        } else if (text_end != std::string_view::npos && element_kind != AiProvenanceFindingKind::unsupported_metadata) {
            record_property(state, source, element_name, xml.substr(text_begin, text_end - text_begin),
                            absolute_offset + text_begin, text_end - text_begin);
        } else if (text_end == std::string_view::npos && element_kind != AiProvenanceFindingKind::unsupported_metadata) {
            record_property(state, source, element_name, {}, absolute_offset + text_begin, 0U);
        }
        cursor = close + 1U;
    }
    if (!saw_tag) {
        add_unsupported(state, source, "unrecognized XMP packet", absolute_offset, xml.size());
        state.report.metadata_scan_complete = false;
        return false;
    }
    if (!open_elements.empty()) {
        add_unsupported(state, source, "unterminated XML element", absolute_offset, xml.size());
        state.report.metadata_scan_complete = false;
        return false;
    }
    return true;
}

void scan_xmp_block(ScanState& state, std::size_t offset, std::size_t count, std::string_view source) {
    if (!fits(state.input.size(), offset, count)) {
        add_unsupported(state, source, "empty or out-of-bounds XMP packet", offset, count, true, true, true);
        state.provenance_reference_seen = true;
        state.report.metadata_scan_complete = false;
        return;
    }
    // An empty packet contains no metadata to miss, so it is not an incomplete scan.
    if (count == 0U) return;
    const auto* data = reinterpret_cast<const char*>(state.input.data() + offset);
    std::string_view packet(data, count);
    while (!packet.empty() && packet.back() == '\0') packet.remove_suffix(1U);
    (void)parse_xmp(state, packet, offset, source);
}

void scan_text_property(ScanState& state, std::string_view source, std::string_view property,
                        std::string_view value, std::size_t offset) {
    const auto kind = classify_property(property);
    if (kind != AiProvenanceFindingKind::unsupported_metadata) {
        record_property(state, source, property, value, offset, value.size());
    }
}

[[nodiscard]] OperationResult<AiProvenanceInspectorReport> scan_tiff(ScanState& state) {
    state.report.container = AiProvenanceContainer::tiff;
    state.report.c2pa_credential_status = AiProvenanceStatus::unsupported;
    state.report.signature_status = AiProvenanceStatus::unsupported;
    state.report.generation_metadata_status = AiProvenanceStatus::missing;
    state.report.editing_information_status = AiProvenanceStatus::missing;
    state.report.embedded_tool_identifier_status = AiProvenanceStatus::missing;
    state.c2pa_scan_supported = false;
    add_limitation(state.report, "TIFF scanning reads the Software and XMP tags; other TIFF metadata tags are not interpreted.");
    add_limitation(state.report, "TIFF C2PA credentials and authenticity signatures are unsupported by this build.");

    if (state.input.size() < 8U) {
        return OperationError{OperationErrorCode::invalid_input, "TIFF header is truncated."};
    }
    const bool little_endian = equals(state.input, 0U, "II");
    const bool classic = tiff_integer(state.input, 2U, 2U, little_endian) == 42U;
    const bool big = tiff_integer(state.input, 2U, 2U, little_endian) == 43U;
    if (!classic && !big) {
        return OperationError{OperationErrorCode::invalid_input, "TIFF header has an unsupported byte order or magic value."};
    }
    const std::size_t count_width = big ? 8U : 2U;
    const std::size_t entry_width = big ? 20U : 12U;
    const std::size_t offset_width = big ? 8U : 4U;
    if (big && (!fits(state.input.size(), 4U, 12U) || tiff_integer(state.input, 4U, 2U, little_endian) != 8U ||
                tiff_integer(state.input, 6U, 2U, little_endian) != 0U)) {
        return OperationError{OperationErrorCode::invalid_input, "BigTIFF header offset size or reserved field is invalid."};
    }
    std::uint64_t ifd = big ? tiff_integer(state.input, 8U, 8U, little_endian)
                            : tiff_integer(state.input, 4U, 4U, little_endian);
    std::vector<std::uint64_t> visited;
    std::size_t entry_count{};
    bool stopped_by_limit{};
    for (std::size_t directory = 0U; ifd != 0U; ++directory) {
        if (cancelled(state)) return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
        if (directory >= 64U) {
            state.report.metadata_scan_complete = false;
            add_limitation(state.report, "The TIFF directory limit was reached; later directories were not scanned.");
            stopped_by_limit = true;
            break;
        }
        if (ifd > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
            return OperationError{OperationErrorCode::invalid_input, "TIFF directory offset is outside the supported range."};
        }
        const auto directory_offset = static_cast<std::size_t>(ifd);
        if (std::find(visited.begin(), visited.end(), ifd) != visited.end()) {
            return OperationError{OperationErrorCode::invalid_input, "TIFF directory chain contains a cycle."};
        }
        visited.push_back(ifd);
        if (!fits(state.input.size(), directory_offset, count_width)) {
            return OperationError{OperationErrorCode::invalid_input, "TIFF directory entry count is truncated."};
        }
        const auto count64 = tiff_integer(state.input, directory_offset, count_width, little_endian);
        if (count64 > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
            return OperationError{OperationErrorCode::invalid_input, "TIFF directory entry count exceeds the supported range."};
        }
        const auto count = static_cast<std::size_t>(count64);
        const auto entries_offset = directory_offset + count_width;
        if (count > (std::numeric_limits<std::size_t>::max() - offset_width) / entry_width) {
            return OperationError{OperationErrorCode::invalid_input, "TIFF directory size overflows the supported range."};
        }
        const auto table_size = count * entry_width + offset_width;
        if (!fits(state.input.size(), entries_offset, table_size)) {
            return OperationError{OperationErrorCode::invalid_input, "TIFF directory entries exceed the input bounds."};
        }
        for (std::size_t index = 0U; index < count; ++index) {
            if ((entry_count % 256U) == 0U && cancelled(state)) {
                return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
            }
            if (entry_count >= state.options.maximum_blocks) {
                state.report.metadata_scan_complete = false;
                add_limitation(state.report, "The configured TIFF entry limit was reached; later metadata was not scanned.");
                stopped_by_limit = true;
                break;
            }
            ++entry_count;
            const auto entry_offset = entries_offset + index * entry_width;
            const auto tag = tiff_integer(state.input, entry_offset, 2U, little_endian);
            const auto type = tiff_integer(state.input, entry_offset + 2U, 2U, little_endian);
            const auto value_count = tiff_integer(state.input, entry_offset + 4U, big ? 8U : 4U, little_endian);
            if (tag != 305U && tag != 700U) continue;
            std::size_t item_size{};
            switch (type) {
            case 1U: case 2U: case 6U: case 7U: item_size = 1U; break;
            case 3U: case 8U: item_size = 2U; break;
            case 4U: case 9U: case 11U: item_size = 4U; break;
            case 5U: case 10U: case 12U: item_size = 8U; break;
            default:
                add_unsupported(state, tag == 700U ? "TIFF tag 700" : "TIFF tag 305",
                                "metadata tag with unsupported TIFF type", entry_offset, entry_width,
                                tag == 305U, tag == 700U, tag == 305U || tag == 700U);
                continue;
            }
            if (value_count > std::numeric_limits<std::size_t>::max() / item_size) {
                return OperationError{OperationErrorCode::invalid_input, "TIFF metadata value size overflows."};
            }
            const auto value_size = static_cast<std::size_t>(value_count) * item_size;
            const auto value_field_offset = entry_offset + (big ? 12U : 8U);
            std::size_t value_offset{};
            if (value_size <= offset_width) {
                value_offset = value_field_offset;
            } else {
                const auto external_offset = tiff_integer(state.input, value_field_offset, offset_width, little_endian);
                if (external_offset > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
                    return OperationError{OperationErrorCode::invalid_input, "TIFF metadata offset is outside the supported range."};
                }
                value_offset = static_cast<std::size_t>(external_offset);
            }
            if (!fits(state.input.size(), value_offset, value_size)) {
                return OperationError{OperationErrorCode::invalid_input, "TIFF metadata value exceeds the input bounds."};
            }
            if (tag == 305U) {
                if (type != 2U) {
                    add_unsupported(state, "TIFF tag 305", "Software tag with unsupported TIFF type",
                                    value_offset, value_size, true, false, true);
                    continue;
                }
                std::size_t value_length = value_size;
                while (value_length > 0U && u8(state.input, value_offset + value_length - 1U) == 0U) {
                    if ((value_length % kCancellationStride) == 0U && cancelled(state)) {
                        return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
                    }
                    --value_length;
                }
                scan_text_property(state, "TIFF tag 305", "Software",
                                   std::string_view(reinterpret_cast<const char*>(state.input.data() + value_offset),
                                                    value_length), value_offset);
            } else if (tag == 700U) {
                if (type != 1U && type != 2U && type != 7U) {
                    add_unsupported(state, "TIFF tag 700", "XMP tag with unsupported TIFF type",
                                    value_offset, value_size, true, true, true);
                    continue;
                }
                scan_xmp_block(state, value_offset, value_size, "TIFF XMP tag 700");
            }
        }
        if (stopped_by_limit) break;
        const auto next_offset_position = entries_offset + count * entry_width;
        if (!fits(state.input.size(), next_offset_position, offset_width)) {
            return OperationError{OperationErrorCode::invalid_input, "TIFF next-directory offset is truncated."};
        }
        ifd = tiff_integer(state.input, next_offset_position, offset_width, little_endian);
    }
    if (stopped_by_limit) state.report.metadata_scan_complete = false;
    return state.report;
}

[[nodiscard]] OperationResult<AiProvenanceInspectorReport> scan_svg(ScanState& state) {
    state.report.container = AiProvenanceContainer::svg;
    state.report.c2pa_credential_status = AiProvenanceStatus::unsupported;
    state.report.signature_status = AiProvenanceStatus::unsupported;
    state.report.generation_metadata_status = AiProvenanceStatus::missing;
    state.report.editing_information_status = AiProvenanceStatus::missing;
    state.report.embedded_tool_identifier_status = AiProvenanceStatus::missing;
    state.c2pa_scan_supported = false;
    add_limitation(state.report, "SVG C2PA credentials and authenticity signatures are unsupported by this build.");
    const auto* data = reinterpret_cast<const char*>(state.input.data());
    const std::string_view document(data, state.input.size());
    const auto root = document.find("<svg");
    if (root == std::string_view::npos || root > 4'096U ||
        (root + 4U < document.size() && xml_name_char(static_cast<unsigned char>(document[root + 4U])))) {
        return OperationError{OperationErrorCode::invalid_input, "SVG root element was not found within the bounded prologue."};
    }
    state.report.metadata_scan_complete = parse_xmp(state, document, 0U, "SVG XML");
    return state.report;
}

[[nodiscard]] bool crc32_matches(ScanState& state, std::size_t type_offset,
                                 std::size_t data_length, std::size_t crc_offset) noexcept {
    std::uint32_t crc = 0xFFFF'FFFFU;
    const auto update = [&crc](std::uint8_t value) {
        crc ^= value;
        for (unsigned int bit = 0U; bit < 8U; ++bit) {
            crc = (crc & 1U) != 0U ? (crc >> 1U) ^ 0xEDB8'8320U : crc >> 1U;
        }
    };
    for (std::size_t index = 0U; index < 4U + data_length; ++index) {
        if ((index % kCancellationStride) == 0U && cancelled(state)) return false;
        update(u8(state.input, type_offset + index));
    }
    return !cancelled(state) && (crc ^ 0xFFFF'FFFFU) == be32(state.input, crc_offset);
}

void append_c2pa_block(ScanState& state, AiProvenanceContainer container, std::string_view source,
                       std::size_t offset, std::size_t count) {
    if (count == 0U) {
        state.provenance_reference_seen = true;
        add_unsupported(state, source, "empty C2PA-like manifest block", offset, count);
        return;
    }
    if (state.report.c2pa_manifest_blocks.size() >= state.options.maximum_blocks) {
        state.report.metadata_scan_complete = false;
        add_limitation(state.report, "The configured metadata-block limit was reached; later provenance blocks were not scanned.");
        return;
    }
    state.report.c2pa_manifest_blocks.push_back(
        {container, static_cast<std::uint64_t>(offset), static_cast<std::uint64_t>(count), source});
    add_finding(state, AiProvenanceFindingKind::c2pa_manifest, AiProvenanceStatus::unverified,
                source, "C2PA manifest block", "present; see report verification status",
                offset, count);
}

[[nodiscard]] bool is_hex_digit(std::uint8_t value) noexcept {
    return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f') ||
           (value >= 'A' && value <= 'F');
}

[[nodiscard]] char ascii_lower(std::uint8_t value) noexcept {
    return value >= 'A' && value <= 'Z' ? static_cast<char>(value + ('a' - 'A'))
                                        : static_cast<char>(value);
}

void reject_extended_xmp(ScanState& state, std::string_view property, std::size_t offset,
                         std::size_t count, std::string_view limitation) {
    add_unsupported(state, "JPEG extended XMP", property, offset, count, true, true, true);
    state.report.metadata_scan_complete = false;
    add_limitation(state.report, std::string(limitation));
}

[[nodiscard]] OperationResult<bool> inspect_extended_xmp_sets(
    ScanState& state, const std::map<std::string, JpegExtendedXmpSet>& sets) {
    for (const auto& [guid, set] : sets) {
        (void)guid;
        if (cancelled(state)) {
            return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
        }
        if (set.fragments.empty()) continue;
        const auto& first = set.fragments.front();
        if (set.inconsistent_length) {
            reject_extended_xmp(state, "inconsistent extended XMP fragment lengths",
                                first.header_source_offset, kJpegExtendedXmpHeaderBytes,
                                "An Extended XMP fragment set declared inconsistent packet lengths and was not parsed.");
            continue;
        }
        auto fragments = set.fragments;
        std::sort(fragments.begin(), fragments.end(), [](const auto& left, const auto& right) {
            if (left.packet_offset != right.packet_offset) return left.packet_offset < right.packet_offset;
            return left.data_source_offset < right.data_source_offset;
        });
        std::size_t covered_until{};
        bool overlap{};
        bool gap{};
        for (const auto& fragment : fragments) {
            if (cancelled(state)) {
                return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
            }
            const auto offset = static_cast<std::size_t>(fragment.packet_offset);
            const auto end = offset + fragment.bytes.size();
            if (offset < covered_until) overlap = true;
            if (offset > covered_until) gap = true;
            if (end > covered_until) covered_until = end;
        }
        if (overlap) {
            reject_extended_xmp(state, "overlapping extended XMP fragments",
                                first.header_source_offset, kJpegExtendedXmpHeaderBytes,
                                "An Extended XMP fragment set contained overlapping ranges and was not parsed.");
            continue;
        }
        if (gap || covered_until != set.total_length) {
            reject_extended_xmp(state, "incomplete extended XMP fragment set",
                                first.header_source_offset, kJpegExtendedXmpHeaderBytes,
                                "An Extended XMP fragment set was interrupted or had missing byte ranges and was not parsed.");
            continue;
        }

        std::string packet;
        std::vector<XmpSourceLocation> locations;
        try {
            packet.resize(set.total_length);
            locations.reserve(fragments.size());
        } catch (...) {
            reject_extended_xmp(state, "extended XMP packet could not be allocated within limits",
                                first.header_source_offset, kJpegExtendedXmpHeaderBytes,
                                "A complete Extended XMP packet could not be allocated within the configured input bound.");
            continue;
        }
        for (const auto& fragment : fragments) {
            if (cancelled(state)) {
                return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
            }
            const auto packet_offset = static_cast<std::size_t>(fragment.packet_offset);
            for (std::size_t copied = 0U; copied < fragment.bytes.size();) {
                if (cancelled(state)) {
                    return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
                }
                const auto amount = std::min(kCancellationStride, fragment.bytes.size() - copied);
                std::copy_n(fragment.bytes.begin() + static_cast<std::ptrdiff_t>(copied), amount,
                            packet.begin() + static_cast<std::ptrdiff_t>(packet_offset + copied));
                copied += amount;
            }
            locations.push_back({packet_offset, fragment.bytes.size(), fragment.data_source_offset});
        }
        std::string digest;
        try {
            digest = md5_hex(packet, state.cancellation);
        } catch (...) {
            reject_extended_xmp(state, "extended XMP integrity check could not be allocated within limits",
                                first.header_source_offset, kJpegExtendedXmpHeaderBytes,
                                "The Extended XMP integrity check could not be allocated within the configured input bound.");
            continue;
        }
        if (cancelled(state)) {
            return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
        }
        if (digest != guid) {
            reject_extended_xmp(state, "extended XMP GUID integrity check failed",
                                first.header_source_offset, kJpegExtendedXmpHeaderBytes,
                                "An Extended XMP packet did not match its Adobe GUID MD5 integrity identifier and was not parsed.");
            continue;
        }
        add_limitation(state.report,
                       "Extended XMP GUIDs are checked with MD5 for packet integrity; this does not authenticate the metadata.");
        state.xmp_source_locations = &locations;
        const auto parsed = parse_xmp(state, packet, 0U, "JPEG extended XMP");
        state.xmp_source_locations = nullptr;
        if (cancelled(state)) {
            return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
        }
        if (!parsed) state.report.metadata_scan_complete = false;
    }
    return true;
}

[[nodiscard]] OperationResult<AiProvenanceInspectorReport> scan_jpeg(ScanState& state) {
    state.report.container = AiProvenanceContainer::jpeg;
    state.report.c2pa_credential_status = AiProvenanceStatus::missing;
    state.report.signature_status = AiProvenanceStatus::missing;
    state.report.generation_metadata_status = AiProvenanceStatus::missing;
    state.report.editing_information_status = AiProvenanceStatus::missing;
    state.report.embedded_tool_identifier_status = AiProvenanceStatus::missing;
    std::size_t cursor = 2U;
    std::size_t marker_count{};
    bool saw_scan{};
    bool saw_eoi{};
    bool stopped_by_limit{};
    bool saw_jumbf_c2pa{};
    std::vector<C2paManifestBlock> app11_segments;
    std::map<std::string, JpegExtendedXmpSet> extended_xmp_sets;
    while (cursor < state.input.size()) {
        if ((cursor % kCancellationStride) == 0U && cancelled(state)) {
            return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
        }
        if (saw_scan) {
            while (cursor < state.input.size()) {
                if ((cursor % kCancellationStride) == 0U && cancelled(state)) {
                    return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
                }
                if (u8(state.input, cursor) != 0xFFU) {
                    ++cursor;
                    continue;
                }
                if (!fits(state.input.size(), cursor, 2U)) break;
                const auto next = u8(state.input, cursor + 1U);
                if (next == 0x00U || (next >= 0xD0U && next <= 0xD7U)) {
                    cursor += 2U;
                    continue;
                }
                if (next == 0xFFU) {
                    ++cursor;
                    continue;
                }
                break;
            }
            saw_scan = false;
        }
        if (!fits(state.input.size(), cursor, 2U) || u8(state.input, cursor) != 0xFFU) {
            return OperationError{OperationErrorCode::invalid_input, "JPEG marker framing is malformed or truncated."};
        }
        while (cursor < state.input.size() && u8(state.input, cursor) == 0xFFU) ++cursor;
        if (cursor >= state.input.size()) break;
        const auto marker = u8(state.input, cursor++);
        if (marker == 0xD9U) {
            saw_eoi = true;
            break;
        }
        if (marker == 0xD8U || marker == 0x01U || (marker >= 0xD0U && marker <= 0xD7U)) continue;
        if (!fits(state.input.size(), cursor, 2U)) {
            return OperationError{OperationErrorCode::invalid_input, "JPEG marker length is truncated."};
        }
        const auto segment_length = static_cast<std::size_t>(be16(state.input, cursor));
        if (segment_length < 2U || !fits(state.input.size(), cursor, segment_length)) {
            return OperationError{OperationErrorCode::invalid_input, "JPEG marker length exceeds the input bounds."};
        }
        const auto payload_offset = cursor + 2U;
        const auto payload_length = segment_length - 2U;
        cursor += segment_length;
        if (++marker_count > state.options.maximum_blocks) {
            state.report.metadata_scan_complete = false;
            add_limitation(state.report, "The configured JPEG marker limit was reached; later metadata was not scanned.");
            stopped_by_limit = true;
            break;
        }
        if (marker == 0xE1U && payload_length >= kJpegXmpPrefix.size() &&
            equals(state.input, payload_offset, kJpegXmpPrefix)) {
            scan_xmp_block(state, payload_offset + kJpegXmpPrefix.size(),
                           payload_length - kJpegXmpPrefix.size(), "JPEG XMP");
        } else if (marker == 0xE1U && payload_length >= kJpegExtendedXmpPrefix.size() &&
                   equals(state.input, payload_offset, kJpegExtendedXmpPrefix)) {
            if (payload_length < kJpegExtendedXmpHeaderBytes) {
                reject_extended_xmp(state, "malformed extended XMP fragment header", payload_offset,
                                    payload_length,
                                    "A malformed Extended XMP fragment header was detected; its metadata was not parsed.");
            } else {
                std::string guid;
                guid.reserve(32U);
                bool valid_guid = true;
                for (std::size_t index = 0U; index < 32U; ++index) {
                    const auto value = u8(state.input, payload_offset + kJpegExtendedXmpPrefix.size() + index);
                    if (!is_hex_digit(value)) valid_guid = false;
                    guid.push_back(ascii_lower(value));
                }
                const auto length_offset = payload_offset + kJpegExtendedXmpPrefix.size() + 32U;
                const auto total_length = be32(state.input, length_offset);
                const auto packet_offset = be32(state.input, length_offset + 4U);
                const auto fragment_data_offset = payload_offset + kJpegExtendedXmpHeaderBytes;
                const auto fragment_data_length = payload_length - kJpegExtendedXmpHeaderBytes;
                if (!valid_guid) {
                    reject_extended_xmp(state, "malformed extended XMP GUID", payload_offset,
                                        kJpegExtendedXmpHeaderBytes,
                                        "An Extended XMP fragment with a malformed GUID was detected; its metadata was not parsed.");
                } else if (total_length == 0U || total_length > state.options.maximum_input_bytes) {
                    reject_extended_xmp(state, "oversized or empty extended XMP packet", payload_offset,
                                        kJpegExtendedXmpHeaderBytes,
                                        "An empty or oversized Extended XMP packet exceeded the configured packet bound and was not parsed.");
                } else if (fragment_data_length == 0U || packet_offset > total_length ||
                           fragment_data_length > static_cast<std::size_t>(total_length - packet_offset)) {
                    reject_extended_xmp(state, "malformed extended XMP fragment range", payload_offset,
                                        payload_length,
                                        "An Extended XMP fragment declared an empty or out-of-range byte interval and was not parsed.");
                } else {
                    auto& set = extended_xmp_sets[guid];
                    if (set.fragments.empty()) set.total_length = total_length;
                    else if (set.total_length != total_length) set.inconsistent_length = true;
                    const auto* data = reinterpret_cast<const char*>(state.input.data() + fragment_data_offset);
                    set.fragments.push_back({total_length, packet_offset,
                                             std::string_view(data, fragment_data_length), payload_offset,
                                             fragment_data_offset});
                }
            }
        } else if (marker == 0xEBU) {
            if (payload_length > 0U) {
                app11_segments.push_back({AiProvenanceContainer::jpeg,
                                          static_cast<std::uint64_t>(payload_offset),
                                          static_cast<std::uint64_t>(payload_length),
                                          "JPEG APP11 sequence candidate"});
            }
            const bool c2pa_label = contains_fold(state.input, payload_offset, payload_length, "c2pa");
            const bool jumbf_box = contains_fold(state.input, payload_offset, payload_length, "jumb");
            if (c2pa_label && jumbf_box) {
                saw_jumbf_c2pa = true;
            } else if (c2pa_label) {
                state.provenance_reference_seen = true;
                add_unsupported(state, "JPEG APP11", "C2PA-like marker without a recognized JUMBF box",
                                payload_offset, payload_length);
            }
        }
        if (marker == 0xDAU) saw_scan = true;
    }
    if (!saw_eoi && !stopped_by_limit) {
        return OperationError{OperationErrorCode::invalid_input, "JPEG end marker is missing."};
    }
    const auto extended_result = inspect_extended_xmp_sets(state, extended_xmp_sets);
    if (const auto* error = std::get_if<OperationError>(&extended_result)) return *error;
    if (saw_jumbf_c2pa) {
        for (const auto& segment : app11_segments) {
            append_c2pa_block(state, segment.container, "JPEG APP11 JUMBF sequence",
                              static_cast<std::size_t>(segment.byte_offset),
                              static_cast<std::size_t>(segment.byte_count));
        }
    }
    if (cursor != state.input.size()) {
        state.report.metadata_scan_complete = false;
        add_limitation(state.report, "Bytes after the JPEG end marker were not interpreted.");
    }
    return state.report;
}

[[nodiscard]] OperationResult<AiProvenanceInspectorReport> scan_png(ScanState& state) {
    state.report.container = AiProvenanceContainer::png;
    state.report.c2pa_credential_status = AiProvenanceStatus::missing;
    state.report.signature_status = AiProvenanceStatus::missing;
    state.report.generation_metadata_status = AiProvenanceStatus::missing;
    state.report.editing_information_status = AiProvenanceStatus::missing;
    state.report.embedded_tool_identifier_status = AiProvenanceStatus::missing;
    std::size_t cursor = 8U;
    std::size_t chunks{};
    bool saw_end{};
    bool stopped_by_limit{};
    while (cursor < state.input.size()) {
        if ((cursor % kCancellationStride) == 0U && cancelled(state)) {
            return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
        }
        if (!fits(state.input.size(), cursor, 12U)) {
            return OperationError{OperationErrorCode::invalid_input, "PNG chunk header is truncated."};
        }
        const auto length32 = be32(state.input, cursor);
        const auto length = static_cast<std::size_t>(length32);
        const auto type_offset = cursor + 4U;
        const auto data_offset = cursor + 8U;
        if (!fits(state.input.size(), data_offset, length) ||
            !fits(state.input.size(), data_offset + length, 4U)) {
            return OperationError{OperationErrorCode::invalid_input, "PNG chunk length exceeds the input bounds."};
        }
        const auto crc_offset = data_offset + length;
        const auto source = std::string_view(reinterpret_cast<const char*>(state.input.data() + type_offset), 4U);
        if (!crc32_matches(state, type_offset, length, crc_offset)) {
            if (cancelled(state)) {
                return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
            }
            return OperationError{OperationErrorCode::invalid_input, "PNG chunk CRC validation failed."};
        }
        cursor = crc_offset + 4U;
        if (++chunks > state.options.maximum_blocks) {
            state.report.metadata_scan_complete = false;
            add_limitation(state.report, "The configured PNG chunk limit was reached; later metadata was not scanned.");
            stopped_by_limit = true;
            break;
        }
        if (source == "caBX") {
            append_c2pa_block(state, AiProvenanceContainer::png, "PNG caBX", data_offset, length);
        } else if (source == "eXIf") {
            add_unsupported(state, "PNG eXIf", "EXIF metadata", data_offset, length, true, true, true);
            state.provenance_reference_seen = true;
        } else if (source == "iTXt" || source == "tEXt" || source == "zTXt") {
            std::size_t keyword_end{};
            while (keyword_end < length && u8(state.input, data_offset + keyword_end) != 0U) {
                if ((keyword_end % kCancellationStride) == 0U && cancelled(state)) {
                    return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
                }
                ++keyword_end;
            }
            if (keyword_end == length || keyword_end == 0U || keyword_end > 79U) {
                return OperationError{OperationErrorCode::invalid_input, "PNG text chunk has an invalid keyword field."};
            } else {
                const auto keyword = std::string_view(reinterpret_cast<const char*>(state.input.data() + data_offset),
                                                      keyword_end);
                if (source == "tEXt") {
                    const auto value_offset = keyword_end + 1U;
                    scan_text_property(state, "PNG tEXt", keyword,
                                       std::string_view(reinterpret_cast<const char*>(state.input.data() + data_offset + value_offset),
                                                        length - value_offset),
                                       data_offset + value_offset);
                } else if (source == "zTXt") {
                    if (!fits(length, keyword_end + 1U, 1U) ||
                        u8(state.input, data_offset + keyword_end + 1U) != 0U) {
                        return OperationError{OperationErrorCode::invalid_input, "PNG zTXt compression method is malformed."};
                    }
                    const auto kind = classify_property(keyword);
                    const bool xmp_packet = ascii_equal_fold(keyword, "XML:com.adobe.xmp");
                    if (kind != AiProvenanceFindingKind::unsupported_metadata || xmp_packet) {
                        add_unsupported(state, "PNG zTXt", keyword, data_offset, length,
                                        kind == AiProvenanceFindingKind::digital_source_type ||
                                            kind == AiProvenanceFindingKind::generation_tool || xmp_packet,
                                        kind == AiProvenanceFindingKind::editing_history || xmp_packet,
                                        kind == AiProvenanceFindingKind::embedded_tool_identifier || xmp_packet);
                        state.provenance_reference_seen = state.provenance_reference_seen || xmp_packet ||
                                                          kind == AiProvenanceFindingKind::provenance_reference;
                    }
                } else {
                    std::size_t field = keyword_end + 1U;
                    if (!fits(length, field, 2U)) {
                        return OperationError{OperationErrorCode::invalid_input, "PNG iTXt fields are truncated."};
                    } else {
                        const auto compressed = u8(state.input, data_offset + field);
                        const auto method = u8(state.input, data_offset + field + 1U);
                        field += 2U;
                        const auto language_end = [&]() {
                            auto pos = field;
                            while (pos < length && u8(state.input, data_offset + pos) != 0U) {
                                if ((pos % kCancellationStride) == 0U && cancelled(state)) return length + 1U;
                                ++pos;
                            }
                            return pos;
                        }();
                        if (language_end > length) {
                            return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
                        }
                        if (language_end == length) {
                            return OperationError{OperationErrorCode::invalid_input, "PNG iTXt language field is unterminated."};
                        } else {
                            field = language_end + 1U;
                            auto translated_end = field;
                            while (translated_end < length && u8(state.input, data_offset + translated_end) != 0U) {
                                if ((translated_end % kCancellationStride) == 0U && cancelled(state)) {
                                    return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
                                }
                                ++translated_end;
                            }
                            if (translated_end == length || compressed > 1U || method != 0U) {
                                return OperationError{OperationErrorCode::invalid_input, "PNG iTXt flags or translated keyword are malformed."};
                            } else {
                                field = translated_end + 1U;
                                const auto text_offset = data_offset + field;
                                const auto text = std::string_view(
                                    reinterpret_cast<const char*>(state.input.data() + text_offset), length - field);
                                if (compressed != 0U) {
                                    const auto kind = classify_property(keyword);
                                    const bool xmp_packet = ascii_equal_fold(keyword, "XML:com.adobe.xmp");
                                    if (kind != AiProvenanceFindingKind::unsupported_metadata || xmp_packet) {
                                        add_unsupported(state, "PNG compressed iTXt", keyword, text_offset,
                                                        length - field,
                                                        kind == AiProvenanceFindingKind::digital_source_type ||
                                                            kind == AiProvenanceFindingKind::generation_tool || xmp_packet,
                                                        kind == AiProvenanceFindingKind::editing_history || xmp_packet,
                                                        kind == AiProvenanceFindingKind::embedded_tool_identifier || xmp_packet);
                                        state.provenance_reference_seen = state.provenance_reference_seen || xmp_packet ||
                                                                          kind == AiProvenanceFindingKind::provenance_reference;
                                    }
                                } else if (ascii_equal_fold(keyword, "XML:com.adobe.xmp")) {
                                    scan_xmp_block(state, text_offset, length - field, "PNG XMP");
                                } else {
                                    scan_text_property(state, "PNG iTXt", keyword, text, text_offset);
                                }
                            }
                        }
                    }
                }
            }
        }
        if (source == "IEND") {
            if (length != 0U) return OperationError{OperationErrorCode::invalid_input, "PNG IEND chunk is malformed."};
            saw_end = true;
            break;
        }
    }
    if (!saw_end && !stopped_by_limit) {
        return OperationError{OperationErrorCode::invalid_input, "PNG IEND chunk is missing."};
    }
    if (stopped_by_limit) return state.report;
    if (cursor != state.input.size()) {
        state.report.metadata_scan_complete = false;
        add_limitation(state.report, "Bytes after the PNG IEND chunk were not interpreted.");
    }
    return state.report;
}

[[nodiscard]] OperationResult<AiProvenanceInspectorReport> scan_webp(ScanState& state) {
    state.report.container = AiProvenanceContainer::webp;
    state.report.c2pa_credential_status = AiProvenanceStatus::missing;
    state.report.signature_status = AiProvenanceStatus::missing;
    state.report.generation_metadata_status = AiProvenanceStatus::missing;
    state.report.editing_information_status = AiProvenanceStatus::missing;
    state.report.embedded_tool_identifier_status = AiProvenanceStatus::missing;
    const auto riff_size = static_cast<std::size_t>(le32(state.input, 4U));
    if (riff_size < 4U || riff_size != state.input.size() - 8U) {
        return OperationError{OperationErrorCode::invalid_input, "WebP RIFF length does not match the input."};
    }
    std::size_t cursor = 12U;
    std::size_t chunks{};
    while (cursor < state.input.size()) {
        if ((cursor % kCancellationStride) == 0U && cancelled(state)) {
            return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
        }
        if (!fits(state.input.size(), cursor, 8U)) {
            return OperationError{OperationErrorCode::invalid_input, "WebP chunk header is truncated."};
        }
        const auto kind = std::string_view(reinterpret_cast<const char*>(state.input.data() + cursor), 4U);
        const auto length = static_cast<std::size_t>(le32(state.input, cursor + 4U));
        const auto data_offset = cursor + 8U;
        if (!fits(state.input.size(), data_offset, length) ||
            !fits(state.input.size(), data_offset + length, length & 1U)) {
            return OperationError{OperationErrorCode::invalid_input, "WebP chunk length exceeds the RIFF bounds."};
        }
        cursor = data_offset + length + (length & 1U);
        if (++chunks > state.options.maximum_blocks) {
            state.report.metadata_scan_complete = false;
            add_limitation(state.report, "The configured WebP chunk limit was reached; later metadata was not scanned.");
            break;
        }
        if (kind == "C2PA") {
            append_c2pa_block(state, AiProvenanceContainer::webp, "WebP C2PA", data_offset, length);
        } else if (kind == "XMP ") {
            scan_xmp_block(state, data_offset, length, "WebP XMP");
        } else if (kind == "EXIF") {
            add_unsupported(state, "WebP EXIF", "EXIF metadata", data_offset, length, true, true, true);
            state.provenance_reference_seen = true;
        }
    }
    if (cursor != state.input.size()) state.report.metadata_scan_complete = false;
    return state.report;
}

void finalize_statuses(ScanState& state) {
    auto& report = state.report;
    if (report.c2pa_manifest_blocks.empty()) {
        report.c2pa_credential_status = state.provenance_reference_seen
                                            ? AiProvenanceStatus::unsupported
                                            : (report.metadata_scan_complete ? AiProvenanceStatus::missing
                                                                             : AiProvenanceStatus::unsupported);
        report.signature_status = state.provenance_reference_seen
                                      ? AiProvenanceStatus::unsupported
                                      : (report.metadata_scan_complete ? AiProvenanceStatus::missing
                                                                       : AiProvenanceStatus::unsupported);
    } else {
        report.c2pa_credential_status = AiProvenanceStatus::unverified;
        report.signature_status = AiProvenanceStatus::unsupported;
        add_limitation(report,
                       "C2PA parsing, signature validation, signer trust, and image binding require a configured "
                       "external verifier.");
        if (state.options.c2pa_signature_verifier && report.metadata_scan_complete) {
            try {
                const auto result = state.options.c2pa_signature_verifier(state.input, report.c2pa_manifest_blocks,
                                                                            state.cancellation);
                report.signature_status = result.status;
                report.cryptographic_verification_performed = result.status == AiProvenanceStatus::verified ||
                                                              result.status == AiProvenanceStatus::unverified;
                report.verifier = sanitize(result.verifier, 256U);
                report.verifier_explanation = sanitize(result.explanation, 1'024U);
                if (result.status == AiProvenanceStatus::verified) {
                    report.c2pa_credential_status = AiProvenanceStatus::verified;
                } else if (result.status == AiProvenanceStatus::missing) {
                    report.signature_status = AiProvenanceStatus::unsupported;
                    report.cryptographic_verification_performed = false;
                    add_limitation(report, "The configured verifier returned an invalid missing status for an embedded manifest.");
                } else if (result.status == AiProvenanceStatus::unsupported) {
                    report.cryptographic_verification_performed = false;
                }
                if (cancelled(state)) {
                    report.cryptographic_verification_performed = false;
                    report.signature_status = AiProvenanceStatus::unsupported;
                    report.c2pa_credential_status = AiProvenanceStatus::unverified;
                    report.verifier_explanation = "Inspection was cancelled while the configured verifier was running.";
                }
                for (auto& finding : report.findings) {
                    if (finding.kind == AiProvenanceFindingKind::c2pa_manifest) {
                        finding.status = report.c2pa_credential_status;
                    }
                }
            } catch (...) {
                report.signature_status = AiProvenanceStatus::unsupported;
                report.cryptographic_verification_performed = false;
                report.verifier.clear();
                report.verifier_explanation = "The configured C2PA verifier failed; no signature status was established.";
            }
        }
        if (!state.options.c2pa_signature_verifier) {
            report.verifier_explanation = "No compatible C2PA signature and trust verifier is configured.";
        } else if (!report.metadata_scan_complete) {
            report.verifier_explanation = "The metadata scan was incomplete, so the configured verifier was not called.";
        }
        add_finding(state, AiProvenanceFindingKind::authenticity_signature, report.signature_status,
                    "C2PA verifier", "Authenticity signature", report.verifier_explanation,
                    0U, 0U);
    }
    if (report.c2pa_manifest_blocks.empty() && !state.c2pa_scan_supported) {
        report.c2pa_credential_status = AiProvenanceStatus::unsupported;
        report.signature_status = AiProvenanceStatus::unsupported;
    }
    report.generation_metadata_status = state.generation_seen ? AiProvenanceStatus::unverified
                                       : state.unsupported_generation ? AiProvenanceStatus::unsupported
                                       : report.metadata_scan_complete ? AiProvenanceStatus::missing
                                                                       : AiProvenanceStatus::unsupported;
    report.editing_information_status = state.editing_seen ? AiProvenanceStatus::unverified
                                        : state.unsupported_editing ? AiProvenanceStatus::unsupported
                                        : report.metadata_scan_complete ? AiProvenanceStatus::missing
                                                                        : AiProvenanceStatus::unsupported;
    report.embedded_tool_identifier_status = state.tools_seen ? AiProvenanceStatus::unverified
                                              : state.unsupported_tools ? AiProvenanceStatus::unsupported
                                              : report.metadata_scan_complete ? AiProvenanceStatus::missing
                                                                              : AiProvenanceStatus::unsupported;
}

} // namespace

OperationResult<AiProvenanceInspectorReport>
inspect_ai_image_provenance(std::span<const std::byte> input, const AiProvenanceInspectorOptions& options,
                            std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
    }
    if (input.empty() || options.maximum_input_bytes == 0U ||
        options.maximum_input_bytes > kAiProvenanceInspectorMaximumInputBytes ||
        options.maximum_blocks == 0U || options.maximum_blocks > kAiProvenanceInspectorMaximumBlocks ||
        options.maximum_findings == 0U || options.maximum_findings > kAiProvenanceInspectorMaximumFindings ||
        options.maximum_value_bytes == 0U || options.maximum_value_bytes > kAiProvenanceInspectorMaximumValueBytes) {
        return OperationError{OperationErrorCode::invalid_input, "Input and provenance inspection limits must be positive and within the supported bounds."};
    }
    if (input.size() > options.maximum_input_bytes) {
        return OperationError{OperationErrorCode::unsupported, "Image exceeds the configured provenance scan size limit."};
    }
    ScanState state{input, options, cancellation};
    state.report.input_bytes = input.size();
    state.report.metadata_scan_complete = true;
    state.report.pixel_content_decoded = false;
    state.report.metadata_values_exposed = false;

    OperationResult<AiProvenanceInspectorReport> scan_result =
        OperationError{OperationErrorCode::unsupported, "Image container format is not supported by the provenance scanner."};
    if (input.size() >= 2U && u8(input, 0U) == 0xFFU && u8(input, 1U) == 0xD8U) {
        scan_result = scan_jpeg(state);
    } else if (input.size() >= 8U && equals(input, 0U, std::string_view("\x89PNG\r\n\x1A\n", 8U))) {
        scan_result = scan_png(state);
    } else if (input.size() >= 12U && equals(input, 0U, "RIFF") && equals(input, 8U, "WEBP")) {
        scan_result = scan_webp(state);
    } else if (input.size() >= 8U && (equals(input, 0U, "II") || equals(input, 0U, "MM"))) {
        scan_result = scan_tiff(state);
    } else if (looks_like_svg(input)) {
        scan_result = scan_svg(state);
    } else {
        state.report.metadata_scan_complete = false;
        state.report.container = AiProvenanceContainer::unknown;
        state.report.c2pa_credential_status = AiProvenanceStatus::unsupported;
        state.report.signature_status = AiProvenanceStatus::unsupported;
        state.report.generation_metadata_status = AiProvenanceStatus::unsupported;
        state.report.editing_information_status = AiProvenanceStatus::unsupported;
        state.report.embedded_tool_identifier_status = AiProvenanceStatus::unsupported;
        add_limitation(state.report, "This build scans JPEG, PNG, WebP, TIFF, and SVG metadata; other formats are unsupported.");
        return state.report;
    }
    if (std::holds_alternative<OperationError>(scan_result)) return std::get<OperationError>(std::move(scan_result));
    if (cancelled(state)) {
        return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
    }
    if (!state.report.metadata_scan_complete) {
        add_limitation(state.report, "Some metadata could not be inspected within the configured structural limits.");
    }
    add_limitation(state.report, "Metadata values are untrusted claims and can be forged or copied independently of image pixels.");
    add_limitation(state.report, "Metadata values may contain identifying information; review them before sharing the report.");
    add_limitation(state.report, "Missing provenance metadata does not indicate whether the image was AI-generated or human-created.");
    add_limitation(state.report, "Image pixels are not decoded; content-to-assertion binding is only checked by an external configured verifier.");
    add_limitation(state.report, "XML metadata parsing uses a bounded ASCII-name subset and does not resolve DTDs, custom entities, or external resources.");
    finalize_statuses(state);
    if (cancelled(state)) {
        return OperationError{OperationErrorCode::cancelled, "AI provenance inspection was cancelled."};
    }
    return std::move(state.report);
}

std::string_view to_string(AiProvenanceContainer container) noexcept {
    switch (container) {
    case AiProvenanceContainer::unknown: return "unknown";
    case AiProvenanceContainer::jpeg: return "jpeg";
    case AiProvenanceContainer::png: return "png";
    case AiProvenanceContainer::webp: return "webp";
    case AiProvenanceContainer::tiff: return "tiff";
    case AiProvenanceContainer::svg: return "svg";
    }
    return "unknown";
}

std::string_view to_string(AiProvenanceStatus status) noexcept {
    switch (status) {
    case AiProvenanceStatus::verified: return "verified";
    case AiProvenanceStatus::unverified: return "unverified";
    case AiProvenanceStatus::missing: return "missing";
    case AiProvenanceStatus::unsupported: return "unsupported";
    }
    return "unsupported";
}

std::string_view to_string(AiProvenanceFindingKind kind) noexcept {
    switch (kind) {
    case AiProvenanceFindingKind::c2pa_manifest: return "c2pa_manifest";
    case AiProvenanceFindingKind::authenticity_signature: return "authenticity_signature";
    case AiProvenanceFindingKind::digital_source_type: return "digital_source_type";
    case AiProvenanceFindingKind::generation_tool: return "generation_tool";
    case AiProvenanceFindingKind::editing_history: return "editing_history";
    case AiProvenanceFindingKind::embedded_tool_identifier: return "embedded_tool_identifier";
    case AiProvenanceFindingKind::provenance_reference: return "provenance_reference";
    case AiProvenanceFindingKind::unsupported_metadata: return "unsupported_metadata";
    }
    return "unsupported_metadata";
}

} // namespace nudglet::diagnostics
