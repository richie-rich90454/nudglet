// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "nudglet/diagnostics/share_check_extraction_backend.h"

#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/image_metadata_privacy_auditor.h"
#include "nudglet/diagnostics/universal_code_reader.h"
#include "nudglet/platform/private_temporary_workspace.h"

#include <qpdf/QPDF.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/Pipeline.hh>
#include <pugixml.hpp>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <set>
#include <optional>
#include <span>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

using PdfObjectIdentity = std::pair<int, int>;
constexpr std::size_t kShareCheckMaximumPdfXmpBytes = kShareCheckMaximumTextSurfaceBytes;
constexpr std::size_t kShareCheckMaximumPdfAttachmentBytes = kShareCheckMaximumTextSurfaceBytes;
constexpr std::size_t kShareCheckMaximumPdfXmlNodes = 16'384U;

[[nodiscard]] OperationError fail(OperationErrorCode code, const char* message) {
    return OperationError{code, message};
}

void wipe_string(std::string& value) noexcept {
    volatile char* bytes = value.data();
    for (std::size_t index = 0U; index < value.size(); ++index) bytes[index] = '\0';
    value.clear();
}

class SensitiveStringWiper final {
  public:
    explicit SensitiveStringWiper(std::string& value) noexcept : value_(value) {}
    ~SensitiveStringWiper() { wipe_string(value_); }
    SensitiveStringWiper(const SensitiveStringWiper&) = delete;
    SensitiveStringWiper& operator=(const SensitiveStringWiper&) = delete;

  private:
    std::string& value_;
};

void wipe_bytes(std::vector<std::uint8_t>& value) noexcept {
    volatile std::uint8_t* bytes = value.data();
    for (std::size_t index = 0U; index < value.size(); ++index) bytes[index] = 0U;
    value.clear();
}

class SensitiveBytesWiper final {
  public:
    explicit SensitiveBytesWiper(std::vector<std::uint8_t>& value) noexcept : value_(value) {}
    ~SensitiveBytesWiper() { wipe_bytes(value_); }
    SensitiveBytesWiper(const SensitiveBytesWiper&) = delete;
    SensitiveBytesWiper& operator=(const SensitiveBytesWiper&) = delete;

  private:
    std::vector<std::uint8_t>& value_;
};

void wipe_bytes(std::vector<std::byte>& value) noexcept {
    volatile std::byte* bytes = value.data();
    for (std::size_t index = 0U; index < value.size(); ++index) bytes[index] = std::byte{0};
    value.clear();
}

class BoundedQpdfTextPipeline final : public Pipeline {
  public:
    explicit BoundedQpdfTextPipeline(std::size_t maximum_bytes)
        : Pipeline("Nudglet Share Check bounded text stream", nullptr), maximum_bytes_(maximum_bytes) {}
    ~BoundedQpdfTextPipeline() override { wipe_string(output_); }

    void write(const unsigned char* data, std::size_t length) override {
        if (length == 0U) return;
        if (length > maximum_bytes_ - std::min(maximum_bytes_, output_.size())) {
            overflowed_ = true;
            throw std::runtime_error("Share Check decoded PDF text stream exceeded its byte limit.");
        }
        output_.append(reinterpret_cast<const char*>(data), length);
    }

    void finish() override {}

    [[nodiscard]] bool overflowed() const noexcept { return overflowed_; }
    [[nodiscard]] std::string take_output() noexcept { return std::move(output_); }

  private:
    std::size_t maximum_bytes_{};
    std::string output_;
    bool overflowed_{};
};

[[nodiscard]] bool read_bounded_qpdf_text_stream(const QPDFObjectHandle& stream, std::size_t maximum_bytes,
                                                 std::string& output) {
    wipe_string(output);
    if (!stream.isStream() || maximum_bytes == 0U) return false;
    BoundedQpdfTextPipeline pipeline(maximum_bytes);
    QPDFObjectHandle decoded_stream = stream;
    try {
        const bool decoded =
            decoded_stream.pipeStreamData(&pipeline, nullptr, 0, qpdf_dl_generalized, true, false);
        pipeline.finish();
        if (!decoded || pipeline.overflowed()) return false;
        output = pipeline.take_output();
        return true;
    } catch (...) {
        return false;
    }
}

[[nodiscard]] PdfObjectIdentity pdf_identity(const QPDFObjectHandle& object) noexcept {
    return {object.getObjectID(), object.getGeneration()};
}

[[nodiscard]] bool contains_ascii_case_insensitive(std::string_view value, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > value.size()) return false;
    for (std::size_t start = 0U; start <= value.size() - needle.size(); ++start) {
        std::size_t index = 0U;
        for (; index < needle.size(); ++index) {
            const auto left = static_cast<unsigned char>(value[start + index]);
            const auto right = static_cast<unsigned char>(needle[index]);
            const auto folded_left = left >= 'A' && left <= 'Z' ? left + ('a' - 'A') : left;
            const auto folded_right = right >= 'A' && right <= 'Z' ? right + ('a' - 'A') : right;
            if (folded_left != folded_right) break;
        }
        if (index == needle.size()) return true;
    }
    return false;
}

struct OwnedMetadataField {
    std::string id;
    std::string name;
    std::string value;
    bool hidden{};
};

struct OwnedTextSurface {
    std::string id;
    ShareCheckTextSource source{ShareCheckTextSource::document_text};
    std::string text;
};

struct OwnedRaster {
    std::string id;
    std::vector<std::uint8_t> pixels;
    std::uint32_t width{};
    std::uint32_t height{};
    std::size_t stride{};
    std::optional<std::filesystem::path> worker_artifact;
};

struct OwnedFile {
    std::string id;
    std::string kind;
    std::vector<OwnedMetadataField> metadata;
    std::vector<OwnedTextSurface> text;
    std::vector<OwnedRaster> rasters;
    ShareCheckStructuralSignals structure;
    ShareCheckExtractedFileSummary summary;
    std::vector<ShareCheckMetadataField> metadata_views;
    std::vector<ShareCheckTextSurface> text_views;
    std::vector<ShareCheckRasterView> raster_views;
    bool xmp_values_complete{true};
    bool attachment_content_complete{true};

    OwnedFile() = default;
    OwnedFile(const OwnedFile&) = delete;
    OwnedFile& operator=(const OwnedFile&) = delete;
    OwnedFile(OwnedFile&&) noexcept = default;
    OwnedFile& operator=(OwnedFile&&) noexcept = default;

    ~OwnedFile() {
        for (auto& field : metadata) {
            wipe_string(field.value);
            wipe_string(field.name);
        }
        for (auto& surface : text) wipe_string(surface.text);
        for (auto& raster : rasters) wipe_bytes(raster.pixels);
    }

    void build_views() {
        metadata_views.clear();
        text_views.clear();
        raster_views.clear();
        metadata_views.reserve(metadata.size());
        text_views.reserve(text.size());
        raster_views.reserve(rasters.size());
        for (const auto& field : metadata)
            metadata_views.push_back({field.id, field.name, field.value, field.hidden});
        for (const auto& surface : text)
            text_views.push_back({surface.id, surface.source, surface.text});
        for (const auto& raster : rasters)
            raster_views.push_back({raster.id, raster.pixels, raster.width, raster.height, raster.stride});
    }
};

struct PdfSurfaceBudget {
    const ShareCheckExtractionOptions& options;
    std::size_t& aggregate_fields;
    std::size_t& aggregate_text_bytes;
    std::size_t& aggregate_surfaces;
    bool metadata_complete{true};
    bool structure_complete{true};
    bool xmp_values_complete{true};
    bool attachment_content_complete{true};
    bool comments_present{};
    bool hidden_metadata_present{};
    std::size_t embedded_attachment_count{};
    std::set<PdfObjectIdentity> attachment_objects;
    std::vector<QPDFObjectHandle> attachment_specs;
    bool gps_metadata_present{};
    std::size_t annotation_count{};
    std::size_t tree_node_count{};
    bool cancelled{};

    [[nodiscard]] bool take_tree_node(std::stop_token cancellation) noexcept {
        if (cancellation.stop_requested()) {
            cancelled = true;
            return false;
        }
        constexpr std::size_t maximum_pdf_tree_nodes = 16'384U;
        if (++tree_node_count > maximum_pdf_tree_nodes) {
            structure_complete = false;
            return false;
        }
        return true;
    }

    void record_attachment(const QPDFObjectHandle& file_spec) {
        bool is_new = false;
        if (file_spec.isIndirect()) {
            is_new = attachment_objects.insert(pdf_identity(file_spec)).second;
        } else {
            is_new = true;
        }
        if (!is_new) return;
        constexpr std::size_t maximum_attachments = 4'096U;
        if (embedded_attachment_count >= maximum_attachments) {
            structure_complete = false;
            attachment_content_complete = false;
            return;
        }
        ++embedded_attachment_count;
        attachment_specs.push_back(file_spec);
    }

    void append_metadata(std::string_view name, QPDFObjectHandle value) {
        if (!value.isString() && !value.isName()) {
            metadata_complete = false;
            return;
        }
        if (aggregate_fields >= options.inspection.maximum_metadata_fields) {
            metadata_complete = false;
            return;
        }
        std::string decoded = value.isString() ? value.getUTF8Value() : value.getName();
        const auto maximum_bytes = std::min(options.inspection.maximum_text_bytes,
                                            kShareCheckMaximumTextBytes);
        if (decoded.size() > kShareCheckMaximumTextSurfaceBytes ||
            decoded.size() > maximum_bytes - std::min(maximum_bytes, aggregate_text_bytes)) {
            wipe_string(decoded);
            metadata_complete = false;
            return;
        }
        const auto metadata_id = "pdf_metadata_" + std::to_string(aggregate_fields);
        std::string safe_name;
        if (name == "/Title") safe_name = "document_title";
        else if (name == "/Author") safe_name = "author";
        else if (name == "/Subject") safe_name = "subject";
        else if (name == "/Keywords") safe_name = "keywords";
        else if (name == "/Creator") safe_name = "creator";
        else if (name == "/Producer") safe_name = "producer";
        else if (name == "/CreationDate") safe_name = "creation_date";
        else if (name == "/ModDate") safe_name = "modification_date";
        else if (name == "/Trapped") safe_name = "trapped";
        else safe_name = "custom_document_metadata";
        if (contains_ascii_case_insensitive(name, "gps") ||
            contains_ascii_case_insensitive(name, "latitude") ||
            contains_ascii_case_insensitive(name, "longitude") ||
            contains_ascii_case_insensitive(name, "location")) {
            gps_metadata_present = true;
        }
        file.metadata.push_back({metadata_id, std::move(safe_name), std::move(decoded), false});
        ++aggregate_fields;
        aggregate_text_bytes += file.metadata.back().value.size();
    }

    void append_surface(std::string_view value, ShareCheckTextSource source, std::string_view prefix) {
        if (value.empty()) return;
        const auto maximum_bytes = std::min(options.inspection.maximum_text_bytes,
                                            kShareCheckMaximumTextBytes);
        if (aggregate_surfaces >= options.inspection.maximum_text_surfaces ||
            value.size() > kShareCheckMaximumTextSurfaceBytes ||
            value.size() > maximum_bytes - std::min(maximum_bytes, aggregate_text_bytes)) {
            structure_complete = false;
            return;
        }
        file.text.push_back({std::string(prefix) + std::to_string(aggregate_surfaces), source,
                             std::string(value)});
        ++aggregate_surfaces;
        aggregate_text_bytes += value.size();
    }

    void append_xmp_values(std::string_view value) {
        if (value.empty()) return;
        const auto previous_surfaces = aggregate_surfaces;
        append_surface(value, ShareCheckTextSource::metadata_text, "pdf_xmp_");
        if (aggregate_surfaces == previous_surfaces) metadata_complete = false;
    }

  private:
    OwnedFile& file;

  public:
    PdfSurfaceBudget(OwnedFile& owned_file, const ShareCheckExtractionOptions& extraction_options,
                     std::size_t& fields, std::size_t& metadata_bytes,
                     std::size_t& surfaces)
        : options(extraction_options), aggregate_fields(fields), aggregate_text_bytes(metadata_bytes),
          aggregate_surfaces(surfaces), file(owned_file) {}
};

