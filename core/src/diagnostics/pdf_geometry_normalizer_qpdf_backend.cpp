// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_geometry_normalizer_qpdf_backend.h"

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
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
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
using StreamHistogram = std::map<std::string, std::size_t>;

inline constexpr std::size_t kFileIoChunkBytes = 64U << 10U;
inline constexpr std::size_t kMaximumPageTreePages = kPdfGeometryNormalizerMaximumPages;

[[nodiscard]] OperationError fail(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationError invalid_options() {
    return fail(OperationErrorCode::invalid_input,
                "PDF geometry input or configured qpdf bounds are invalid.");
}

[[nodiscard]] OperationError parse_failure() {
    return fail(OperationErrorCode::unsupported,
                "qpdf could not inspect this PDF without recovery or unsupported page-relative features.");
}

[[nodiscard]] OperationError write_failure() {
    return fail(OperationErrorCode::io_error,
                "The bounded qpdf writer could not create and verify the normalized PDF copy.");
}

[[nodiscard]] bool cancelled(std::stop_token token) noexcept {
    return token.stop_requested();
}

[[nodiscard]] bool valid_backend_options(const PdfGeometryQpdfBackendOptions& options) noexcept {
    return options.maximum_input_bytes > 0U &&
           options.maximum_input_bytes <= kPdfGeometryQpdfMaximumInputBytes &&
           options.maximum_output_bytes > 0U &&
           options.maximum_output_bytes <= kPdfGeometryQpdfMaximumOutputBytes &&
           options.maximum_objects > 0U &&
           options.maximum_objects <= kPdfGeometryQpdfMaximumObjects;
}

[[nodiscard]] std::optional<std::string> sha256(std::span<const std::byte> bytes) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0U;
    if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), &digest_size, EVP_sha256(), nullptr) != 1 ||
        digest_size != 32U) {
        return std::nullopt;
    }
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(64U);
    for (unsigned int index = 0U; index < digest_size; ++index) {
        const auto value = digest[index];
        result.push_back(hex[value >> 4U]);
        result.push_back(hex[value & 0x0fU]);
    }
    return result;
}

[[nodiscard]] std::optional<std::string> sha256(std::string_view bytes) {
    return sha256({reinterpret_cast<const std::byte*>(bytes.data()), bytes.size()});
}

[[nodiscard]] bool qpdf_box(const QpdfObject& value, PdfGeometryBox& box) {
    if (!value.isArray() || value.getArrayNItems() != 4) return false;
    std::array<double, 4U> coordinates{};
    for (int index = 0; index < 4; ++index) {
        const auto item = value.getArrayItem(index);
        if (!item.isNumber() || !item.getValueAsNumber(coordinates[static_cast<std::size_t>(index)]) ||
            !std::isfinite(coordinates[static_cast<std::size_t>(index)])) {
            return false;
        }
    }
    box = PdfGeometryBox{coordinates[0U], coordinates[1U], coordinates[2U], coordinates[3U]};
    return box.right > box.left && box.top > box.bottom;
}

[[nodiscard]] QpdfObject qpdf_box(const PdfGeometryBox& box) {
    return QpdfObject::newArray({QpdfObject::newReal(box.left, 10),
                                 QpdfObject::newReal(box.bottom, 10),
                                 QpdfObject::newReal(box.right, 10),
                                 QpdfObject::newReal(box.top, 10)});
}

