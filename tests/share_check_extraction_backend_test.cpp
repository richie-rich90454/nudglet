// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/ffmpeg_image_encoder.h"
#include "nudglet/diagnostics/share_check_extraction_backend.h"
#include "nudglet/platform/private_temporary_workspace.h"

#include <catch2/catch_test_macros.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <sstream>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

[[nodiscard]] std::filesystem::path make_test_root() {
    const auto canonical_temp = std::filesystem::canonical(std::filesystem::temp_directory_path());
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root = canonical_temp / ("nudglet-share-check-" + std::to_string(nonce));
    std::filesystem::create_directory(root);
#if !defined(_WIN32)
    std::filesystem::permissions(root, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace);
#endif
    return root;
}

[[nodiscard]] std::vector<std::uint8_t> make_small_png() {
    constexpr std::array<std::uint8_t, 4U * 4U * 4U> rgba{
        240U, 240U, 240U, 255U, 32U, 80U, 120U, 255U,
        240U, 240U, 240U, 255U, 32U, 80U, 120U, 255U,
        32U, 80U, 120U, 255U, 240U, 240U, 240U, 255U,
        32U, 80U, 120U, 255U, 240U, 240U, 240U, 255U,
        240U, 240U, 240U, 255U, 32U, 80U, 120U, 255U,
        240U, 240U, 240U, 255U, 32U, 80U, 120U, 255U,
        32U, 80U, 120U, 255U, 240U, 240U, 240U, 255U,
        32U, 80U, 120U, 255U, 240U, 240U, 240U, 255U,
    };
    const auto encoded = nudglet::diagnostics::encode_raster_png({4U, 4U, 16U, rgba});
    if (const auto* bytes = std::get_if<std::vector<std::uint8_t>>(&encoded)) return *bytes;
    return {};
}

struct AvCodecContextDeleter {
    void operator()(AVCodecContext* context) const noexcept { avcodec_free_context(&context); }
};

struct AvFrameDeleter {
    void operator()(AVFrame* frame) const noexcept { av_frame_free(&frame); }
};

struct AvPacketDeleter {
    void operator()(AVPacket* packet) const noexcept { av_packet_free(&packet); }
};

[[nodiscard]] std::vector<std::uint8_t> make_small_jpeg() {
    const AVCodec* encoder = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (encoder == nullptr) return {};
    const auto preferred_format = AV_PIX_FMT_YUVJ420P;
    bool format_supported = false;
#if LIBAVCODEC_VERSION_MAJOR >= 61
    const void* supported_formats = nullptr;
    int supported_format_count = 0;
    format_supported =
        avcodec_get_supported_config(nullptr, encoder, AV_CODEC_CONFIG_PIX_FORMAT, 0U, &supported_formats,
                                    &supported_format_count) != 0 ||
        supported_formats == nullptr;
    if (!format_supported) {
        const auto* formats = static_cast<const AVPixelFormat*>(supported_formats);
        for (int index = 0; index < supported_format_count; ++index)
            format_supported = format_supported || formats[index] == preferred_format;
    }
#else
    format_supported = encoder->pix_fmts == nullptr;
    if (encoder->pix_fmts != nullptr) {
        for (const auto* candidate = encoder->pix_fmts; *candidate != AV_PIX_FMT_NONE; ++candidate)
            format_supported = format_supported || *candidate == preferred_format;
    }
#endif
    if (!format_supported) return {};

    std::unique_ptr<AVCodecContext, AvCodecContextDeleter> context(avcodec_alloc_context3(encoder));
    if (context == nullptr) return {};
    context->width = 32;
    context->height = 32;
    context->pix_fmt = preferred_format;
    context->time_base = AVRational{1, 25};
    context->framerate = AVRational{25, 1};
    context->color_range = AVCOL_RANGE_JPEG;
    context->thread_count = 1;
    if (avcodec_open2(context.get(), encoder, nullptr) < 0) return {};

    std::unique_ptr<AVFrame, AvFrameDeleter> frame(av_frame_alloc());
    std::unique_ptr<AVPacket, AvPacketDeleter> packet(av_packet_alloc());
    if (frame == nullptr || packet == nullptr) return {};
    frame->format = context->pix_fmt;
    frame->width = context->width;
    frame->height = context->height;
    frame->pts = 0;
    if (av_frame_get_buffer(frame.get(), 32) < 0 || av_frame_make_writable(frame.get()) < 0) return {};
    const auto* description = av_pix_fmt_desc_get(context->pix_fmt);
    if (description == nullptr) return {};
    for (int plane = 0; plane < 3; ++plane) {
        const bool chroma_plane = plane == 1 || plane == 2;
        const auto plane_width = chroma_plane
            ? (context->width + (1 << description->log2_chroma_w) - 1) >> description->log2_chroma_w
            : context->width;
        const auto plane_height = chroma_plane
            ? (context->height + (1 << description->log2_chroma_h) - 1) >> description->log2_chroma_h
            : context->height;
        for (int row = 0; row < plane_height; ++row)
            std::fill_n(frame->data[plane] + static_cast<std::ptrdiff_t>(row) * frame->linesize[plane],
                        plane_width, static_cast<std::uint8_t>(128U));
    }
    if (avcodec_send_frame(context.get(), frame.get()) < 0 ||
        avcodec_receive_packet(context.get(), packet.get()) < 0 || packet->size <= 0) return {};
    return std::vector<std::uint8_t>(packet->data, packet->data + packet->size);
}