[[nodiscard]] std::string pdf_text_value(const QPDFObjectHandle& object, std::size_t maximum_bytes,
                                         bool& complete) {
    if (!object.isString()) return {};
    auto decoded = object.getUTF8Value();
    if (decoded.size() > maximum_bytes) {
        wipe_string(decoded);
        complete = false;
        return {};
    }
    return decoded;
}

void wipe_xml_cstring(const char* value) noexcept {
    if (value == nullptr) return;
    volatile char* bytes = const_cast<char*>(value);
    while (*bytes != '\0') *bytes++ = '\0';
}

class XmlDocumentWiper final {
  public:
    explicit XmlDocumentWiper(pugi::xml_document& document) noexcept : document_(document) {}
    ~XmlDocumentWiper() noexcept {
        try {
            std::vector<pugi::xml_node> pending;
            pending.push_back(document_);
            while (!pending.empty()) {
                const auto node = pending.back();
                pending.pop_back();
                wipe_xml_cstring(node.name());
                wipe_xml_cstring(node.value());
                for (auto attribute = node.first_attribute(); attribute; attribute = attribute.next_attribute()) {
                    wipe_xml_cstring(attribute.name());
                    wipe_xml_cstring(attribute.value());
                }
                for (auto child = node.first_child(); child; child = child.next_sibling())
                    pending.push_back(child);
            }
        } catch (...) {
            // Best-effort cleanup must never mask the inspection result while unwinding.
        }
    }

  private:
    pugi::xml_document& document_;
};

[[nodiscard]] bool decode_xmp_values(std::string_view xml, std::string& output,
                                     std::stop_token cancellation) {
    wipe_string(output);
    if (xml.empty() || xml.size() > kShareCheckMaximumPdfXmpBytes || cancellation.stop_requested() ||
        contains_ascii_case_insensitive(xml, "<!doctype") ||
        contains_ascii_case_insensitive(xml, "<!entity")) {
        return false;
    }

    pugi::xml_document document;
    XmlDocumentWiper wipe_document(document);
    constexpr unsigned int parse_options = pugi::parse_default | pugi::parse_comments |
                                           pugi::parse_pi | pugi::parse_ws_pcdata;
    const auto parsed = document.load_buffer(xml.data(), xml.size(), parse_options, pugi::encoding_auto);
    if (!parsed) return false;

    struct PendingNode {
        pugi::xml_node node;
        std::size_t depth{};
    };
    std::vector<PendingNode> pending;
    pending.push_back({document, 0U});
    output.reserve(std::min(xml.size(), kShareCheckMaximumPdfXmpBytes));
    std::size_t visited_nodes = 0U;
    std::size_t visited_attributes = 0U;
    const auto append_value = [&](std::string_view value) {
        if (value.empty()) return true;
        if (output.size() >= kShareCheckMaximumPdfXmpBytes ||
            value.size() > kShareCheckMaximumPdfXmpBytes - output.size()) return false;
        if (!output.empty()) output.push_back(' ');
        if (value.size() > kShareCheckMaximumPdfXmpBytes - output.size()) return false;
        output.append(value);
        return true;
    };

    while (!pending.empty()) {
        if (cancellation.stop_requested()) {
            wipe_string(output);
            return false;
        }
        const auto current = pending.back();
        pending.pop_back();
        if (current.depth > 64U || ++visited_nodes > kShareCheckMaximumPdfXmlNodes) {
            wipe_string(output);
            return false;
        }
        const auto type = current.node.type();
        if ((type == pugi::node_pcdata || type == pugi::node_cdata || type == pugi::node_comment ||
             type == pugi::node_pi) && !append_value(current.node.value())) {
            wipe_string(output);
            return false;
        }
        for (auto attribute = current.node.first_attribute(); attribute; attribute = attribute.next_attribute()) {
            if (++visited_attributes > kShareCheckMaximumPdfXmlNodes ||
                !append_value(attribute.value())) {
                wipe_string(output);
                return false;
            }
        }
        for (auto child = current.node.last_child(); child; child = child.previous_sibling())
            pending.push_back({child, current.depth + 1U});
    }
    return true;
}

struct RasterXmpExtraction {
    bool present{};
    bool complete{true};
    std::string values;

    RasterXmpExtraction() = default;
    RasterXmpExtraction(const RasterXmpExtraction&) = delete;
    RasterXmpExtraction& operator=(const RasterXmpExtraction&) = delete;
    RasterXmpExtraction(RasterXmpExtraction&& other) noexcept
        : present(other.present), complete(other.complete), values(std::move(other.values)) {
        other.present = false;
    }
    ~RasterXmpExtraction() { wipe_string(values); }
};

[[nodiscard]] std::uint32_t read_u32_be(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
    return (static_cast<std::uint32_t>(bytes[offset]) << 24U) |
           (static_cast<std::uint32_t>(bytes[offset + 1U]) << 16U) |
           (static_cast<std::uint32_t>(bytes[offset + 2U]) << 8U) |
           static_cast<std::uint32_t>(bytes[offset + 3U]);
}

[[nodiscard]] std::uint32_t read_u32_le(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(bytes[offset]) |
           (static_cast<std::uint32_t>(bytes[offset + 1U]) << 8U) |
           (static_cast<std::uint32_t>(bytes[offset + 2U]) << 16U) |
           (static_cast<std::uint32_t>(bytes[offset + 3U]) << 24U);
}

[[nodiscard]] bool bytes_at(std::span<const std::uint8_t> bytes, std::size_t offset,
                            std::string_view expected) noexcept {
    if (offset > bytes.size() || expected.size() > bytes.size() - offset) return false;
    for (std::size_t index = 0U; index < expected.size(); ++index)
        if (bytes[offset + index] != static_cast<std::uint8_t>(expected[index])) return false;
    return true;
}

[[nodiscard]] bool append_decoded_xmp_packet(RasterXmpExtraction& extraction, std::string_view packet,
                                             std::stop_token cancellation) {
    extraction.present = true;
    std::string decoded;
    SensitiveStringWiper wipe_decoded(decoded);
    if (!decode_xmp_values(packet, decoded, cancellation)) {
        extraction.complete = false;
        wipe_string(decoded);
        return false;
    }
    if (!decoded.empty()) {
        if (extraction.values.size() >= kShareCheckMaximumPdfXmpBytes ||
            decoded.size() > kShareCheckMaximumPdfXmpBytes - extraction.values.size()) {
            extraction.complete = false;
            wipe_string(decoded);
            return false;
        }
        if (!extraction.values.empty()) extraction.values.push_back(' ');
        if (decoded.size() > kShareCheckMaximumPdfXmpBytes - extraction.values.size()) {
            extraction.complete = false;
            wipe_string(decoded);
            return false;
        }
        extraction.values.append(decoded);
    }
    wipe_string(decoded);
    return true;
}

[[nodiscard]] bool inflate_bounded_xmp_packet(std::span<const std::uint8_t> compressed,
                                              std::string& packet,
                                              std::stop_token cancellation) {
    wipe_string(packet);
    if (compressed.empty() || compressed.size() > kShareCheckMaximumPdfXmpBytes ||
        compressed.size() > std::numeric_limits<uInt>::max() || cancellation.stop_requested()) return false;

    z_stream stream{};
    if (inflateInit(&stream) != Z_OK) return false;
    struct InflateEnd final {
        z_stream& stream;
        ~InflateEnd() { inflateEnd(&stream); }
    } end{stream};
    stream.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(compressed.data()));
    stream.avail_in = static_cast<uInt>(compressed.size());
    std::array<char, 16U * 1024U> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            wipe_string(packet);
            return false;
        }
        stream.next_out = reinterpret_cast<Bytef*>(chunk.data());
        stream.avail_out = static_cast<uInt>(chunk.size());
        const auto status = inflate(&stream, Z_NO_FLUSH);
        const auto produced = chunk.size() - stream.avail_out;
        if (produced > kShareCheckMaximumPdfXmpBytes - std::min(packet.size(), kShareCheckMaximumPdfXmpBytes)) {
            wipe_string(packet);
            return false;
        }
        packet.append(chunk.data(), produced);
        if (status == Z_STREAM_END) {
            if (stream.total_in != compressed.size() || stream.avail_in != 0U) {
                wipe_string(packet);
                return false;
            }
            return true;
        }
        if (status != Z_OK || (produced == 0U && stream.avail_in == 0U)) {
            wipe_string(packet);
            return false;
        }
    }
}

struct ExtendedXmpReference {
    bool present{};
    bool valid{true};
    std::string guid;
};

[[nodiscard]] std::string_view xml_local_name(std::string_view qualified_name) noexcept {
    const auto separator = qualified_name.rfind(':');
    return separator == std::string_view::npos ? qualified_name : qualified_name.substr(separator + 1U);
}

[[nodiscard]] bool parse_xmp_guid(std::string_view value, std::string& guid) {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' ||
                              value.front() == '\r' || value.front() == '\n')) value.remove_prefix(1U);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t' ||
                              value.back() == '\r' || value.back() == '\n')) value.remove_suffix(1U);
    if (value.size() != 32U) return false;
    guid.clear();
    guid.reserve(value.size());
    for (const auto character : value) {
        if (!((character >= '0' && character <= '9') || (character >= 'a' && character <= 'f') ||
              (character >= 'A' && character <= 'F'))) {
            guid.clear();
            return false;
        }
        guid.push_back(character >= 'a' && character <= 'f' ? static_cast<char>(character - 'a' + 'A') : character);
    }
    return true;
}

[[nodiscard]] ExtendedXmpReference find_extended_xmp_reference(std::string_view packet,
                                                               std::stop_token cancellation) {
    ExtendedXmpReference reference;
    if (packet.empty() || packet.size() > kShareCheckMaximumPdfXmpBytes || cancellation.stop_requested() ||
        contains_ascii_case_insensitive(packet, "<!doctype") || contains_ascii_case_insensitive(packet, "<!entity")) {
        reference.valid = false;
        return reference;
    }
    pugi::xml_document document;
    XmlDocumentWiper wipe_document(document);
    const auto parsed = document.load_buffer(packet.data(), packet.size(), pugi::parse_default | pugi::parse_ws_pcdata,
                                             pugi::encoding_auto);
    if (!parsed) {
        reference.valid = false;
        return reference;
    }
    struct PendingNode {
        pugi::xml_node node;
        std::size_t depth{};
    };
    std::vector<PendingNode> pending{{document, 0U}};
    std::size_t visited = 0U;
    std::size_t visited_attributes = 0U;
    const auto accept_guid = [&](std::string_view value) {
        std::string candidate;
        if (!parse_xmp_guid(value, candidate)) {
            reference.valid = false;
            return;
        }
        if (!reference.guid.empty() && reference.guid != candidate) {
            reference.valid = false;
            return;
        }
        reference.guid = std::move(candidate);
        reference.present = true;
    };
    while (!pending.empty()) {
        if (cancellation.stop_requested() || ++visited > kShareCheckMaximumPdfXmlNodes) {
            reference.valid = false;
            return reference;
        }
        const auto current = pending.back();
        pending.pop_back();
        if (current.depth > 64U) {
            reference.valid = false;
            return reference;
        }
        const auto node = current.node;
        for (auto attribute = node.first_attribute(); attribute; attribute = attribute.next_attribute()) {
            if (++visited_attributes > kShareCheckMaximumPdfXmlNodes) {
                reference.valid = false;
                return reference;
            }
            if (xml_local_name(attribute.name()) == "HasExtendedXMP") accept_guid(attribute.value());
        }
        if (node.type() == pugi::node_element && xml_local_name(node.name()) == "HasExtendedXMP")
            accept_guid(node.child_value());
        for (auto child = node.last_child(); child; child = child.previous_sibling())
            pending.push_back({child, current.depth + 1U});
    }
    return reference;
}