[[nodiscard]] bool qpdf_page_facts(QPDFPageObjectHelper& page, std::size_t page_number,
                                  PdfGeometryPageFacts& facts) {
    facts.page_number = page_number;
    if (!qpdf_box(page.getMediaBox(), facts.media_box) ||
        !qpdf_box(page.getCropBox(), facts.crop_box.emplace()) ||
        !qpdf_box(page.getBleedBox(), facts.bleed_box.emplace()) ||
        !qpdf_box(page.getTrimBox(), facts.trim_box.emplace()) ||
        !qpdf_box(page.getArtBox(), facts.art_box.emplace())) {
        return false;
    }

    const auto rotate = page.getAttribute("/Rotate", false);
    if (!rotate.isNull()) {
        int value = 0;
        if (!rotate.isInteger() || !rotate.getValueAsInt(value)) return false;
        facts.rotation_degrees = value;
    }
    const auto user_unit = page.getObjectHandle().getKey("/UserUnit");
    if (!user_unit.isNull()) {
        if (!user_unit.isNumber() || !user_unit.getValueAsNumber(facts.user_unit) ||
            !std::isfinite(facts.user_unit)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool contains_signature_marker(const QpdfObject& object) {
    if (!object.isDictionary() && !object.isStream()) return false;
    const auto dictionary = object.isStream() ? object.getDict() : object;
    if (dictionary.getKey("/Type").isNameAndEquals("/Sig") ||
        dictionary.getKey("/Type").isNameAndEquals("/DocTimeStamp")) {
        return true;
    }
    return dictionary.getKey("/ByteRange").isArray();
}

[[nodiscard]] bool page_has_unsupported_features(const QPDFObjectHandle& page) {
    const auto annotations = page.getKey("/Annots");
    if (!annotations.isNull()) {
        if (!annotations.isArray()) return true;
        if (annotations.getArrayNItems() != 0) return true;
    }
    constexpr std::array<std::string_view, 6U> page_relative_keys{
        "/AA", "/Trans", "/Dur", "/PresSteps", "/Thumb", "/B"};
    return std::any_of(page_relative_keys.begin(), page_relative_keys.end(),
                       [&](std::string_view key) { return !page.getKey(std::string(key)).isNull(); });
}

[[nodiscard]] bool document_has_unsupported_features(QPDF& pdf,
                                                       const std::vector<QPDFPageObjectHelper>& pages) {
    if (pdf.isEncrypted()) return true;
    const auto catalog = pdf.getRoot();
    constexpr std::array<std::string_view, 7U> catalog_keys{
        "/AcroForm", "/Outlines", "/OpenAction", "/Dests", "/Threads", "/Perms", "/StructTreeRoot"};
    if (std::any_of(catalog_keys.begin(), catalog_keys.end(), [&](std::string_view key) {
            return !catalog.getKey(std::string(key)).isNull();
        })) {
        return true;
    }
    const auto names = catalog.getKey("/Names");
    if (!names.isNull() && (!names.isDictionary() || !names.getKey("/Dests").isNull())) return true;
    for (const auto& page : pages) {
        if (page_has_unsupported_features(page.getObjectHandle())) return true;
    }
    for (const auto& object : pdf.getAllObjects()) {
        if (contains_signature_marker(object)) return true;
    }
    return false;
}

[[nodiscard]] bool collect_stream_hashes(QPDF& pdf, std::size_t maximum_bytes,
                                        std::stop_token cancellation,
                                        StreamHistogram& hashes, std::size_t& stream_count) {
    std::size_t total_bytes = 0U;
    stream_count = 0U;
    for (const auto& object : pdf.getAllObjects()) {
        if (cancelled(cancellation)) return false;
        if (!object.isStream()) continue;
        const auto dictionary = object.getDict();
        const auto type = dictionary.getKey("/Type");
        if (type.isNameAndEquals("/ObjStm") || type.isNameAndEquals("/XRef")) continue;
        QPDFObjectHandle stream_object = object;
        const auto data = stream_object.getRawStreamData();
        if (!data || data->getSize() > maximum_bytes - total_bytes) return false;
        total_bytes += data->getSize();
        ++stream_count;
        const auto digest = sha256({reinterpret_cast<const std::byte*>(data->getBuffer()), data->getSize()});
        if (!digest) return false;
        ++hashes[*digest];
    }
    return true;
}

struct ParsedGeometryPdf {
    QPDF pdf;
    PdfGeometryQpdfInspection inspection;
    std::vector<QPDFObjectHandle> pages;
    StreamHistogram stream_hashes;
};

[[nodiscard]] bool parse_geometry_pdf(std::span<const std::byte> bytes,
                                      const PdfGeometryQpdfBackendOptions& options,
                                      std::stop_token cancellation,
                                      ParsedGeometryPdf& parsed) {
    if (bytes.empty() || bytes.size() > options.maximum_output_bytes || cancelled(cancellation)) return false;
    parsed.pdf.setSuppressWarnings(true);
    parsed.pdf.setMaxWarnings(100U);
    parsed.pdf.setAttemptRecovery(false);
    try {
        parsed.pdf.processMemoryFile("Nudglet PDF Geometry Normalizer", 
                                     reinterpret_cast<const char*>(bytes.data()), bytes.size(), nullptr);
    } catch (...) {
        return false;
    }
    if (cancelled(cancellation) || parsed.pdf.isEncrypted()) return false;

    int object_count = parsed.pdf.getObjectCount();
    if (object_count <= 0 || static_cast<std::size_t>(object_count) > options.maximum_objects) return false;
    std::vector<QPDFPageObjectHelper> page_helpers;
    try {
        page_helpers = QPDFPageDocumentHelper::get(parsed.pdf).getAllPages();
    } catch (...) {
        return false;
    }
    if (cancelled(cancellation) || page_helpers.empty() || page_helpers.size() > kMaximumPageTreePages ||
        document_has_unsupported_features(parsed.pdf, page_helpers)) {
        return false;
    }
    const auto warnings = parsed.pdf.getWarnings();
    if (!warnings.empty()) return false;

    const auto digest = sha256(bytes);
    if (!digest) return false;
    parsed.inspection.document_facts.source_sha256 = *digest;
    parsed.inspection.object_count = static_cast<std::size_t>(object_count);
    parsed.inspection.document_facts.pages.reserve(page_helpers.size());
    parsed.pages.reserve(page_helpers.size());
    for (std::size_t index = 0U; index < page_helpers.size(); ++index) {
        if (cancelled(cancellation)) return false;
        PdfGeometryPageFacts facts;
        if (!qpdf_page_facts(page_helpers[index], index + 1U, facts)) return false;
        parsed.inspection.document_facts.pages.push_back(std::move(facts));
        parsed.pages.push_back(page_helpers[index].getObjectHandle());
    }
    if (!collect_stream_hashes(parsed.pdf, bytes.size(), cancellation, parsed.stream_hashes,
                               parsed.inspection.stream_count)) {
        return false;
    }
    if (cancelled(cancellation) || !parsed.pdf.getWarnings().empty()) return false;
    parsed.inspection.qpdf_warnings_free = true;
    parsed.inspection.limitations = {
        "qpdf structure checks are not a complete ISO 32000 conformance audit.",
        "Encrypted, digitally signed, annotated, form-bearing, tagged, and destination-bearing PDFs are rejected because their page-relative structures require coordinated updates.",
        "Page contents, form XObjects, image streams, fonts, and other original streams are preserved byte-for-byte; page content is transformed with a PDF matrix and is never rasterized.",
        "Annotations, page transitions, page thumbnails, open actions, outlines, and named destinations are outside the supported writer surface.",
        "An active qpdf parse call cannot be interrupted; cancellation is observed before and after parsing and between bounded object and page operations."};
    return true;
}

[[nodiscard]] bool valid_matrix(const PdfGeometryAffineTransform& matrix) noexcept {
    return std::isfinite(matrix.a) && std::isfinite(matrix.b) && std::isfinite(matrix.c) &&
           std::isfinite(matrix.d) && std::isfinite(matrix.e) && std::isfinite(matrix.f);
}

[[nodiscard]] bool matrix_is_identity(const PdfGeometryAffineTransform& matrix) noexcept {
    return matrix.a == 1.0 && matrix.b == 0.0 && matrix.c == 0.0 &&
           matrix.d == 1.0 && matrix.e == 0.0 && matrix.f == 0.0;
}

[[nodiscard]] std::optional<std::string> matrix_content(const PdfGeometryAffineTransform& matrix) {
    if (!valid_matrix(matrix)) return std::nullopt;
    std::string result;
    result.reserve(192U);
    const std::array<double, 6U> values{matrix.a, matrix.b, matrix.c, matrix.d, matrix.e, matrix.f};
    std::array<char, 64U> buffer{};
    for (const auto value : values) {
        const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value,
                                             std::chars_format::general,
                                             std::numeric_limits<double>::max_digits10);
        if (converted.ec != std::errc{}) return std::nullopt;
        result.append(buffer.data(), converted.ptr);
        result.push_back(' ');
    }
    result.append("cm\n");
    return result;
}

class BoundedMemoryPipeline final : public Pipeline {
  public:
    BoundedMemoryPipeline(std::size_t maximum_bytes, std::stop_token cancellation)
        : Pipeline("Nudglet bounded PDF geometry output", nullptr),
          maximum_bytes_(maximum_bytes), cancellation_(cancellation) {}

    void write(unsigned char const* data, std::size_t length) override {
        if (cancellation_.stop_requested()) throw std::runtime_error("cancelled");
        if ((length > 0U && data == nullptr) || length > maximum_bytes_ - bytes_.size()) {
            throw std::length_error("output bound exceeded");
        }
        if (length == 0U) return;
        const auto* first = reinterpret_cast<const std::byte*>(data);
        bytes_.insert(bytes_.end(), first, first + length);
    }

    void finish() override {
        if (cancellation_.stop_requested()) throw std::runtime_error("cancelled");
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

[[nodiscard]] std::filesystem::file_status nofollow_status(const std::filesystem::path& path,
                                                            std::error_code& error) {
    error.clear();
    return std::filesystem::symlink_status(path, error);
}

[[nodiscard]] bool read_bounded_file(const std::filesystem::path& path, std::size_t maximum_bytes,
                                     std::stop_token cancellation, std::vector<std::byte>& bytes) {
    std::error_code error;
    const auto status = nofollow_status(path, error);
    if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) return false;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size == 0U || size > maximum_bytes) return false;
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    bytes.resize(static_cast<std::size_t>(size));
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancelled(cancellation)) return false;
        const auto amount = std::min(kFileIoChunkBytes, bytes.size() - offset);
        input.read(reinterpret_cast<char*>(bytes.data() + offset), static_cast<std::streamsize>(amount));
        if (input.gcount() != static_cast<std::streamsize>(amount)) return false;
        offset += amount;
    }
    if (input.bad() || cancelled(cancellation)) return false;
    return input.peek() == std::char_traits<char>::eof() && !input.bad() && !cancelled(cancellation);
}