void append_u32_be(std::vector<std::uint8_t>& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<std::uint8_t>((value >> 24U) & 0xffU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xffU));
    bytes.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xffU));
    bytes.push_back(static_cast<std::uint8_t>(value & 0xffU));
}

[[nodiscard]] std::uint32_t png_crc32(std::span<const std::uint8_t> bytes) {
    std::uint32_t crc = 0xffffffffU;
    for (const auto byte : bytes) {
        crc ^= byte;
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1U) ^ (0xedb88320U & (0U - (crc & 1U)));
    }
    return ~crc;
}

void append_jpeg_app1(std::vector<std::uint8_t>& jpeg, std::span<const std::uint8_t> payload) {
    if (payload.size() > 65'533U) return;
    const auto segment_length = static_cast<std::uint16_t>(payload.size() + 2U);
    jpeg.push_back(0xffU);
    jpeg.push_back(0xe1U);
    jpeg.push_back(static_cast<std::uint8_t>(segment_length >> 8U));
    jpeg.push_back(static_cast<std::uint8_t>(segment_length & 0xffU));
    jpeg.insert(jpeg.end(), payload.begin(), payload.end());
}

[[nodiscard]] std::vector<std::uint8_t> add_jpeg_extended_xmp(std::vector<std::uint8_t> jpeg,
                                                              std::string_view xml,
                                                              std::string_view guid) {
    constexpr std::string_view standard_header{"http://ns.adobe.com/xap/1.0/\0", 29U};
    constexpr std::string_view extended_header{"http://ns.adobe.com/xmp/extension/\0", 35U};
    if (jpeg.size() < 2U || jpeg[0U] != 0xffU || jpeg[1U] != 0xd8U || guid.size() != 32U ||
        xml.empty() || xml.size() > 65'535U) return {};

    const std::string standard_packet =
        "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\" "
        "xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\" "
        "xmlns:xmpNote=\"http://ns.adobe.com/xmp/note/\"><rdf:RDF><rdf:Description "
        "xmpNote:HasExtendedXMP=\"" + std::string(guid) + "\"/></rdf:RDF></x:xmpmeta>";
    std::vector<std::uint8_t> standard_payload(standard_header.begin(), standard_header.end());
    standard_payload.insert(standard_payload.end(), standard_packet.begin(), standard_packet.end());

    std::vector<std::uint8_t> with_metadata;
    with_metadata.reserve(jpeg.size() + standard_payload.size() + xml.size() + 128U);
    with_metadata.insert(with_metadata.end(), jpeg.begin(), jpeg.begin() + 2);
    append_jpeg_app1(with_metadata, standard_payload);
    const auto midpoint = xml.size() / 2U;
    const std::array<std::pair<std::size_t, std::size_t>, 2U> chunks{
        std::pair{midpoint, xml.size() - midpoint}, std::pair{0U, midpoint}};
    for (const auto [chunk_offset, chunk_size] : chunks) {
        std::vector<std::uint8_t> payload(extended_header.begin(), extended_header.end());
        payload.insert(payload.end(), guid.begin(), guid.end());
        append_u32_be(payload, static_cast<std::uint32_t>(xml.size()));
        append_u32_be(payload, static_cast<std::uint32_t>(chunk_offset));
        payload.insert(payload.end(), xml.begin() + static_cast<std::ptrdiff_t>(chunk_offset),
                       xml.begin() + static_cast<std::ptrdiff_t>(chunk_offset + chunk_size));
        append_jpeg_app1(with_metadata, payload);
    }
    with_metadata.insert(with_metadata.end(), jpeg.begin() + 2, jpeg.end());
    return with_metadata;
}

[[nodiscard]] std::vector<std::uint8_t> make_zlib_stored_block(std::string_view value) {
    if (value.empty() || value.size() > 65'535U) return {};
    std::vector<std::uint8_t> compressed{0x78U, 0x01U, 0x01U};
    const auto length = static_cast<std::uint16_t>(value.size());
    const auto inverse_length = static_cast<std::uint16_t>(~length);
    compressed.push_back(static_cast<std::uint8_t>(length & 0xffU));
    compressed.push_back(static_cast<std::uint8_t>(length >> 8U));
    compressed.push_back(static_cast<std::uint8_t>(inverse_length & 0xffU));
    compressed.push_back(static_cast<std::uint8_t>(inverse_length >> 8U));
    compressed.insert(compressed.end(), value.begin(), value.end());
    std::uint32_t adler_a = 1U;
    std::uint32_t adler_b = 0U;
    for (const auto character : value) {
        adler_a = (adler_a + static_cast<std::uint8_t>(character)) % 65'521U;
        adler_b = (adler_b + adler_a) % 65'521U;
    }
    append_u32_be(compressed, (adler_b << 16U) | adler_a);
    return compressed;
}

[[nodiscard]] std::vector<std::uint8_t> add_png_xmp(std::vector<std::uint8_t> png, std::string_view xml,
                                                    bool compressed = false) {
    std::vector<std::uint8_t> data{'X', 'M', 'L', ':', 'c', 'o', 'm', '.', 'a', 'd', 'o', 'b', 'e', '.',
                                   'x', 'm', 'p', 0U, 0U, 0U, 0U, 0U};
    std::vector<std::uint8_t> compressed_xml;
    if (compressed) {
        compressed_xml = make_zlib_stored_block(xml);
        if (compressed_xml.empty()) return {};
        data[18U] = 1U;
        data.insert(data.end(), compressed_xml.begin(), compressed_xml.end());
    } else {
        data.insert(data.end(), xml.begin(), xml.end());
    }
    std::vector<std::uint8_t> crc_data{'i', 'T', 'X', 't'};
    crc_data.insert(crc_data.end(), data.begin(), data.end());
    std::vector<std::uint8_t> chunk;
    append_u32_be(chunk, static_cast<std::uint32_t>(data.size()));
    chunk.insert(chunk.end(), crc_data.begin(), crc_data.begin() + 4);
    chunk.insert(chunk.end(), data.begin(), data.end());
    append_u32_be(chunk, png_crc32(crc_data));

    constexpr std::array<std::uint8_t, 4U> iend{'I', 'E', 'N', 'D'};
    const auto marker = std::search(png.begin(), png.end(), iend.begin(), iend.end());
    if (marker == png.end() || marker - png.begin() < 4) return {};
    const auto insertion = static_cast<std::size_t>(marker - png.begin()) - 4U;
    png.insert(png.begin() + static_cast<std::ptrdiff_t>(insertion), chunk.begin(), chunk.end());
    return png;
}

#if defined(NUDGLET_PDFIUM_WORKER_PATH)
[[nodiscard]] std::string make_pdf_with_private_surfaces(
    std::string_view attachment_subtype = "text#2Fplain",
    std::string_view attachment_text = "embedded.person@example.com") {
    const std::string xmp_packet =
        "<?xpacket begin=''?><x:xmpmeta xmlns:x=\"adobe:ns:meta/\" "
        "xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\" "
        "xmlns:dc=\"http://purl.org/dc/elements/1.1/\"><rdf:RDF><rdf:Description>"
        "<dc:creator>xmp.person&#64;example.com</dc:creator></rdf:Description></rdf:RDF></x:xmpmeta>";
    const std::vector<std::string> objects{
        "<< /Type /Catalog /Pages 2 0 R /Metadata 10 0 R /Names << /EmbeddedFiles 9 0 R >> >>",
        "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
        "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 72 72] /Resources << >> "
        "/Contents 4 0 R /Annots [6 0 R] >>",
        "<< /Length 0 >>\nstream\n\nendstream",
        "<< /Author (metadata.person@example.com) >>",
        "<< /Type /Annot /Subtype /FileAttachment /FS 8 0 R "
        "/Contents (annotation.person@example.com) /Rect [0 0 10 10] >>",
        "<< /Type /EmbeddedFile /Subtype /" + std::string(attachment_subtype) + " /Length " +
            std::to_string(attachment_text.size()) +
            " >>\nstream\n" + std::string(attachment_text) + "\nendstream",
        "<< /Type /Filespec /F (evidence.bin) /EF << /F 7 0 R >> >>",
        "<< /Names [(evidence.bin) 8 0 R] >>",
        "<< /Type /Metadata /Subtype /XML /Length " + std::to_string(xmp_packet.size()) +
            " >>\nstream\n" + xmp_packet + "\nendstream",
    };
    std::string pdf = "%PDF-1.4\n";
    std::array<std::size_t, 11U> offsets{};
    for (std::size_t index = 0U; index < objects.size(); ++index) {
        offsets[index + 1U] = pdf.size();
        pdf += std::to_string(index + 1U) + " 0 obj\n" + objects[index] + "\nendobj\n";
    }
    const auto xref_offset = pdf.size();
    std::ostringstream xref;
    xref << "xref\n0 11\n0000000000 65535 f \n";
    for (std::size_t index = 1U; index < offsets.size(); ++index)
        xref << std::setw(10) << std::setfill('0') << offsets[index] << " 00000 n \n";
    xref << "trailer\n<< /Size 11 /Root 1 0 R /Info 5 0 R >>\nstartxref\n"
         << xref_offset << "\n%%EOF\n";
    pdf += xref.str();
    return pdf;
}

[[nodiscard]] std::string make_utf32_text(std::string_view ascii, bool big_endian) {
    std::string encoded;
    if (big_endian) encoded.append("\x00\x00\xfe\xff", 4U);
    else encoded.append("\xff\xfe\x00\x00", 4U);
    encoded.reserve(4U + ascii.size() * 4U);
    for (const auto character : ascii) {
        const auto value = static_cast<std::uint32_t>(static_cast<unsigned char>(character));
        if (big_endian) {
            encoded.push_back(static_cast<char>((value >> 24U) & 0xffU));
            encoded.push_back(static_cast<char>((value >> 16U) & 0xffU));
            encoded.push_back(static_cast<char>((value >> 8U) & 0xffU));
            encoded.push_back(static_cast<char>(value & 0xffU));
        } else {
            encoded.push_back(static_cast<char>(value & 0xffU));
            encoded.push_back(static_cast<char>((value >> 8U) & 0xffU));
            encoded.push_back(static_cast<char>((value >> 16U) & 0xffU));
            encoded.push_back(static_cast<char>((value >> 24U) & 0xffU));
        }
    }
    return encoded;
}
#endif

} // namespace

TEST_CASE("Share Check extraction analyzes local raster images and reports unavailable coverage") {
    namespace fs = std::filesystem;
    using nudglet::diagnostics::ShareCheckExtractionReport;
    using nudglet::diagnostics::inspect_selected_local_files;
    using nudglet::platform::PrivateTemporaryWorkspace;
    using nudglet::platform::TemporaryArtifactKind;

    const fs::path root = make_test_root();
    {
        auto created = PrivateTemporaryWorkspace::create(root);
        REQUIRE(std::holds_alternative<PrivateTemporaryWorkspace>(created));
        auto& workspace = std::get<PrivateTemporaryWorkspace>(created);
        auto allocated = workspace.allocate_file_path(TemporaryArtifactKind::png);
        REQUIRE(std::holds_alternative<fs::path>(allocated));
        const auto image_path = std::get<fs::path>(allocated);
        const auto png = make_small_png();
        REQUIRE_FALSE(png.empty());
        {
            std::ofstream output(image_path, std::ios::binary);
            REQUIRE(output.good());
            output.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
            REQUIRE(output.good());
        }

        const std::array<fs::path, 1U> selected{image_path};
        const auto inspected = inspect_selected_local_files(selected, {});
        REQUIRE(std::holds_alternative<ShareCheckExtractionReport>(inspected));
        const auto& report = std::get<ShareCheckExtractionReport>(inspected);
        REQUIRE(report.files.size() == 1U);
        CHECK(report.files[0U].kind == "raster image");
        CHECK(report.files[0U].inspected_units == 1U);
        CHECK(report.files[0U].qr_analysis_complete);
        CHECK_FALSE(report.files[0U].face_analysis_complete);
        CHECK_FALSE(report.disclosures.inspection_complete);
        CHECK_FALSE(report.disclosures.source_data_mutated);
        CHECK(std::find(report.coverage_gaps.begin(), report.coverage_gaps.end(),
                        "Face detection is unavailable in this build; face coverage is incomplete.") !=
              report.coverage_gaps.end());
    }
    std::error_code error;
    fs::remove_all(root, error);
}

TEST_CASE("Share Check decodes bounded raster XMP values without returning their contents") {
    namespace fs = std::filesystem;
    using nudglet::diagnostics::ShareCheckExtractionReport;
    using nudglet::diagnostics::ShareCheckFindingCategory;
    using nudglet::diagnostics::ShareCheckFindingSource;
    using nudglet::diagnostics::inspect_selected_local_files;

    const fs::path root = make_test_root();
    {
        const fs::path image_path = root / "xmp.png";
        const std::string xmp =
            "<?xpacket begin=''?><x:xmpmeta xmlns:x=\"adobe:ns:meta/\" "
            "xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\" "
            "xmlns:dc=\"http://purl.org/dc/elements/1.1/\"><rdf:RDF><rdf:Description>"
            "<dc:creator>image.person&#64;example.com</dc:creator></rdf:Description></rdf:RDF></x:xmpmeta>";
        auto png = add_png_xmp(make_small_png(), xmp);
        REQUIRE_FALSE(png.empty());
        {
            std::ofstream output(image_path, std::ios::binary);
            REQUIRE(output.good());
            output.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
            REQUIRE(output.good());
        }

        const std::array<fs::path, 1U> selected{image_path};
        const auto inspected = inspect_selected_local_files(selected, {});
        REQUIRE(std::holds_alternative<ShareCheckExtractionReport>(inspected));
        const auto& report = std::get<ShareCheckExtractionReport>(inspected);
        REQUIRE(report.files.size() == 1U);
        CHECK(report.files[0U].metadata_complete);
        CHECK(std::any_of(report.disclosures.findings.begin(), report.disclosures.findings.end(),
                          [](const auto& finding) {
                              return finding.category == ShareCheckFindingCategory::email_address &&
                                     finding.source == ShareCheckFindingSource::metadata &&
                                     finding.source_id == "image_xmp_0";
                          }));
        for (const auto& finding : report.disclosures.findings) {
            CHECK(finding.file_id.find("image.person@example.com") == std::string::npos);
            CHECK(finding.source_id.find("image.person@example.com") == std::string::npos);
        }
    }
    std::error_code error;
    fs::remove_all(root, error);
}

TEST_CASE("Share Check reassembles out-of-order bounded JPEG extended XMP chunks") {
    namespace fs = std::filesystem;
    using nudglet::diagnostics::ShareCheckExtractionReport;
    using nudglet::diagnostics::ShareCheckFindingCategory;
    using nudglet::diagnostics::ShareCheckFindingSource;
    using nudglet::diagnostics::inspect_selected_local_files;

    const fs::path root = make_test_root();
    {
        const fs::path image_path = root / "extended-xmp.jpg";
        constexpr std::string_view guid{"0123456789ABCDEF0123456789ABCDEF"};
        const std::string extended_xmp =
            "<x:xmpmeta xmlns:x=\"adobe:ns:meta/\" "
            "xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\" "
            "xmlns:dc=\"http://purl.org/dc/elements/1.1/\"><rdf:RDF><rdf:Description>"
            "<dc:creator>extended.person&#64;example.com</dc:creator></rdf:Description></rdf:RDF></x:xmpmeta>";
        auto jpeg = add_jpeg_extended_xmp(make_small_jpeg(), extended_xmp, guid);
        REQUIRE_FALSE(jpeg.empty());
        {
            std::ofstream output(image_path, std::ios::binary);
            REQUIRE(output.good());
            output.write(reinterpret_cast<const char*>(jpeg.data()), static_cast<std::streamsize>(jpeg.size()));
            REQUIRE(output.good());
        }

        const std::array<fs::path, 1U> selected{image_path};
        const auto inspected = inspect_selected_local_files(selected, {});
        REQUIRE(std::holds_alternative<ShareCheckExtractionReport>(inspected));
        const auto& report = std::get<ShareCheckExtractionReport>(inspected);
        REQUIRE(report.files.size() == 1U);
        CHECK(report.files[0U].metadata_complete);
        CHECK(std::any_of(report.disclosures.findings.begin(), report.disclosures.findings.end(),
                          [](const auto& finding) {
                              return finding.category == ShareCheckFindingCategory::email_address &&
                                     finding.source == ShareCheckFindingSource::metadata &&
                                     finding.source_id == "image_xmp_0";
                          }));
        for (const auto& finding : report.disclosures.findings) {
            CHECK(finding.file_id.find("extended.person@example.com") == std::string::npos);
            CHECK(finding.source_id.find("extended.person@example.com") == std::string::npos);
        }
    }
    std::error_code error;
    fs::remove_all(root, error);
}

TEST_CASE("Share Check inflates bounded compressed PNG XMP before privacy scanning") {
    namespace fs = std::filesystem;
    using nudglet::diagnostics::ShareCheckExtractionReport;
    using nudglet::diagnostics::ShareCheckFindingCategory;
    using nudglet::diagnostics::ShareCheckFindingSource;
    using nudglet::diagnostics::inspect_selected_local_files;

    const fs::path root = make_test_root();
    {
        const fs::path image_path = root / "compressed-xmp.png";
        const std::string xmp =
            "<?xpacket begin=''?><x:xmpmeta xmlns:x=\"adobe:ns:meta/\" "
            "xmlns:rdf=\"http://www.w3.org/1999/02/22-rdf-syntax-ns#\" "
            "xmlns:dc=\"http://purl.org/dc/elements/1.1/\"><rdf:RDF><rdf:Description>"
            "<dc:creator>compressed.person&#64;example.com</dc:creator></rdf:Description></rdf:RDF></x:xmpmeta>";
        auto png = add_png_xmp(make_small_png(), xmp, true);
        REQUIRE_FALSE(png.empty());
        {
            std::ofstream output(image_path, std::ios::binary);
            REQUIRE(output.good());
            output.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
            REQUIRE(output.good());
        }

        const std::array<fs::path, 1U> selected{image_path};
        const auto inspected = inspect_selected_local_files(selected, {});
        REQUIRE(std::holds_alternative<ShareCheckExtractionReport>(inspected));
        const auto& report = std::get<ShareCheckExtractionReport>(inspected);
        REQUIRE(report.files.size() == 1U);
        CHECK(report.files[0U].metadata_complete);
        CHECK(std::any_of(report.disclosures.findings.begin(), report.disclosures.findings.end(),
                          [](const auto& finding) {
                              return finding.category == ShareCheckFindingCategory::email_address &&
                                     finding.source == ShareCheckFindingSource::metadata &&
                                     finding.source_id == "image_xmp_0";
                          }));
        for (const auto& finding : report.disclosures.findings) {
            CHECK(finding.file_id.find("compressed.person@example.com") == std::string::npos);
            CHECK(finding.source_id.find("compressed.person@example.com") == std::string::npos);
        }
    }
    std::error_code error;
    fs::remove_all(root, error);
}

TEST_CASE("Share Check extraction rejects unsupported files and honors cancellation before reads") {
    using nudglet::OperationError;
    using nudglet::OperationErrorCode;
    using nudglet::diagnostics::ShareCheckExtractionOptions;
    using nudglet::diagnostics::inspect_selected_local_files;

    const std::array<std::filesystem::path, 1U> unsupported{
        std::filesystem::absolute(std::filesystem::temp_directory_path() / "share-check-unsupported.txt"),
    };
    const auto unsupported_result = inspect_selected_local_files(unsupported, ShareCheckExtractionOptions{});
    REQUIRE(std::holds_alternative<OperationError>(unsupported_result));
    CHECK(std::get<OperationError>(unsupported_result).code == OperationErrorCode::unsupported);

    std::stop_source cancellation;
    cancellation.request_stop();
    const std::array<std::filesystem::path, 1U> cancelled_path{unsupported[0U]};
    const auto cancelled_result = inspect_selected_local_files(
        cancelled_path, ShareCheckExtractionOptions{}, cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled_result));
    CHECK(std::get<OperationError>(cancelled_result).code == OperationErrorCode::cancelled);
}

#if defined(NUDGLET_PDFIUM_WORKER_PATH)
TEST_CASE("Share Check extracts bounded PDF metadata annotation text and attachment structure") {
    namespace fs = std::filesystem;
    using nudglet::diagnostics::ShareCheckExtractionOptions;
    using nudglet::diagnostics::ShareCheckFindingCategory;
    using nudglet::diagnostics::ShareCheckFindingSource;
    using nudglet::diagnostics::ShareCheckExtractionReport;
    using nudglet::diagnostics::inspect_selected_local_files;

    const fs::path root = make_test_root();
    {
        const fs::path input = root / "private-surfaces.pdf";
        const auto pdf = make_pdf_with_private_surfaces();
        {
            std::ofstream output(input, std::ios::binary);
            REQUIRE(output.good());
            output.write(pdf.data(), static_cast<std::streamsize>(pdf.size()));
            REQUIRE(output.good());
        }

        ShareCheckExtractionOptions options;
        options.private_temporary_root = root;
        options.pdfium.executable = fs::path(NUDGLET_PDFIUM_WORKER_PATH);
        options.maximum_rendered_pages = 0U;
        const std::array<fs::path, 1U> selected{input};
        const auto inspected = inspect_selected_local_files(selected, options);
        REQUIRE(std::holds_alternative<ShareCheckExtractionReport>(inspected));
        const auto& report = std::get<ShareCheckExtractionReport>(inspected);
        REQUIRE(report.files.size() == 1U);
        CHECK(report.files[0U].metadata_complete);
        CHECK_FALSE(report.files[0U].structure_complete);
        CHECK_FALSE(report.disclosures.inspection_complete);
        CHECK_FALSE(report.disclosures.source_data_mutated);
        CHECK(std::any_of(report.disclosures.findings.begin(), report.disclosures.findings.end(),
                          [](const auto& finding) {
                              return finding.category == ShareCheckFindingCategory::email_address;
                          }));
        CHECK(std::any_of(report.disclosures.findings.begin(), report.disclosures.findings.end(),
                          [](const auto& finding) {
                              return finding.category == ShareCheckFindingCategory::embedded_attachment;
                          }));
        CHECK(std::count_if(report.disclosures.findings.begin(), report.disclosures.findings.end(),
                            [](const auto& finding) {
                                return finding.category == ShareCheckFindingCategory::email_address &&
                                       finding.source == ShareCheckFindingSource::embedded_attachment_content;
                            }) == 1U);
        CHECK(std::count_if(report.disclosures.findings.begin(), report.disclosures.findings.end(),
                            [](const auto& finding) {
                                return finding.category == ShareCheckFindingCategory::email_address &&
                                       finding.source == ShareCheckFindingSource::metadata;
                            }) >= 2U);
        CHECK(std::find(report.coverage_gaps.begin(), report.coverage_gaps.end(),
                        "PDF invisible-text, clipped-text, and occluded-text classification remains incomplete.") !=
              report.coverage_gaps.end());
        for (const auto& finding : report.disclosures.findings) {
            CHECK(finding.file_id.find("metadata.person@example.com") == std::string::npos);
            CHECK(finding.source_id.find("annotation.person@example.com") == std::string::npos);
            CHECK(finding.source_id.find("xmp.person@example.com") == std::string::npos);
            CHECK(finding.source_id.find("embedded.person@example.com") == std::string::npos);
        }

        const fs::path unsupported_attachment = root / "unsupported-attachment.pdf";
        const auto unsupported_pdf = make_pdf_with_private_surfaces("application#2Foctet-stream");
        {
            std::ofstream output(unsupported_attachment, std::ios::binary);
            REQUIRE(output.good());
            output.write(unsupported_pdf.data(), static_cast<std::streamsize>(unsupported_pdf.size()));
            REQUIRE(output.good());
        }
        const std::array<fs::path, 1U> unsupported_selected{unsupported_attachment};
        const auto unsupported_inspected = inspect_selected_local_files(unsupported_selected, options);
        REQUIRE(std::holds_alternative<ShareCheckExtractionReport>(unsupported_inspected));
        const auto& unsupported_report = std::get<ShareCheckExtractionReport>(unsupported_inspected);
        CHECK(std::find(unsupported_report.coverage_gaps.begin(), unsupported_report.coverage_gaps.end(),
                        "One or more PDF embedded-file contents were unsupported or exceeded decoding limits.") !=
              unsupported_report.coverage_gaps.end());

        const fs::path utf32_le_attachment = root / "utf32-le-attachment.pdf";
        const fs::path utf32_be_attachment = root / "utf32-be-attachment.pdf";
        const auto utf32_le_pdf = make_pdf_with_private_surfaces(
            "text#2Fplain", make_utf32_text("le.person@example.com", false));
        const auto utf32_be_pdf = make_pdf_with_private_surfaces(
            "text#2Fplain", make_utf32_text("be.person@example.com", true));
        for (const auto& [path, contents] : std::array<std::pair<fs::path, const std::string*>, 2U>{
                 std::pair{utf32_le_attachment, &utf32_le_pdf}, std::pair{utf32_be_attachment, &utf32_be_pdf}}) {
            std::ofstream output(path, std::ios::binary);
            REQUIRE(output.good());
            output.write(contents->data(), static_cast<std::streamsize>(contents->size()));
            REQUIRE(output.good());
        }
        const std::array<fs::path, 2U> utf32_selected{utf32_le_attachment, utf32_be_attachment};
        const auto utf32_inspected = inspect_selected_local_files(utf32_selected, options);
        REQUIRE(std::holds_alternative<ShareCheckExtractionReport>(utf32_inspected));
        const auto& utf32_report = std::get<ShareCheckExtractionReport>(utf32_inspected);
        REQUIRE(utf32_report.files.size() == 2U);
        CHECK(std::count_if(utf32_report.disclosures.findings.begin(), utf32_report.disclosures.findings.end(),
                            [](const auto& finding) {
                                return finding.category == ShareCheckFindingCategory::email_address &&
                                       finding.source == ShareCheckFindingSource::embedded_attachment_content;
                            }) == 2U);
        for (const auto& finding : utf32_report.disclosures.findings) {
            CHECK(finding.file_id.find("le.person@example.com") == std::string::npos);
            CHECK(finding.file_id.find("be.person@example.com") == std::string::npos);
            CHECK(finding.source_id.find("le.person@example.com") == std::string::npos);
            CHECK(finding.source_id.find("be.person@example.com") == std::string::npos);
        }
    }
    std::error_code error;
    fs::remove_all(root, error);
}
#endif