[[nodiscard]] RasterXmpExtraction extract_jpeg_xmp(std::span<const std::uint8_t> bytes,
                                                   std::stop_token cancellation) {
    RasterXmpExtraction extraction;
    constexpr std::string_view standard_header{"http://ns.adobe.com/xap/1.0/\0", 29U};
    constexpr std::string_view extended_header{"http://ns.adobe.com/xmp/extension/\0", 35U};
    constexpr std::size_t maximum_extended_chunks = 4'096U;
    bool has_extended_chunks = false;
    std::size_t extended_chunk_count = 0U;
    std::string extended_guid;
    std::optional<std::size_t> extended_total_size;
    std::vector<std::uint8_t> extended_data;
    SensitiveBytesWiper wipe_extended_data(extended_data);
    std::vector<std::uint8_t> extended_coverage;
    std::string expected_extended_guid;
    bool expected_extended_reference = false;
    bool extended_assembly_valid = true;
    if (bytes.size() < 2U || bytes[0U] != 0xffU || bytes[1U] != 0xd8U) {
        extraction.complete = false;
        return extraction;
    }
    std::size_t offset = 2U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested() || bytes[offset] != 0xffU) {
            extraction.complete = false;
            break;
        }
        while (offset < bytes.size() && bytes[offset] == 0xffU) ++offset;
        if (offset >= bytes.size()) {
            extraction.complete = false;
            break;
        }
        const auto marker = bytes[offset++];
        if (marker == 0xd9U || marker == 0xdaU) break;
        if (marker == 0x01U || (marker >= 0xd0U && marker <= 0xd7U)) continue;
        if (offset > bytes.size() || bytes.size() - offset < 2U) {
            extraction.complete = false;
            break;
        }
        const auto segment_length = static_cast<std::size_t>(
            (static_cast<std::uint16_t>(bytes[offset]) << 8U) | bytes[offset + 1U]);
        if (segment_length < 2U || segment_length > bytes.size() - offset) {
            extraction.complete = false;
            break;
        }
        const std::size_t payload_offset = offset + 2U;
        const std::size_t payload_length = segment_length - 2U;
        const auto payload = bytes.subspan(payload_offset, payload_length);
        if (marker == 0xe1U && bytes_at(payload, 0U, standard_header)) {
            const std::string_view packet(reinterpret_cast<const char*>(payload.data() + standard_header.size()),
                                          payload.size() - standard_header.size());
            const auto reference = find_extended_xmp_reference(packet, cancellation);
            if (!reference.valid) extraction.complete = false;
            if (reference.present) {
                expected_extended_reference = true;
                if (!expected_extended_guid.empty() && expected_extended_guid != reference.guid)
                    extraction.complete = false;
                else
                    expected_extended_guid = reference.guid;
            }
            append_decoded_xmp_packet(extraction, packet, cancellation);
        } else if (marker == 0xe1U && bytes_at(payload, 0U, extended_header)) {
            extraction.present = true;
            has_extended_chunks = true;
            if (++extended_chunk_count > maximum_extended_chunks || payload.size() < 75U ||
                payload.size() - 75U > kShareCheckMaximumPdfXmpBytes) {
                extraction.complete = false;
                extended_assembly_valid = false;
            } else {
                const auto guid_bytes = payload.subspan(35U, 32U);
                std::string chunk_guid;
                const std::string_view raw_guid(reinterpret_cast<const char*>(guid_bytes.data()), guid_bytes.size());
                if (!parse_xmp_guid(raw_guid, chunk_guid)) {
                    extraction.complete = false;
                    extended_assembly_valid = false;
                } else {
                    // Extended APP1 payloads store the GUID, full packet length and packet offset
                    // before each bounded data slice; slices may arrive in any order.
                    const auto total_size = static_cast<std::size_t>(read_u32_be(
                        std::span<const std::uint8_t>(payload.data(), payload.size()), 67U));
                    const auto chunk_offset = static_cast<std::size_t>(read_u32_be(
                        std::span<const std::uint8_t>(payload.data(), payload.size()), 71U));
                    const auto chunk_data = payload.subspan(75U);
                    if (total_size == 0U || total_size > kShareCheckMaximumPdfXmpBytes ||
                        chunk_offset > total_size || chunk_data.size() > total_size - chunk_offset ||
                        (!extended_guid.empty() && extended_guid != chunk_guid) ||
                        (extended_total_size && *extended_total_size != total_size)) {
                        extraction.complete = false;
                        extended_assembly_valid = false;
                    } else {
                        if (extended_guid.empty()) {
                            extended_guid = std::move(chunk_guid);
                            extended_total_size = total_size;
                            extended_data.resize(total_size);
                            extended_coverage.resize(total_size);
                        }
                        for (std::size_t index = 0U; index < chunk_data.size(); ++index) {
                            const auto position = chunk_offset + index;
                            if (extended_coverage[position] != 0U && extended_data[position] != chunk_data[index]) {
                                extraction.complete = false;
                                extended_assembly_valid = false;
                                break;
                            }
                            extended_data[position] = chunk_data[index];
                            extended_coverage[position] = 1U;
                        }
                    }
                }
            }
        }
        offset += segment_length;
    }
    if (expected_extended_reference && !has_extended_chunks) extraction.complete = false;
    if (has_extended_chunks) {
        const bool all_bytes_present = extended_total_size &&
            std::all_of(extended_coverage.begin(), extended_coverage.end(), [](std::uint8_t value) { return value != 0U; });
        if (!all_bytes_present || (expected_extended_reference && expected_extended_guid != extended_guid)) {
            extraction.complete = false;
            extended_assembly_valid = false;
        }
        if (extended_assembly_valid && all_bytes_present) {
            append_decoded_xmp_packet(extraction,
                {reinterpret_cast<const char*>(extended_data.data()), extended_data.size()}, cancellation);
        }
        wipe_bytes(extended_coverage);
    }
    return extraction;
}

[[nodiscard]] RasterXmpExtraction extract_png_xmp(std::span<const std::uint8_t> bytes,
                                                  std::stop_token cancellation) {
    RasterXmpExtraction extraction;
    constexpr std::array<std::uint8_t, 8U> signature{0x89U, 0x50U, 0x4eU, 0x47U, 0x0dU, 0x0aU, 0x1aU, 0x0aU};
    if (bytes.size() < signature.size() || !std::equal(signature.begin(), signature.end(), bytes.begin())) {
        extraction.complete = false;
        return extraction;
    }
    std::size_t offset = signature.size();
    while (offset < bytes.size()) {
        if (cancellation.stop_requested() || bytes.size() - offset < 12U) {
            extraction.complete = false;
            break;
        }
        const auto length = static_cast<std::size_t>(read_u32_be(bytes, offset));
        const auto type_offset = offset + 4U;
        const auto data_offset = offset + 8U;
        if (length > bytes.size() - data_offset || bytes.size() - data_offset - length < 4U) {
            extraction.complete = false;
            break;
        }
        if (bytes_at(bytes, type_offset, "iTXt")) {
            const auto chunk = bytes.subspan(data_offset, length);
            const auto keyword_end = std::find(chunk.begin(), chunk.end(), static_cast<std::uint8_t>(0U));
            if (keyword_end == chunk.end()) {
                extraction.complete = false;
            } else {
                const std::size_t keyword_size = static_cast<std::size_t>(keyword_end - chunk.begin());
                const std::string_view keyword(reinterpret_cast<const char*>(chunk.data()), keyword_size);
                if (keyword == "XML:com.adobe.xmp") {
                    extraction.present = true;
                    const std::size_t fields_offset = keyword_size + 1U;
                    if (fields_offset + 2U > chunk.size()) {
                        extraction.complete = false;
                    } else {
                        const auto compressed = chunk[fields_offset];
                        const auto method = chunk[fields_offset + 1U];
                        std::size_t text_offset = fields_offset + 2U;
                        const auto skip_null_terminated = [&](std::size_t& cursor) {
                            while (cursor < chunk.size() && chunk[cursor] != 0U) ++cursor;
                            if (cursor >= chunk.size()) return false;
                            ++cursor;
                            return true;
                        };
                        if ((compressed > 1U || method != 0U) ||
                            !skip_null_terminated(text_offset) || !skip_null_terminated(text_offset)) {
                            extraction.complete = false;
                        } else {
                            const auto packet = chunk.subspan(text_offset);
                            if (compressed == 0U) {
                                append_decoded_xmp_packet(extraction,
                                    {reinterpret_cast<const char*>(packet.data()), packet.size()}, cancellation);
                            } else {
                                std::string inflated;
                                SensitiveStringWiper wipe_inflated(inflated);
                                if (!inflate_bounded_xmp_packet(packet, inflated, cancellation)) {
                                    extraction.complete = false;
                                } else {
                                    append_decoded_xmp_packet(extraction, inflated, cancellation);
                                }
                            }
                        }
                    }
                }
            }
        }
        offset = data_offset + length + 4U;
        if (bytes_at(bytes, type_offset, "IEND")) break;
    }
    return extraction;
}

[[nodiscard]] RasterXmpExtraction extract_webp_xmp(std::span<const std::uint8_t> bytes,
                                                   std::stop_token cancellation) {
    RasterXmpExtraction extraction;
    if (bytes.size() < 12U || !bytes_at(bytes, 0U, "RIFF") || !bytes_at(bytes, 8U, "WEBP") ||
        static_cast<std::size_t>(read_u32_le(bytes, 4U)) != bytes.size() - 8U) {
        extraction.complete = false;
        return extraction;
    }
    std::size_t offset = 12U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested() || bytes.size() - offset < 8U) {
            extraction.complete = false;
            break;
        }
        const auto length = static_cast<std::size_t>(read_u32_le(bytes, offset + 4U));
        const auto data_offset = offset + 8U;
        const auto padding = length & 1U;
        if (length > bytes.size() - data_offset || padding > bytes.size() - data_offset - length) {
            extraction.complete = false;
            break;
        }
        if (bytes_at(bytes, offset, "XMP ")) {
            extraction.present = true;
            const auto packet = bytes.subspan(data_offset, length);
            append_decoded_xmp_packet(extraction,
                {reinterpret_cast<const char*>(packet.data()), packet.size()}, cancellation);
        }
        offset = data_offset + length + padding;
    }
    return extraction;
}

[[nodiscard]] RasterXmpExtraction extract_raster_xmp(std::string_view extension,
                                                     std::span<const std::uint8_t> bytes,
                                                     std::stop_token cancellation) {
    if (extension == ".jpg" || extension == ".jpeg") return extract_jpeg_xmp(bytes, cancellation);
    if (extension == ".png") return extract_png_xmp(bytes, cancellation);
    if (extension == ".webp") return extract_webp_xmp(bytes, cancellation);
    return {};
}

void append_utf8_codepoint(std::string& output, std::uint32_t value) {
    if (value <= 0x7fU) {
        output.push_back(static_cast<char>(value));
    } else if (value <= 0x7ffU) {
        output.push_back(static_cast<char>(0xc0U | (value >> 6U)));
        output.push_back(static_cast<char>(0x80U | (value & 0x3fU)));
    } else if (value <= 0xffffU) {
        output.push_back(static_cast<char>(0xe0U | (value >> 12U)));
        output.push_back(static_cast<char>(0x80U | ((value >> 6U) & 0x3fU)));
        output.push_back(static_cast<char>(0x80U | (value & 0x3fU)));
    } else {
        output.push_back(static_cast<char>(0xf0U | (value >> 18U)));
        output.push_back(static_cast<char>(0x80U | ((value >> 12U) & 0x3fU)));
        output.push_back(static_cast<char>(0x80U | ((value >> 6U) & 0x3fU)));
        output.push_back(static_cast<char>(0x80U | (value & 0x3fU)));
    }
}

[[nodiscard]] bool decode_utf16_text(std::string_view bytes, std::string& output) {
    if (bytes.size() < 2U || (bytes.size() - 2U) % 2U != 0U) return false;
    const bool big_endian = static_cast<unsigned char>(bytes[0]) == 0xfeU;
    const auto unit_at = [&](std::size_t offset) {
        const auto first = static_cast<unsigned char>(bytes[offset]);
        const auto second = static_cast<unsigned char>(bytes[offset + 1U]);
        return big_endian ? static_cast<std::uint16_t>((first << 8U) | second)
                          : static_cast<std::uint16_t>(first | (second << 8U));
    };
    output.clear();
    output.reserve(bytes.size());
    for (std::size_t offset = 2U; offset < bytes.size(); offset += 2U) {
        std::uint32_t value = unit_at(offset);
        if (value == 0U || (value < 0x20U && value != '\t' && value != '\n' && value != '\r')) return false;
        if (value >= 0xd800U && value <= 0xdbffU) {
            if (offset + 3U >= bytes.size()) return false;
            const std::uint32_t low = unit_at(offset + 2U);
            if (low < 0xdc00U || low > 0xdfffU) return false;
            value = 0x10000U + ((value - 0xd800U) << 10U) + (low - 0xdc00U);
            offset += 2U;
        } else if (value >= 0xdc00U && value <= 0xdfffU) {
            return false;
        }
        append_utf8_codepoint(output, value);
        if (output.size() > kShareCheckMaximumPdfAttachmentBytes) return false;
    }
    return true;
}