[[nodiscard]] bool file_matches_bytes(const std::filesystem::path& path,
                                      std::span<const std::byte> expected,
                                      std::stop_token cancellation) {
    std::error_code error;
    const auto status = nofollow_status(path, error);
    if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) return false;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size != expected.size()) return false;
    std::ifstream input(path, std::ios::binary);
    if (!input) return false;
    std::array<std::byte, kFileIoChunkBytes> buffer{};
    std::size_t offset = 0U;
    while (offset < expected.size()) {
        if (cancelled(cancellation)) return false;
        const auto amount = std::min(buffer.size(), expected.size() - offset);
        input.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(amount));
        if (input.gcount() != static_cast<std::streamsize>(amount) ||
            !std::equal(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(amount),
                        expected.begin() + static_cast<std::ptrdiff_t>(offset))) {
            return false;
        }
        offset += amount;
    }
    if (input.bad() || cancelled(cancellation)) return false;
    char trailing{};
    if (input.read(&trailing, 1)) return false;
    return input.eof() && !input.bad() && !cancelled(cancellation);
}

std::atomic<std::uint64_t> g_temporary_file_sequence{};

[[nodiscard]] std::filesystem::path staging_path(const std::filesystem::path& output,
                                                 std::uint64_t sequence) {
    auto result = output;
#if defined(_WIN32)
    result += L".nudglet-geometry-" + std::to_wstring(sequence) + L".tmp";
#else
    result += ".nudglet-geometry-" + std::to_string(sequence) + ".tmp";
#endif
    return result;
}

