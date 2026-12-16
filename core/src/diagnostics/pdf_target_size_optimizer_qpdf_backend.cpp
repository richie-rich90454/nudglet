// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_target_size_optimizer_qpdf_backend.h"
#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/pdf_target_size_optimizer.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libswscale/swscale.h>
}

#include <qpdf/Pipeline.hh>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>
#include <qpdf/QPDFWriter.hh>

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace nudglet::diagnostics {
namespace {

using QpdfObject = QPDFObjectHandle;
using DigestHistogram = std::map<std::string, std::size_t>;
constexpr std::size_t kIoChunkBytes = 64U << 10U;
constexpr std::size_t kMaximumResourceDepth = 32U;
constexpr std::size_t kMaximumResourceReferencesPerPage = 16'384U;
std::atomic<std::uint64_t> g_temporary_file_sequence{1U};

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] bool cancelled(std::stop_token token) noexcept { return token.stop_requested(); }

[[nodiscard]] bool valid_options(const PdfTargetQpdfBackendOptions& options) noexcept {
    return options.maximum_input_bytes > 0U &&
           options.maximum_input_bytes <= kPdfTargetOptimizerQpdfMaximumInputBytes &&
           options.maximum_output_bytes > 0U &&
           options.maximum_output_bytes <= kPdfTargetOptimizerQpdfMaximumOutputBytes &&
           options.maximum_objects > 0U &&
           options.maximum_objects <= kPdfTargetOptimizerQpdfMaximumObjects &&
           options.maximum_images > 0U &&
           options.maximum_images <= kPdfTargetOptimizerQpdfMaximumImages;
}

[[nodiscard]] std::optional<std::string> sha256(std::span<const std::byte> bytes) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0U;
    if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), &digest_size, EVP_sha256(), nullptr) != 1 ||
        digest_size != 32U) return std::nullopt;
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(64U);
    for (unsigned int index = 0U; index < digest_size; ++index) {
        result.push_back(hex[digest[index] >> 4U]);
        result.push_back(hex[digest[index] & 0x0fU]);
    }
    return result;
}

[[nodiscard]] std::string object_id(const QpdfObject& object) {
    const int number = object.getObjectID();
    if (number <= 0) return {};
    return std::to_string(number) + "-" + std::to_string(object.getGeneration());
}

[[nodiscard]] bool read_integer(const QpdfObject& object, std::size_t maximum,
                                std::size_t& value) {
    int parsed = 0;
    if (!object.isInteger() || !object.getValueAsInt(parsed) || parsed <= 0 ||
        static_cast<std::size_t>(parsed) > maximum) return false;
    value = static_cast<std::size_t>(parsed);
    return true;
}

[[nodiscard]] std::string name_value(const QpdfObject& object) {
    if (object.isName()) return object.getName();
    if (object.isArray()) {
        std::string value;
        const int count = std::min(object.getArrayNItems(), 8);
        for (int index = 0; index < count; ++index) {
            if (index != 0) value.append(", ");
            const auto item = object.getArrayItem(index);
            value.append(item.isName() ? item.getName() : "unsupported");
        }
        if (object.getArrayNItems() > count) value.append(", …");
        return value;
    }
    return object.isNull() ? "none" : "complex";
}

[[nodiscard]] bool read_box(const QpdfObject& object, std::array<double, 4U>& box) {
    if (!object.isArray() || object.getArrayNItems() != 4) return false;
    for (int index = 0; index < 4; ++index) {
        double value = 0.0;
        const auto item = object.getArrayItem(index);
        if (!item.isNumber() || !item.getValueAsNumber(value) || !std::isfinite(value)) return false;
        box[static_cast<std::size_t>(index)] = value;
    }
    return box[2U] > box[0U] && box[3U] > box[1U];
}

[[nodiscard]] std::string image_fingerprint(const PdfTargetQpdfImageResource& image,
                                            std::string_view stream_digest) {
    return std::to_string(image.width) + "x" + std::to_string(image.height) + ":" +
           std::to_string(image.bits_per_component) + ":" + image.color_space + ":" +
           image.filter + ":" + std::string(stream_digest);
}

struct InternalImage {
    PdfTargetQpdfImageResource report;
    std::string raw_digest;
    QpdfObject object;
};

struct ParsedPdf {
    QPDF pdf;
    PdfTargetQpdfInspection inspection;
    DigestHistogram reachable_streams;
    std::vector<std::vector<std::string>> page_image_fingerprints;
    std::vector<InternalImage> images;
    bool relationship_scan_complete{true};
    bool safe_for_rewrite{true};
};

[[nodiscard]] bool add_stream_hash(const QpdfObject& object, DigestHistogram& streams,
                                   std::size_t& count, std::stop_token cancellation) {
    if (cancelled(cancellation)) return false;
    QPDFObjectHandle stream_object = object;
    const auto data = stream_object.getRawStreamData();
    if (!data) return false;
    const auto digest = sha256({reinterpret_cast<const std::byte*>(data->getBuffer()), data->getSize()});
    if (!digest) return false;
    ++streams[*digest];
    ++count;
    return true;
}

[[nodiscard]] bool collect_reachable_streams(const QpdfObject& object,
                                             std::set<std::string>& visited_indirect,
                                             DigestHistogram& streams,
                                             std::size_t& stream_count,
                                             std::size_t& node_count,
                                             std::size_t maximum_nodes,
                                             std::size_t depth,
                                             std::stop_token cancellation) {
    if (cancelled(cancellation) || depth > 256U || ++node_count > maximum_nodes) return false;
    if (object.isIndirect()) {
        const auto id = object_id(object);
        if (id.empty() || !visited_indirect.insert(id).second) return true;
    }
    if (object.isStream()) {
        if (!add_stream_hash(object, streams, stream_count, cancellation)) return false;
        const auto dictionary = object.getDict();
        for (const auto& key : dictionary.getKeys()) {
            if (!collect_reachable_streams(dictionary.getKey(key), visited_indirect, streams,
                                           stream_count, node_count, maximum_nodes, depth + 1U,
                                           cancellation)) return false;
        }
        return true;
    }
    if (object.isDictionary()) {
        for (const auto& key : object.getKeys()) {
            if (!collect_reachable_streams(object.getKey(key), visited_indirect, streams,
                                           stream_count, node_count, maximum_nodes, depth + 1U,
                                           cancellation)) return false;
        }
    } else if (object.isArray()) {
        const int count = object.getArrayNItems();
        if (count < 0 || static_cast<std::size_t>(count) > maximum_nodes) return false;
        for (int index = 0; index < count; ++index) {
            if (!collect_reachable_streams(object.getArrayItem(index), visited_indirect, streams,
                                           stream_count, node_count, maximum_nodes, depth + 1U,
                                           cancellation)) return false;
        }
    }
    return true;
}

struct ImageAccumulator {
    InternalImage image;
    std::set<std::size_t> pages;
};