[[nodiscard]] bool decode_utf32_text(std::string_view bytes, std::string& output) {
    if (bytes.size() < 4U || (bytes.size() - 4U) % 4U != 0U) return false;
    const bool big_endian = static_cast<unsigned char>(bytes[0]) == 0x00U;
    const auto codepoint_at = [&](std::size_t offset) {
        const auto first = static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset]));
        const auto second = static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 1U]));
        const auto third = static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 2U]));
        const auto fourth = static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[offset + 3U]));
        return big_endian ? (first << 24U) | (second << 16U) | (third << 8U) | fourth
                          : first | (second << 8U) | (third << 16U) | (fourth << 24U);
    };
    output.clear();
    output.reserve(bytes.size());
    for (std::size_t offset = 4U; offset < bytes.size(); offset += 4U) {
        const auto value = codepoint_at(offset);
        if (value == 0U || (value < 0x20U && value != '\t' && value != '\n' && value != '\r') ||
            value > 0x10ffffU || (value >= 0xd800U && value <= 0xdfffU)) return false;
        append_utf8_codepoint(output, value);
    }
    return true;
}

[[nodiscard]] bool valid_attachment_utf8(std::string_view text) noexcept {
    std::size_t offset = 0U;
    while (offset < text.size()) {
        const auto first = static_cast<unsigned char>(text[offset]);
        if (first == 0U || (first < 0x20U && first != '\t' && first != '\n' && first != '\r' && first != '\f'))
            return false;
        std::size_t length = 0U;
        std::uint32_t value = 0U;
        if (first < 0x80U) { length = 1U; value = first; }
        else if ((first & 0xe0U) == 0xc0U) { length = 2U; value = first & 0x1fU; }
        else if ((first & 0xf0U) == 0xe0U) { length = 3U; value = first & 0x0fU; }
        else if ((first & 0xf8U) == 0xf0U) { length = 4U; value = first & 0x07U; }
        else return false;
        if (length > text.size() - offset) return false;
        for (std::size_t index = 1U; index < length; ++index) {
            const auto continuation = static_cast<unsigned char>(text[offset + index]);
            if ((continuation & 0xc0U) != 0x80U) return false;
            value = (value << 6U) | (continuation & 0x3fU);
        }
        if ((length == 2U && value < 0x80U) || (length == 3U && value < 0x800U) ||
            (length == 4U && value < 0x10000U) || value > 0x10ffffU ||
            (value >= 0xd800U && value <= 0xdfffU)) return false;
        offset += length;
    }
    return true;
}

[[nodiscard]] bool supported_text_attachment(const QPDFObjectHandle& stream) {
    const auto subtype = stream.getDict().getKey("/Subtype");
    if (!subtype.isName()) return false;
    const auto name = subtype.getName();
    return contains_ascii_case_insensitive(name, "text#2fplain") ||
           contains_ascii_case_insensitive(name, "text/plain") ||
           contains_ascii_case_insensitive(name, "text#2fcsv") ||
           contains_ascii_case_insensitive(name, "text/csv") ||
           contains_ascii_case_insensitive(name, "text#2ftab-separated-values") ||
           contains_ascii_case_insensitive(name, "text/tab-separated-values");
}

[[nodiscard]] bool decode_supported_attachment(const QPDFObjectHandle& stream, std::string& output) {
    wipe_string(output);
    if (!stream.isStream() || !supported_text_attachment(stream)) return false;
    const auto dictionary = stream.getDict();
    const auto declared_length = dictionary.getKey("/Length");
    if (!declared_length.isInteger() || declared_length.getIntValue() < 0 ||
        static_cast<std::uint64_t>(declared_length.getIntValue()) > kShareCheckMaximumPdfAttachmentBytes)
        return false;
    const auto parameters = dictionary.getKey("/Params");
    if (!parameters.isNull() && !parameters.isDictionary()) return false;
    if (parameters.isDictionary()) {
        const auto declared_size = parameters.getKey("/Size");
        if (!declared_size.isNull() &&
            (!declared_size.isInteger() || declared_size.getIntValue() < 0 ||
             static_cast<std::uint64_t>(declared_size.getIntValue()) > kShareCheckMaximumPdfAttachmentBytes))
            return false;
    }
    std::string encoded;
    SensitiveStringWiper wipe_encoded(encoded);
    if (!read_bounded_qpdf_text_stream(stream, kShareCheckMaximumPdfAttachmentBytes, encoded)) {
        return false;
    }
    if (encoded.empty()) return true;
    const std::string_view bytes(encoded);
    const bool utf32 = bytes.size() >= 4U &&
        ((static_cast<unsigned char>(bytes[0]) == 0x00U &&
          static_cast<unsigned char>(bytes[1]) == 0x00U &&
          static_cast<unsigned char>(bytes[2]) == 0xfeU &&
          static_cast<unsigned char>(bytes[3]) == 0xffU) ||
         (static_cast<unsigned char>(bytes[0]) == 0xffU &&
          static_cast<unsigned char>(bytes[1]) == 0xfeU &&
          static_cast<unsigned char>(bytes[2]) == 0x00U &&
          static_cast<unsigned char>(bytes[3]) == 0x00U));
    const bool utf16 = bytes.size() >= 2U &&
        ((static_cast<unsigned char>(bytes[0]) == 0xfeU && static_cast<unsigned char>(bytes[1]) == 0xffU) ||
         (static_cast<unsigned char>(bytes[0]) == 0xffU && static_cast<unsigned char>(bytes[1]) == 0xfeU));
    bool decoded = false;
    if (utf32) {
        decoded = decode_utf32_text(bytes, output);
    } else if (utf16) {
        decoded = decode_utf16_text(bytes, output);
    } else if (valid_attachment_utf8(bytes)) {
        output.assign(bytes);
        decoded = true;
    }
    if (!decoded) wipe_string(output);
    return decoded;
}

void inspect_pdf_page_annotations(const QPDFObjectHandle& page, PdfSurfaceBudget& budget,
                                 std::stop_token cancellation) {
    const auto annotations = page.getKey("/Annots");
    if (annotations.isNull()) return;
    if (!annotations.isArray()) {
        budget.structure_complete = false;
        return;
    }
    const int count = annotations.getArrayNItems();
    constexpr std::size_t maximum_annotations = 4'096U;
    if (count < 0 || static_cast<std::size_t>(count) > maximum_annotations -
                         std::min(maximum_annotations, budget.annotation_count)) {
        budget.structure_complete = false;
        return;
    }
    for (int index = 0; index < count; ++index) {
        if (!budget.take_tree_node(cancellation)) return;
        ++budget.annotation_count;
        const auto annotation = annotations.getArrayItem(index);
        if (!annotation.isDictionary()) {
            budget.structure_complete = false;
            continue;
        }
        const auto subtype = annotation.getKey("/Subtype");
        if (subtype.isName() && subtype.getName() == "/FileAttachment") {
            const auto file_spec = annotation.getKey("/FS");
            if (file_spec.isDictionary() && file_spec.getKey("/EF").isDictionary())
                budget.record_attachment(file_spec);
            else {
                budget.structure_complete = false;
                budget.attachment_content_complete = false;
            }
        }
        const auto contents = annotation.getKey("/Contents");
        const auto title = annotation.getKey("/T");
        const auto subject = annotation.getKey("/Subj");
        const bool has_comment_text = contents.isString() || title.isString() || subject.isString();
        if (has_comment_text) budget.comments_present = true;
        bool text_complete = true;
        for (const auto* item : {&contents, &title, &subject}) {
            if (!item->isNull() && !item->isString()) {
                text_complete = false;
                continue;
            }
            auto text = pdf_text_value(*item, kShareCheckMaximumTextSurfaceBytes, text_complete);
            if (!text.empty()) {
                const bool note = subtype.isName() && subtype.getName() == "/Text";
                budget.append_surface(text, note ? ShareCheckTextSource::comment : ShareCheckTextSource::annotation,
                                      "pdf_annotation_");
                wipe_string(text);
            }
        }
        if (!text_complete) budget.structure_complete = false;
    }
}

void inspect_pdf_page_tree(const QPDFObjectHandle& node, PdfSurfaceBudget& budget,
                           std::set<PdfObjectIdentity>& visited, std::vector<QPDFObjectHandle>& pages,
                           std::size_t depth, std::size_t maximum_pages, std::stop_token cancellation) {
    if (depth > 64U || !budget.take_tree_node(cancellation) || !node.isDictionary()) {
        budget.structure_complete = false;
        budget.attachment_content_complete = false;
        return;
    }
    const auto identity = pdf_identity(node);
    if (identity.first > 0 && !visited.insert(identity).second) {
        budget.structure_complete = false;
        budget.attachment_content_complete = false;
        return;
    }
    const auto type = node.getKey("/Type");
    if (type.isName() && type.getName() == "/Page") {
        if (pages.size() >= maximum_pages) {
            budget.structure_complete = false;
            budget.attachment_content_complete = false;
            return;
        }
        pages.push_back(node);
        inspect_pdf_page_annotations(node, budget, cancellation);
        return;
    }
    if (!type.isName() || type.getName() != "/Pages") {
        budget.structure_complete = false;
        budget.attachment_content_complete = false;
        return;
    }
    const auto kids = node.getKey("/Kids");
    if (!kids.isArray()) {
        budget.structure_complete = false;
        budget.attachment_content_complete = false;
        return;
    }
    const int count = kids.getArrayNItems();
    if (count < 0 || static_cast<std::size_t>(count) > maximum_pages) {
        budget.structure_complete = false;
        budget.attachment_content_complete = false;
        return;
    }
    for (int index = 0; index < count; ++index) {
        if (cancellation.stop_requested()) {
            budget.cancelled = true;
            return;
        }
        inspect_pdf_page_tree(kids.getArrayItem(index), budget, visited, pages,
                              depth + 1U, maximum_pages, cancellation);
    }
}

void inspect_pdf_attachment_name_tree(const QPDFObjectHandle& node, PdfSurfaceBudget& budget,
                                     std::set<PdfObjectIdentity>& visited, std::stop_token cancellation,
                                     std::size_t depth = 0U) {
    if (node.isNull()) return;
    if (depth > 64U || !budget.take_tree_node(cancellation) || !node.isDictionary()) {
        budget.structure_complete = false;
        budget.attachment_content_complete = false;
        return;
    }
    const auto identity = pdf_identity(node);
    if (identity.first > 0 && !visited.insert(identity).second) {
        budget.structure_complete = false;
        budget.attachment_content_complete = false;
        return;
    }
    const auto names = node.getKey("/Names");
    if (!names.isNull()) {
        if (!names.isArray()) {
            budget.structure_complete = false;
            budget.attachment_content_complete = false;
        } else {
            const int count = names.getArrayNItems();
            if (count < 0 || count > 8'192 || (count % 2) != 0) {
                budget.structure_complete = false;
                budget.attachment_content_complete = false;
            } else {
                for (int index = 1; index < count; index += 2) {
                    if (cancellation.stop_requested()) {
                        budget.cancelled = true;
                        return;
                    }
                    const auto file_spec = names.getArrayItem(index);
                    if (file_spec.isDictionary() && file_spec.getKey("/EF").isDictionary()) {
                        budget.record_attachment(file_spec);
                    } else {
                        budget.structure_complete = false;
                        budget.attachment_content_complete = false;
                    }
                }
            }
        }
    }
    const auto kids = node.getKey("/Kids");
    if (!kids.isNull()) {
        if (!kids.isArray() || kids.getArrayNItems() > 4'096) {
            budget.structure_complete = false;
            budget.attachment_content_complete = false;
            return;
        }
        const int count = kids.getArrayNItems();
        for (int index = 0; index < count; ++index)
            inspect_pdf_attachment_name_tree(kids.getArrayItem(index), budget, visited, cancellation, depth + 1U);
    }
}