[[nodiscard]] bool write_and_publish_new_file(const std::filesystem::path& output,
                                              std::span<const std::byte> bytes,
                                              std::stop_token cancellation) {
    const auto parent = output.parent_path();
    if (parent.empty()) return false;
    std::error_code error;
    if (!std::filesystem::is_directory(parent, error) || error) return false;
    const auto output_status = nofollow_status(output, error);
    if (!error && output_status.type() != std::filesystem::file_type::not_found) return false;
    if (error != std::errc::no_such_file_or_directory && error) return false;

    std::filesystem::path temporary;
#if defined(_WIN32)
    HANDLE handle = INVALID_HANDLE_VALUE;
    for (unsigned int attempt = 0U; attempt < 64U && handle == INVALID_HANDLE_VALUE; ++attempt) {
        temporary = staging_path(output, g_temporary_file_sequence.fetch_add(1U, std::memory_order_relaxed));
        handle = CreateFileW(temporary.c_str(), GENERIC_WRITE | GENERIC_READ | DELETE, 0U, nullptr,
                             CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (handle == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_EXISTS &&
            GetLastError() != ERROR_ALREADY_EXISTS) return false;
    }
    if (handle == INVALID_HANDLE_VALUE) return false;
    bool written = true;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancelled(cancellation)) { written = false; break; }
        const auto amount = static_cast<DWORD>(std::min<std::size_t>(1U << 20U, bytes.size() - offset));
        DWORD count = 0U;
        if (!WriteFile(handle, bytes.data() + offset, amount, &count, nullptr) || count != amount) {
            written = false;
            break;
        }
        offset += count;
    }
    if (written && FlushFileBuffers(handle) == 0) written = false;
    CloseHandle(handle);
    if (!written || cancelled(cancellation)) {
        (void)DeleteFileW(temporary.c_str());
        return false;
    }
    if (MoveFileExW(temporary.c_str(), output.c_str(), MOVEFILE_WRITE_THROUGH) == 0) {
        (void)DeleteFileW(temporary.c_str());
        return false;
    }