[[nodiscard]] bool add_image(const QpdfObject& object, std::size_t page_number,
                             std::map<std::string, ImageAccumulator>& images,
                             std::vector<std::string>& page_ids,
                             std::vector<std::string>& page_fingerprints,
                             std::size_t maximum_images) {
    const auto dictionary = object.getDict();
    const auto id = object_id(object);
    QPDFObjectHandle stream_object = object;
    const auto data = stream_object.getRawStreamData();
    if (!data || data->getSize() == 0U) return false;
    const auto digest = sha256({reinterpret_cast<const std::byte*>(data->getBuffer()), data->getSize()});
    if (!digest) return false;

    PdfTargetQpdfImageResource report;
    report.object_id = id.empty() ? "direct-image-page-" + std::to_string(page_number) : id;
    report.encoded_bytes = data->getSize();
    report.color_space = name_value(dictionary.getKey("/ColorSpace"));
    report.filter = name_value(dictionary.getKey("/Filter"));
    report.image_samples_are_decoded = false;
    report.recompression_supported = false;
    report.coverage_note = "Encoded image stream inspected; pixel samples were not decoded or rendered.";
    const auto width_ok = read_integer(dictionary.getKey("/Width"), 100'000U, report.width);
    const auto height_ok = read_integer(dictionary.getKey("/Height"), 100'000U, report.height);
    const auto bits_ok = read_integer(dictionary.getKey("/BitsPerComponent"), 64U,
                                      report.bits_per_component);
    if (width_ok && height_ok && report.width <= 100'000'000U / report.height) {
        report.pixel_count = report.width * report.height;
    } else {
        report.coverage_note = "Image dimensions are absent or outside the inspection bounds; samples were not decoded.";
    }
    if (!bits_ok) report.bits_per_component = 0U;
    const auto image_mask = dictionary.getKey("/ImageMask");
    const bool has_unsupported_image_mask = !image_mask.isNull() &&
        (!image_mask.isBool() || image_mask.getBoolValue());
    const bool simple_dct_rgb = !id.empty() &&
        object.getDict().getKey("/Filter").isNameAndEquals("/DCTDecode") &&
        dictionary.getKey("/ColorSpace").isNameAndEquals("/DeviceRGB") &&
        report.bits_per_component == 8U && width_ok && height_ok &&
        report.width <= kRasterImageDecoderMaximumDimension &&
        report.height <= kRasterImageDecoderMaximumDimension &&
        report.pixel_count > 0U && report.pixel_count <= kRasterImageDecoderMaximumPixels &&
        data->getSize() <= kRasterImageDecoderMaximumInputBytes &&
        dictionary.getKey("/Decode").isNull() && dictionary.getKey("/DecodeParms").isNull() &&
        dictionary.getKey("/Mask").isNull() && dictionary.getKey("/SMask").isNull() &&
        !has_unsupported_image_mask;
    report.recompression_supported = simple_dct_rgb;
    if (simple_dct_rgb) {
        report.coverage_note = "Supported for bounded JPEG recompression: 8-bit DeviceRGB DCT image, without masks or custom decode parameters.";
    } else {
        report.coverage_note = "Inspection only. Recompression is limited to 8-bit DeviceRGB DCT images without masks, custom decode parameters, or unsupported dimensions.";
    }
    const auto fingerprint = image_fingerprint(report, *digest);

    const std::string key = id.empty() ? report.object_id + "-" + *digest : id;
    auto found = images.find(key);
    if (found == images.end()) {
        if (images.size() >= maximum_images) return false;
        ImageAccumulator accumulator;
        accumulator.image.report = std::move(report);
        accumulator.image.raw_digest = *digest;
        accumulator.image.object = object;
        found = images.emplace(key, std::move(accumulator)).first;
    } else if (found->second.image.raw_digest != *digest) {
        return false;
    }
    found->second.pages.insert(page_number);
    page_ids.push_back(found->second.image.report.object_id);
    page_fingerprints.push_back(fingerprint);
    return true;
}

[[nodiscard]] bool scan_resources(const QpdfObject& resources, std::size_t page_number,
                                  std::size_t depth, std::size_t& references,
                                  std::set<std::string>& visited_forms,
                                  std::map<std::string, ImageAccumulator>& images,
                                  std::vector<std::string>& page_ids,
                                  std::vector<std::string>& page_fingerprints,
                                  bool& contains_forms,
                                  bool& complete,
                                  std::size_t maximum_images,
                                  std::stop_token cancellation) {
    if (cancelled(cancellation)) return false;
    if (depth > kMaximumResourceDepth) {
        complete = false;
        return true;
    }
    if (resources.isNull()) return true;
    if (!resources.isDictionary()) {
        complete = false;
        return true;
    }
    const auto xobjects = resources.getKey("/XObject");
    if (xobjects.isNull()) return true;
    if (!xobjects.isDictionary()) {
        complete = false;
        return true;
    }
    for (const auto& name : xobjects.getKeys()) {
        if (cancelled(cancellation) || ++references > kMaximumResourceReferencesPerPage) return false;
        const auto object = xobjects.getKey(name);
        if (!object.isStream()) {
            complete = false;
            continue;
        }
        const auto subtype = object.getDict().getKey("/Subtype");
        if (subtype.isNameAndEquals("/Image")) {
            if (!add_image(object, page_number, images, page_ids, page_fingerprints, maximum_images)) {
                complete = false;
            }
        } else if (subtype.isNameAndEquals("/Form")) {
            contains_forms = true;
            const auto form_id = object_id(object);
            if (!form_id.empty() && !visited_forms.insert(form_id).second) continue;
            const auto form_resources = object.getDict().getKey("/Resources");
            if (form_resources.isNull()) {
                complete = false;
                continue;
            }
            if (!scan_resources(form_resources, page_number, depth + 1U, references,
                                visited_forms, images, page_ids, page_fingerprints,
                                contains_forms, complete, maximum_images, cancellation)) return false;
        } else {
            complete = false;
        }
    }
    return true;
}

[[nodiscard]] bool has_signature(QPDF& pdf, std::stop_token cancellation) {
    for (const auto& object : pdf.getAllObjects()) {
        if (cancelled(cancellation)) return true;
        if (!object.isDictionary() && !object.isStream()) continue;
        const auto dictionary = object.isStream() ? object.getDict() : object;
        if (dictionary.getKey("/ByteRange").isArray() ||
            dictionary.getKey("/Type").isNameAndEquals("/Sig") ||
            dictionary.getKey("/Type").isNameAndEquals("/DocTimeStamp")) return true;
    }
    return false;
}

[[nodiscard]] bool parse_pdf_impl(std::span<const std::byte> bytes,
                                  const std::filesystem::path& source_path,
                                  const PdfTargetQpdfBackendOptions& options,
                                  std::stop_token cancellation,
                                  ParsedPdf& parsed) {
    if (bytes.empty() || bytes.size() > options.maximum_input_bytes || cancelled(cancellation)) return false;
    parsed.pdf.setSuppressWarnings(true);
    parsed.pdf.setMaxWarnings(100U);
    parsed.pdf.setAttemptRecovery(false);
    try {
        parsed.pdf.processMemoryFile("Nudglet Keep This Page Sharp", 
                                     reinterpret_cast<const char*>(bytes.data()), bytes.size(), nullptr);
    } catch (...) {
        return false;
    }
    if (cancelled(cancellation) || parsed.pdf.isEncrypted()) {
        parsed.safe_for_rewrite = false;
        parsed.inspection.limitations.push_back("Encrypted PDFs are not supported by this local writer.");
        return false;
    }
    const int object_count = parsed.pdf.getObjectCount();
    if (object_count <= 0 || static_cast<std::size_t>(object_count) > options.maximum_objects) return false;
    parsed.inspection.source_path = source_path;
    parsed.inspection.source_pdf_bytes = bytes.size();
    parsed.inspection.object_count = static_cast<std::size_t>(object_count);
    const auto source_digest = sha256(bytes);
    if (!source_digest) return false;
    parsed.inspection.source_sha256 = *source_digest;

    std::vector<QPDFPageObjectHelper> page_helpers;
    try {
        page_helpers = QPDFPageDocumentHelper::get(parsed.pdf).getAllPages();
    } catch (...) {
        return false;
    }
    if (page_helpers.empty() || page_helpers.size() > kPdfTargetOptimizerMaximumPages) return false;
    if (has_signature(parsed.pdf, cancellation)) {
        if (cancelled(cancellation)) return false;
        parsed.safe_for_rewrite = false;
        parsed.inspection.limitations.push_back("Digitally signed PDFs are not rewritten because any qpdf rewrite invalidates their signatures.");
    }
    const auto catalog = parsed.pdf.getRoot();
    if (!catalog.getKey("/AcroForm").isNull()) {
        parsed.safe_for_rewrite = false;
        parsed.inspection.limitations.push_back("AcroForm PDFs are not rewritten because interactive form appearances are outside this writer's preservation contract.");
    }

    std::map<std::string, ImageAccumulator> images;
    parsed.inspection.pages.reserve(page_helpers.size());
    parsed.page_image_fingerprints.resize(page_helpers.size());
    for (std::size_t index = 0U; index < page_helpers.size(); ++index) {
        if (cancelled(cancellation)) return false;
        auto& helper = page_helpers[index];
        PdfTargetQpdfPageInspection page;
        page.page_number = index + 1U;
        if (!read_box(helper.getMediaBox(), page.media_box)) return false;
        const auto rotation = helper.getAttribute("/Rotate", false);
        if (!rotation.isNull() && (!rotation.isInteger() || !rotation.getValueAsInt(page.rotation_degrees))) return false;
        const auto annotations = helper.getObjectHandle().getKey("/Annots");
        if (!annotations.isNull() && (!annotations.isArray() || annotations.getArrayNItems() != 0)) {
            parsed.safe_for_rewrite = false;
            parsed.inspection.limitations.push_back("Pages with annotations are inspected but not rewritten; annotation appearances and links are outside this writer's preservation contract.");
        }
        std::set<std::string> visited_forms;
        std::size_t references = 0U;
        bool complete = true;
        const auto resources = helper.getAttribute("/Resources", true);
        if (!scan_resources(resources, page.page_number, 0U, references, visited_forms,
                            images, page.image_object_ids,
                            parsed.page_image_fingerprints[index], page.contains_form_xobjects,
                            complete, options.maximum_images, cancellation)) return false;
        if (!complete) {
            parsed.relationship_scan_complete = false;
            parsed.inspection.limitations.push_back("One or more page/form image-resource relationships could not be resolved within bounds; no output copy will be created.");
        }
        std::sort(page.image_object_ids.begin(), page.image_object_ids.end());
        std::sort(parsed.page_image_fingerprints[index].begin(), parsed.page_image_fingerprints[index].end());
        parsed.inspection.pages.push_back(std::move(page));
    }
    for (auto& [key, accumulator] : images) {
        (void)key;
        accumulator.image.report.page_numbers.assign(accumulator.pages.begin(), accumulator.pages.end());
        accumulator.image.report.shared_across_pages = accumulator.pages.size() > 1U;
        parsed.images.push_back(std::move(accumulator.image));
    }
    std::sort(parsed.images.begin(), parsed.images.end(), [](const auto& left, const auto& right) {
        return left.report.object_id < right.report.object_id;
    });
    for (const auto& image : parsed.images) parsed.inspection.images.push_back(image.report);

    std::set<std::string> visited;
    std::size_t node_count = 0U;
    if (!collect_reachable_streams(parsed.pdf.getRoot(), visited, parsed.reachable_streams,
                                   parsed.inspection.reachable_stream_count, node_count,
                                   options.maximum_objects * 8U, 0U, cancellation)) return false;
    const auto warnings = parsed.pdf.getWarnings();
    parsed.inspection.qpdf_warnings_free = warnings.empty();
    if (!warnings.empty()) {
        parsed.safe_for_rewrite = false;
        parsed.inspection.limitations.push_back("qpdf reported parse warnings; no candidate copy will be written.");
    }
    parsed.inspection.copy_writer_supported = parsed.safe_for_rewrite &&
                                              parsed.relationship_scan_complete &&
                                              parsed.inspection.qpdf_warnings_free;
    parsed.inspection.limitations.push_back("This review parses PDF structure and encoded image-stream metadata only. It does not decode image pixels, render pages, or create visual before-and-after previews.");
    parsed.inspection.limitations.push_back("The copy operation packs non-stream PDF objects into object streams and reuses all reachable stream data byte-for-byte. It does not recompress image samples or promise that every PDF will become smaller.");
    parsed.inspection.limitations.push_back("Image-resource traversal follows page and Form XObject resources. Annotation appearances and interactive form appearances are excluded and block copy creation.");
    return true;
}

[[nodiscard]] bool parse_pdf(std::span<const std::byte> bytes,
                             const std::filesystem::path& source_path,
                             const PdfTargetQpdfBackendOptions& options,
                             std::stop_token cancellation,
                             ParsedPdf& parsed) {
    try {
        return parse_pdf_impl(bytes, source_path, options, cancellation, parsed);
    } catch (...) {
        return false;
    }
}

class BoundedMemoryPipeline final : public Pipeline {
public:
    BoundedMemoryPipeline(std::size_t maximum_bytes, std::stop_token cancellation)
        : Pipeline("Nudglet bounded Keep This Page Sharp output", nullptr),
          maximum_bytes_(maximum_bytes), cancellation_(cancellation) {}
    void write(unsigned char const* data, std::size_t length) override {
        if (cancelled(cancellation_)) throw std::runtime_error("cancelled");
        if ((length > 0U && data == nullptr) || length > maximum_bytes_ - bytes_.size()) {
            throw std::length_error("PDF output bound exceeded");
        }
        if (length == 0U) return;
        const auto* first = reinterpret_cast<const std::byte*>(data);
        bytes_.insert(bytes_.end(), first, first + length);
    }
    void finish() override {
        if (cancelled(cancellation_)) throw std::runtime_error("cancelled");
        finished_ = true;
    }
    [[nodiscard]] bool finished() const noexcept { return finished_; }
    [[nodiscard]] std::vector<std::byte> take_bytes() { return std::move(bytes_); }
private:
    std::size_t maximum_bytes_{};
    std::stop_token cancellation_;
    std::vector<std::byte> bytes_;
    bool finished_{};
};

[[nodiscard]] bool read_bounded_file(const std::filesystem::path& path, std::size_t maximum_bytes,
                                     std::stop_token cancellation, std::vector<std::byte>& bytes) {
    bytes.clear();
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER size{};
    const bool regular = GetFileInformationByHandle(file, &info) != 0 &&
                         (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
                         GetFileSizeEx(file, &size) != 0 && size.QuadPart > 0 &&
                         static_cast<unsigned long long>(size.QuadPart) <= maximum_bytes;
    if (!regular) { CloseHandle(file); return false; }
    bytes.reserve(static_cast<std::size_t>(size.QuadPart));
    std::array<std::byte, kIoChunkBytes> buffer{};
    for (;;) {
        if (cancelled(cancellation)) { CloseHandle(file); bytes.clear(); return false; }
        DWORD read = 0U;
        if (ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr) == 0) {
            CloseHandle(file); bytes.clear(); return false;
        }
        if (read == 0U) break;
        if (read > maximum_bytes - bytes.size()) { CloseHandle(file); bytes.clear(); return false; }
        bytes.insert(bytes.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(read));
    }
    CloseHandle(file);
    return bytes.size() == static_cast<std::size_t>(size.QuadPart);
#else
    const int file = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (file < 0) return false;
    struct stat info{};
    if (fstat(file, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
        static_cast<unsigned long long>(info.st_size) > maximum_bytes) {
        close(file); return false;
    }
    bytes.reserve(static_cast<std::size_t>(info.st_size));
    std::array<std::byte, kIoChunkBytes> buffer{};
    for (;;) {
        if (cancelled(cancellation)) { close(file); bytes.clear(); return false; }
        const auto count = read(file, buffer.data(), buffer.size());
        if (count < 0) {
            if (errno == EINTR) continue;
            close(file); bytes.clear(); return false;
        }
        if (count == 0) break;
        const auto amount = static_cast<std::size_t>(count);
        if (amount > maximum_bytes - bytes.size()) { close(file); bytes.clear(); return false; }
        bytes.insert(bytes.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(amount));
    }
    close(file);
    return bytes.size() == static_cast<std::size_t>(info.st_size);
#endif
}

[[nodiscard]] bool path_is_same(const std::filesystem::path& source,
                                const std::filesystem::path& output) {
    std::error_code error_code;
    const auto absolute_source = std::filesystem::absolute(source, error_code).lexically_normal();
    if (error_code) return true;
    const auto absolute_output = std::filesystem::absolute(output, error_code).lexically_normal();
    if (error_code) return true;
    if (absolute_source == absolute_output) return true;
    const bool output_exists = std::filesystem::exists(absolute_output, error_code);
    if (error_code || !output_exists) return false;
    error_code.clear();
    const bool same_file = std::filesystem::equivalent(absolute_source, absolute_output, error_code);
    return error_code || same_file;
}

[[nodiscard]] bool write_all_exclusive(const std::filesystem::path& path,
                                       std::span<const std::byte> bytes,
                                       std::stop_token cancellation) {
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    std::size_t offset = 0U;
    bool success = true;
    while (offset < bytes.size()) {
        if (cancelled(cancellation)) { success = false; break; }
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD written = 0U;
        if (WriteFile(file, bytes.data() + offset, amount, &written, nullptr) == 0 || written != amount) {
            success = false; break;
        }
        offset += written;
    }
    if (success && FlushFileBuffers(file) == 0) success = false;
    CloseHandle(file);
    if (!success) DeleteFileW(path.c_str());
    return success;
#else
    const int file = open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (file < 0) return false;
    std::size_t offset = 0U;
    bool success = true;
    while (offset < bytes.size()) {
        if (cancelled(cancellation)) { success = false; break; }
        const auto count = write(file, bytes.data() + offset, bytes.size() - offset);
        if (count < 0) {
            if (errno == EINTR) continue;
            success = false; break;
        }
        if (count == 0) { success = false; break; }
        offset += static_cast<std::size_t>(count);
    }
    if (success && fsync(file) != 0) success = false;
    close(file);
    if (!success) unlink(path.c_str());
    return success;
#endif
}

[[nodiscard]] std::filesystem::path temporary_sibling(const std::filesystem::path& output) {
    const auto sequence = g_temporary_file_sequence.fetch_add(1U, std::memory_order_relaxed);
#if defined(_WIN32)
    const auto process_id = static_cast<unsigned long long>(GetCurrentProcessId());
    return output.parent_path() / (output.filename().wstring() + L".nudglet-" +
                                   std::to_wstring(process_id) + L"-" + std::to_wstring(sequence) + L".tmp");
#else
    const auto process_id = static_cast<unsigned long long>(getpid());
    return output.parent_path() / (output.filename().string() + ".nudglet-" +
                                   std::to_string(process_id) + "-" + std::to_string(sequence) + ".tmp");
#endif
}

void remove_published_candidate_if_matches(const std::filesystem::path& path,
                                           std::string_view expected_digest,
                                           std::size_t maximum_bytes) {
    std::vector<std::byte> bytes;
    if (!read_bounded_file(path, maximum_bytes, {}, bytes)) return;
    const auto digest = sha256(bytes);
    if (!digest || *digest != expected_digest) return;
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

[[nodiscard]] bool publish_no_replace(const std::filesystem::path& output,
                                      std::span<const std::byte> bytes,
                                      std::stop_token cancellation) {
    std::error_code error_code;
    const auto output_status = std::filesystem::symlink_status(output, error_code);
    if (output_status.type() != std::filesystem::file_type::not_found) return false;
    if (error_code && error_code != std::errc::no_such_file_or_directory) return false;
    // A missing output path still reports ENOENT here; do not let it poison the parent check.
    error_code.clear();
    const auto parent = output.parent_path().empty() ? std::filesystem::current_path(error_code)
                                                      : output.parent_path();
    if (error_code || !std::filesystem::is_directory(parent, error_code) || error_code) return false;
    for (unsigned attempt = 0U; attempt < 8U; ++attempt) {
        const auto temporary = temporary_sibling(output);
        if (!write_all_exclusive(temporary, bytes, cancellation)) {
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            if (cancelled(cancellation)) return false;
            continue;
        }
        if (cancelled(cancellation)) {
            std::filesystem::remove(temporary, error_code);
            return false;
        }
#if defined(_WIN32)
        const bool moved = MoveFileExW(temporary.c_str(), output.c_str(), MOVEFILE_WRITE_THROUGH) != 0;
#else
        const bool moved = link(temporary.c_str(), output.c_str()) == 0;
        unlink(temporary.c_str());
#endif
        if (moved) return true;
        std::filesystem::remove(temporary, error_code);
        return false;
    }
    return false;
}

[[nodiscard]] bool same_box(const std::array<double, 4U>& left,
                            const std::array<double, 4U>& right) noexcept {
    for (std::size_t index = 0U; index < left.size(); ++index) {
        if (std::abs(left[index] - right[index]) > 1.0e-8) return false;
    }
    return true;
}

[[nodiscard]] bool valid_sha256_hex(std::string_view value) noexcept {
    if (value.size() != 64U) return false;
    for (const char character : value) {
        if (!((character >= '0' && character <= '9') || (character >= 'a' && character <= 'f'))) return false;
    }
    return true;
}

[[nodiscard]] bool valid_optimization_options(const PdfTargetQpdfOptimizationOptions& options,
                                             const PdfTargetQpdfBackendOptions& backend) noexcept {
    if (options.target_bytes == 0U || options.target_bytes > backend.maximum_output_bytes ||
        !std::isfinite(options.maximum_normalized_quality_loss) ||
        options.maximum_normalized_quality_loss < 0.0 || options.maximum_normalized_quality_loss > 1.0 ||
        options.jpeg_quality_steps.empty() ||
        options.jpeg_quality_steps.size() > kPdfTargetOptimizerQpdfMaximumRecompressionSteps ||
        options.maximum_total_decoded_pixels == 0U ||
        options.maximum_total_decoded_pixels > kPdfTargetOptimizerQpdfMaximumDecodedPixels ||
        options.maximum_total_candidate_bytes == 0U ||
        options.maximum_total_candidate_bytes > kPdfTargetOptimizerQpdfMaximumCandidateBytes ||
        options.maximum_candidate_writes == 0U ||
        options.maximum_candidate_writes > kPdfTargetOptimizerQpdfMaximumCandidateWrites ||
        options.image_quality_selections.size() > kPdfTargetOptimizerQpdfMaximumImages ||
        (!options.expected_source_sha256.empty() && !valid_sha256_hex(options.expected_source_sha256))) return false;
    unsigned previous = 100U;
    for (const unsigned quality : options.jpeg_quality_steps) {
        if (quality < 20U || quality > 95U || quality >= previous) return false;
        previous = quality;
    }
    for (const auto& selection : options.image_quality_selections) {
        if (selection.image_object_id.empty() || selection.jpeg_quality < 20U ||
            selection.jpeg_quality > 95U ||
            pdf_target_jpeg_quality_setting_loss_proxy(selection.jpeg_quality) >
                options.maximum_normalized_quality_loss) return false;
    }
    return true;
}

[[nodiscard]] unsigned jpeg_quality_qscale(unsigned quality) noexcept {
    const auto scaled = 31U - ((quality - 20U) * 29U / 75U);
    return std::clamp(scaled, 2U, 31U);
}

struct AvCodecDeleter { void operator()(AVCodecContext* value) const noexcept { avcodec_free_context(&value); } };
struct AvFrameDeleter { void operator()(AVFrame* value) const noexcept { av_frame_free(&value); } };
struct AvPacketDeleter { void operator()(AVPacket* value) const noexcept { av_packet_free(&value); } };
struct SwsDeleter { void operator()(SwsContext* value) const noexcept { sws_freeContext(value); } };

[[nodiscard]] OperationResult<std::vector<std::uint8_t>> encode_pdf_jpeg(
    const DecodedRasterImage& image, unsigned quality, std::size_t maximum_output_bytes,
    std::stop_token cancellation) {
    const auto fail = [](OperationErrorCode code, std::string message) -> OperationResult<std::vector<std::uint8_t>> {
        return OperationError{code, std::move(message)};
    };
    if (cancelled(cancellation)) return fail(OperationErrorCode::cancelled, "PDF image recompression was cancelled.");
    if (image.width == 0U || image.height == 0U || quality < 20U || quality > 95U ||
        image.width > kRasterImageDecoderMaximumDimension || image.height > kRasterImageDecoderMaximumDimension ||
        image.width > kRasterImageDecoderMaximumPixels / image.height ||
        image.row_stride != static_cast<std::size_t>(image.width) * 3U ||
        image.rgb24.size() != image.row_stride * static_cast<std::size_t>(image.height)) {
        return fail(OperationErrorCode::invalid_input, "Decoded PDF image dimensions or RGB layout are outside the recompression bounds.");
    }
    const AVCodec* encoder = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (encoder == nullptr) return fail(OperationErrorCode::unsupported, "The linked FFmpeg build has no baseline JPEG encoder.");
    AVPixelFormat pixel_format = AV_PIX_FMT_YUVJ444P;
#if LIBAVCODEC_VERSION_MAJOR >= 61
    const void* supported_formats = nullptr;
    int supported_format_count = 0;
    if (avcodec_get_supported_config(nullptr, encoder, AV_CODEC_CONFIG_PIX_FORMAT, 0U, &supported_formats,
                                    &supported_format_count) == 0 &&
        supported_formats != nullptr) {
        const auto* formats = static_cast<const AVPixelFormat*>(supported_formats);
        bool supported = false;
        for (int index = 0; index < supported_format_count; ++index) {
            if (formats[index] == AV_PIX_FMT_YUVJ444P) { pixel_format = formats[index]; supported = true; break; }
        }
        if (!supported) {
            for (int index = 0; index < supported_format_count; ++index) {
                if (formats[index] == AV_PIX_FMT_YUVJ422P || formats[index] == AV_PIX_FMT_YUVJ420P) {
                    pixel_format = formats[index]; supported = true; break;
                }
            }
        }
        if (!supported) return fail(OperationErrorCode::unsupported, "The linked JPEG encoder has no supported YCbCr pixel format.");
    }
#else
    if (encoder->pix_fmts != nullptr) {
        bool supported = false;
        for (const auto* item = encoder->pix_fmts; *item != AV_PIX_FMT_NONE; ++item) {
            if (*item == AV_PIX_FMT_YUVJ444P) { pixel_format = *item; supported = true; break; }
        }
        if (!supported) {
            for (const auto* item = encoder->pix_fmts; *item != AV_PIX_FMT_NONE; ++item) {
                if (*item == AV_PIX_FMT_YUVJ422P || *item == AV_PIX_FMT_YUVJ420P) {
                    pixel_format = *item; supported = true; break;
                }
            }
        }
        if (!supported) return fail(OperationErrorCode::unsupported, "The linked JPEG encoder has no supported YCbCr pixel format.");
    }
#endif
    std::unique_ptr<AVCodecContext, AvCodecDeleter> context(avcodec_alloc_context3(encoder));
    if (!context) return fail(OperationErrorCode::internal_error, "Could not allocate the bounded PDF JPEG encoder.");
    context->width = static_cast<int>(image.width);
    context->height = static_cast<int>(image.height);
    context->pix_fmt = pixel_format;
    context->time_base = AVRational{1, 1};
    context->thread_count = 1;
    context->color_range = AVCOL_RANGE_JPEG;
    context->flags |= AV_CODEC_FLAG_QSCALE;
    const int qscale = static_cast<int>(jpeg_quality_qscale(quality));
    context->global_quality = qscale * FF_QP2LAMBDA;
    context->qmin = qscale;
    context->qmax = qscale;
    int status = avcodec_open2(context.get(), encoder, nullptr);
    if (status < 0) return fail(OperationErrorCode::unsupported, "The linked JPEG encoder could not open the selected quality mode.");

    std::unique_ptr<AVFrame, AvFrameDeleter> frame(av_frame_alloc());
    std::unique_ptr<AVPacket, AvPacketDeleter> packet(av_packet_alloc());
    if (!frame || !packet) return fail(OperationErrorCode::internal_error, "Could not allocate bounded JPEG frame buffers.");
    frame->format = context->pix_fmt;
    frame->width = context->width;
    frame->height = context->height;
    frame->pts = 0;
    frame->quality = context->global_quality;
    status = av_frame_get_buffer(frame.get(), 32);
    if (status < 0) return fail(OperationErrorCode::internal_error, "Could not allocate the JPEG frame pixels.");
    status = av_frame_make_writable(frame.get());
    if (status < 0) return fail(OperationErrorCode::internal_error, "The JPEG frame pixels are not writable.");
    std::unique_ptr<SwsContext, SwsDeleter> scaler(sws_getContext(
        context->width, context->height, AV_PIX_FMT_RGB24, context->width, context->height,
        context->pix_fmt, SWS_BICUBIC, nullptr, nullptr, nullptr));
    if (!scaler) return fail(OperationErrorCode::unsupported, "FFmpeg cannot convert the PDF image to JPEG pixels.");
    const std::uint8_t* source_planes[4]{image.rgb24.data(), nullptr, nullptr, nullptr};
    const int source_strides[4]{static_cast<int>(image.row_stride), 0, 0, 0};
    const int converted_rows = sws_scale(scaler.get(), source_planes, source_strides, 0,
        context->height, frame->data, frame->linesize);
    if (converted_rows != context->height)
        return fail(OperationErrorCode::io_error, "FFmpeg returned an incomplete PDF JPEG frame.");
    if (cancelled(cancellation)) return fail(OperationErrorCode::cancelled, "PDF image recompression was cancelled.");

    std::vector<std::uint8_t> encoded;
    const auto drain = [&]() -> std::optional<OperationErrorCode> {
        for (;;) {
            if (cancelled(cancellation)) return OperationErrorCode::cancelled;
            status = avcodec_receive_packet(context.get(), packet.get());
            if (status == AVERROR(EAGAIN) || status == AVERROR_EOF) return std::nullopt;
            if (status < 0) return OperationErrorCode::io_error;
            if (packet->size < 0 || static_cast<std::size_t>(packet->size) > maximum_output_bytes - encoded.size())
                return OperationErrorCode::invalid_input;
            encoded.insert(encoded.end(), packet->data, packet->data + packet->size);
            av_packet_unref(packet.get());
        }
    };
    status = avcodec_send_frame(context.get(), frame.get());
    if (status < 0) return fail(OperationErrorCode::io_error, "The JPEG encoder rejected a PDF image frame.");
    auto drain_error = drain();
    if (drain_error.has_value()) {
        return fail(*drain_error, *drain_error == OperationErrorCode::cancelled
            ? "PDF image recompression was cancelled." : "The JPEG candidate exceeded its output bound or could not be encoded.");
    }
    status = avcodec_send_frame(context.get(), nullptr);
    if (status < 0 && status != AVERROR_EOF)
        return fail(OperationErrorCode::io_error, "The JPEG encoder could not finish a PDF image candidate.");
    if (status != AVERROR_EOF) {
        drain_error = drain();
        if (drain_error.has_value())
            return fail(*drain_error, "The JPEG encoder returned an incomplete PDF image candidate.");
    }
    if (encoded.empty()) return fail(OperationErrorCode::io_error, "The JPEG encoder returned an empty image candidate.");
    return encoded;
}

struct EncodedImageOption {
    unsigned quality{};
    double normalized_loss{};
    std::vector<std::uint8_t> bytes;
};

struct ImageCandidateSet {
    const InternalImage* source{};
    std::vector<EncodedImageOption> options;
};

[[nodiscard]] bool write_optimization_candidate(
    std::span<const std::byte> source_bytes, const std::filesystem::path& source_path,
    const PdfTargetQpdfBackendOptions& backend_options,
    const std::map<std::string, const EncodedImageOption*>& changes,
    std::size_t maximum_output_bytes, std::stop_token cancellation,
    std::vector<std::byte>& output_bytes) {
    ParsedPdf candidate;
    if (!parse_pdf(source_bytes, source_path, backend_options, cancellation, candidate) ||
        !candidate.inspection.copy_writer_supported) return false;
    for (const auto& [id, option] : changes) {
        if (cancelled(cancellation) || option == nullptr) return false;
        const auto image = std::find_if(candidate.images.begin(), candidate.images.end(),
            [&](const InternalImage& item) { return item.report.object_id == id; });
        if (image == candidate.images.end() || !image->report.recompression_supported) return false;
        const std::string encoded(reinterpret_cast<const char*>(option->bytes.data()), option->bytes.size());
        image->object.replaceStreamData(encoded, QpdfObject::newName("/DCTDecode"), QpdfObject::newNull());
        image->object.setFilterOnWrite(true);
    }
    if (cancelled(cancellation)) return false;
    BoundedMemoryPipeline output(maximum_output_bytes, cancellation);
    try {
        QPDFWriter writer(candidate.pdf);
        writer.setDecodeLevel(qpdf_dl_none);
        writer.setCompressStreams(false);
        writer.setRecompressFlate(false);
        writer.setObjectStreamMode(qpdf_o_generate);
        writer.setOutputPipeline(&output);
        writer.write();
    } catch (...) {
        return false;
    }
    if (!output.finished() || cancelled(cancellation)) return false;
    output_bytes = output.take_bytes();
    if (output_bytes.empty() || output_bytes.size() > maximum_output_bytes) return false;
    return true;
}

[[nodiscard]] bool same_page_geometry(const PdfTargetQpdfInspection& before,
                                      const PdfTargetQpdfInspection& after) noexcept {
    if (before.pages.size() != after.pages.size()) return false;
    for (std::size_t index = 0U; index < before.pages.size(); ++index) {
        const auto& left = before.pages[index];
        const auto& right = after.pages[index];
        if (left.page_number != right.page_number || left.rotation_degrees != right.rotation_degrees ||
            !same_box(left.media_box, right.media_box)) return false;
    }
    return true;
}

[[nodiscard]] bool decrement_digest(DigestHistogram& histogram, std::string_view digest) {
    const auto found = histogram.find(std::string(digest));
    if (found == histogram.end() || found->second == 0U) return false;
    if (--found->second == 0U) histogram.erase(found);
    return true;
}

} // namespace

double pdf_target_jpeg_quality_setting_loss_proxy(unsigned jpeg_quality) noexcept {
    if (jpeg_quality < 20U || jpeg_quality > 95U)
        return std::numeric_limits<double>::quiet_NaN();
    return static_cast<double>(jpeg_quality_qscale(jpeg_quality) - 2U) / 29.0;
}

OperationResult<PdfTargetQpdfInspection> inspect_pdf_target_size_file(
    const std::filesystem::path& source_path,
    const PdfTargetQpdfBackendOptions& options,
    std::stop_token cancellation) {
    if (cancelled(cancellation)) return error(OperationErrorCode::cancelled, "PDF inspection was cancelled before local file access.");
    if (!valid_options(options) || source_path.empty())
        return error(OperationErrorCode::invalid_input, "PDF inspection path or qpdf limits are invalid.");
    std::vector<std::byte> source_bytes;
    if (!read_bounded_file(source_path, options.maximum_input_bytes, cancellation, source_bytes)) {
        if (cancelled(cancellation)) return error(OperationErrorCode::cancelled, "PDF inspection was cancelled while reading the local file.");
        return error(OperationErrorCode::io_error, "Choose a bounded regular local PDF file; symbolic links and non-regular files are not accepted.");
    }
    ParsedPdf parsed;
    if (!parse_pdf(source_bytes, source_path, options, cancellation, parsed)) {
        if (cancelled(cancellation)) return error(OperationErrorCode::cancelled, "PDF inspection was cancelled between bounded qpdf stages.");
        return error(OperationErrorCode::unsupported, "qpdf could not complete bounded page, image-resource, and stream inspection for this PDF.");
    }
    return std::move(parsed.inspection);
}

OperationResult<PdfTargetQpdfCopyResult> create_pdf_target_size_compact_copy(
    const std::filesystem::path& source_path,
    const std::filesystem::path& output_path,
    const std::vector<std::size_t>& protected_page_numbers,
    const PdfTargetQpdfBackendOptions& options,
    std::stop_token cancellation) {
    if (cancelled(cancellation)) return error(OperationErrorCode::cancelled, "PDF compaction was cancelled before local file access.");
    if (!valid_options(options) || source_path.empty() || output_path.empty() || path_is_same(source_path, output_path))
        return error(OperationErrorCode::invalid_input, "PDF source, new output path, or qpdf limits are invalid.");
    std::vector<std::byte> source_bytes;
    if (!read_bounded_file(source_path, options.maximum_input_bytes, cancellation, source_bytes)) {
        if (cancelled(cancellation)) return error(OperationErrorCode::cancelled, "PDF compaction was cancelled while reading the local file.");
        return error(OperationErrorCode::io_error, "The source must be a bounded regular local PDF; symbolic links are not accepted.");
    }
    ParsedPdf source;
    if (!parse_pdf(source_bytes, source_path, options, cancellation, source)) {
        if (cancelled(cancellation)) return error(OperationErrorCode::cancelled, "PDF compaction was cancelled during source inspection.");
        return error(OperationErrorCode::unsupported, "qpdf could not complete safe source inspection; no output file was created.");
    }
    if (!source.inspection.copy_writer_supported) {
        return error(OperationErrorCode::unsupported, "This PDF uses page-relative structures or incomplete image-resource coverage outside the safe copy writer's supported scope.");
    }
    std::set<std::size_t> protected_pages;
    for (const auto page_number : protected_page_numbers) {
        if (page_number == 0U || page_number > source.inspection.pages.size() ||
            !protected_pages.insert(page_number).second) {
            return error(OperationErrorCode::invalid_input, "Protected page selections must be unique one-based page numbers in the inspected document.");
        }
    }
    if (cancelled(cancellation)) return error(OperationErrorCode::cancelled, "PDF compaction was cancelled before the qpdf writer started.");

    const auto maximum_candidate_bytes = std::min(options.maximum_output_bytes, source_bytes.size() - 1U);
    BoundedMemoryPipeline output(maximum_candidate_bytes, cancellation);
    try {
        QPDFWriter writer(source.pdf);
        writer.setDecodeLevel(qpdf_dl_none);
        writer.setCompressStreams(false);
        writer.setRecompressFlate(false);
        writer.setObjectStreamMode(qpdf_o_generate);
        writer.setOutputPipeline(&output);
        writer.write();
    } catch (...) {
        if (cancelled(cancellation)) return error(OperationErrorCode::cancelled, "PDF compaction was cancelled while qpdf wrote its bounded candidate.");
        return error(OperationErrorCode::unsupported, "qpdf could not produce a bounded lossless object-stream candidate.");
    }
    if (!output.finished() || cancelled(cancellation)) {
        if (cancelled(cancellation)) return error(OperationErrorCode::cancelled, "PDF compaction was cancelled before candidate verification.");
        return error(OperationErrorCode::io_error, "qpdf did not finish the candidate PDF stream.");
    }
    auto output_bytes = output.take_bytes();
    if (output_bytes.empty() || output_bytes.size() >= source_bytes.size()) {
        return error(OperationErrorCode::unsupported, "Lossless object packing did not produce a smaller PDF; no copy was saved.");
    }
    if (cancelled(cancellation)) return error(OperationErrorCode::cancelled, "PDF compaction was cancelled before independent candidate inspection.");

    ParsedPdf reopened;
    if (!parse_pdf(output_bytes, output_path, options, cancellation, reopened) ||
        !reopened.inspection.qpdf_warnings_free) {
        if (cancelled(cancellation)) return error(OperationErrorCode::cancelled, "PDF candidate verification was cancelled before publication.");
        return error(OperationErrorCode::unsupported, "The qpdf candidate could not be independently reopened without warnings; no copy was saved.");
    }
    if (source.inspection.pages.size() != reopened.inspection.pages.size() ||
        source.reachable_streams != reopened.reachable_streams ||
        source.page_image_fingerprints != reopened.page_image_fingerprints) {
        return error(OperationErrorCode::unsupported, "Candidate verification found changed reachable streams, page geometry coverage, or image-resource coverage; no copy was saved.");
    }
    bool geometry_preserved = true;
    for (std::size_t index = 0U; index < source.inspection.pages.size(); ++index) {
        const auto& before = source.inspection.pages[index];
        const auto& after = reopened.inspection.pages[index];
        if (before.page_number != after.page_number || before.rotation_degrees != after.rotation_degrees ||
            !same_box(before.media_box, after.media_box)) {
            geometry_preserved = false;
            break;
        }
    }
    if (!geometry_preserved) return error(OperationErrorCode::unsupported, "Candidate verification found changed page geometry; no copy was saved.");
    if (cancelled(cancellation)) return error(OperationErrorCode::cancelled, "PDF compaction was cancelled before safe no-overwrite publication.");

    std::error_code path_error;
    const auto absolute_source = std::filesystem::absolute(source_path, path_error).lexically_normal();
    if (path_error) return error(OperationErrorCode::invalid_input, "The source path could not be resolved.");
    const auto absolute_output = std::filesystem::absolute(output_path, path_error).lexically_normal();
    if (path_error || path_is_same(absolute_source, absolute_output))
        return error(OperationErrorCode::invalid_input, "The output must resolve to a distinct new file path.");
    if (!publish_no_replace(absolute_output, output_bytes, cancellation)) {
        if (cancelled(cancellation)) return error(OperationErrorCode::cancelled, "PDF compaction was cancelled before the new output path was published.");
        return error(OperationErrorCode::io_error, "The verified copy could not be published without replacing an existing path.");
    }

    std::vector<std::byte> source_readback;
    std::vector<std::byte> output_readback;
    if (!read_bounded_file(absolute_source, options.maximum_input_bytes, {}, source_readback) ||
        !read_bounded_file(absolute_output, options.maximum_output_bytes, {}, output_readback)) {
        return error(OperationErrorCode::io_error, "The published copy or original source could not be read back for exact evidence.");
    }
    const auto source_readback_digest = sha256(source_readback);
    const auto output_digest = sha256(output_bytes);
    const auto output_readback_digest = sha256(output_readback);
    if (!source_readback_digest || !output_digest || !output_readback_digest ||
        *source_readback_digest != source.inspection.source_sha256 ||
        *output_digest != *output_readback_digest || output_readback != output_bytes) {
        if (output_digest) remove_published_candidate_if_matches(absolute_output, *output_digest,
                                                                 options.maximum_output_bytes);
        return error(OperationErrorCode::io_error, "Published-copy readback or source-preservation evidence did not match; the copy is not reported as verified.");
    }
    const auto source_objects = source.inspection.object_count;
    const auto output_objects = reopened.inspection.object_count;
    const auto packed_objects = source_objects > output_objects ? source_objects - output_objects : 0U;
    return PdfTargetQpdfCopyResult{
        absolute_source,
        absolute_output,
        source_bytes.size(),
        output_readback.size(),
        source_bytes.size() - output_readback.size(),
        source.inspection.source_sha256,
        *output_readback_digest,
        true,
        true,
        true,
        geometry_preserved,
        true,
        true,
        protected_pages.size(),
        packed_objects,
        {
            "The output uses qpdf object streams for PDF dictionaries; all reachable source streams were byte-for-byte identical on reopen.",
            "Protected pages retain their page boxes, rotation, image-resource coverage, and the same underlying reachable streams. PDF object numbering and dictionary packing may differ.",
            "Image samples are reused without decoding or recompression. No visual page render, pixel comparison, lossy quality adjustment, or exact target-size optimization was performed.",
            "A PDF rewrite can invalidate digital signatures; signed PDFs are rejected. Annotations and interactive forms are also rejected because their appearance streams are outside this writer's preservation contract."
        }
    };
}

OperationResult<PdfTargetQpdfOptimizationResult> optimize_pdf_target_size_file(
    const std::filesystem::path& source_path,
    const std::filesystem::path& output_path,
    const PdfTargetQpdfOptimizationOptions& options,
    const PdfTargetQpdfBackendOptions& backend_options,
    std::stop_token cancellation) {
    if (cancelled(cancellation))
        return error(OperationErrorCode::cancelled, "PDF image optimization was cancelled before local file access.");
    if (!valid_options(backend_options) || !valid_optimization_options(options, backend_options) ||
        source_path.empty() || output_path.empty() || path_is_same(source_path, output_path)) {
        return error(OperationErrorCode::invalid_input,
                     "PDF optimization paths, target, JPEG quality selections, setting-proxy ceiling, or bounded candidate limits are invalid.");
    }
    std::vector<std::byte> source_bytes;
    if (!read_bounded_file(source_path, backend_options.maximum_input_bytes, cancellation, source_bytes)) {
        if (cancelled(cancellation))
            return error(OperationErrorCode::cancelled, "PDF optimization was cancelled while reading the local source.");
        return error(OperationErrorCode::io_error,
                     "Choose a bounded regular local PDF; symbolic links and non-regular files are not accepted.");
    }
    ParsedPdf source;
    if (!parse_pdf(source_bytes, source_path, backend_options, cancellation, source)) {
        if (cancelled(cancellation))
            return error(OperationErrorCode::cancelled, "PDF optimization was cancelled during source inspection.");
        return error(OperationErrorCode::unsupported,
                     "qpdf could not complete safe source inspection; no output file was created.");
    }
    if (!options.expected_source_sha256.empty() &&
        options.expected_source_sha256 != source.inspection.source_sha256) {
        return error(OperationErrorCode::io_error,
                     "The local PDF changed after inspection; inspect the current source and retry.");
    }
    if (!source.inspection.copy_writer_supported) {
        return error(OperationErrorCode::unsupported,
                     "This PDF has signatures, unsupported page appearances, or incomplete image-resource coverage outside the safe optimizer's scope.");
    }

    std::set<std::size_t> protected_pages;
    for (const auto page_number : options.protected_page_numbers) {
        if (page_number == 0U || page_number > source.inspection.pages.size() ||
            !protected_pages.insert(page_number).second) {
            return error(OperationErrorCode::invalid_input,
                         "Protected page selections must be unique one-based page numbers in the inspected document.");
        }
    }
    std::map<std::string, const InternalImage*> images_by_id;
    for (const auto& image : source.images) images_by_id.emplace(image.report.object_id, &image);
    std::set<std::string> protected_images;
    for (const auto& image_id : options.protected_image_object_ids) {
        if (image_id.empty() || !protected_images.insert(image_id).second ||
            !images_by_id.contains(image_id)) {
            return error(OperationErrorCode::invalid_input,
                         "Protected image selections must be unique image object IDs from the current inspection.");
        }
    }
    std::map<std::string, unsigned> selected_quality_by_image;
    for (const auto& selection : options.image_quality_selections) {
        const auto image = images_by_id.find(selection.image_object_id);
        if (image == images_by_id.end()) {
            return error(OperationErrorCode::invalid_input,
                         "A selected JPEG quality must name an image object ID from the current inspection.");
        }
        const auto& report = image->second->report;
        const bool page_is_protected = std::any_of(report.page_numbers.begin(), report.page_numbers.end(),
            [&](std::size_t page) { return protected_pages.contains(page); });
        if (protected_images.contains(selection.image_object_id) || page_is_protected) {
            return error(OperationErrorCode::invalid_input,
                         "A JPEG quality cannot be selected for an explicitly protected image or protected page.");
        }
        if (options.minimum_image_pixels != 0U && report.pixel_count < options.minimum_image_pixels) {
            return error(OperationErrorCode::invalid_input,
                         "A JPEG quality cannot be selected for an image protected by the minimum-pixel policy.");
        }
        if (!report.recompression_supported) {
            return error(OperationErrorCode::unsupported,
                         "A JPEG quality cannot be selected for an image outside the supported recompression scope.");
        }
        if (!selected_quality_by_image.emplace(selection.image_object_id, selection.jpeg_quality).second) {
            return error(OperationErrorCode::invalid_input,
                         "Selected JPEG quality settings must use unique inspected image object IDs.");
        }
    }

    std::vector<ImageCandidateSet> candidate_sets;
    std::size_t decoded_pixels = 0U;
    std::size_t encoded_candidate_bytes = 0U;
    std::vector<std::string> limitations;
    std::vector<const InternalImage*> candidate_images;
    candidate_images.reserve(source.images.size());
    for (const auto& image : source.images) candidate_images.push_back(&image);
    std::stable_sort(candidate_images.begin(), candidate_images.end(), [&](const auto* left, const auto* right) {
        return selected_quality_by_image.contains(left->report.object_id) &&
               !selected_quality_by_image.contains(right->report.object_id);
    });
    for (const auto* image_pointer : candidate_images) {
        const auto& image = *image_pointer;
        if (cancelled(cancellation))
            return error(OperationErrorCode::cancelled, "PDF image candidate generation was cancelled.");
        const bool page_is_protected = std::any_of(image.report.page_numbers.begin(), image.report.page_numbers.end(),
            [&](std::size_t page) { return protected_pages.contains(page); });
        const auto selected_quality = selected_quality_by_image.find(image.report.object_id);
        const bool has_user_selected_quality = selected_quality != selected_quality_by_image.end();
        if (protected_images.contains(image.report.object_id) || page_is_protected ||
            (options.minimum_image_pixels != 0U && image.report.pixel_count < options.minimum_image_pixels) ||
            !image.report.recompression_supported) continue;
        if (image.report.pixel_count == 0U ||
            image.report.pixel_count > options.maximum_total_decoded_pixels - decoded_pixels) {
            if (has_user_selected_quality) {
                return error(OperationErrorCode::unsupported,
                             "The selected image quality exceeds the aggregate decoded-pixel limit.");
            }
            limitations.push_back("Image " + image.report.object_id +
                " remained unchanged because adding its pixels would exceed the total decode bound.");
            continue;
        }
        QPDFObjectHandle image_object = image.object;
        const auto raw = image_object.getRawStreamData();
        if (!raw || raw->getSize() == 0U || raw->getSize() > kRasterImageDecoderMaximumInputBytes) {
            if (has_user_selected_quality) {
                return error(OperationErrorCode::unsupported,
                             "The explicitly selected image could not be read inside the encoded-stream bound.");
            }
            limitations.push_back("Image " + image.report.object_id +
                " remained unchanged because its encoded stream could not be read within bounds.");
            continue;
        }
        const auto* encoded_data = reinterpret_cast<const std::uint8_t*>(raw->getBuffer());
        RasterImageDecodeOptions decode_options;
        decode_options.maximum_input_bytes = kRasterImageDecoderMaximumInputBytes;
        decode_options.maximum_pixels = std::min(options.maximum_total_decoded_pixels, kRasterImageDecoderMaximumPixels);
        decode_options.maximum_dimension = kRasterImageDecoderMaximumDimension;
        decode_options.maximum_output_bytes = kRasterImageDecoderMaximumOutputBytes;
        const auto decoded_result = decode_raster_image_bytes(
            {encoded_data, raw->getSize()}, decode_options, cancellation);
        if (const auto* failure = std::get_if<OperationError>(&decoded_result)) {
            if (failure->code == OperationErrorCode::cancelled) return *failure;
            if (has_user_selected_quality) {
                return error(OperationErrorCode::unsupported,
                             "The explicitly selected image could not be decoded inside the configured bounds.");
            }
            limitations.push_back("Image " + image.report.object_id +
                " remained unchanged because FFmpeg could not decode it inside the supported bounds.");
            continue;
        }
        auto decoded = std::get<DecodedRasterImage>(decoded_result);
        if (decoded.width != image.report.width || decoded.height != image.report.height ||
            decoded.rgb24.empty()) {
            if (has_user_selected_quality) {
                return error(OperationErrorCode::unsupported,
                             "The explicitly selected image decoded with dimensions outside its PDF dictionary.");
            }
            limitations.push_back("Image " + image.report.object_id +
                " remained unchanged because decoded dimensions did not match its PDF dictionary.");
            continue;
        }
        decoded_pixels += image.report.pixel_count;
        ImageCandidateSet candidates;
        candidates.source = &image;
        std::size_t previous_size = image.report.encoded_bytes;
        bool stop_candidate_generation = false;
        const auto encode_quality = [&](unsigned quality) -> std::optional<OperationError> {
            const double loss = pdf_target_jpeg_quality_setting_loss_proxy(quality);
            auto encoded_result = encode_pdf_jpeg(decoded, quality,
                std::min(options.maximum_total_candidate_bytes - encoded_candidate_bytes,
                         kRasterImageDecoderMaximumInputBytes), cancellation);
            if (const auto* failure = std::get_if<OperationError>(&encoded_result)) {
                if (failure->code == OperationErrorCode::cancelled) return *failure;
                if (failure->code == OperationErrorCode::invalid_input) {
                    if (has_user_selected_quality) {
                        return error(OperationErrorCode::unsupported,
                                     "The selected JPEG candidate exceeds the aggregate candidate-byte limit.");
                    }
                    limitations.push_back("Candidate generation stopped at the configured aggregate JPEG byte bound.");
                    stop_candidate_generation = true;
                    return std::nullopt;
                }
                if (has_user_selected_quality) {
                    return error(OperationErrorCode::unsupported,
                                 "The linked JPEG encoder could not create the explicitly selected candidate.");
                }
                limitations.push_back("Image " + image.report.object_id +
                    " remained unchanged because the linked JPEG encoder could not create a candidate.");
                stop_candidate_generation = true;
                return std::nullopt;
            }
            auto bytes = std::get<std::vector<std::uint8_t>>(std::move(encoded_result));
            if (bytes.size() >= previous_size) return std::nullopt;
            if (bytes.size() > options.maximum_total_candidate_bytes - encoded_candidate_bytes) {
                if (has_user_selected_quality) {
                    return error(OperationErrorCode::unsupported,
                                 "The selected JPEG candidate exceeds the aggregate candidate-byte limit.");
                }
                limitations.push_back("Candidate generation stopped at the configured aggregate JPEG byte bound.");
                stop_candidate_generation = true;
                return std::nullopt;
            }
            previous_size = bytes.size();
            encoded_candidate_bytes += bytes.size();
            candidates.options.push_back({quality, loss, std::move(bytes)});
            return std::nullopt;
        };
        if (has_user_selected_quality) {
            if (const auto failure = encode_quality(selected_quality->second); failure.has_value()) return *failure;
        } else {
            for (const unsigned quality : options.jpeg_quality_steps) {
                if (pdf_target_jpeg_quality_setting_loss_proxy(quality) > options.maximum_normalized_quality_loss)
                    continue;
                if (const auto failure = encode_quality(quality); failure.has_value()) return *failure;
                if (stop_candidate_generation) break;
            }
        }
        if (has_user_selected_quality && candidates.options.empty()) {
            return error(OperationErrorCode::unsupported,
                         "The explicitly selected JPEG quality did not produce a smaller bounded candidate for this image.");
        }
        if (!candidates.options.empty()) candidate_sets.push_back(std::move(candidates));
    }

    const auto maximum_candidate_size = backend_options.maximum_output_bytes;
    std::vector<std::optional<std::size_t>> selected(candidate_sets.size());
    std::vector<bool> user_selected_quality(candidate_sets.size(), false);
    for (std::size_t index = 0U; index < candidate_sets.size(); ++index) {
        const auto found = selected_quality_by_image.find(candidate_sets[index].source->report.object_id);
        if (found == selected_quality_by_image.end()) continue;
        const auto candidate = std::find_if(candidate_sets[index].options.begin(), candidate_sets[index].options.end(),
            [&](const EncodedImageOption& option) { return option.quality == found->second; });
        if (candidate == candidate_sets[index].options.end()) {
            return error(OperationErrorCode::internal_error,
                         "The explicitly selected JPEG candidate was not retained for output generation.");
        }
        selected[index] = static_cast<std::size_t>(std::distance(candidate_sets[index].options.begin(), candidate));
        user_selected_quality[index] = true;
    }
    std::vector<std::byte> exact_candidate;
    std::size_t candidate_writes = 0U;
    bool target_met = false;
    for (;;) {
        if (cancelled(cancellation))
            return error(OperationErrorCode::cancelled, "PDF optimization was cancelled before candidate verification.");
        std::map<std::string, const EncodedImageOption*> selected_images;
        for (std::size_t index = 0U; index < selected.size(); ++index) {
            if (selected[index].has_value()) {
                selected_images.emplace(candidate_sets[index].source->report.object_id,
                    &candidate_sets[index].options[*selected[index]]);
            }
        }
        if (candidate_writes >= options.maximum_candidate_writes) {
            limitations.push_back("The exact-size search stopped at its configured candidate-write limit.");
            break;
        }
        std::vector<std::byte> current_candidate;
        if (!write_optimization_candidate(source_bytes, source_path, backend_options, selected_images,
                                          maximum_candidate_size, cancellation, current_candidate)) {
            if (cancelled(cancellation))
                return error(OperationErrorCode::cancelled, "PDF optimization was cancelled during a bounded qpdf candidate write.");
            return error(OperationErrorCode::unsupported,
                         "qpdf could not create a bounded candidate from the selected supported image streams.");
        }
        ++candidate_writes;
        exact_candidate = std::move(current_candidate);
        if (exact_candidate.size() <= options.target_bytes) {
            target_met = true;
            break;
        }

        std::optional<std::size_t> best_set;
        double best_cost_per_saved_byte = std::numeric_limits<double>::infinity();
        for (std::size_t index = 0U; index < candidate_sets.size(); ++index) {
            if (user_selected_quality[index]) continue;
            const std::size_t next_index = selected[index].has_value() ? *selected[index] + 1U : 0U;
            if (next_index >= candidate_sets[index].options.size()) continue;
            const auto& option = candidate_sets[index].options[next_index];
            const auto previous_bytes = selected[index].has_value()
                ? candidate_sets[index].options[*selected[index]].bytes.size()
                : candidate_sets[index].source->report.encoded_bytes;
            if (option.bytes.size() >= previous_bytes) continue;
            const double previous_loss = selected[index].has_value()
                ? candidate_sets[index].options[*selected[index]].normalized_loss : 0.0;
            const double added_loss = std::max(0.0, option.normalized_loss - previous_loss);
            const double saved_bytes = static_cast<double>(previous_bytes - option.bytes.size());
            const double score = added_loss * static_cast<double>(candidate_sets[index].source->report.pixel_count) /
                                 std::max(1.0, saved_bytes);
            if (score < best_cost_per_saved_byte) {
                best_cost_per_saved_byte = score;
                best_set = index;
            }
        }
        if (!best_set.has_value()) break;
        const std::size_t next_index = selected[*best_set].has_value() ? *selected[*best_set] + 1U : 0U;
        selected[*best_set] = next_index;
    }

    PdfTargetQpdfOptimizationResult result;
    result.source_path = source_path;
    std::error_code output_path_error;
    result.output_path = std::filesystem::absolute(output_path, output_path_error).lexically_normal();
    if (output_path_error)
        return error(OperationErrorCode::invalid_input, "The output path could not be resolved safely.");
    result.source_sha256 = source.inspection.source_sha256;
    result.source_pdf_bytes = source_bytes.size();
    result.target_bytes = options.target_bytes;
    result.target_met = target_met;
    result.protected_page_count = protected_pages.size();
    result.protected_image_count = protected_images.size();
    result.requested_image_quality_selections = options.image_quality_selections;
    result.limitations = std::move(limitations);
    if (!target_met) {
        if (!exact_candidate.empty()) result.exact_output_pdf_bytes = exact_candidate.size();
        result.output_path.clear();
        result.limitations.push_back("No output was created because no bounded candidate satisfied the exact measured maximum target size and requested quality/pixel policy.");
        std::vector<std::byte> source_readback;
        if (!read_bounded_file(source_path, backend_options.maximum_input_bytes, cancellation, source_readback)) {
            if (cancelled(cancellation))
                return error(OperationErrorCode::cancelled, "PDF optimization was cancelled before source-preservation verification.");
            return error(OperationErrorCode::io_error, "The source could not be read back after the target-size search.");
        }
        const auto source_readback_digest = sha256(source_readback);
        if (!source_readback_digest || *source_readback_digest != source.inspection.source_sha256 ||
            source_readback != source_bytes) {
            return error(OperationErrorCode::io_error, "The source changed while the bounded target-size search was running.");
        }
        result.source_unchanged = true;
        return result;
    }

    for (std::size_t index = 0U; index < selected.size(); ++index) {
        if (!selected[index].has_value()) continue;
        const auto& image = *candidate_sets[index].source;
        const auto& option = candidate_sets[index].options[*selected[index]];
        result.image_changes.push_back({image.report.object_id, image.report.page_numbers,
            image.report.encoded_bytes, option.bytes.size(), image.report.width, image.report.height,
            option.quality, option.normalized_loss, image.report.shared_across_pages,
            user_selected_quality[index]});
    }
    std::set<std::size_t> affected_pages;
    for (const auto& change : result.image_changes) {
        affected_pages.insert(change.page_numbers.begin(), change.page_numbers.end());
    }
    result.affected_page_numbers.assign(affected_pages.begin(), affected_pages.end());

    ParsedPdf reopened;
    if (!parse_pdf(exact_candidate, result.output_path, backend_options, cancellation, reopened) ||
        !reopened.inspection.qpdf_warnings_free) {
        if (cancelled(cancellation))
            return error(OperationErrorCode::cancelled, "PDF output verification was cancelled before publication.");
        return error(OperationErrorCode::unsupported,
                     "The optimized PDF could not be independently reopened without warnings; no file was saved.");
    }
    result.qpdf_reopen_verified = true;
    result.page_geometry_preserved = same_page_geometry(source.inspection, reopened.inspection);
    if (!result.page_geometry_preserved)
        return error(OperationErrorCode::unsupported, "The optimized candidate changed page count, boxes, or rotation; no output was saved.");

    DigestHistogram expected_streams = source.reachable_streams;
    auto expected_page_images = source.page_image_fingerprints;
    for (const auto& change : result.image_changes) {
        const auto found = images_by_id.find(change.object_id);
        if (found == images_by_id.end())
            return error(OperationErrorCode::internal_error, "An optimized image was not present in the original inspection.");
        const auto& source_image = *found->second;
        const auto selected_it = std::find_if(candidate_sets.begin(), candidate_sets.end(),
            [&](const ImageCandidateSet& set) { return set.source->report.object_id == change.object_id; });
        if (selected_it == candidate_sets.end())
            return error(OperationErrorCode::internal_error, "An optimized image candidate could not be correlated to the source.");
        const auto set_index = static_cast<std::size_t>(std::distance(candidate_sets.begin(), selected_it));
        const auto& encoded = selected_it->options[*selected[set_index]].bytes;
        const auto digest = sha256({reinterpret_cast<const std::byte*>(encoded.data()), encoded.size()});
        if (!digest || !decrement_digest(expected_streams, source_image.raw_digest))
            return error(OperationErrorCode::unsupported, "The source stream inventory could not account for a changed image safely.");
        ++expected_streams[*digest];
        const auto old_fingerprint = image_fingerprint(source_image.report, source_image.raw_digest);
        const auto new_fingerprint = image_fingerprint(source_image.report, *digest);
        for (const auto page_number : change.page_numbers) {
            if (page_number == 0U || page_number > expected_page_images.size())
                return error(OperationErrorCode::internal_error, "An optimized image referenced an invalid page number.");
            auto& fingerprints = expected_page_images[page_number - 1U];
            for (auto& fingerprint : fingerprints) {
                if (fingerprint == old_fingerprint) fingerprint = new_fingerprint;
            }
            std::sort(fingerprints.begin(), fingerprints.end());
        }
    }
    result.all_non_candidate_streams_preserved = expected_streams == reopened.reachable_streams;
    result.vector_content_preserved = result.all_non_candidate_streams_preserved;
    result.font_content_preserved = result.all_non_candidate_streams_preserved;
    result.protected_pages_preserved = true;
    result.protected_images_preserved = true;
    if (source.page_image_fingerprints.size() != reopened.page_image_fingerprints.size()) {
        result.protected_pages_preserved = false;
    } else {
        for (std::size_t index = 0U; index < source.page_image_fingerprints.size(); ++index) {
            auto expected = source.page_image_fingerprints[index];
            auto actual = reopened.page_image_fingerprints[index];
            std::sort(expected.begin(), expected.end());
            std::sort(actual.begin(), actual.end());
            if (protected_pages.contains(index + 1U) && expected != actual) result.protected_pages_preserved = false;
            if (expected_page_images[index] != actual) result.protected_images_preserved = false;
            if (source.inspection.pages[index].image_object_ids.size() !=
                reopened.inspection.pages[index].image_object_ids.size()) result.protected_images_preserved = false;
        }
    }
    if (!result.all_non_candidate_streams_preserved || !result.protected_pages_preserved ||
        !result.protected_images_preserved || !result.vector_content_preserved || !result.font_content_preserved) {
        return error(OperationErrorCode::unsupported,
                     "Independent verification found a changed non-candidate stream, protected page, image relationship, vector stream, or font stream; no output was saved.");
    }
    if (cancelled(cancellation))
        return error(OperationErrorCode::cancelled, "PDF optimization was cancelled before safe no-overwrite publication.");

    std::error_code path_error;
    const auto absolute_source = std::filesystem::absolute(source_path, path_error).lexically_normal();
    if (path_error) return error(OperationErrorCode::invalid_input, "The source path could not be resolved.");
    const auto absolute_output = std::filesystem::absolute(output_path, path_error).lexically_normal();
    if (path_error || path_is_same(absolute_source, absolute_output))
        return error(OperationErrorCode::invalid_input, "The output must resolve to a distinct new file path.");
    if (!publish_no_replace(absolute_output, exact_candidate, cancellation)) {
        if (cancelled(cancellation)) return error(OperationErrorCode::cancelled, "PDF optimization was cancelled before output publication.");
        return error(OperationErrorCode::io_error, "The verified optimized PDF could not be published without replacing an existing path.");
    }
    std::vector<std::byte> source_readback;
    std::vector<std::byte> output_readback;
    const auto output_candidate_digest = sha256(exact_candidate);
    if (!read_bounded_file(absolute_source, backend_options.maximum_input_bytes, {}, source_readback) ||
        !read_bounded_file(absolute_output, backend_options.maximum_output_bytes, {}, output_readback)) {
        if (output_candidate_digest)
            remove_published_candidate_if_matches(absolute_output, *output_candidate_digest,
                                                  backend_options.maximum_output_bytes);
        return error(OperationErrorCode::io_error, "The source or optimized output could not be read back for exact byte verification.");
    }
    const auto source_readback_digest = sha256(source_readback);
    const auto output_readback_digest = sha256(output_readback);
    if (!source_readback_digest || !output_candidate_digest || !output_readback_digest ||
        *source_readback_digest != source.inspection.source_sha256 ||
        *output_candidate_digest != *output_readback_digest || output_readback != exact_candidate) {
        if (output_candidate_digest) remove_published_candidate_if_matches(absolute_output, *output_candidate_digest,
                                                                            backend_options.maximum_output_bytes);
        return error(OperationErrorCode::io_error,
                     "Published output read-back or source-preservation evidence did not match; no verified result is reported.");
    }
    result.output_path = absolute_output;
    result.exact_output_pdf_bytes = output_readback.size();
    result.bytes_saved = source_readback.size() > output_readback.size()
        ? source_readback.size() - output_readback.size() : 0U;
    result.source_unchanged = true;
    result.output_readback_matches = true;
    result.output_sha256 = *output_readback_digest;
    result.exact_target_size_verified = output_readback.size() <= options.target_bytes;
    result.output_created = true;
    result.limitations.push_back("Image recompression changed only selected simple DeviceRGB JPEG streams. The normalized quality-loss value reflects the encoder setting; no perceptual quality score is claimed.");
    result.limitations.push_back("All selected pages remain vector PDFs. No page or whole-document rasterization was used. The changed-page list can be rendered by the separately installed PDFium worker for before/after preview and pixel comparison.");
    result.limitations.push_back("JPEG recompression supports only bounded 8-bit DeviceRGB DCT images without masks, custom decode arrays, or custom decode parameters. Other image resources remain unchanged.");
    if (!result.exact_target_size_verified) {
        if (output_candidate_digest)
            remove_published_candidate_if_matches(absolute_output, *output_candidate_digest,
                                                  backend_options.maximum_output_bytes);
        return error(OperationErrorCode::io_error, "The read-back output exceeded the requested maximum target; it was not reported as a successful optimization.");
    }
    return result;
}

} // namespace nudglet::diagnostics