void inspect_pdf_attachment_contents(PdfSurfaceBudget& budget, std::stop_token cancellation) {
    std::set<PdfObjectIdentity> inspected_streams;
    for (std::size_t attachment_index = 0U; attachment_index < budget.attachment_specs.size(); ++attachment_index) {
        if (cancellation.stop_requested()) {
            budget.cancelled = true;
            return;
        }
        const auto file_spec = budget.attachment_specs[attachment_index];
        const auto dictionary = file_spec.isStream() ? file_spec.getDict() : file_spec;
        const auto embedded_files = dictionary.isDictionary() ? dictionary.getKey("/EF") : QPDFObjectHandle::newNull();
        if (!embedded_files.isDictionary()) {
            budget.structure_complete = false;
            budget.attachment_content_complete = false;
            continue;
        }
        const auto keys = embedded_files.getKeys();
        if (keys.empty() || keys.size() > 8U) {
            budget.structure_complete = false;
            budget.attachment_content_complete = false;
            continue;
        }
        for (const auto& key : keys) {
            if (cancellation.stop_requested()) {
                budget.cancelled = true;
                return;
            }
            const auto stream = embedded_files.getKey(key);
            if (!stream.isStream()) {
                budget.structure_complete = false;
                budget.attachment_content_complete = false;
                continue;
            }
            const auto identity = pdf_identity(stream);
            if (identity.first > 0 && !inspected_streams.insert(identity).second) continue;

            std::string decoded;
            SensitiveStringWiper wipe_decoded(decoded);
            if (!decode_supported_attachment(stream, decoded)) {
                budget.structure_complete = false;
                budget.attachment_content_complete = false;
                wipe_string(decoded);
                continue;
            }
            if (!decoded.empty()) {
                const auto previous_surfaces = budget.aggregate_surfaces;
                budget.append_surface(decoded, ShareCheckTextSource::embedded_attachment, "pdf_attachment_");
                if (budget.aggregate_surfaces == previous_surfaces) budget.structure_complete = false;
                if (budget.aggregate_surfaces == previous_surfaces) budget.attachment_content_complete = false;
            }
            wipe_string(decoded);
        }
    }
}

[[nodiscard]] bool inspect_pdf_xmp_stream(const QPDFObjectHandle& metadata_stream, PdfSurfaceBudget& budget,
                                          std::stop_token cancellation) {
    if (!metadata_stream.isStream()) return false;
    const auto dictionary = metadata_stream.getDict();
    const auto declared_length = dictionary.getKey("/Length");
    if (!declared_length.isInteger() || declared_length.getIntValue() < 0 ||
        static_cast<std::uint64_t>(declared_length.getIntValue()) > kShareCheckMaximumPdfXmpBytes)
        return false;
    std::string packet;
    SensitiveStringWiper wipe_packet(packet);
    if (!read_bounded_qpdf_text_stream(metadata_stream, kShareCheckMaximumPdfXmpBytes, packet) ||
        cancellation.stop_requested()) {
        budget.metadata_complete = false;
        return false;
    }
    std::string decoded_values;
    SensitiveStringWiper wipe_values(decoded_values);
    const bool parsed = decode_xmp_values(packet, decoded_values, cancellation);
    if (parsed && !cancellation.stop_requested()) budget.append_xmp_values(decoded_values);
    else budget.metadata_complete = false;
    return parsed && !cancellation.stop_requested();
}

[[nodiscard]] bool inspect_pdf_sensitive_surfaces(std::span<const std::uint8_t> bytes, OwnedFile& file,
                                                  const ShareCheckExtractionOptions& options,
                                                  std::size_t& aggregate_metadata_fields,
                                                  std::size_t& aggregate_text_bytes,
                                                  std::size_t& aggregate_text_surfaces,
                                                  std::size_t expected_pages,
                                                  std::stop_token cancellation) {
    PdfSurfaceBudget budget(file, options, aggregate_metadata_fields, aggregate_text_bytes,
                            aggregate_text_surfaces);
    bool parsed = false;
    try {
        QPDF pdf;
        pdf.processMemoryFile("Nudglet Share Check local PDF", reinterpret_cast<const char*>(bytes.data()),
                              bytes.size());
        parsed = true;
        const auto trailer = pdf.getTrailer();
        const auto information = trailer.getKey("/Info");
        if (!information.isNull()) {
            if (!information.isDictionary()) {
                budget.metadata_complete = false;
            } else {
                for (const auto& key : information.getKeys()) {
                    if (cancellation.stop_requested()) {
                        budget.cancelled = true;
                        break;
                    }
                    const auto value = information.getKey(key);
                    if (key == "/Title" || key == "/Subject" || key == "/Keywords" ||
                        contains_ascii_case_insensitive(key, "comment")) budget.comments_present = true;
                    budget.append_metadata(key, value);
                }
            }
        }
        const auto root = pdf.getRoot();
        const auto metadata_stream = root.getKey("/Metadata");
        std::set<PdfObjectIdentity> inspected_xmp_streams;
        if (!metadata_stream.isNull()) {
            budget.hidden_metadata_present = true;
            const auto identity = pdf_identity(metadata_stream);
            if (identity.first > 0) inspected_xmp_streams.insert(identity);
            if (!inspect_pdf_xmp_stream(metadata_stream, budget, cancellation)) {
                budget.metadata_complete = false;
                budget.xmp_values_complete = false;
            }
        }
        constexpr std::size_t maximum_pdf_objects_for_xmp = 65'536U;
        const int pdf_object_count = pdf.getObjectCount();
        if (pdf_object_count < 0 || static_cast<std::size_t>(pdf_object_count) > maximum_pdf_objects_for_xmp) {
            budget.metadata_complete = false;
            budget.xmp_values_complete = false;
        } else {
            for (const auto& object : pdf.getAllObjects()) {
                if (cancellation.stop_requested()) {
                    budget.cancelled = true;
                    break;
                }
                if (!object.isStream() || !object.getDict().getKey("/Type").isNameAndEquals("/Metadata")) continue;
                const auto identity = pdf_identity(object);
                if (identity.first > 0 && !inspected_xmp_streams.insert(identity).second) continue;
                budget.hidden_metadata_present = true;
                if (!inspect_pdf_xmp_stream(object, budget, cancellation)) {
                    budget.metadata_complete = false;
                    budget.xmp_values_complete = false;
                }
            }
        }
        const auto names = root.getKey("/Names");
        if (!names.isNull() && !names.isDictionary()) {
            budget.structure_complete = false;
            budget.attachment_content_complete = false;
        }
        const auto embedded_files = names.isDictionary() ? names.getKey("/EmbeddedFiles") : QPDFObjectHandle::newNull();
        std::set<PdfObjectIdentity> visited_name_nodes;
        if (!embedded_files.isNull())
            inspect_pdf_attachment_name_tree(embedded_files, budget, visited_name_nodes, cancellation);
        const auto associated_files = root.getKey("/AF");
        if (!associated_files.isNull()) {
            if (!associated_files.isArray() || associated_files.getArrayNItems() > 4'096) {
                budget.structure_complete = false;
                budget.attachment_content_complete = false;
            } else {
                const int count = associated_files.getArrayNItems();
                for (int index = 0; index < count; ++index) {
                    const auto file_spec = associated_files.getArrayItem(index);
                    if (file_spec.isDictionary() && file_spec.getKey("/EF").isDictionary())
                        budget.record_attachment(file_spec);
                    else {
                        budget.structure_complete = false;
                        budget.attachment_content_complete = false;
                    }
                }
            }
        }

        std::vector<QPDFObjectHandle> pages;
        std::set<PdfObjectIdentity> visited_pages;
        inspect_pdf_page_tree(root.getKey("/Pages"), budget, visited_pages, pages,
                              0U, options.maximum_pages_per_pdf, cancellation);
        if (pages.size() != expected_pages) budget.structure_complete = false;
        inspect_pdf_attachment_contents(budget, cancellation);
    } catch (const std::exception&) {
        parsed = false;
        budget.metadata_complete = false;
        budget.structure_complete = false;
        budget.xmp_values_complete = false;
        budget.attachment_content_complete = false;
    } catch (...) {
        parsed = false;
        budget.metadata_complete = false;
        budget.structure_complete = false;
        budget.xmp_values_complete = false;
        budget.attachment_content_complete = false;
    }
    if (budget.cancelled || cancellation.stop_requested()) return false;
    file.structure.comments_present = budget.comments_present;
    file.structure.gps_metadata_present = budget.gps_metadata_present;
    file.structure.embedded_attachment_count = std::min<std::size_t>(budget.embedded_attachment_count, 4'096U);
    file.structure.hidden_metadata_present = budget.hidden_metadata_present;
    // PDFium supplies visible page text, but this parser does not classify invisible text-rendering
    // operators or clipped/occluded content. Keep hidden-text coverage incomplete unconditionally.
    file.structure.hidden_text_present = false;
    file.structure.metadata_inspection_complete = parsed && budget.metadata_complete;
    file.xmp_values_complete = budget.xmp_values_complete;
    file.attachment_content_complete = budget.attachment_content_complete;
    file.structure.structure_inspection_complete = parsed && budget.structure_complete;
    return parsed && !budget.cancelled;
}

struct FileRead {
    std::vector<std::uint8_t> bytes;
};

struct FileReadWiper {
    std::vector<std::uint8_t>& bytes;
    ~FileReadWiper() { wipe_bytes(bytes); }
};

[[nodiscard]] OperationResult<FileRead> read_bounded_no_follow(const std::filesystem::path& path,
                                                                std::size_t maximum_bytes,
                                                                std::stop_token cancellation) {
    if (path.empty() || !path.is_absolute() || maximum_bytes == 0U)
        return fail(OperationErrorCode::invalid_input, "The selected local file path or read limit is invalid.");
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return fail(OperationErrorCode::io_error, "A selected local file could not be opened safely.");
    BY_HANDLE_FILE_INFORMATION information{};
    LARGE_INTEGER size{};
    const bool valid = GetFileInformationByHandle(handle, &information) != 0 &&
                       (information.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
                       GetFileSizeEx(handle, &size) != 0 && size.QuadPart >= 0 &&
                       static_cast<unsigned long long>(size.QuadPart) <= maximum_bytes;
    if (!valid) {
        CloseHandle(handle);
        return fail(OperationErrorCode::invalid_input, "A selected file is not a bounded ordinary local file.");
    }
    FileRead result;
    result.bytes.resize(static_cast<std::size_t>(size.QuadPart));
    std::size_t offset = 0U;
    while (offset < result.bytes.size()) {
        if (cancellation.stop_requested()) {
            CloseHandle(handle);
            wipe_bytes(result.bytes);
            return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
        }
        const auto remaining = result.bytes.size() - offset;
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, 1U << 20U));
        DWORD read = 0U;
        if (ReadFile(handle, result.bytes.data() + offset, chunk, &read, nullptr) == 0 || read == 0U) {
            CloseHandle(handle);
            wipe_bytes(result.bytes);
            return fail(OperationErrorCode::io_error, "A selected local file could not be read completely.");
        }
        offset += static_cast<std::size_t>(read);
    }
    CloseHandle(handle);
    return result;
#else
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(path.c_str(), flags);
    if (descriptor < 0) return fail(OperationErrorCode::io_error, "A selected local file could not be opened safely.");
    struct stat status {};
    if (::fstat(descriptor, &status) != 0 || !S_ISREG(status.st_mode) || status.st_size < 0 ||
        static_cast<unsigned long long>(status.st_size) > maximum_bytes) {
        ::close(descriptor);
        return fail(OperationErrorCode::invalid_input, "A selected file is not a bounded ordinary local file.");
    }
    FileRead result;
    result.bytes.resize(static_cast<std::size_t>(status.st_size));
    std::size_t offset = 0U;
    while (offset < result.bytes.size()) {
        if (cancellation.stop_requested()) {
            ::close(descriptor);
            wipe_bytes(result.bytes);
            return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
        }
        const auto count = ::read(descriptor, result.bytes.data() + offset,
                                  std::min<std::size_t>(result.bytes.size() - offset, 1U << 20U));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            ::close(descriptor);
            wipe_bytes(result.bytes);
            return fail(OperationErrorCode::io_error, "A selected local file could not be read completely.");
        }
        offset += static_cast<std::size_t>(count);
    }
    ::close(descriptor);
    return result;
#endif
}