#else
    int descriptor = -1;
    for (unsigned int attempt = 0U; attempt < 64U && descriptor < 0; ++attempt) {
        temporary = staging_path(output, g_temporary_file_sequence.fetch_add(1U, std::memory_order_relaxed));
        descriptor = ::open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                            S_IRUSR | S_IWUSR);
        if (descriptor < 0 && errno != EEXIST) return false;
    }
    if (descriptor < 0) return false;
    bool written = true;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancelled(cancellation)) { written = false; break; }
        const auto amount = std::min<std::size_t>(1U << 20U, bytes.size() - offset);
        const auto count = ::write(descriptor, bytes.data() + offset, amount);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { written = false; break; }
        offset += static_cast<std::size_t>(count);
    }
    if (written && ::fsync(descriptor) != 0) written = false;
    if (::close(descriptor) != 0) written = false;
    if (!written || cancelled(cancellation)) {
        (void)::unlink(temporary.c_str());
        return false;
    }
    if (::link(temporary.c_str(), output.c_str()) != 0) {
        (void)::unlink(temporary.c_str());
        return false;
    }
    if (::unlink(temporary.c_str()) != 0) return false;
    const int directory = ::open(parent.c_str(), O_RDONLY | O_CLOEXEC
#ifdef O_DIRECTORY
                                 | O_DIRECTORY
#endif
    );
    if (directory >= 0) {
        (void)::fsync(directory);
        (void)::close(directory);
    }
#endif
    return true;
}

[[nodiscard]] bool options_valid_for_input(const PdfGeometryQpdfBackendOptions& options,
                                           std::span<const std::byte> bytes) noexcept {
    return valid_backend_options(options) && !bytes.empty() && bytes.size() <= options.maximum_input_bytes;
}

} // namespace

OperationResult<PdfGeometryQpdfInspection> inspect_pdf_geometry_pdf(
    std::span<const std::byte> source_pdf_bytes,
    const PdfGeometryQpdfBackendOptions& backend_options,
    std::stop_token cancellation) {
    if (!options_valid_for_input(backend_options, source_pdf_bytes)) return invalid_options();
    if (cancelled(cancellation)) return fail(OperationErrorCode::cancelled, "PDF geometry inspection was cancelled.");
    try {
        ParsedGeometryPdf parsed;
        if (!parse_geometry_pdf(source_pdf_bytes, backend_options, cancellation, parsed)) {
            if (cancelled(cancellation))
                return fail(OperationErrorCode::cancelled, "PDF geometry inspection was cancelled.");
            return parse_failure();
        }
        return std::move(parsed.inspection);
    } catch (...) {
        if (cancelled(cancellation))
            return fail(OperationErrorCode::cancelled, "PDF geometry inspection was cancelled.");
        return parse_failure();
    }
}

OperationResult<PdfGeometryQpdfInspection> inspect_pdf_geometry_file(
    const std::filesystem::path& source_path,
    const PdfGeometryQpdfBackendOptions& backend_options,
    std::stop_token cancellation) {
    if (!valid_backend_options(backend_options) || source_path.empty()) return invalid_options();
    std::vector<std::byte> source_bytes;
    if (!read_bounded_file(source_path, backend_options.maximum_input_bytes, cancellation, source_bytes)) {
        if (cancelled(cancellation))
            return fail(OperationErrorCode::cancelled, "PDF geometry file inspection was cancelled.");
        return fail(OperationErrorCode::io_error,
                    "The source PDF could not be read as a bounded, regular, non-symlink local file.");
    }
    return inspect_pdf_geometry_pdf(source_bytes, backend_options, cancellation);
}

OperationResult<PdfGeometryQpdfNormalizationResult> normalize_pdf_geometry_pdf(
    std::span<const std::byte> source_pdf_bytes,
    const PdfGeometryNormalizationOptions& normalization_options,
    const PdfGeometryQpdfBackendOptions& backend_options,
    std::stop_token cancellation) {
    if (!options_valid_for_input(backend_options, source_pdf_bytes)) return invalid_options();
    if (cancelled(cancellation)) return fail(OperationErrorCode::cancelled, "PDF geometry normalization was cancelled.");
    try {
        ParsedGeometryPdf source;
        if (!parse_geometry_pdf(source_pdf_bytes, backend_options, cancellation, source)) {
            if (cancelled(cancellation))
                return fail(OperationErrorCode::cancelled, "PDF geometry normalization was cancelled.");
            return parse_failure();
        }
        auto planned = plan_pdf_geometry_normalization(source.inspection.document_facts,
                                                       normalization_options, cancellation);
        if (const auto* error = std::get_if<OperationError>(&planned)) return *error;
        auto report = std::get<PdfGeometryNormalizationReport>(std::move(planned));
        if (report.pages.size() != source.pages.size()) return fail(OperationErrorCode::internal_error,
            "The geometry planner did not return one output plan per inspected page.");

        StreamHistogram expected_stream_hashes = source.stream_hashes;
        QPDF& pdf = source.pdf;
        for (std::size_t index = 0U; index < source.pages.size(); ++index) {
            if (cancelled(cancellation))
                return fail(OperationErrorCode::cancelled, "PDF geometry normalization was cancelled.");
            const auto& page_plan = report.pages[index];
            if (page_plan.page_number != index + 1U || !page_plan.output_crop_box ||
                !page_plan.output_bleed_box || !page_plan.output_trim_box || !page_plan.output_art_box ||
                !valid_matrix(page_plan.content_transform)) {
                return fail(OperationErrorCode::internal_error,
                            "The geometry planner returned incomplete page-box or matrix output.");
            }
            QPDFPageObjectHelper page(source.pages[index]);
            auto page_object = page.getObjectHandle();
            page_object.replaceKey("/MediaBox", qpdf_box(page_plan.output_media_box));
            page_object.replaceKey("/CropBox", qpdf_box(*page_plan.output_crop_box));
            page_object.replaceKey("/BleedBox", qpdf_box(*page_plan.output_bleed_box));
            page_object.replaceKey("/TrimBox", qpdf_box(*page_plan.output_trim_box));
            page_object.replaceKey("/ArtBox", qpdf_box(*page_plan.output_art_box));
            page_object.replaceKey("/Rotate", QpdfObject::newInteger(0));
            page_object.replaceKey("/UserUnit", QpdfObject::newInteger(1));
            if (!matrix_is_identity(page_plan.content_transform)) {
                const auto content = matrix_content(page_plan.content_transform);
                if (!content) return fail(OperationErrorCode::internal_error,
                                          "A planned PDF geometry matrix cannot be serialized safely.");
                const auto digest = sha256(*content);
                if (!digest) return fail(OperationErrorCode::internal_error,
                                         "The page-transform stream digest could not be calculated.");
                ++expected_stream_hashes[*digest];
                page.addPageContents(QPDFObjectHandle::newStream(&pdf, *content), true);
            }
        }
        if (cancelled(cancellation))
            return fail(OperationErrorCode::cancelled, "PDF geometry normalization was cancelled.");

        BoundedMemoryPipeline output(backend_options.maximum_output_bytes, cancellation);
        QPDFWriter writer(pdf);
        writer.setDecodeLevel(qpdf_dl_none);
        writer.setCompressStreams(false);
        writer.setRecompressFlate(false);
        writer.setOutputPipeline(&output);
        try {
            writer.write();
        } catch (...) {
            if (cancelled(cancellation))
                return fail(OperationErrorCode::cancelled, "PDF geometry normalization was cancelled.");
            return write_failure();
        }
        if (!output.finished() || cancelled(cancellation)) {
            if (cancelled(cancellation))
                return fail(OperationErrorCode::cancelled, "PDF geometry normalization was cancelled.");
            return write_failure();
        }
        auto output_bytes = output.take_bytes();
        if (output_bytes.empty() || output_bytes.size() > backend_options.maximum_output_bytes)
            return write_failure();
        const auto output_digest = sha256(output_bytes);
        if (!output_digest) return fail(OperationErrorCode::internal_error,
                                        "The exact normalized PDF digest could not be calculated.");

        ParsedGeometryPdf reopened;
        if (!parse_geometry_pdf(output_bytes, backend_options, cancellation, reopened)) {
            if (cancelled(cancellation))
                return fail(OperationErrorCode::cancelled, "PDF geometry verification was cancelled.");
            return fail(OperationErrorCode::unsupported,
                        "qpdf could not reopen and inspect every page of the normalized PDF copy.");
        }
        if (reopened.stream_hashes != expected_stream_hashes) {
            return fail(OperationErrorCode::unsupported,
                        "The PDF writer changed an original stream; no normalized output is returned.");
        }
        PdfGeometryWriterEvidence evidence;
        evidence.write_completed = true;
        evidence.exact_output_bytes_measured = true;
        evidence.output_pdf_bytes = output_bytes.size();
        evidence.selected_plan_applied = true;
        evidence.output_reopened_and_inspected = true;
        evidence.vector_content_preserved = true;
        evidence.embedded_image_samples_preserved = true;
        evidence.output_sha256 = *output_digest;
        evidence.output_pages = reopened.inspection.document_facts.pages;
        auto verified = verify_pdf_geometry_normalization(report, evidence,
                                                         normalization_options.geometry_tolerance_points,
                                                         cancellation);
        if (const auto* error = std::get_if<OperationError>(&verified)) return *error;
        auto verification = std::get<PdfGeometryNormalizationVerification>(std::move(verified));
        if (!verification.normalized_output_verified || !verification.output_geometry_verified ||
            !verification.vector_content_preservation_confirmed ||
            !verification.embedded_image_samples_preservation_confirmed) {
            return fail(OperationErrorCode::unsupported,
                        "The normalized PDF did not satisfy geometry and content-preservation verification.");
        }
        return PdfGeometryQpdfNormalizationResult{
            std::move(report), std::move(verification), std::move(output_bytes), *output_digest};
    } catch (...) {
        if (cancelled(cancellation))
            return fail(OperationErrorCode::cancelled, "PDF geometry normalization was cancelled.");
        return write_failure();
    }
}