[[nodiscard]] OperationResult<std::monostate> write_private_artifact(
    const std::filesystem::path& path, std::span<const std::uint8_t> bytes,
    std::stop_token cancellation) {
    if (path.empty() || !path.is_absolute() || bytes.empty())
        return fail(OperationErrorCode::invalid_input, "A private image artifact could not be staged.");
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return fail(OperationErrorCode::io_error, "A private image artifact could not be created exclusively.");
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            CloseHandle(handle);
            DeleteFileW(path.c_str());
            return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
        }
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD written = 0U;
        if (WriteFile(handle, bytes.data() + offset, chunk, &written, nullptr) == 0 || written == 0U) {
            CloseHandle(handle);
            DeleteFileW(path.c_str());
            return fail(OperationErrorCode::io_error, "A private image artifact could not be written completely.");
        }
        offset += static_cast<std::size_t>(written);
    }
    if (FlushFileBuffers(handle) == 0) {
        CloseHandle(handle);
        DeleteFileW(path.c_str());
        return fail(OperationErrorCode::io_error, "A private image artifact could not be flushed.");
    }
    CloseHandle(handle);
    return std::monostate{};
#else
    int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(path.c_str(), flags, S_IRUSR | S_IWUSR);
    if (descriptor < 0)
        return fail(OperationErrorCode::io_error, "A private image artifact could not be created exclusively.");
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            ::close(descriptor);
            ::unlink(path.c_str());
            return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
        }
        const auto count = ::write(descriptor, bytes.data() + offset,
                                   std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            ::close(descriptor);
            ::unlink(path.c_str());
            return fail(OperationErrorCode::io_error, "A private image artifact could not be written completely.");
        }
        offset += static_cast<std::size_t>(count);
    }
    if (::fsync(descriptor) != 0) {
        ::close(descriptor);
        ::unlink(path.c_str());
        return fail(OperationErrorCode::io_error, "A private image artifact could not be flushed.");
    }
    ::close(descriptor);
    return std::monostate{};
#endif
}

[[nodiscard]] std::string extension_ascii(const std::filesystem::path& path) {
    const auto encoded = path.extension().u8string();
    std::string extension(reinterpret_cast<const char*>(encoded.data()), encoded.size());
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char value) {
        return static_cast<char>(value >= 'A' && value <= 'Z' ? value + ('a' - 'A') : value);
    });
    return extension;
}

[[nodiscard]] bool is_pdf_extension(std::string_view extension) noexcept { return extension == ".pdf"; }

[[nodiscard]] bool is_raster_extension(std::string_view extension) noexcept {
    constexpr std::array<std::string_view, 7U> supported{
        ".png", ".jpg", ".jpeg", ".bmp", ".tif", ".tiff", ".webp",
    };
    return std::find(supported.begin(), supported.end(), extension) != supported.end();
}

[[nodiscard]] bool metadata_audit_extension(std::string_view extension) noexcept {
    return extension == ".jpg" || extension == ".jpeg" || extension == ".png" || extension == ".webp";
}

[[nodiscard]] bool remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] bool safe_language_id(std::string_view value) noexcept {
    if (value.empty() || value.size() > workers::kTesseractOcrWorkerMaximumLanguageBytes) return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char character) {
        return (character >= 'A' && character <= 'Z') || (character >= 'a' && character <= 'z') ||
               (character >= '0' && character <= '9') || character == '_' || character == '-';
    });
}

[[nodiscard]] std::string request_id(std::string_view stage, std::size_t file_index, std::size_t unit_index) {
    return "sharecheck-" + std::string(stage) + "-" + std::to_string(file_index) + "-" +
           std::to_string(unit_index);
}

void wipe_decoded_code(DecodedCode& code) noexcept {
    wipe_string(code.format_name);
    wipe_string(code.text);
    wipe_string(code.symbology_identifier);
    wipe_bytes(code.raw_payload);
    wipe_string(code.interpretation.text);
    if (code.interpretation.url) wipe_string(*code.interpretation.url);
    if (code.interpretation.wifi) {
        wipe_string(code.interpretation.wifi->ssid);
        wipe_string(code.interpretation.wifi->authentication);
        if (code.interpretation.wifi->password) wipe_string(*code.interpretation.wifi->password);
    }
    if (code.interpretation.contact) {
        for (auto& value : code.interpretation.contact->names) wipe_string(value);
        for (auto& value : code.interpretation.contact->phone_numbers) wipe_string(value);
        for (auto& value : code.interpretation.contact->email_addresses) wipe_string(value);
        for (auto& value : code.interpretation.contact->organizations) wipe_string(value);
    }
}

class DecodedCodeWiper final {
  public:
    explicit DecodedCodeWiper(UniversalCodeReaderReport& report) : report_(report) {}
    ~DecodedCodeWiper() {
        for (auto& code : report_.codes) wipe_decoded_code(code);
    }
  private:
    UniversalCodeReaderReport& report_;
};

[[nodiscard]] std::size_t rgb24_bytes(std::uint32_t width, std::uint32_t height,
                                      std::size_t stride) noexcept {
    if (width == 0U || height == 0U || width > kShareCheckMaximumImageDimension ||
        height > kShareCheckMaximumImageDimension || width > std::numeric_limits<std::size_t>::max() / 3U)
        return 0U;
    const auto minimum_stride = static_cast<std::size_t>(width) * 3U;
    if (stride < minimum_stride || height > std::numeric_limits<std::size_t>::max() / stride) return 0U;
    return stride * static_cast<std::size_t>(height);
}

void append_metadata_findings(OwnedFile& file, const ImageMetadataPrivacyAuditorReport& report,
                              std::size_t& aggregate_fields, std::size_t& aggregate_text_bytes,
                              const ShareCheckOptions& inspection) {
    file.structure.metadata_inspection_complete = report.metadata_scan_complete;
    std::size_t index = 0U;
    for (const auto& finding : report.findings) {
        if (index >= kShareCheckMaximumMetadataFields || aggregate_fields >= inspection.maximum_metadata_fields) {
            file.structure.metadata_inspection_complete = false;
            break;
        }
        const auto name = to_string(finding.field);
        if (name.empty()) continue;
        if (name.size() > inspection.maximum_text_bytes -
                              std::min(inspection.maximum_text_bytes, aggregate_text_bytes)) {
            file.structure.metadata_inspection_complete = false;
            break;
        }
        const bool hidden = finding.field == ImageMetadataField::opaque_metadata;
        file.metadata.push_back({"metadata_" + std::to_string(index), std::string(name), {}, hidden});
        ++index;
        ++aggregate_fields;
        aggregate_text_bytes += name.size();
    }
    const auto append_fixed = [&](std::string id, std::string_view name, bool hidden) {
        if (aggregate_fields >= inspection.maximum_metadata_fields ||
            name.size() > inspection.maximum_text_bytes - std::min(inspection.maximum_text_bytes, aggregate_text_bytes)) {
            file.structure.metadata_inspection_complete = false;
            return;
        }
        file.metadata.push_back({std::move(id), std::string(name), {}, hidden});
        ++aggregate_fields;
        aggregate_text_bytes += name.size();
    };
    if (report.gps_item_count > 0U && file.metadata.empty())
        append_fixed("metadata_gps", "gps_coordinates", false);
    if (report.comment_item_count > 0U && file.metadata.empty())
        append_fixed("metadata_comment", "comments_and_authorship", false);
    if (report.opaque_metadata_block_count > 0U && file.metadata.empty())
        append_fixed("metadata_opaque", "opaque_metadata", true);
}

[[nodiscard]] OperationResult<ShareCheckImageAnalysis> analyze_raster(
    const ShareCheckRasterView& raster, const OwnedRaster& owned_raster,
    const ShareCheckExtractionOptions& options, platform::PrivateTemporaryWorkspace* workspace,
    std::stop_token cancellation) {
    if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
    ShareCheckImageAnalysis analysis;
    analysis.ocr_complete = false;
    analysis.qr_analysis_complete = false;
    analysis.face_analysis_complete = false;

    UniversalCodeReaderOptions code_options;
    code_options.maximum_symbols = kUniversalCodeReaderMaximumSymbols;
    code_options.maximum_payload_bytes = kUniversalCodeReaderMaximumPayloadBytes;
    const CodeImageView code_image{raster.rgb24, raster.width, raster.height, raster.row_stride,
                                   CodeImagePixelFormat::rgb24};
    auto code_result = decode_universal_codes(code_image, code_options, cancellation);
    if (auto* codes = std::get_if<UniversalCodeReaderReport>(&code_result)) {
        DecodedCodeWiper wipe(*codes);
        analysis.qr_code_count = codes->codes.size();
        analysis.qr_analysis_complete = !codes->results_truncated;
    } else if (std::get<OperationError>(code_result).code == OperationErrorCode::cancelled ||
               cancellation.stop_requested()) {
        return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
    }

    if (!options.ocr) return analysis;
    if (workspace == nullptr) return analysis;
    std::filesystem::path artifact_path;
    if (owned_raster.worker_artifact) {
        artifact_path = *owned_raster.worker_artifact;
    } else {
        auto allocated = workspace->allocate_file_path(platform::TemporaryArtifactKind::opaque);
        if (const auto* failure = std::get_if<OperationError>(&allocated)) return *failure;
        artifact_path = std::get<std::filesystem::path>(std::move(allocated));
        auto written = write_private_artifact(artifact_path, raster.rgb24, cancellation);
        if (const auto* failure = std::get_if<OperationError>(&written)) return *failure;
    }
    if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");

    workers::TesseractOcrWorkerClient client(options.ocr->worker);
    const double width_points = static_cast<double>(raster.width) * 72.0 /
                                static_cast<double>(options.ocr->dpi);
    const double height_points = static_cast<double>(raster.height) * 72.0 /
                                 static_cast<double>(options.ocr->dpi);
    const SearchablePdfPageGeometry geometry{width_points, height_points, 0U};
    auto recognized = client.recognize_rgb24_page(
        artifact_path, raster.width, raster.height, raster.row_stride,
        options.ocr->dpi, options.ocr->tessdata_directory, geometry,
        options.ocr->selected_languages, std::string(raster.image_id) + "-ocr", {}, cancellation);
    if (const auto* failure = std::get_if<OperationError>(&recognized)) {
        if (failure->code == OperationErrorCode::cancelled || cancellation.stop_requested())
            return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
        return analysis;
    }
    auto& page = std::get<SearchablePdfOcrPage>(recognized);
    analysis.ocr_complete = page.state == SearchablePdfOcrPageState::complete ||
                            page.state == SearchablePdfOcrPageState::no_text;
    if (page.blocks.size() > kShareCheckMaximumOcrBlocksPerImage) analysis.ocr_complete = false;
    const auto block_count = std::min(page.blocks.size(), kShareCheckMaximumOcrBlocksPerImage);
    analysis.ocr_text_blocks.reserve(block_count);
    for (std::size_t index = 0U; index < page.blocks.size(); ++index) {
        if (cancellation.stop_requested()) {
            for (auto& block : page.blocks) wipe_string(block.text);
            for (auto& text : analysis.ocr_text_blocks) wipe_string(text);
            return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
        }
        if (index < block_count) {
            analysis.ocr_text_blocks.push_back(page.blocks[index].text);
            wipe_string(page.blocks[index].text);
        } else {
            wipe_string(page.blocks[index].text);
        }
    }
    return analysis;
}