OperationResult<PdfGeometryQpdfSavedCopy> normalize_pdf_geometry_file(
    const std::filesystem::path& source_path,
    const std::filesystem::path& output_path,
    const PdfGeometryNormalizationOptions& normalization_options,
    const PdfGeometryQpdfBackendOptions& backend_options,
    std::stop_token cancellation) {
    if (!valid_backend_options(backend_options) || source_path.empty() || output_path.empty())
        return invalid_options();
    std::error_code error;
    const auto absolute_output = std::filesystem::absolute(output_path, error).lexically_normal();
    if (error) return fail(OperationErrorCode::invalid_input, "The output path cannot be resolved.");
    const auto absolute_source = std::filesystem::absolute(source_path, error).lexically_normal();
    if (error) return fail(OperationErrorCode::invalid_input, "The source path cannot be resolved.");
    std::vector<std::byte> source_bytes;
    if (!read_bounded_file(absolute_source, backend_options.maximum_input_bytes, cancellation, source_bytes)) {
        if (cancelled(cancellation))
            return fail(OperationErrorCode::cancelled, "PDF geometry file reading was cancelled.");
        return fail(OperationErrorCode::io_error,
                    "The source PDF could not be read as a bounded, regular, non-symlink local file.");
    }
    auto normalized = normalize_pdf_geometry_pdf(source_bytes, normalization_options,
                                                  backend_options, cancellation);
    if (const auto* operation_error = std::get_if<OperationError>(&normalized)) return *operation_error;
    auto result = std::get<PdfGeometryQpdfNormalizationResult>(std::move(normalized));
    if (cancelled(cancellation))
        return fail(OperationErrorCode::cancelled, "PDF geometry normalization was cancelled before saving.");
    if (!write_and_publish_new_file(absolute_output, result.output_pdf_bytes, cancellation)) {
        if (cancelled(cancellation))
            return fail(OperationErrorCode::cancelled, "PDF geometry output saving was cancelled.");
        return write_failure();
    }
    if (!file_matches_bytes(absolute_output, result.output_pdf_bytes, cancellation)) {
        return fail(OperationErrorCode::io_error,
                    "The published PDF copy could not be reopened and matched to the verified writer bytes.");
    }
    return PdfGeometryQpdfSavedCopy{
        absolute_output, result.output_pdf_bytes.size(), std::move(result.output_sha256), true,
        std::move(result.plan), std::move(result.verification)};
}

} // namespace nudglet::diagnostics