[[nodiscard]] OperationResult<ShareCheckExtractionReport> inspect_impl(
    std::span<const std::filesystem::path> selected_files, const ShareCheckExtractionOptions& options,
    std::stop_token cancellation) {
    if (selected_files.empty() || selected_files.size() > kShareCheckMaximumFiles ||
        options.maximum_input_bytes == 0U || options.maximum_input_bytes > kShareCheckExtractionMaximumInputBytes ||
        options.maximum_pages_per_pdf == 0U || options.maximum_pages_per_pdf > kShareCheckExtractionMaximumPagesPerPdf ||
        options.maximum_total_pdf_pages == 0U ||
        options.maximum_total_pdf_pages > kShareCheckExtractionMaximumTotalPdfPages ||
        options.maximum_rendered_pages > kShareCheckExtractionMaximumRenderedPages ||
        options.inspection.maximum_text_bytes == 0U ||
        options.inspection.maximum_text_bytes > kShareCheckMaximumTextBytes ||
        options.inspection.maximum_metadata_fields == 0U ||
        options.inspection.maximum_metadata_fields > kShareCheckMaximumMetadataFields ||
        options.inspection.maximum_text_surfaces == 0U ||
        options.inspection.maximum_text_surfaces > kShareCheckMaximumTextSurfaces ||
        options.inspection.maximum_images == 0U || options.inspection.maximum_images > kShareCheckMaximumImages ||
        options.inspection.maximum_image_pixels == 0U ||
        options.inspection.maximum_image_pixels > kShareCheckMaximumImagePixels ||
        options.inspection.maximum_image_bytes == 0U ||
        options.inspection.maximum_image_bytes > kShareCheckMaximumImageBytes ||
        options.inspection.maximum_findings == 0U ||
        options.inspection.maximum_findings > kShareCheckMaximumFindings) {
        return fail(OperationErrorCode::invalid_input, "Share Check selections or extraction limits are outside supported bounds.");
    }
    if (options.ocr) {
        const auto& ocr = *options.ocr;
        if (!ocr.worker.executable.is_absolute() || !ocr.tessdata_directory.is_absolute() ||
            ocr.selected_languages.empty() ||
            ocr.selected_languages.size() > workers::kTesseractOcrWorkerMaximumLanguages ||
            ocr.dpi < 70U || ocr.dpi > 600U ||
            !std::all_of(ocr.selected_languages.begin(), ocr.selected_languages.end(),
                         [](const std::string& language) { return safe_language_id(language); })) {
            return fail(OperationErrorCode::invalid_input, "Optional local OCR settings are outside supported bounds.");
        }
    }
    const bool has_pdf_input = std::any_of(selected_files.begin(), selected_files.end(), [](const auto& path) {
        return is_pdf_extension(extension_ascii(path));
    });
    if (has_pdf_input && (options.pdfium.executable.empty() || !options.pdfium.executable.is_absolute()))
        return fail(OperationErrorCode::invalid_input, "The isolated PDFium worker path is not configured.");

    bool needs_private_workspace = options.ocr.has_value();
    for (const auto& path : selected_files) {
        if (is_pdf_extension(extension_ascii(path))) needs_private_workspace = true;
    }
    std::optional<platform::PrivateTemporaryWorkspace> workspace;
    if (needs_private_workspace) {
        if (options.private_temporary_root.empty() || !options.private_temporary_root.is_absolute())
            return fail(OperationErrorCode::permission_denied,
                        "A secured per-user cache is required for private local image staging.");
        auto created = platform::PrivateTemporaryWorkspace::create(options.private_temporary_root);
        if (const auto* failure = std::get_if<OperationError>(&created)) return *failure;
        workspace.emplace(std::get<platform::PrivateTemporaryWorkspace>(std::move(created)));
    }

    std::vector<OwnedFile> owned_files;
    owned_files.reserve(selected_files.size());
    ShareCheckExtractionReport output;
    output.files.reserve(selected_files.size());
    std::size_t total_pdf_pages = 0U;
    std::size_t total_rendered_pages = 0U;
    std::size_t total_raster_images = 0U;
    std::size_t total_raster_bytes = 0U;
    std::size_t total_raster_pixels = 0U;
    std::size_t total_metadata_fields = 0U;
    std::size_t total_text_bytes = 0U;
    std::size_t total_text_surfaces = 0U;

    for (std::size_t file_index = 0U; file_index < selected_files.size(); ++file_index) {
        if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
        const auto& path = selected_files[file_index];
        if (path.empty() || !path.is_absolute() || remote_path(path))
            return fail(OperationErrorCode::invalid_input, "Every selected input must be an absolute local file path.");
        const auto extension = extension_ascii(path);
        if (!is_pdf_extension(extension) && !is_raster_extension(extension))
            return fail(OperationErrorCode::unsupported, "Share Check supports local PDF and recognized raster-image files only.");

        OwnedFile file;
        file.id = "file_" + std::to_string(file_index);
        file.kind = is_pdf_extension(extension) ? "PDF" : "raster image";
        file.summary.file_id = file.id;
        file.summary.kind = file.kind;
        file.summary.ocr_complete = true;
        file.summary.qr_analysis_complete = true;
        if (is_pdf_extension(extension)) {
            workers::PdfiumWorkerClientOptions worker_options = options.pdfium;
            worker_options.maximum_input_bytes = std::min(worker_options.maximum_input_bytes, options.maximum_input_bytes);
            worker_options.maximum_pages = static_cast<std::uint32_t>(options.maximum_pages_per_pdf);
            worker_options.maximum_text_bytes = std::min(worker_options.maximum_text_bytes,
                                                          kShareCheckMaximumTextSurfaceBytes);
            worker_options.maximum_render_dimension = std::min(worker_options.maximum_render_dimension,
                                                               kShareCheckMaximumImageDimension);
            worker_options.maximum_render_pixels = std::min({worker_options.maximum_render_pixels,
                options.inspection.maximum_image_pixels, kShareCheckMaximumImagePixels});
            auto pdf_source = read_bounded_no_follow(path, worker_options.maximum_input_bytes, cancellation);
            if (const auto* failure = std::get_if<OperationError>(&pdf_source)) return *failure;
            auto pdf_bytes = std::move(std::get<FileRead>(pdf_source).bytes);
            FileReadWiper wipe_pdf_bytes{pdf_bytes};
            if (pdf_bytes.empty())
                return fail(OperationErrorCode::invalid_input, "The selected PDF is empty and could not be inspected.");
            auto staged_path_result = workspace->allocate_file_path(platform::TemporaryArtifactKind::opaque);
            if (const auto* failure = std::get_if<OperationError>(&staged_path_result)) return *failure;
            const auto staged_pdf_path = std::get<std::filesystem::path>(std::move(staged_path_result));
            auto staged = write_private_artifact(staged_pdf_path, pdf_bytes, cancellation);
            if (const auto* failure = std::get_if<OperationError>(&staged)) return *failure;
            workers::PdfiumWorkerClient worker(std::move(worker_options));
            auto document = worker.inspect_document(staged_pdf_path, request_id("document", file_index, 0U), cancellation);
            if (const auto* failure = std::get_if<OperationError>(&document)) return *failure;
            const auto& info = std::get<workers::PdfiumDocumentInfo>(document);
            if (info.page_count == 0U || info.page_count > options.maximum_pages_per_pdf ||
                info.page_count > options.maximum_total_pdf_pages - std::min(options.maximum_total_pdf_pages, total_pdf_pages)) {
                return fail(OperationErrorCode::invalid_input, "The selected PDF set exceeds bounded page limits.");
            }
            total_pdf_pages += info.page_count;
            file.summary.expected_units = info.page_count;
            file.summary.structure_complete = false;
            file.summary.metadata_complete = false;
            file.summary.text_complete = info.pages.size() >= info.page_count;
            file.structure.text_extraction_complete = file.summary.text_complete;
            if (info.pages.size() < info.page_count)
                output.coverage_gaps.emplace_back("PDF page geometry was unavailable for one or more pages.");
            const bool pdf_surfaces_parsed = inspect_pdf_sensitive_surfaces(
                pdf_bytes, file, options, total_metadata_fields, total_text_bytes, total_text_surfaces,
                info.page_count, cancellation);
            if (cancellation.stop_requested())
                return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
            if (!pdf_surfaces_parsed || !file.structure.metadata_inspection_complete)
                output.coverage_gaps.emplace_back(
                    "Some PDF document-info or metadata values could not be inspected completely.");
            if (!file.xmp_values_complete)
                output.coverage_gaps.emplace_back(
                    "One or more PDF XMP metadata values could not be decoded within the configured bounds.");
            if (!file.attachment_content_complete)
                output.coverage_gaps.emplace_back(
                    "One or more PDF embedded-file contents were unsupported or exceeded decoding limits.");
            if (!file.structure.structure_inspection_complete)
                output.coverage_gaps.emplace_back(
                    "Some PDF comments, annotations, or embedded-file structure could not be traversed completely.");
            output.coverage_gaps.emplace_back(
                "PDF invisible-text, clipped-text, and occluded-text classification remains incomplete.");
            file.summary.metadata_complete = file.structure.metadata_inspection_complete;
            // Hidden-text classification is part of the requested structure coverage and is not
            // provided by PDFium's visible-text extraction, so the aggregate stays incomplete.
            file.structure.structure_inspection_complete = false;
            file.summary.structure_complete = false;

            for (std::uint32_t page_index = 0U; page_index < info.page_count; ++page_index) {
                if (cancellation.stop_requested()) return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
                auto page_text = worker.extract_page_text(staged_pdf_path, page_index,
                                                          request_id("text", file_index, page_index), cancellation);
                if (const auto* text_failure = std::get_if<OperationError>(&page_text)) {
                    if (text_failure->code == OperationErrorCode::cancelled || cancellation.stop_requested())
                        return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
                    file.summary.text_complete = false;
                    file.structure.text_extraction_complete = false;
                } else {
                    auto& extracted = std::get<workers::PdfiumPageText>(page_text);
                    const auto text_limit = std::min(options.inspection.maximum_text_bytes, kShareCheckMaximumTextBytes);
                    const auto surface_limit = std::min(options.inspection.maximum_text_surfaces,
                                                        kShareCheckMaximumTextSurfaces);
                    const bool text_fits = extracted.text_utf8.size() <= kShareCheckMaximumTextSurfaceBytes &&
                                           extracted.text_utf8.size() <= text_limit - std::min(text_limit, total_text_bytes) &&
                                           total_text_surfaces < surface_limit;
                    if (extracted.truncated || !text_fits) {
                        file.summary.text_complete = false;
                        file.structure.text_extraction_complete = false;
                        if (text_fits) {
                            file.text.push_back({"page_" + std::to_string(page_index),
                                                 ShareCheckTextSource::document_text,
                                                 extracted.text_utf8});
                            wipe_string(extracted.text_utf8);
                            total_text_bytes += file.text.back().text.size();
                            ++total_text_surfaces;
                        } else {
                            wipe_string(extracted.text_utf8);
                        }
                    } else {
                        file.text.push_back({"page_" + std::to_string(page_index),
                                             ShareCheckTextSource::document_text,
                                             extracted.text_utf8});
                        wipe_string(extracted.text_utf8);
                        total_text_bytes += file.text.back().text.size();
                        ++total_text_surfaces;
                    }
                }

                if (total_rendered_pages >= options.maximum_rendered_pages ||
                    total_raster_images >= options.inspection.maximum_images) {
                    file.summary.qr_analysis_complete = false;
                    file.summary.ocr_complete = false;
                    continue;
                }
                if (!workspace) {
                    file.summary.qr_analysis_complete = false;
                    file.summary.ocr_complete = false;
                    continue;
                }
                auto artifact = workspace->allocate_file_path(platform::TemporaryArtifactKind::opaque);
                if (const auto* failure = std::get_if<OperationError>(&artifact)) return *failure;
                const auto artifact_path = std::get<std::filesystem::path>(std::move(artifact));
                auto rendered = worker.render_page_rgb24(staged_pdf_path, page_index, 144U, artifact_path,
                                                         request_id("render", file_index, page_index), cancellation);
                if (const auto* render_failure = std::get_if<OperationError>(&rendered)) {
                    if (render_failure->code == OperationErrorCode::cancelled || cancellation.stop_requested())
                        return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
                    file.summary.qr_analysis_complete = false;
                    file.summary.ocr_complete = false;
                    continue;
                }
                auto rendered_page = std::get<workers::PdfiumRenderedPage>(std::move(rendered));
                const auto expected_bytes = rgb24_bytes(rendered_page.width_pixels, rendered_page.height_pixels,
                                                        rendered_page.row_stride_bytes);
                if (expected_bytes == 0U || expected_bytes > kShareCheckMaximumImageBytes ||
                    rendered_page.byte_count != expected_bytes || rendered_page.artifact_path != artifact_path) {
                    file.summary.qr_analysis_complete = false;
                    file.summary.ocr_complete = false;
                    continue;
                }
                auto image_bytes = read_bounded_no_follow(artifact_path, kShareCheckMaximumImageBytes, cancellation);
                if (const auto* failure = std::get_if<OperationError>(&image_bytes)) {
                    if (failure->code == OperationErrorCode::cancelled) return *failure;
                    file.summary.qr_analysis_complete = false;
                    file.summary.ocr_complete = false;
                    continue;
                }
                auto pixels = std::move(std::get<FileRead>(image_bytes).bytes);
                if (pixels.size() != expected_bytes) {
                    wipe_bytes(pixels);
                    file.summary.qr_analysis_complete = false;
                    file.summary.ocr_complete = false;
                    continue;
                }
                const auto page_pixels = static_cast<std::size_t>(rendered_page.width_pixels) *
                                         static_cast<std::size_t>(rendered_page.height_pixels);
                if (pixels.size() > options.inspection.maximum_image_bytes -
                                        std::min(options.inspection.maximum_image_bytes, total_raster_bytes) ||
                    page_pixels > options.inspection.maximum_image_pixels -
                                      std::min(options.inspection.maximum_image_pixels, total_raster_pixels)) {
                    wipe_bytes(pixels);
                    file.summary.qr_analysis_complete = false;
                    file.summary.ocr_complete = false;
                    continue;
                }
                ++total_raster_images;
                total_raster_bytes += pixels.size();
                total_raster_pixels += page_pixels;
                file.rasters.push_back({"image_" + std::to_string(file_index) + "_" + std::to_string(page_index),
                                        std::move(pixels),
                                        rendered_page.width_pixels, rendered_page.height_pixels,
                                        rendered_page.row_stride_bytes, artifact_path});
                ++total_rendered_pages;
            }
            file.summary.inspected_units = info.page_count;
            if (!file.summary.text_complete)
                output.coverage_gaps.emplace_back("One or more PDF pages could not be fully read as searchable text.");
            if (total_rendered_pages >= options.maximum_rendered_pages && total_pdf_pages > total_rendered_pages)
                output.coverage_gaps.emplace_back("Rendered-page QR/OCR inspection stopped at the configured page limit.");
        } else {
            auto input = read_bounded_no_follow(path, options.maximum_input_bytes, cancellation);
            if (const auto* failure = std::get_if<OperationError>(&input)) return *failure;
            auto encoded = std::move(std::get<FileRead>(input).bytes);
            if (encoded.empty()) return fail(OperationErrorCode::invalid_input, "An empty image cannot be inspected.");

            if (metadata_audit_extension(extension) && encoded.size() <= kImageMetadataPrivacyAuditorMaximumInputBytes) {
                auto raster_xmp = extract_raster_xmp(extension, encoded, cancellation);
                bool xmp_values_scanned = raster_xmp.present && raster_xmp.complete;
                if (xmp_values_scanned && !raster_xmp.values.empty()) {
                    const auto text_limit = std::min(options.inspection.maximum_text_bytes,
                                                     kShareCheckMaximumTextBytes);
                    if (raster_xmp.values.size() > kShareCheckMaximumTextSurfaceBytes ||
                        raster_xmp.values.size() > text_limit - std::min(text_limit, total_text_bytes) ||
                        total_text_surfaces >= std::min(options.inspection.maximum_text_surfaces,
                                                       kShareCheckMaximumTextSurfaces)) {
                        xmp_values_scanned = false;
                        raster_xmp.complete = false;
                    } else {
                        file.text.push_back({"image_xmp_" + std::to_string(file_index),
                                             ShareCheckTextSource::metadata_text,
                                             std::move(raster_xmp.values)});
                        total_text_bytes += file.text.back().text.size();
                        ++total_text_surfaces;
                    }
                }
                ImageMetadataPrivacyAuditorOptions metadata_options;
                metadata_options.maximum_input_bytes = kImageMetadataPrivacyAuditorMaximumInputBytes;
                metadata_options.xmp_values_inspected_by_caller = xmp_values_scanned;
                const auto bytes = std::as_bytes(std::span<const std::uint8_t>(encoded));
                auto metadata_result = audit_image_metadata_privacy(bytes, metadata_options, cancellation);
                if (auto* report = std::get_if<ImageMetadataPrivacyAuditorReport>(&metadata_result)) {
                    append_metadata_findings(file, *report, total_metadata_fields, total_text_bytes,
                                              options.inspection);
                    file.summary.metadata_complete = report->metadata_scan_complete && raster_xmp.complete;
                    file.structure.metadata_inspection_complete = file.summary.metadata_complete;
                    wipe_bytes(report->preview_bytes_data);
                    if (!raster_xmp.complete)
                        output.coverage_gaps.emplace_back(
                            "One or more raster XMP metadata values could not be decoded or scanned within the configured bounds.");
                } else if (std::get<OperationError>(metadata_result).code == OperationErrorCode::cancelled ||
                           cancellation.stop_requested()) {
                    wipe_string(raster_xmp.values);
                    wipe_bytes(encoded);
                    return fail(OperationErrorCode::cancelled, "Share Check was cancelled.");
                }
                wipe_string(raster_xmp.values);
            }

            if (total_raster_images >= options.inspection.maximum_images) {
                wipe_bytes(encoded);
                file.summary.qr_analysis_complete = false;
                file.summary.ocr_complete = false;
                file.summary.face_analysis_complete = false;
                file.summary.expected_units = 1U;
                output.coverage_gaps.emplace_back("Raster-image analysis reached the configured total image limit.");
                output.coverage_gaps.emplace_back("Face detection is unavailable in this build; face coverage is incomplete.");
                file.summary.inspected_units = 0U;
                file.summary.structure_complete = false;
                file.summary.text_complete = false;
                file.structure.structure_inspection_complete = false;
                file.structure.text_extraction_complete = false;
                owned_files.push_back(std::move(file));
                owned_files.back().build_views();
                continue;
            }

            RasterImageDecodeOptions decode_options;
            decode_options.maximum_input_bytes = std::min(options.maximum_input_bytes,
                                                           kRasterImageDecoderMaximumInputBytes);
            decode_options.maximum_pixels = std::min(options.inspection.maximum_image_pixels,
                                                      kRasterImageDecoderMaximumPixels);
            decode_options.maximum_output_bytes = std::min(options.inspection.maximum_image_bytes,
                                                            kRasterImageDecoderMaximumOutputBytes);
            auto decoded = decode_raster_image_bytes(encoded, decode_options, cancellation);
            wipe_bytes(encoded);
            if (const auto* failure = std::get_if<OperationError>(&decoded)) return *failure;
            auto pixels = std::move(std::get<DecodedRasterImage>(decoded));
            const auto expected_bytes = rgb24_bytes(pixels.width, pixels.height, pixels.row_stride);
            if (expected_bytes == 0U || expected_bytes != pixels.rgb24.size())
                return fail(OperationErrorCode::invalid_input, "The decoded image exceeds Share Check pixel bounds.");
            const auto image_pixels = static_cast<std::size_t>(pixels.width) * static_cast<std::size_t>(pixels.height);
            if (pixels.rgb24.size() > options.inspection.maximum_image_bytes -
                                          std::min(options.inspection.maximum_image_bytes, total_raster_bytes) ||
                image_pixels > options.inspection.maximum_image_pixels -
                                   std::min(options.inspection.maximum_image_pixels, total_raster_pixels)) {
                wipe_bytes(pixels.rgb24);
                file.summary.qr_analysis_complete = false;
                file.summary.ocr_complete = false;
                file.summary.face_analysis_complete = false;
                file.summary.expected_units = 1U;
                file.summary.inspected_units = 0U;
                output.coverage_gaps.emplace_back("Raster-image analysis reached the configured aggregate pixel or byte limit.");
                file.summary.structure_complete = false;
                file.summary.text_complete = false;
                file.structure.structure_inspection_complete = false;
                file.structure.text_extraction_complete = false;
                owned_files.push_back(std::move(file));
                owned_files.back().build_views();
                continue;
            }
            ++total_raster_images;
            total_raster_bytes += pixels.rgb24.size();
            total_raster_pixels += image_pixels;
            file.rasters.push_back({"image_" + std::to_string(file_index) + "_0", std::move(pixels.rgb24), pixels.width, pixels.height,
                                    pixels.row_stride, {}});
            file.summary.expected_units = 1U;
            file.summary.inspected_units = 1U;
            file.summary.structure_complete = false;
            file.summary.text_complete = false;
            file.summary.metadata_complete = file.structure.metadata_inspection_complete;
            file.structure.structure_inspection_complete = false;
            file.structure.text_extraction_complete = false;
            if (!metadata_audit_extension(extension) || !file.summary.metadata_complete)
                output.coverage_gaps.emplace_back(
                    "Metadata inspection is unavailable or incomplete for one or more selected raster formats.");
        }

        if (file.rasters.empty()) {
            file.summary.qr_analysis_complete = false;
            file.summary.ocr_complete = false;
            file.summary.face_analysis_complete = false;
        }
        if (!options.ocr && (file.kind == "PDF" || !file.rasters.empty()))
            output.coverage_gaps.emplace_back("OCR was not requested; rasterized text may be present.");
        if (file.kind == "PDF" || !file.rasters.empty())
            output.coverage_gaps.emplace_back("Face detection is unavailable in this build; face coverage is incomplete.");
        if (!file.summary.structure_complete)
            output.coverage_gaps.emplace_back("Comments, attachments, hidden metadata, and parser-specific structure were not fully inspected.");
        owned_files.push_back(std::move(file));
        owned_files.back().build_views();
    }

    std::vector<ShareCheckFileView> views;
    views.reserve(owned_files.size());
    for (const auto& file : owned_files) {
        views.push_back({file.id, file.metadata_views, file.text_views, file.raster_views, file.structure});
    }

    ShareCheckImageAnalysisCallback analyzer = [&](const ShareCheckRasterView& raster, std::stop_token token) {
        for (const auto& file : owned_files) {
            for (const auto& candidate : file.rasters) {
                if (candidate.id == raster.image_id) return analyze_raster(raster, candidate, options,
                                                                           workspace ? &*workspace : nullptr, token);
            }
        }
        return OperationResult<ShareCheckImageAnalysis>{fail(OperationErrorCode::invalid_input,
                                                             "The selected image review surface could not be located.")};
    };
    auto inspected = inspect_for_sharing(views, analyzer, options.inspection, cancellation);
    if (const auto* failure = std::get_if<OperationError>(&inspected)) return *failure;
    output.disclosures = std::get<ShareCheckReport>(std::move(inspected));
    for (auto& file : owned_files) {
        const auto coverage = std::find_if(output.disclosures.file_coverage.begin(), output.disclosures.file_coverage.end(),
                                           [&](const ShareCheckFileCoverage& item) { return item.file_id == file.id; });
        if (coverage != output.disclosures.file_coverage.end()) {
            file.summary.ocr_complete = file.summary.ocr_complete && coverage->ocr_complete;
            file.summary.qr_analysis_complete = file.summary.qr_analysis_complete && coverage->qr_analysis_complete;
            file.summary.face_analysis_complete = file.summary.face_analysis_complete && coverage->face_analysis_complete;
            file.summary.metadata_complete = coverage->metadata_complete;
            file.summary.structure_complete = coverage->structure_complete;
            file.summary.text_complete = coverage->text_complete;
        }
        if (!file.summary.qr_analysis_complete && !file.rasters.empty())
            output.coverage_gaps.emplace_back("QR-code inspection was incomplete for one or more image surfaces.");
        if (options.ocr && !file.summary.ocr_complete && !file.rasters.empty())
            output.coverage_gaps.emplace_back("Optional local OCR was incomplete for one or more image surfaces.");
        output.files.push_back(file.summary);
    }
    std::sort(output.coverage_gaps.begin(), output.coverage_gaps.end());
    output.coverage_gaps.erase(std::unique(output.coverage_gaps.begin(), output.coverage_gaps.end()),
                               output.coverage_gaps.end());
    return output;
}

} // namespace

OperationResult<ShareCheckExtractionReport>
inspect_selected_local_files(std::span<const std::filesystem::path> selected_files,
                             const ShareCheckExtractionOptions& options,
                             std::stop_token cancellation) {
    try {
        return inspect_impl(selected_files, options, cancellation);
    } catch (const std::bad_alloc&) {
        return fail(OperationErrorCode::invalid_input, "Share Check reached a bounded memory limit.");
    } catch (const std::filesystem::filesystem_error&) {
        return fail(OperationErrorCode::io_error, "A selected local file could not be inspected safely.");
    } catch (...) {
        return fail(OperationErrorCode::internal_error, "Share Check stopped after an internal extraction error.");
    }
}

} // namespace nudglet::diagnostics
