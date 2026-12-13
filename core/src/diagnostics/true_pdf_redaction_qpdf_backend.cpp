// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/true_pdf_redaction_qpdf_backend.h"

#include "nudglet/platform/private_temporary_workspace.h"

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
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#define NOMINMAX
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

using ObjectIdentity = std::pair<int, int>;
using Surface = TruePdfRedactionSurface;
using Selection = TruePdfRedactionSelection;
using QpdfObject = QPDFObjectHandle;

constexpr std::uint32_t kRedactionDpi = 144U;
constexpr std::size_t kMaximumTraversalDepth = 128U;
constexpr std::size_t kMaximumNameTreeNodes = 50'000U;
constexpr std::array<std::string_view, kTruePdfRedactionMaximumSurfaces> kSurfaceNames{
    "rendered_page_appearance", "extracted_text", "hidden_text", "annotations",
    "metadata", "embedded_attachments", "content_streams"};

std::atomic<std::uint64_t> g_request_sequence{};

[[nodiscard]] OperationError fail(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationError invalid_input() {
    return fail(OperationErrorCode::invalid_input,
                "PDF redaction input or configured bounds are invalid.");
}

[[nodiscard]] OperationError parser_failure() {
    return fail(OperationErrorCode::unsupported,
                "The local PDF parser could not safely classify every required source surface.");
}

[[nodiscard]] OperationError writer_failure() {
    return fail(OperationErrorCode::io_error,
                "The local PDF writer could not safely create the redacted candidate.");
}

[[nodiscard]] OperationError cancelled() {
    return fail(OperationErrorCode::cancelled,
                "PDF qpdf processing was cancelled before complete evidence or verified output could be returned.");
}

[[nodiscard]] bool is_cancelled(std::stop_token token) noexcept {
    return token.stop_requested();
}

[[nodiscard]] bool valid_inspection_options(const TruePdfRedactionQpdfBackendOptions& options) noexcept {
    return options.maximum_input_bytes > 0U &&
           options.maximum_input_bytes <= kTruePdfRedactionQpdfMaximumInputBytes &&
           options.maximum_objects > 0U &&
           options.maximum_objects <= kTruePdfRedactionQpdfMaximumObjects &&
           options.maximum_decoded_stream_bytes > 0U &&
           options.maximum_decoded_stream_bytes <= kTruePdfRedactionQpdfMaximumDecodedStreamBytes &&
           options.pdfium.maximum_pages > 0U &&
           options.pdfium.maximum_pages <= kTruePdfRedactionQpdfMaximumPages;
}

[[nodiscard]] bool valid_options(const TruePdfRedactionQpdfBackendOptions& options) noexcept {
    return valid_inspection_options(options) &&
           options.maximum_output_bytes > 0U &&
           options.maximum_output_bytes <= kTruePdfRedactionMaximumOutputBytes &&
           options.pdfium.maximum_input_bytes > 0U &&
           options.pdfium.maximum_input_bytes <= workers::kPdfiumWorkerMaximumInputBytes &&
           options.pdfium.timeout > std::chrono::milliseconds::zero() &&
           options.pdfium.maximum_text_bytes > 0U &&
           options.pdfium.maximum_text_bytes <= workers::kPdfiumWorkerMaximumTextBytes &&
           options.pdfium.maximum_render_dimension > 0U &&
           options.pdfium.maximum_render_dimension <= workers::kPdfiumWorkerMaximumRenderDimension &&
           options.pdfium.maximum_render_pixels > 0U &&
           options.pdfium.maximum_render_pixels <= workers::kPdfiumWorkerMaximumRenderPixels &&
           !options.private_temporary_root.empty() && options.private_temporary_root.is_absolute();
}

[[nodiscard]] std::string request_id(std::string_view operation, std::uint32_t page = 0U) {
    const auto sequence = g_request_sequence.fetch_add(1U, std::memory_order_relaxed);
    return "true-redaction-" + std::string(operation) + "-" + std::to_string(page) + "-" +
           std::to_string(sequence);
}

[[nodiscard]] std::optional<std::string> sha256_hex(std::span<const std::byte> bytes) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0U;
    const auto* data = reinterpret_cast<const unsigned char*>(bytes.data());
    if (EVP_Digest(data, bytes.size(), digest.data(), &digest_size, EVP_sha256(), nullptr) != 1 ||
        digest_size != 32U) {
        return std::nullopt;
    }
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(64U);
    for (unsigned int index = 0U; index < digest_size; ++index) {
        const unsigned char byte = digest[index];
        result.push_back(hex[byte >> 4U]);
        result.push_back(hex[byte & 0x0fU]);
    }
    return result;
}

[[nodiscard]] std::optional<std::string> sha256_text(std::string_view text) {
    return sha256_hex({reinterpret_cast<const std::byte*>(text.data()), text.size()});
}

[[nodiscard]] bool facts_equal(const TruePdfRedactionSourceFacts& left,
                               const TruePdfRedactionSourceFacts& right) noexcept {
    if (left.structurally_valid != right.structurally_valid ||
        left.source_sha256_hex != right.source_sha256_hex || left.page_count != right.page_count ||
        left.encrypted != right.encrypted || left.decryption_authorized != right.decryption_authorized ||
        left.modification_permission_known != right.modification_permission_known ||
        left.modification_allowed != right.modification_allowed ||
        left.digital_signature_count != right.digital_signature_count ||
        left.surfaces.size() != right.surfaces.size()) {
        return false;
    }
    for (std::size_t index = 0U; index < left.surfaces.size(); ++index) {
        const auto& a = left.surfaces[index];
        const auto& b = right.surfaces[index];
        if (a.surface != b.surface || a.presence != b.presence || a.source_units != b.source_units) return false;
    }
    return true;
}

[[nodiscard]] bool selections_equal(const Selection& left, const Selection& right) noexcept {
    if (left.id != right.id || left.selector_evidence_id != right.selector_evidence_id ||
        left.kind != right.kind || left.selector_value != right.selector_value ||
        left.page_number != right.page_number || left.region.has_value() != right.region.has_value()) {
        return false;
    }
    if (!left.region) return true;
    return left.region->x == right.region->x && left.region->y == right.region->y &&
           left.region->width == right.region->width && left.region->height == right.region->height;
}

[[nodiscard]] ObjectIdentity identity_of(const QpdfObject& object) noexcept {
    return {object.getObjectID(), object.getGeneration()};
}

[[nodiscard]] bool valid_page_array(const QpdfObject& array, std::size_t& count) {
    if (array.isNull()) {
        count = 0U;
        return true;
    }
    if (!array.isArray()) return false;
    const int item_count = array.getArrayNItems();
    if (item_count < 0) return false;
    count = static_cast<std::size_t>(item_count);
    return count <= kTruePdfRedactionQpdfMaximumObjects;
}

struct ParseFacts {
    TruePdfRedactionPdfInspection inspection;
    std::vector<QpdfObject> pages;
    std::vector<QpdfObject> objects;
    QpdfObject root;
    QpdfObject trailer;
};

[[nodiscard]] bool count_annotations(const std::vector<QpdfObject>& pages, std::size_t& result) {
    result = 0U;
    for (const auto& page : pages) {
        std::size_t count = 0U;
        if (!valid_page_array(page.getKey("/Annots"), count) ||
            count > kTruePdfRedactionQpdfMaximumObjects - result) {
            return false;
        }
        result += count;
    }
    return true;
}

[[nodiscard]] bool has_signature(const QpdfObject& object) {
    if (!object.isDictionary() && !object.isStream()) return false;
    const auto dictionary = object.isStream() ? object.getDict() : object;
    if (dictionary.getKey("/Type").isNameAndEquals("/Sig") ||
        dictionary.getKey("/Type").isNameAndEquals("/DocTimeStamp")) return true;
    const auto byte_range = dictionary.getKey("/ByteRange");
    return byte_range.isArray() && byte_range.getArrayNItems() >= 4 &&
           dictionary.getKey("/Contents").isString();
}

[[nodiscard]] bool count_pdf_facts(QPDF& pdf, std::span<const std::byte> source,
                                   const TruePdfRedactionQpdfBackendOptions& options,
                                   ParseFacts& facts) {
    const auto count = pdf.getObjectCount();
    if (count < 0 || static_cast<std::size_t>(count) > options.maximum_objects) return false;
    facts.objects = pdf.getAllObjects();
    if (facts.objects.size() > options.maximum_objects) return false;
    for (const auto& page : QPDFPageDocumentHelper::get(pdf).getAllPages()) {
        facts.pages.push_back(page.getObjectHandle());
    }
    if (facts.pages.empty() || facts.pages.size() > options.pdfium.maximum_pages ||
        facts.pages.size() > kTruePdfRedactionQpdfMaximumPages) {
        return false;
    }
    facts.root = pdf.getRoot();
    facts.trailer = pdf.getTrailer();
    if (!facts.root.isDictionary() || !facts.root.getKey("/Pages").isDictionary() ||
        !facts.trailer.isDictionary()) {
        return false;
    }
    auto digest = sha256_hex(source);
    if (!digest) return false;

    auto& inspection = facts.inspection;
    inspection.page_count = facts.pages.size();
    inspection.object_count = facts.objects.size();
    inspection.source_facts.structurally_valid = true;
    inspection.source_facts.source_sha256_hex = std::move(*digest);
    inspection.source_facts.page_count = facts.pages.size();
    inspection.source_facts.encrypted = pdf.isEncrypted();
    inspection.source_facts.decryption_authorized = !inspection.source_facts.encrypted ||
        (!options.decryption_password.empty() &&
         (pdf.ownerPasswordMatched() || pdf.userPasswordMatched()));
    inspection.source_facts.modification_permission_known = true;
    inspection.source_facts.modification_allowed = !inspection.source_facts.encrypted || pdf.allowModifyAll();
    if (!count_annotations(facts.pages, inspection.annotation_count)) return false;
    std::size_t streams = 0U;
    std::size_t metadata = 0U;
    std::size_t signatures = 0U;
    std::size_t embedded_files = 0U;
    for (const auto& object : facts.objects) {
        if (object.isStream()) {
            ++streams;
            if (object.getDict().getKey("/Type").isNameAndEquals("/Metadata")) ++metadata;
            if (object.getDict().getKey("/Type").isNameAndEquals("/EmbeddedFile")) ++embedded_files;
        }
        if (has_signature(object)) ++signatures;
        if (object.isDictionary() && object.getKey("/Type").isNameAndEquals("/Filespec")) ++embedded_files;
    }
    if (!facts.trailer.getKey("/Info").isNull()) ++metadata;
    if (!facts.root.getKey("/Metadata").isNull() &&
        !facts.root.getKey("/Metadata").isStreamOfType("/Metadata")) {
        ++metadata;
    }
    inspection.stream_count = streams;
    inspection.metadata_object_count = metadata;
    inspection.embedded_file_count = embedded_files;
    inspection.source_facts.digital_signature_count = signatures;

    const auto append_surface = [&](Surface surface, std::size_t units, bool page_based = false) {
        const bool present = page_based || units != 0U;
        inspection.source_facts.surfaces.push_back(
            {surface, present ? TruePdfRedactionSurfacePresence::present
                              : TruePdfRedactionSurfacePresence::absent,
             present ? (page_based ? facts.pages.size() : std::max<std::size_t>(units, 1U)) : 0U});
    };
    append_surface(Surface::rendered_page_appearance, facts.pages.size(), true);
    // qpdf doesn't classify the graphics/text visibility state. Inventory every page as a possible
    // text or hidden-text carrier; the independent PDFium read checks extracted text on every page.
    append_surface(Surface::extracted_text, facts.pages.size(), true);
    append_surface(Surface::hidden_text, facts.pages.size(), true);
    append_surface(Surface::annotations, inspection.annotation_count);
    append_surface(Surface::metadata, metadata);
    append_surface(Surface::embedded_attachments, embedded_files);
    append_surface(Surface::content_streams, streams);
    inspection.limitations = {
        "Page text and hidden-text surfaces are conservatively inventoried for every page; qpdf does not classify text visibility.",
        "The parser inventories embedded-file streams and file specifications but does not identify OCR text inside images.",
        "Encrypted files require an explicit password; encrypted files with an empty user password are not treated as authorized."};
    inspection.source_facts.encrypted = pdf.isEncrypted();
    inspection.qpdf_warnings_free = pdf.getWarnings().empty();
    return inspection.qpdf_warnings_free;
}

[[nodiscard]] bool parse_pdf(QPDF& pdf, std::span<const std::byte> bytes,
                             const TruePdfRedactionQpdfBackendOptions& options) {
    pdf.setSuppressWarnings(true);
    pdf.setMaxWarnings(1'000U);
    pdf.setAttemptRecovery(false);
    const auto* data = reinterpret_cast<const char*>(bytes.data());
    const char* password = options.decryption_password.empty() ? nullptr : options.decryption_password.c_str();
    pdf.processMemoryFile("Nudglet local PDF redaction", data, bytes.size(), password);
    return true;
}

class QpdfSearchBudget final {
  public:
    explicit QpdfSearchBudget(const TruePdfRedactionQpdfBackendOptions& options)
        : maximum_nodes_(options.maximum_objects), maximum_stream_bytes_(options.maximum_decoded_stream_bytes) {}

    [[nodiscard]] bool consume_node() noexcept {
        if (nodes_ >= maximum_nodes_) return false;
        ++nodes_;
        return true;
    }

    [[nodiscard]] bool consume_stream(std::size_t size) noexcept {
        if (size > maximum_stream_bytes_ - stream_bytes_) return false;
        stream_bytes_ += size;
        return true;
    }

  private:
    std::size_t maximum_nodes_{};
    std::size_t maximum_stream_bytes_{};
    std::size_t nodes_{};
    std::size_t stream_bytes_{};
};

[[nodiscard]] bool bytes_contain(std::span<const unsigned char> haystack, std::string_view needle) noexcept {
    if (needle.empty() || haystack.empty() || needle.size() > haystack.size()) return false;
    const auto* first = reinterpret_cast<const char*>(haystack.data());
    return std::search(first, first + haystack.size(), needle.begin(), needle.end()) != first + haystack.size();
}

[[nodiscard]] bool string_contains(const QpdfObject& object, std::string_view needle) {
    if (!object.isString()) return false;
    const auto utf8 = object.getUTF8Value();
    if (utf8.find(needle) != std::string::npos) return true;
    return object.getStringValue().find(needle) != std::string::npos;
}

[[nodiscard]] bool object_contains(const QpdfObject& object, std::string_view needle,
                                   bool search_keys, QpdfSearchBudget& budget,
                                   std::set<ObjectIdentity>& visited, std::size_t depth,
                                   bool& complete, std::stop_token cancellation) {
    if (cancellation.stop_requested() || depth > kMaximumTraversalDepth || !budget.consume_node()) {
        complete = false;
        return false;
    }
    if (object.isIndirect()) {
        const auto identity = identity_of(object);
        if (identity.first > 0 && !visited.insert(identity).second) return false;
    }
    if (string_contains(object, needle)) return true;
    if (object.isStream()) {
        const auto dictionary = object.getDict();
        for (const auto& key : dictionary.getKeys()) {
            if (search_keys && key.find(needle) != std::string::npos) return true;
            if (object_contains(dictionary.getKey(key), needle, search_keys, budget, visited,
                                depth + 1U, complete, cancellation)) return true;
        }
        try {
            QPDFObjectHandle stream_object = object;
            const auto stream = stream_object.getStreamData(qpdf_dl_all);
            if (!stream || !budget.consume_stream(stream->getSize())) {
                complete = false;
                return false;
            }
            const auto* data = reinterpret_cast<const unsigned char*>(stream->getBuffer());
            if (bytes_contain({data, stream->getSize()}, needle)) return true;
        } catch (...) {
            complete = false;
        }
        return false;
    }
    if (object.isArray()) {
        const int count = object.getArrayNItems();
        if (count < 0 || static_cast<std::size_t>(count) > kTruePdfRedactionQpdfMaximumObjects) {
            complete = false;
            return false;
        }
        for (int index = 0; index < count; ++index) {
            if (object_contains(object.getArrayItem(index), needle, search_keys, budget, visited,
                                depth + 1U, complete, cancellation)) return true;
        }
    } else if (object.isDictionary()) {
        for (const auto& key : object.getKeys()) {
            if (search_keys && key.find(needle) != std::string::npos) return true;
            if (object_contains(object.getKey(key), needle, search_keys, budget, visited,
                                depth + 1U, complete, cancellation)) return true;
        }
    }
    return false;
}

[[nodiscard]] bool contains_in_object(const QpdfObject& object, std::string_view needle,
                                     bool search_keys,
                                     const TruePdfRedactionQpdfBackendOptions& options,
                                     std::stop_token cancellation, bool& complete) {
    QpdfSearchBudget budget(options);
    std::set<ObjectIdentity> visited;
    complete = true;
    return object_contains(object, needle, search_keys, budget, visited, 0U, complete, cancellation);
}

[[nodiscard]] bool annotation_matches(const QpdfObject& annotation, std::string_view target,
                                      const TruePdfRedactionQpdfBackendOptions& options,
                                      std::stop_token cancellation, bool& complete) {
    return contains_in_object(annotation, target, false, options, cancellation, complete);
}

[[nodiscard]] bool named_tree_is_well_formed(const QpdfObject& node, std::size_t depth,
                                             std::size_t& nodes, std::size_t& files) {
    if (node.isNull()) return true;
    if (depth > kMaximumTraversalDepth || ++nodes > kMaximumNameTreeNodes || !node.isDictionary()) return false;
    const auto names = node.getKey("/Names");
    if (!names.isNull()) {
        if (!names.isArray()) return false;
        const int count = names.getArrayNItems();
        if (count < 0 || (count % 2) != 0 || static_cast<std::size_t>(count) > kTruePdfRedactionQpdfMaximumObjects)
            return false;
        for (int index = 1; index < count; index += 2) {
            const auto filespec = names.getArrayItem(index);
            if (!filespec.isDictionary()) return false;
            ++files;
        }
    }
    const auto kids = node.getKey("/Kids");
    if (!kids.isNull()) {
        if (!kids.isArray()) return false;
        const int count = kids.getArrayNItems();
        if (count < 0 || static_cast<std::size_t>(count) > kTruePdfRedactionQpdfMaximumObjects) return false;
        for (int index = 0; index < count; ++index) {
            if (!named_tree_is_well_formed(kids.getArrayItem(index), depth + 1U, nodes, files)) return false;
        }
    }
    return !names.isNull() || !kids.isNull();
}

[[nodiscard]] bool valid_crop_box(QPDFPageObjectHelper& page, double& left, double& bottom,
                                  double& right, double& top) {
    const auto box = page.getCropBox();
    if (!box.isArray() || box.getArrayNItems() != 4) return false;
    const auto get_number = [&](int index, double& value) {
        const auto item = box.getArrayItem(index);
        return item.isNumber() && item.getValueAsNumber(value) && std::isfinite(value);
    };
    if (!get_number(0, left) || !get_number(1, bottom) || !get_number(2, right) || !get_number(3, top))
        return false;
    return right > left && top > bottom && right - left <= 1'000'000.0 && top - bottom <= 1'000'000.0;
}

[[nodiscard]] std::optional<std::string> number_text(double value) {
    std::array<char, 64U> buffer{};
    const auto result = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value,
                                      std::chars_format::general, 12);
    if (result.ec != std::errc{}) return std::nullopt;
    return std::string(buffer.data(), result.ptr);
}

[[nodiscard]] bool has_pdfium_executable(const TruePdfRedactionQpdfBackendOptions& options) noexcept {
    return !options.pdfium.executable.empty() && options.pdfium.executable.is_absolute();
}

#if defined(_WIN32)
class NativeFile final {
  public:
    explicit NativeFile(HANDLE handle = INVALID_HANDLE_VALUE) noexcept : handle_(handle) {}
    ~NativeFile() { if (handle_ != INVALID_HANDLE_VALUE && handle_ != nullptr) CloseHandle(handle_); }
    NativeFile(const NativeFile&) = delete;
    NativeFile& operator=(const NativeFile&) = delete;
    [[nodiscard]] HANDLE get() const noexcept { return handle_; }
  private:
    HANDLE handle_;
};
#else
class NativeFile final {
  public:
    explicit NativeFile(int descriptor = -1) noexcept : descriptor_(descriptor) {}
    ~NativeFile() { if (descriptor_ >= 0) static_cast<void>(::close(descriptor_)); }
    NativeFile(const NativeFile&) = delete;
    NativeFile& operator=(const NativeFile&) = delete;
    [[nodiscard]] int get() const noexcept { return descriptor_; }
  private:
    int descriptor_;
};
#endif

[[nodiscard]] OperationResult<std::monostate> write_private_new_file(
    const std::filesystem::path& path, std::span<const std::byte> bytes) {
#if defined(_WIN32)
    NativeFile file(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (file.get() == INVALID_HANDLE_VALUE) {
        return fail(OperationErrorCode::io_error, "A private PDF staging file could not be created.");
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto remaining = bytes.size() - offset;
        const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, MAXDWORD));
        DWORD written = 0U;
        if (!WriteFile(file.get(), bytes.data() + offset, chunk, &written, nullptr) || written == 0U) {
            return fail(OperationErrorCode::io_error, "A private PDF staging file could not be written.");
        }
        offset += written;
    }
    if (!FlushFileBuffers(file.get())) {
        return fail(OperationErrorCode::io_error, "A private PDF staging file could not be flushed.");
    }
#else
    const int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    NativeFile file(descriptor);
    if (file.get() < 0) {
        return fail(OperationErrorCode::io_error, "A private PDF staging file could not be created.");
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto written = ::write(file.get(), bytes.data() + offset, bytes.size() - offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            return fail(OperationErrorCode::io_error, "A private PDF staging file could not be written.");
        }
        offset += static_cast<std::size_t>(written);
    }
    if (::fsync(file.get()) != 0) {
        return fail(OperationErrorCode::io_error, "A private PDF staging file could not be flushed.");
    }
#endif
    return std::monostate{};
}

[[nodiscard]] OperationResult<std::filesystem::path> stage_pdf(
    platform::PrivateTemporaryWorkspace& workspace, std::span<const std::byte> bytes) {
    auto path_result = workspace.allocate_file_path(platform::TemporaryArtifactKind::pdf);
    if (const auto* error = std::get_if<OperationError>(&path_result)) return *error;
    auto path = std::get<std::filesystem::path>(std::move(path_result));
    auto written = write_private_new_file(path, bytes);
    if (const auto* error = std::get_if<OperationError>(&written)) return *error;
    return path;
}

struct RgbFrame {
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t dpi{};
    std::vector<std::byte> pixels;
};

[[nodiscard]] OperationResult<RgbFrame> render_rgb24(
    workers::PdfiumWorkerClient& client, platform::PrivateTemporaryWorkspace& workspace,
    const std::filesystem::path& pdf_path, std::uint32_t page, std::uint32_t dpi,
    std::stop_token cancellation) {
    if (is_cancelled(cancellation)) return cancelled();
    auto artifact_result = workspace.allocate_file_path(platform::TemporaryArtifactKind::opaque);
    if (const auto* error = std::get_if<OperationError>(&artifact_result)) return *error;
    const auto artifact = std::get<std::filesystem::path>(std::move(artifact_result));
    auto rendered = client.render_page_rgb24(pdf_path, page, dpi, artifact, request_id("render", page), cancellation);
    if (const auto* error = std::get_if<OperationError>(&rendered)) return *error;
    const auto& metadata = std::get<workers::PdfiumRenderedPage>(rendered);
    if (metadata.page_index != page || metadata.width_pixels == 0U || metadata.height_pixels == 0U ||
        metadata.dpi != dpi || metadata.row_stride_bytes != static_cast<std::size_t>(metadata.width_pixels) * 3U ||
        metadata.byte_count != metadata.row_stride_bytes * metadata.height_pixels ||
        metadata.byte_count > workers::kPdfiumWorkerMaximumRenderPixels * 3U ||
        metadata.artifact_path != artifact) {
        std::error_code ignored;
        static_cast<void>(std::filesystem::remove(artifact, ignored));
        return fail(OperationErrorCode::io_error, "PDFium returned invalid bounded render metadata.");
    }
    std::error_code status_error;
    const auto status = std::filesystem::symlink_status(artifact, status_error);
    if (status_error || !std::filesystem::is_regular_file(status)) {
        return fail(OperationErrorCode::io_error, "PDFium did not create a regular private render artifact.");
    }
    std::ifstream input(artifact, std::ios::binary);
    if (!input) return fail(OperationErrorCode::io_error, "The private PDF render artifact could not be read.");
    RgbFrame result;
    result.width = metadata.width_pixels;
    result.height = metadata.height_pixels;
    result.dpi = metadata.dpi;
    result.pixels.resize(metadata.byte_count);
    input.read(reinterpret_cast<char*>(result.pixels.data()), static_cast<std::streamsize>(result.pixels.size()));
    const bool read_ok = input.gcount() == static_cast<std::streamsize>(result.pixels.size()) && input.peek() == EOF;
    input.close();
    std::error_code cleanup_error;
    const bool removed = std::filesystem::remove(artifact, cleanup_error) && !cleanup_error;
    if (!read_ok || !removed) {
        return fail(OperationErrorCode::io_error, "The private PDF render artifact could not be read and removed safely.");
    }
    return result;
}

[[nodiscard]] OperationResult<std::vector<std::byte>> write_qpdf_to_memory(
    QPDF& pdf, std::size_t maximum_bytes, bool drop_unreferenced = true) {
    try {
        QPDFWriter writer(pdf);
        writer.setOutputMemory();
        writer.setPreserveEncryption(false);
        writer.setPreserveUnreferencedObjects(!drop_unreferenced);
        writer.write();
        const auto output = writer.getBufferSharedPointer();
        if (!output || output->getSize() == 0U || output->getSize() > maximum_bytes) return writer_failure();
        const auto* bytes = reinterpret_cast<const std::byte*>(output->getBuffer());
        return std::vector<std::byte>(bytes, bytes + output->getSize());
    } catch (...) {
        return writer_failure();
    }
}

[[nodiscard]] OperationResult<std::vector<std::byte>> create_pdfium_source_view(
    std::span<const std::byte> original, const TruePdfRedactionPdfInspection& inspection,
    const TruePdfRedactionQpdfBackendOptions& options, std::stop_token cancellation) {
    if (!inspection.source_facts.encrypted) return std::vector<std::byte>(original.begin(), original.end());
    if (cancellation.stop_requested()) return cancelled();
    QPDF pdf;
    try {
        parse_pdf(pdf, original, options);
        ParseFacts facts;
        if (!count_pdf_facts(pdf, original, options, facts) ||
            !facts_equal(facts.inspection.source_facts, inspection.source_facts)) return parser_failure();
        return write_qpdf_to_memory(pdf, std::min(options.maximum_output_bytes,
                                                  options.pdfium.maximum_input_bytes));
    } catch (...) {
        return parser_failure();
    }
}

[[nodiscard]] bool valid_pdfium_document(const workers::PdfiumDocumentInfo& document,
                                         std::size_t expected_pages, std::size_t expected_bytes) noexcept {
    return document.page_count == expected_pages && document.pages.size() == expected_pages &&
           document.input_bytes == expected_bytes;
}

[[nodiscard]] bool collect_page_streams(QPDFPageObjectHelper& page,
                                        std::set<ObjectIdentity>& identities,
                                        std::set<std::string>& hashes,
                                        std::size_t& stream_bytes,
                                        const TruePdfRedactionQpdfBackendOptions& options,
                                        std::stop_token cancellation) {
    std::vector<QpdfObject> streams;
    const auto contents = page.getObjectHandle().getKey("/Contents");
    if (contents.isStream()) {
        streams.push_back(contents);
    } else if (contents.isArray()) {
        const int count = contents.getArrayNItems();
        if (count < 0 || static_cast<std::size_t>(count) > options.maximum_objects) return false;
        for (int index = 0; index < count; ++index) {
            const auto item = contents.getArrayItem(index);
            if (!item.isStream()) return false;
            streams.push_back(item);
        }
    } else if (!contents.isNull()) {
        return false;
    }
    page.forEachXObject(true, [&streams](QpdfObject& object, QpdfObject&, const std::string&) {
        if (object.isStream()) streams.push_back(object);
    });

    for (const auto& stream : streams) {
        if (cancellation.stop_requested()) return false;
        const auto identity = identity_of(stream);
        if (identity.first > 0) identities.insert(identity);
        try {
            QPDFObjectHandle stream_object = stream;
            const auto decoded = stream_object.getStreamData(qpdf_dl_all);
            if (!decoded || decoded->getSize() > options.maximum_decoded_stream_bytes - stream_bytes) return false;
            stream_bytes += decoded->getSize();
            const auto* data = reinterpret_cast<const std::byte*>(decoded->getBuffer());
            const auto digest = sha256_hex({data, decoded->getSize()});
            if (!digest) return false;
            hashes.insert(*digest);
        } catch (...) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool object_contains_target_in_page_annotations(
    const QpdfObject& page, std::string_view target,
    const TruePdfRedactionQpdfBackendOptions& options, std::stop_token cancellation,
    bool& complete) {
    const auto annotations = page.getKey("/Annots");
    if (annotations.isNull()) return false;
    if (!annotations.isArray()) {
        complete = false;
        return false;
    }
    const int count = annotations.getArrayNItems();
    if (count < 0 || static_cast<std::size_t>(count) > options.maximum_objects) {
        complete = false;
        return false;
    }
    for (int index = 0; index < count; ++index) {
        bool item_complete = true;
        if (annotation_matches(annotations.getArrayItem(index), target, options, cancellation, item_complete)) {
            complete = complete && item_complete;
            return true;
        }
        complete = complete && item_complete;
        if (cancellation.stop_requested()) {
            complete = false;
            return false;
        }
    }
    return false;
}

struct ImageMask {
    TruePdfNormalizedRegion region;
};

struct RedactionPlan {
    std::set<std::size_t> full_black_pages;
    std::map<std::size_t, std::vector<ImageMask>> image_masks;
    std::vector<std::set<std::size_t>> pages_by_selection;
    std::set<ObjectIdentity> sensitive_object_ids;
    std::set<std::string> sensitive_stream_hashes;
    std::vector<std::string> limitations{
        "Page text and hidden text are removed by full-page raster redaction because this backend does not map text selections to glyph boxes.",
        "Image-region redaction applies the caller-provided page rectangle and rasterizes the selected page at 144 DPI; text remains image-only on that page.",
        "All document metadata and embedded-file references are removed for every redaction operation.",
        "Tagged-PDF structure, outlines, and document actions are removed so alternate text and navigation strings cannot retain selected content.",
        "Every page with annotations or form widgets is fully raster-redacted so stale appearances and signature widgets cannot remain.",
        "The verifier uses PDFium text extraction and rendering plus qpdf object-graph checks; it does not prove that target pixels were identified by OCR.",
        "The current request carries a selector evidence identifier but no structured source-selection evidence object; page text, annotation, metadata, and attachment targets are matched locally from the supplied selector value."};
    bool remove_metadata{true};
    bool remove_attachments{true};
};

[[nodiscard]] bool metadata_contains(QPDF& pdf, const QpdfObject& root, std::string_view target,
                                     const TruePdfRedactionQpdfBackendOptions& options,
                                     std::stop_token cancellation, bool& complete) {
    QpdfSearchBudget budget(options);
    std::set<ObjectIdentity> visited;
    complete = true;
    const auto info = pdf.getTrailer().getKey("/Info");
    if (!info.isNull()) {
        std::set<ObjectIdentity> info_visited;
        if (object_contains(info, target, true, budget, info_visited, 0U, complete, cancellation)) return true;
        if (!complete) return false;
    }
    const auto walk = [&](const auto& self, const QpdfObject& object, std::size_t depth) -> bool {
        if (cancellation.stop_requested() || depth > kMaximumTraversalDepth || !budget.consume_node()) {
            complete = false;
            return false;
        }
        if (object.isIndirect()) {
            const auto identity = identity_of(object);
            if (identity.first > 0 && !visited.insert(identity).second) return false;
        }
        auto dictionary = object.isStream() ? object.getDict() : object;
        if (object.isStream() && dictionary.getKey("/Type").isNameAndEquals("/Metadata")) {
            std::set<ObjectIdentity> metadata_visited;
            if (object_contains(object, target, true, budget, metadata_visited, depth, complete, cancellation))
                return true;
            if (!complete) return false;
        }
        if (object.isArray()) {
            const int count = object.getArrayNItems();
            if (count < 0 || static_cast<std::size_t>(count) > options.maximum_objects) {
                complete = false;
                return false;
            }
            for (int index = 0; index < count; ++index) {
                if (self(self, object.getArrayItem(index), depth + 1U)) return true;
                if (!complete) return false;
            }
        } else if (dictionary.isDictionary()) {
            for (const auto& key : dictionary.getKeys()) {
                const auto child = dictionary.getKey(key);
                if (key == "/Metadata") {
                    std::set<ObjectIdentity> metadata_visited;
                    if (object_contains(child, target, true, budget, metadata_visited,
                                        depth + 1U, complete, cancellation)) return true;
                    if (!complete) return false;
                }
                if (self(self, child, depth + 1U)) return true;
                if (!complete) return false;
            }
        }
        return false;
    };
    return walk(walk, root, 0U);
}

[[nodiscard]] QpdfObject embedded_files_tree(const QpdfObject& root) {
    return root.getKey("/Names").getKeyIfDict("/EmbeddedFiles");
}

[[nodiscard]] bool collect_named_file_specs(const QpdfObject& node, std::size_t depth,
                                            std::size_t& visited_nodes,
                                            std::vector<QpdfObject>& files,
                                            std::set<ObjectIdentity>& file_ids) {
    if (node.isNull()) return true;
    if (depth > kMaximumTraversalDepth || ++visited_nodes > kMaximumNameTreeNodes || !node.isDictionary())
        return false;
    const auto names = node.getKey("/Names");
    if (!names.isNull()) {
        if (!names.isArray()) return false;
        const int count = names.getArrayNItems();
        if (count < 0 || (count & 1) != 0 || static_cast<std::size_t>(count) > kTruePdfRedactionQpdfMaximumObjects)
            return false;
        for (int index = 1; index < count; index += 2) {
            const auto file_spec = names.getArrayItem(index);
            if (!file_spec.isDictionary()) return false;
            const auto identity = identity_of(file_spec);
            if (identity.first > 0 && !file_ids.insert(identity).second) continue;
            files.push_back(file_spec);
        }
    }
    const auto kids = node.getKey("/Kids");
    if (!kids.isNull()) {
        if (!kids.isArray()) return false;
        const int count = kids.getArrayNItems();
        if (count < 0 || static_cast<std::size_t>(count) > kTruePdfRedactionQpdfMaximumObjects) return false;
        for (int index = 0; index < count; ++index) {
            if (!collect_named_file_specs(kids.getArrayItem(index), depth + 1U, visited_nodes,
                                          files, file_ids)) return false;
        }
    }
    return !names.isNull() || !kids.isNull();
}

[[nodiscard]] bool attachment_contains(QPDF& pdf, const QpdfObject& root, std::string_view target,
                                       const TruePdfRedactionQpdfBackendOptions& options,
                                       std::stop_token cancellation, bool& complete) {
    QpdfSearchBudget budget(options);
    std::set<ObjectIdentity> visited;
    const auto walk = [&](const auto& self, const QpdfObject& object, std::size_t depth) -> bool {
        if (cancellation.stop_requested() || depth > kMaximumTraversalDepth || !budget.consume_node()) {
            complete = false;
            return false;
        }
        if (object.isIndirect()) {
            const auto identity = identity_of(object);
            if (identity.first > 0 && !visited.insert(identity).second) return false;
        }
        auto dictionary = object.isStream() ? object.getDict() : object;
        if (dictionary.isDictionary() &&
            (dictionary.getKey("/Type").isNameAndEquals("/Filespec") ||
             !dictionary.getKey("/EF").isNull())) {
            std::set<ObjectIdentity> file_spec_visited;
            if (object_contains(object, target, true, budget, file_spec_visited, depth, complete, cancellation))
                return true;
            if (!complete) return false;
        }
        if (object.isStream()) return true;
        if (object.isArray()) {
            const int count = object.getArrayNItems();
            if (count < 0 || static_cast<std::size_t>(count) > options.maximum_objects) {
                complete = false;
                return false;
            }
            for (int index = 0; index < count; ++index) {
                if (self(self, object.getArrayItem(index), depth + 1U)) return true;
                if (!complete) return false;
            }
        } else if (object.isDictionary()) {
            for (const auto& key : object.getKeys()) {
                if (self(self, object.getKey(key), depth + 1U)) return true;
                if (!complete) return false;
            }
        }
        return false;
    };
    complete = true;
    return walk(walk, pdf.getRoot(), 0U);
}

[[nodiscard]] bool annotation_page_has_widget(const QpdfObject& page) {
    const auto annotations = page.getKey("/Annots");
    if (!annotations.isArray()) return false;
    const int count = annotations.getArrayNItems();
    if (count < 0) return false;
    for (int index = 0; index < count; ++index) {
        const auto item = annotations.getArrayItem(index);
        if (item.getKey("/Subtype").isNameAndEquals("/Widget")) return true;
    }
    return false;
}

[[nodiscard]] OperationResult<RedactionPlan> resolve_plan(
    QPDF& pdf, const ParseFacts& parsed, const std::vector<Selection>& selections,
    workers::PdfiumWorkerClient& pdfium, platform::PrivateTemporaryWorkspace& workspace,
    const std::filesystem::path& source_view_path,
    const TruePdfRedactionQpdfBackendOptions& options, std::stop_token cancellation) {
    RedactionPlan plan;
    plan.pages_by_selection.resize(selections.size());
    const auto text_document = pdfium.inspect_document(source_view_path, request_id("source-inspect"), cancellation);
    if (const auto* error = std::get_if<OperationError>(&text_document)) return *error;
    const auto& text_info = std::get<workers::PdfiumDocumentInfo>(text_document);
    std::error_code file_error;
    const auto source_view_size = std::filesystem::file_size(source_view_path, file_error);
    if (file_error || !valid_pdfium_document(text_info, parsed.pages.size(), static_cast<std::size_t>(source_view_size))) {
        return parser_failure();
    }

    std::vector<workers::PdfiumPageText> page_text;
    page_text.reserve(parsed.pages.size());
    for (std::uint32_t page_index = 0U; page_index < text_info.page_count; ++page_index) {
        if (cancellation.stop_requested()) return cancelled();
        auto result = pdfium.extract_page_text(source_view_path, page_index,
                                               request_id("source-text", page_index), cancellation);
        if (const auto* error = std::get_if<OperationError>(&result)) return *error;
        auto item = std::get<workers::PdfiumPageText>(std::move(result));
        if (item.page_index != page_index || item.page_count != text_info.page_count || item.truncated ||
            item.input_bytes != source_view_size) {
            return fail(OperationErrorCode::unsupported,
                        "PDFium text extraction was truncated or did not match the inspected source.");
        }
        page_text.push_back(std::move(item));
    }

    for (std::size_t selection_index = 0U; selection_index < selections.size(); ++selection_index) {
        if (cancellation.stop_requested()) return cancelled();
        const auto& selection = selections[selection_index];
        const auto page_in_scope = [&](std::size_t page_index) {
            return !selection.page_number.has_value() || *selection.page_number == page_index + 1U;
        };
        auto& selected_pages = plan.pages_by_selection[selection_index];
        bool source_match = false;
        switch (selection.kind) {
        case TruePdfRedactionSelectionKind::text:
        case TruePdfRedactionSelectionKind::hidden_content:
            for (std::size_t page_index = 0U; page_index < page_text.size(); ++page_index) {
                if (page_in_scope(page_index) &&
                    page_text[page_index].text_utf8.find(selection.selector_value) != std::string::npos) {
                    selected_pages.insert(page_index);
                    plan.full_black_pages.insert(page_index);
                    source_match = true;
                }
            }
            break;
        case TruePdfRedactionSelectionKind::image_region: {
            const std::size_t page_index = static_cast<std::size_t>(*selection.page_number - 1U);
            // The caller supplies a page-bounded region from its source-side selection evidence.
            // Redact the rectangle even when its current pixels are white or transparent; deciding
            // whether the source object was an image is not necessary to remove its page appearance.
            selected_pages.insert(page_index);
            plan.image_masks[page_index].push_back({*selection.region});
            source_match = true;
            break;
        }
        case TruePdfRedactionSelectionKind::annotation:
            for (std::size_t page_index = 0U; page_index < parsed.pages.size(); ++page_index) {
                if (!page_in_scope(page_index)) continue;
                bool complete = true;
                const bool found = object_contains_target_in_page_annotations(
                    parsed.pages[page_index], selection.selector_value, options, cancellation, complete);
                if (!complete) return parser_failure();
                if (found) {
                    selected_pages.insert(page_index);
                    plan.full_black_pages.insert(page_index);
                    source_match = true;
                }
            }
            break;
        case TruePdfRedactionSelectionKind::metadata_field: {
            bool complete = true;
            source_match = metadata_contains(pdf, parsed.root, selection.selector_value,
                                             options, cancellation, complete);
            if (!complete) return parser_failure();
            break;
        }
        case TruePdfRedactionSelectionKind::embedded_attachment: {
            bool complete = true;
            source_match = attachment_contains(pdf, parsed.root, selection.selector_value,
                                                options, cancellation, complete);
            if (!complete) return parser_failure();
            break;
        }
        }
        if (!source_match) {
            return fail(OperationErrorCode::not_found,
                        "A requested redaction target could not be confirmed on the specified source surface.");
        }
    }

    // qpdf's writer drops unreferenced objects. A page is made an explicit full-page scrub when it
    // carries annotations, since an annotation's appearance stream is layered above /Contents.
    for (std::size_t page_index = 0U; page_index < parsed.pages.size(); ++page_index) {
        const auto annotations = parsed.pages[page_index].getKey("/Annots");
        if (annotation_page_has_widget(parsed.pages[page_index]) ||
            (annotations.isArray() && annotations.getArrayNItems() > 0)) {
            plan.full_black_pages.insert(page_index);
        }
    }

    std::vector<std::set<ObjectIdentity>> page_asset_ids(parsed.pages.size());
    std::vector<std::set<std::string>> page_asset_hashes(parsed.pages.size());
    for (std::size_t page_index = 0U; page_index < parsed.pages.size(); ++page_index) {
        QPDFPageObjectHelper page(parsed.pages[page_index]);
        std::size_t byte_count = 0U;
        if (!collect_page_streams(page, page_asset_ids[page_index], page_asset_hashes[page_index],
                                  byte_count, options, cancellation)) {
            return parser_failure();
        }
        const auto annotations = parsed.pages[page_index].getKey("/Annots");
        if (annotations.isArray()) {
            const int annotation_count = annotations.getArrayNItems();
            for (int index = 0; index < annotation_count; ++index) {
                const auto annotation = annotations.getArrayItem(index);
                bool complete = true;
                QpdfSearchBudget budget(options);
                std::set<ObjectIdentity> visited;
                // Walk annotation dictionaries and appearance streams without exposing values.
                const auto collect_annotation_streams = [&](const auto& self, const QpdfObject& object,
                                                            std::size_t depth) -> void {
                    if (!complete || depth > kMaximumTraversalDepth || cancellation.stop_requested() ||
                        !budget.consume_node()) {
                        complete = false;
                        return;
                    }
                    if (object.isIndirect()) {
                        const auto identity = identity_of(object);
                        if (identity.first > 0 && !visited.insert(identity).second) return;
                    }
                    if (object.isStream()) {
                        const auto identity = identity_of(object);
                        if (identity.first > 0) page_asset_ids[page_index].insert(identity);
                        try {
                            QPDFObjectHandle stream_object = object;
                            const auto data = stream_object.getStreamData(qpdf_dl_all);
                            if (!data || !budget.consume_stream(data->getSize())) {
                                complete = false;
                                return;
                            }
                            const auto digest = sha256_hex({reinterpret_cast<const std::byte*>(data->getBuffer()),
                                                           data->getSize()});
                            if (!digest) { complete = false; return; }
                            page_asset_hashes[page_index].insert(*digest);
                        } catch (...) { complete = false; return; }
                        self(self, object.getDict(), depth + 1U);
                    } else if (object.isArray()) {
                        const int count = object.getArrayNItems();
                        if (count < 0 || static_cast<std::size_t>(count) > options.maximum_objects) {
                            complete = false;
                            return;
                        }
                        for (int child = 0; child < count; ++child) self(self, object.getArrayItem(child), depth + 1U);
                    } else if (object.isDictionary()) {
                        for (const auto& key : object.getKeys()) self(self, object.getKey(key), depth + 1U);
                    }
                };
                collect_annotation_streams(collect_annotation_streams, annotation, 0U);
                if (!complete) return parser_failure();
            }
        }
    }

    // If a selected page shares content or XObject streams, every page referencing those same
    // objects is scrubbed too. This prevents a shared source object remaining reachable elsewhere.
    bool changed = true;
    while (changed) {
        changed = false;
        std::set<ObjectIdentity> sensitive_ids;
        std::set<std::string> sensitive_hashes;
        for (const auto page_index : plan.full_black_pages) {
            sensitive_ids.insert(page_asset_ids[page_index].begin(), page_asset_ids[page_index].end());
            sensitive_hashes.insert(page_asset_hashes[page_index].begin(), page_asset_hashes[page_index].end());
        }
        for (const auto& [page_index, masks] : plan.image_masks) {
            (void)masks;
            sensitive_ids.insert(page_asset_ids[page_index].begin(), page_asset_ids[page_index].end());
            sensitive_hashes.insert(page_asset_hashes[page_index].begin(), page_asset_hashes[page_index].end());
        }
        for (std::size_t page_index = 0U; page_index < parsed.pages.size(); ++page_index) {
            if (plan.full_black_pages.contains(page_index) || plan.image_masks.contains(page_index)) continue;
            const bool shares_identity = std::any_of(page_asset_ids[page_index].begin(), page_asset_ids[page_index].end(),
                [&](const ObjectIdentity& identity) { return sensitive_ids.contains(identity); });
            const bool shares_stream = std::any_of(page_asset_hashes[page_index].begin(), page_asset_hashes[page_index].end(),
                [&](const std::string& digest) { return sensitive_hashes.contains(digest); });
            if (shares_identity || shares_stream) {
                plan.full_black_pages.insert(page_index);
                changed = true;
            }
        }
    }

    for (const auto page_index : plan.full_black_pages) {
        plan.sensitive_object_ids.insert(page_asset_ids[page_index].begin(), page_asset_ids[page_index].end());
        plan.sensitive_stream_hashes.insert(page_asset_hashes[page_index].begin(), page_asset_hashes[page_index].end());
    }
    for (const auto& [page_index, masks] : plan.image_masks) {
        (void)masks;
        plan.sensitive_object_ids.insert(page_asset_ids[page_index].begin(), page_asset_ids[page_index].end());
        plan.sensitive_stream_hashes.insert(page_asset_hashes[page_index].begin(), page_asset_hashes[page_index].end());
    }
    for (auto it = plan.image_masks.begin(); it != plan.image_masks.end();) {
        if (plan.full_black_pages.contains(it->first)) it = plan.image_masks.erase(it);
        else ++it;
    }
    return plan;
}

[[nodiscard]] bool mask_frame(RgbFrame& frame, const std::vector<ImageMask>& masks) {
    for (const auto& mask : masks) {
        const auto& region = mask.region;
        const auto x0 = static_cast<std::uint32_t>(std::floor(region.x * frame.width));
        const auto y0 = static_cast<std::uint32_t>(std::floor(region.y * frame.height));
        const auto x1 = static_cast<std::uint32_t>(std::ceil((region.x + region.width) * frame.width));
        const auto y1 = static_cast<std::uint32_t>(std::ceil((region.y + region.height) * frame.height));
        if (x0 >= x1 || y0 >= y1 || x1 > frame.width || y1 > frame.height) return false;
        for (std::uint32_t y = y0; y < y1; ++y) {
            for (std::uint32_t x = x0; x < x1; ++x) {
                const auto offset = (static_cast<std::size_t>(y) * frame.width + x) * 3U;
                frame.pixels[offset] = std::byte{0};
                frame.pixels[offset + 1U] = std::byte{0};
                frame.pixels[offset + 2U] = std::byte{0};
            }
        }
    }
    return true;
}

[[nodiscard]] bool redact_page_to_black(QPDF& pdf, const QpdfObject& page_object) {
    QPDFPageObjectHelper page(page_object);
    double left = 0.0;
    double bottom = 0.0;
    double right = 0.0;
    double top = 0.0;
    if (!valid_crop_box(page, left, bottom, right, top)) return false;
    const auto x = number_text(left);
    const auto y = number_text(bottom);
    const auto width = number_text(right - left);
    const auto height = number_text(top - bottom);
    if (!x || !y || !width || !height) return false;
    std::string content{"q\n0 g\n"};
    content.append(*x).append(" ").append(*y).append(" ").append(*width).append(" ")
        .append(*height).append(" re\nf\nQ\n");
    auto stream = pdf.newStream(content);
    auto page_dict = page.getObjectHandle();
    const std::set<std::string> retained{
        "/Type", "/Parent", "/MediaBox", "/CropBox", "/BleedBox", "/TrimBox", "/ArtBox",
        "/Rotate", "/UserUnit"};
    const auto keys = page_dict.getKeys();
    for (const auto& key : keys) {
        if (!retained.contains(key)) page_dict.removeKey(key);
    }
    page_dict.replaceKey("/Resources", QpdfObject::newDictionary());
    page_dict.replaceKey("/Contents", stream);
    return true;
}

[[nodiscard]] bool redact_page_to_raster(QPDF& pdf, const QpdfObject& page_object,
                                         const RgbFrame& frame) {
    if (frame.width == 0U || frame.height == 0U || frame.dpi == 0U ||
        frame.pixels.size() != static_cast<std::size_t>(frame.width) * frame.height * 3U) return false;
    const double width_points = static_cast<double>(frame.width) * 72.0 / static_cast<double>(frame.dpi);
    const double height_points = static_cast<double>(frame.height) * 72.0 / static_cast<double>(frame.dpi);
    if (!std::isfinite(width_points) || !std::isfinite(height_points) || width_points <= 0.0 || height_points <= 0.0)
        return false;

    std::string raw_pixels(reinterpret_cast<const char*>(frame.pixels.data()), frame.pixels.size());
    auto image = pdf.newStream(raw_pixels);
    auto image_dict = image.getDict();
    image_dict.replaceKey("/Type", QpdfObject::newName("/XObject"));
    image_dict.replaceKey("/Subtype", QpdfObject::newName("/Image"));
    image_dict.replaceKey("/Width", QpdfObject::newInteger(static_cast<long long>(frame.width)));
    image_dict.replaceKey("/Height", QpdfObject::newInteger(static_cast<long long>(frame.height)));
    image_dict.replaceKey("/ColorSpace", QpdfObject::newName("/DeviceRGB"));
    image_dict.replaceKey("/BitsPerComponent", QpdfObject::newInteger(8));

    auto xobjects = QpdfObject::newDictionary({{"/NudgletRedactedImage", image}});
    auto resources = QpdfObject::newDictionary({{"/XObject", xobjects}});
    const auto width_text = number_text(width_points);
    const auto height_text = number_text(height_points);
    if (!width_text || !height_text) return false;
    const std::string content = "q\n" + *width_text + " 0 0 " + *height_text + " 0 0 cm\n" +
                               "/NudgletRedactedImage Do\nQ\n";
    auto page_dict = page_object;
    const auto keys = page_dict.getKeys();
    const std::set<std::string> retained{"/Type", "/Parent"};
    for (const auto& key : keys) {
        if (!retained.contains(key)) page_dict.removeKey(key);
    }
    auto box = QpdfObject::newArray({QpdfObject::newInteger(0), QpdfObject::newInteger(0),
        QpdfObject::newReal(width_points, 8), QpdfObject::newReal(height_points, 8)});
    page_dict.replaceKey("/MediaBox", box);
    page_dict.replaceKey("/CropBox", box.shallowCopy());
    page_dict.replaceKey("/Rotate", QpdfObject::newInteger(0));
    page_dict.replaceKey("/UserUnit", QpdfObject::newInteger(1));
    page_dict.replaceKey("/Resources", resources);
    page_dict.replaceKey("/Contents", pdf.newStream(content));
    return true;
}

[[nodiscard]] bool scrub_global_surfaces(QPDF& pdf, const ParseFacts& parsed) {
    auto root = parsed.root;
    root.removeKey("/AcroForm");
    root.removeKey("/Metadata");
    root.removeKey("/AF");
    root.removeKey("/Perms");
    root.removeKey("/DSS");
    root.removeKey("/StructTreeRoot");
    root.removeKey("/MarkInfo");
    root.removeKey("/Outlines");
    root.removeKey("/OpenAction");
    root.removeKey("/AA");
    root.removeKey("/Lang");
    auto names = root.getKey("/Names");
    if (!names.isNull()) {
        if (!names.isDictionary()) return false;
        names.removeKey("/EmbeddedFiles");
        names.removeKey("/JavaScript");
        if (names.getKeys().empty()) root.removeKey("/Names");
    }
    pdf.getTrailer().removeKey("/Info");

    const auto objects = pdf.getAllObjects();
    for (const auto& object : objects) {
        if (!object.isDictionary() && !object.isStream()) continue;
        auto dictionary = object.isStream() ? object.getDict() : object;
        dictionary.removeKey("/Metadata");
        dictionary.removeKey("/AF");
        dictionary.removeKey("/EF");
        dictionary.removeKey("/AA");
        dictionary.removeKey("/OpenAction");
        dictionary.removeKey("/JS");
        dictionary.removeKey("/PieceInfo");
        dictionary.removeKey("/Lang");
        if (dictionary.getKey("/Type").isNameAndEquals("/Filespec")) {
            dictionary.removeKey("/F");
            dictionary.removeKey("/UF");
            dictionary.removeKey("/Desc");
            dictionary.removeKey("/AFRelationship");
        }
    }
    return true;
}

[[nodiscard]] bool frame_is_black(const RgbFrame& frame) noexcept {
    return std::all_of(frame.pixels.begin(), frame.pixels.end(), [](std::byte value) { return value == std::byte{0}; });
}

[[nodiscard]] bool mask_is_black(const RgbFrame& frame, const std::vector<ImageMask>& masks) noexcept {
    for (const auto& mask : masks) {
        const auto& region = mask.region;
        const auto x0 = static_cast<std::uint32_t>(std::floor(region.x * frame.width));
        const auto y0 = static_cast<std::uint32_t>(std::floor(region.y * frame.height));
        const auto x1 = static_cast<std::uint32_t>(std::ceil((region.x + region.width) * frame.width));
        const auto y1 = static_cast<std::uint32_t>(std::ceil((region.y + region.height) * frame.height));
        if (x0 >= x1 || y0 >= y1 || x1 > frame.width || y1 > frame.height) return false;
        for (std::uint32_t y = y0; y < y1; ++y) {
            for (std::uint32_t x = x0; x < x1; ++x) {
                const auto offset = (static_cast<std::size_t>(y) * frame.width + x) * 3U;
                if (frame.pixels[offset] != std::byte{0} || frame.pixels[offset + 1U] != std::byte{0} ||
                    frame.pixels[offset + 2U] != std::byte{0}) return false;
            }
        }
    }
    return true;
}

[[nodiscard]] bool same_unredacted_frame(const RgbFrame& source, const RgbFrame& output) noexcept {
    return source.width == output.width && source.height == output.height && source.dpi == output.dpi &&
           source.pixels == output.pixels;
}

[[nodiscard]] bool masked_frame_matches(const RgbFrame& source, const RgbFrame& output,
                                        const std::vector<ImageMask>& masks) noexcept {
    if (source.width != output.width || source.height != output.height || source.dpi != output.dpi ||
        source.pixels.size() != output.pixels.size() || !mask_is_black(output, masks)) return false;
    std::vector<bool> masked(static_cast<std::size_t>(source.width) * source.height, false);
    for (const auto& mask : masks) {
        const auto x0 = static_cast<std::uint32_t>(std::floor(mask.region.x * source.width));
        const auto y0 = static_cast<std::uint32_t>(std::floor(mask.region.y * source.height));
        const auto x1 = static_cast<std::uint32_t>(std::ceil((mask.region.x + mask.region.width) * source.width));
        const auto y1 = static_cast<std::uint32_t>(std::ceil((mask.region.y + mask.region.height) * source.height));
        if (x0 >= x1 || y0 >= y1 || x1 > source.width || y1 > source.height) return false;
        for (std::uint32_t y = y0; y < y1; ++y)
            for (std::uint32_t x = x0; x < x1; ++x)
                masked[static_cast<std::size_t>(y) * source.width + x] = true;
    }
    for (std::uint32_t y = 0U; y < source.height; ++y) {
        for (std::uint32_t x = 0U; x < source.width; ++x) {
            const auto pixel = static_cast<std::size_t>(y) * source.width + x;
            if (masked[pixel]) continue;
            const auto offset = pixel * 3U;
            for (std::size_t channel = 0U; channel < 3U; ++channel) {
                const auto a = static_cast<int>(std::to_integer<unsigned char>(source.pixels[offset + channel]));
                const auto b = static_cast<int>(std::to_integer<unsigned char>(output.pixels[offset + channel]));
                if (std::abs(a - b) > 3) return false;
            }
        }
    }
    return true;
}

[[nodiscard]] bool collect_output_stream_hashes(const ParseFacts& parsed,
                                                const TruePdfRedactionQpdfBackendOptions& options,
                                                std::set<std::string>& hashes,
                                                std::size_t& stream_bytes,
                                                std::stop_token cancellation) {
    for (const auto& object : parsed.objects) {
        if (cancellation.stop_requested()) return false;
        if (!object.isStream()) continue;
        try {
            QPDFObjectHandle stream_object = object;
            const auto data = stream_object.getStreamData(qpdf_dl_all);
            if (!data || data->getSize() > options.maximum_decoded_stream_bytes - stream_bytes) return false;
            stream_bytes += data->getSize();
            const auto digest = sha256_hex({reinterpret_cast<const std::byte*>(data->getBuffer()), data->getSize()});
            if (!digest) return false;
            hashes.insert(*digest);
        } catch (...) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool graph_contains_target(const ParseFacts& parsed, std::string_view target,
                                         const TruePdfRedactionQpdfBackendOptions& options,
                                         std::stop_token cancellation, bool& complete) {
    QpdfSearchBudget budget(options);
    std::set<ObjectIdentity> visited;
    complete = true;
    for (const auto& object : parsed.objects) {
        if (cancellation.stop_requested()) {
            complete = false;
            return false;
        }
        if (object_contains(object, target, true, budget, visited, 0U, complete, cancellation)) return true;
        if (!complete) return false;
    }
    return false;
}

[[nodiscard]] std::size_t count_output_annotations(const std::vector<QpdfObject>& pages) {
    std::size_t result = 0U;
    for (const auto& page : pages) {
        const auto annotations = page.getKey("/Annots");
        if (!annotations.isArray()) continue;
        const int count = annotations.getArrayNItems();
        if (count > 0) result += static_cast<std::size_t>(count);
    }
    return result;
}

[[nodiscard]] bool signature_free(const ParseFacts& parsed) {
    for (const auto& object : parsed.objects) if (has_signature(object)) return false;
    return parsed.root.getKey("/AcroForm").isNull() && parsed.root.getKey("/Perms").isNull() &&
           parsed.root.getKey("/DSS").isNull();
}

[[nodiscard]] bool global_sensitive_references_removed(const ParseFacts& parsed) {
    const auto root = parsed.root;
    for (const auto key : {"/Metadata", "/AF", "/Perms", "/DSS", "/StructTreeRoot", "/MarkInfo",
                           "/Outlines", "/OpenAction", "/AA", "/Lang", "/AcroForm"}) {
        if (!root.getKey(key).isNull()) return false;
    }
    auto names = root.getKey("/Names");
    if (!names.isNull() && (!names.isDictionary() || !names.getKey("/EmbeddedFiles").isNull() ||
                            !names.getKey("/JavaScript").isNull())) return false;
    for (const auto& object : parsed.objects) {
        if (!object.isDictionary() && !object.isStream()) continue;
        auto dictionary = object.isStream() ? object.getDict() : object;
        for (const auto key : {"/Metadata", "/AF", "/EF", "/AA", "/OpenAction", "/JS", "/PieceInfo", "/Lang"}) {
            if (!dictionary.getKey(key).isNull()) return false;
        }
    }
    return true;
}

[[nodiscard]] TruePdfRedactionOutputCoverage coverage(Surface surface, std::size_t units) {
    return {surface, TruePdfRedactionCoverageState::complete, units, units};
}

[[nodiscard]] bool all_pages_have_complete_text(const std::vector<workers::PdfiumPageText>& pages,
                                                std::size_t expected_pages) noexcept {
    return pages.size() == expected_pages &&
        std::all_of(pages.begin(), pages.end(), [](const auto& page) { return !page.truncated; });
}

class SurfaceEvidenceCollector final {
  public:
    SurfaceEvidenceCollector(std::size_t maximum_records, std::size_t maximum_bytes)
        : maximum_records_(maximum_records), maximum_bytes_(maximum_bytes) {}

    [[nodiscard]] bool add(PdfRedactionSurface surface, std::optional<std::uint32_t> page,
                           std::string text) {
        if (text.empty()) return true;
        if (text.size() > kPdfRedactionVerifierMaximumEvidenceRecordBytes ||
            evidence_.size() >= maximum_records_ || text.size() > maximum_bytes_ - bytes_) {
            return false;
        }
        bytes_ += text.size();
        evidence_.push_back({surface, PdfEvidenceRepresentation::decoded_pdf_string, page,
                             std::move(text)});
        return true;
    }

    [[nodiscard]] std::vector<PdfRedactionEvidence> take() { return std::move(evidence_); }
    [[nodiscard]] std::size_t bytes() const noexcept { return bytes_; }

  private:
    std::size_t maximum_records_{};
    std::size_t maximum_bytes_{};
    std::size_t bytes_{};
    std::vector<PdfRedactionEvidence> evidence_;
};

void append_codepoint_utf8(std::string& output, std::uint32_t value) {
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

[[nodiscard]] std::optional<std::string> decode_pdf_text_bytes(std::string_view bytes) {
    if (bytes.size() >= 2U && static_cast<unsigned char>(bytes[0]) == 0xfeU &&
        static_cast<unsigned char>(bytes[1]) == 0xffU) {
        if ((bytes.size() - 2U) % 2U != 0U) return std::nullopt;
        std::string output;
        for (std::size_t index = 2U; index < bytes.size(); index += 2U) {
            std::uint32_t value = (static_cast<unsigned char>(bytes[index]) << 8U) |
                                  static_cast<unsigned char>(bytes[index + 1U]);
            if (value >= 0xd800U && value <= 0xdbffU) {
                if (index + 3U >= bytes.size()) return std::nullopt;
                const std::uint32_t low = (static_cast<unsigned char>(bytes[index + 2U]) << 8U) |
                                          static_cast<unsigned char>(bytes[index + 3U]);
                if (low < 0xdc00U || low > 0xdfffU) return std::nullopt;
                value = 0x10000U + ((value - 0xd800U) << 10U) + (low - 0xdc00U);
                index += 2U;
            } else if (value >= 0xdc00U && value <= 0xdfffU) {
                return std::nullopt;
            }
            append_codepoint_utf8(output, value);
        }
        return output;
    }
    if (bytes.size() >= 2U && static_cast<unsigned char>(bytes[0]) == 0xffU &&
        static_cast<unsigned char>(bytes[1]) == 0xfeU) {
        if ((bytes.size() - 2U) % 2U != 0U) return std::nullopt;
        std::string output;
        for (std::size_t index = 2U; index < bytes.size(); index += 2U) {
            std::uint32_t value = static_cast<unsigned char>(bytes[index]) |
                                  (static_cast<unsigned char>(bytes[index + 1U]) << 8U);
            if (value >= 0xd800U && value <= 0xdbffU) {
                if (index + 3U >= bytes.size()) return std::nullopt;
                const std::uint32_t low = static_cast<unsigned char>(bytes[index + 2U]) |
                                          (static_cast<unsigned char>(bytes[index + 3U]) << 8U);
                if (low < 0xdc00U || low > 0xdfffU) return std::nullopt;
                value = 0x10000U + ((value - 0xd800U) << 10U) + (low - 0xdc00U);
                index += 2U;
            } else if (value >= 0xdc00U && value <= 0xdfffU) {
                return std::nullopt;
            }
            append_codepoint_utf8(output, value);
        }
        return output;
    }
    for (const unsigned char byte : bytes) {
        if (byte >= 0x80U || byte == 0U) return std::nullopt;
    }
    return std::string(bytes);
}

[[nodiscard]] std::optional<std::string> decode_pdf_string(const QpdfObject& object) {
    if (!object.isString()) return std::nullopt;
    try {
        const auto utf8 = object.getUTF8Value();
        if (utf8.find('\0') != std::string::npos) return std::nullopt;
        return utf8;
    } catch (...) {
        return std::nullopt;
    }
}

[[nodiscard]] bool append_bounded(std::string& output, std::string_view text) {
    constexpr std::size_t maximum = kPdfRedactionVerifierMaximumEvidenceRecordBytes;
    if (text.size() > maximum - output.size()) return false;
    output.append(text);
    return true;
}

[[nodiscard]] std::size_t bounded_verifier_unit_count(std::size_t count) noexcept {
    return std::min(count, kPdfRedactionVerifierMaximumPages);
}

enum class PdfContentTokenKind { word, number, string, other };

struct PdfContentToken {
    PdfContentTokenKind kind{PdfContentTokenKind::other};
    std::string text;
    double number{};
    bool decodable{true};
};

[[nodiscard]] bool pdf_space(unsigned char value) noexcept {
    return value == 0U || value == 9U || value == 10U || value == 12U || value == 13U || value == 32U;
}

[[nodiscard]] bool pdf_delimiter(unsigned char value) noexcept {
    return pdf_space(value) || value == '(' || value == ')' || value == '<' || value == '>' ||
           value == '[' || value == ']' || value == '{' || value == '}' || value == '/' || value == '%';
}

[[nodiscard]] std::optional<PdfContentToken> next_pdf_content_token(
    std::string_view bytes, std::size_t& offset, std::stop_token cancellation, bool& complete) {
    while (offset < bytes.size()) {
        if ((offset & 0xfffU) == 0U && cancellation.stop_requested()) {
            complete = false;
            return std::nullopt;
        }
        const auto value = static_cast<unsigned char>(bytes[offset]);
        if (pdf_space(value)) {
            ++offset;
            continue;
        }
        if (value == '%') {
            while (offset < bytes.size() && bytes[offset] != '\r' && bytes[offset] != '\n') {
                if ((offset & 0xfffU) == 0U && cancellation.stop_requested()) {
                    complete = false;
                    return std::nullopt;
                }
                ++offset;
            }
            continue;
        }
        break;
    }
    if (offset >= bytes.size()) return std::nullopt;
    const unsigned char first = static_cast<unsigned char>(bytes[offset++]);
    PdfContentToken token;
    bool token_too_large = false;
    const auto append_token_byte = [&](char character) {
        if (token.text.size() < kPdfRedactionVerifierMaximumEvidenceRecordBytes)
            token.text.push_back(character);
        else token_too_large = true;
    };
    if (first == '(') {
        std::string decoded;
        bool too_large = false;
        const auto append_byte = [&](char value) {
            if (decoded.size() < kPdfRedactionVerifierMaximumEvidenceRecordBytes) decoded.push_back(value);
            else too_large = true;
        };
        std::size_t nesting = 1U;
        while (offset < bytes.size() && nesting > 0U) {
            if ((offset & 0xfffU) == 0U && cancellation.stop_requested()) {
                complete = false;
                return std::nullopt;
            }
            const char character = bytes[offset++];
            if (character == '\\') {
                if (offset >= bytes.size()) { complete = false; return std::nullopt; }
                const char escaped = bytes[offset++];
                switch (escaped) {
                case 'n': append_byte('\n'); break;
                case 'r': append_byte('\r'); break;
                case 't': append_byte('\t'); break;
                case 'b': append_byte('\b'); break;
                case 'f': append_byte('\f'); break;
                case '\r': if (offset < bytes.size() && bytes[offset] == '\n') ++offset; break;
                case '\n': break;
                default:
                    if (escaped >= '0' && escaped <= '7') {
                        unsigned int byte = static_cast<unsigned int>(escaped - '0');
                        for (unsigned int digits = 1U; digits < 3U && offset < bytes.size() &&
                             bytes[offset] >= '0' && bytes[offset] <= '7'; ++digits) {
                            byte = (byte << 3U) | static_cast<unsigned int>(bytes[offset++] - '0');
                        }
                        append_byte(static_cast<char>(byte & 0xffU));
                    } else {
                        append_byte(escaped);
                    }
                    break;
                }
            } else if (character == '(') {
                ++nesting;
                append_byte(character);
            } else if (character == ')') {
                if (--nesting > 0U) append_byte(character);
            } else {
                append_byte(character);
            }
        }
        if (nesting != 0U) { complete = false; return std::nullopt; }
        const auto utf8 = too_large ? std::optional<std::string>{} : decode_pdf_text_bytes(decoded);
        if (too_large) complete = false;
        token.kind = PdfContentTokenKind::string;
        token.decodable = utf8.has_value();
        if (utf8) token.text = *utf8;
        return token;
    }
    if (first == '<') {
        if (offset < bytes.size() && bytes[offset] == '<') {
            ++offset;
            token.text = "<<";
            return token;
        }
        std::string decoded;
        bool too_large = false;
        int high_nibble = -1;
        bool terminated = false;
        while (offset < bytes.size()) {
            const auto character = static_cast<unsigned char>(bytes[offset++]);
            if (character == '>') { terminated = true; break; }
            if (pdf_space(character)) continue;
            const int digit = character >= '0' && character <= '9' ? character - '0' :
                character >= 'A' && character <= 'F' ? character - 'A' + 10 :
                character >= 'a' && character <= 'f' ? character - 'a' + 10 : -1;
            if (digit < 0) { complete = false; return std::nullopt; }
            if (high_nibble < 0) high_nibble = digit;
            else {
                if (decoded.size() < kPdfRedactionVerifierMaximumEvidenceRecordBytes)
                    decoded.push_back(static_cast<char>((high_nibble << 4) | digit));
                else too_large = true;
                high_nibble = -1;
            }
        }
        if (!terminated) { complete = false; return std::nullopt; }
        if (high_nibble >= 0) {
            if (decoded.size() < kPdfRedactionVerifierMaximumEvidenceRecordBytes)
                decoded.push_back(static_cast<char>(high_nibble << 4));
            else too_large = true;
        }
        const auto utf8 = too_large ? std::optional<std::string>{} : decode_pdf_text_bytes(decoded);
        if (too_large) complete = false;
        token.kind = PdfContentTokenKind::string;
        token.decodable = utf8.has_value();
        if (utf8) token.text = *utf8;
        return token;
    }
    if (first == '[' || first == ']' || first == '/' || first == '{' || first == '}' || first == ')') {
        if (first == ')') { complete = false; return std::nullopt; }
        append_token_byte(static_cast<char>(first));
        if (first == '/') {
            while (offset < bytes.size() && !pdf_delimiter(static_cast<unsigned char>(bytes[offset]))) {
                if ((offset & 0xfffU) == 0U && cancellation.stop_requested()) {
                    complete = false;
                    return std::nullopt;
                }
                append_token_byte(bytes[offset++]);
            }
        }
        if (token_too_large) { complete = false; return std::nullopt; }
        return token;
    }
    if (first == '>') {
        if (offset < bytes.size() && bytes[offset] == '>') ++offset;
        token.text = ">>";
        return token;
    }
    append_token_byte(static_cast<char>(first));
    while (offset < bytes.size() && !pdf_delimiter(static_cast<unsigned char>(bytes[offset]))) {
        if ((offset & 0xfffU) == 0U && cancellation.stop_requested()) {
            complete = false;
            return std::nullopt;
        }
        append_token_byte(bytes[offset++]);
    }
    if (token_too_large) { complete = false; return std::nullopt; }
    double number = 0.0;
    const auto parsed = std::from_chars(token.text.data(), token.text.data() + token.text.size(), number,
                                        std::chars_format::general);
    if (!token.text.empty() && parsed.ec == std::errc{} && parsed.ptr == token.text.data() + token.text.size()) {
        token.kind = PdfContentTokenKind::number;
        token.number = number;
    } else {
        token.kind = PdfContentTokenKind::word;
    }
    return token;
}

struct PdfContentText {
    std::string all_text;
    std::string hidden_text;
    bool complete{true};
    bool had_hidden_text{};
};

struct PageContentStream {
    QpdfObject object;
    bool page_contents{};
};

[[nodiscard]] bool scan_pdf_content_stream(std::string_view bytes, std::stop_token cancellation,
                                           PdfContentText& result, std::vector<PdfContentToken>& operands,
                                           std::vector<int>& graphics_modes, int& render_mode,
                                           bool& in_text_object) {
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) return false;
        auto next = next_pdf_content_token(bytes, offset, cancellation, result.complete);
        if (!result.complete) return false;
        if (!next) break;
        auto token = std::move(*next);
        if (token.kind != PdfContentTokenKind::word) {
            if (operands.size() >= 4'096U) {
                result.complete = false;
                operands.clear();
            }
            operands.push_back(std::move(token));
            continue;
        }
        const auto& operation = token.text;
        if (operation == "BI") {
            result.complete = false;
            operands.clear();
            return true;
        }
        if (operation == "q") {
            if (graphics_modes.size() >= 4'096U) result.complete = false;
            else graphics_modes.push_back(render_mode);
        } else if (operation == "Q") {
            if (graphics_modes.empty()) result.complete = false;
            else { render_mode = graphics_modes.back(); graphics_modes.pop_back(); }
        } else if (operation == "BT") {
            if (in_text_object) result.complete = false;
            in_text_object = true;
        } else if (operation == "ET") {
            if (!in_text_object) result.complete = false;
            in_text_object = false;
        } else if (operation == "Tr") {
            const auto number = std::find_if(operands.rbegin(), operands.rend(), [](const auto& item) {
                return item.kind == PdfContentTokenKind::number;
            });
            if (!in_text_object || number == operands.rend() || number->number < 0.0 || number->number > 7.0 ||
                std::floor(number->number) != number->number) {
                result.complete = false;
            } else {
                render_mode = static_cast<int>(number->number);
            }
        } else if (operation == "Tj" || operation == "TJ" || operation == "'" || operation == "\"") {
            if (!in_text_object) result.complete = false;
            std::string shown;
            bool has_string = false;
            bool can_decode = true;
            for (const auto& operand : operands) {
                if (operand.kind != PdfContentTokenKind::string) continue;
                has_string = true;
                can_decode = can_decode && operand.decodable;
                if (operand.decodable) {
                    if (!append_bounded(shown, operand.text)) can_decode = false;
                }
            }
            if (has_string && !can_decode) result.complete = false;
            if (has_string && can_decode) {
                if (!result.all_text.empty() && !append_bounded(result.all_text, "\n")) result.complete = false;
                if (!append_bounded(result.all_text, shown)) result.complete = false;
                if (render_mode == 3 || render_mode == 7) {
                    result.had_hidden_text = true;
                    if (!result.hidden_text.empty() && !append_bounded(result.hidden_text, "\n"))
                        result.complete = false;
                    if (!append_bounded(result.hidden_text, shown)) result.complete = false;
                }
            }
        }
        operands.clear();
    }
    return result.complete;
}

[[nodiscard]] bool valid_utf8_pdf_text(std::string_view text) noexcept {
    std::size_t offset = 0U;
    while (offset < text.size()) {
        const auto first = static_cast<unsigned char>(text[offset]);
        if (first == 0U || (first < 0x20U && first != '\t' && first != '\n' &&
                            first != '\f' && first != '\r')) return false;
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

[[nodiscard]] std::optional<std::string> decode_embedded_text(std::string_view bytes) {
    if (bytes.size() >= 2U &&
        ((static_cast<unsigned char>(bytes[0]) == 0xfeU && static_cast<unsigned char>(bytes[1]) == 0xffU) ||
         (static_cast<unsigned char>(bytes[0]) == 0xffU && static_cast<unsigned char>(bytes[1]) == 0xfeU))) {
        return decode_pdf_text_bytes(bytes);
    }
    if (!valid_utf8_pdf_text(bytes)) return std::nullopt;
    return std::string(bytes);
}

[[nodiscard]] bool collect_pdf_string_values(const QpdfObject& object, PdfRedactionSurface surface,
                                             SurfaceEvidenceCollector& collector, QpdfSearchBudget& budget,
                                             std::set<ObjectIdentity>& visited, std::size_t depth,
                                             std::optional<std::uint32_t> page,
                                             std::stop_token cancellation, bool& complete,
                                             bool annotation_context = false) {
    if (cancellation.stop_requested() || depth > kMaximumTraversalDepth || !budget.consume_node()) {
        complete = false;
        return false;
    }
    if (object.isIndirect()) {
        const auto identity = identity_of(object);
        if (identity.first > 0 && !visited.insert(identity).second) return true;
    }
    if (object.isString()) {
        const auto text = decode_pdf_string(object);
        if (!text || !collector.add(surface, page, *text)) {
            complete = false;
            return false;
        }
        return true;
    }
    if (object.isArray()) {
        const int count = object.getArrayNItems();
        if (count < 0 || static_cast<std::size_t>(count) > kTruePdfRedactionQpdfMaximumObjects) {
            complete = false;
            return false;
        }
        for (int index = 0; index < count; ++index) {
            if (!collect_pdf_string_values(object.getArrayItem(index), surface, collector, budget,
                                          visited, depth + 1U, page, cancellation, complete,
                                          annotation_context)) return false;
        }
        return true;
    }
    const auto dictionary = object.isStream() ? object.getDict() : object;
    if (dictionary.isDictionary()) {
        const auto keys = dictionary.getKeys();
        for (const auto& key : keys) {
            if (annotation_context && (key == "/P" || key == "/Parent" || key == "/AP" ||
                                       key == "/Popup" || key == "/IRT")) continue;
            if (!collect_pdf_string_values(dictionary.getKey(key), surface, collector, budget,
                                          visited, depth + 1U, page, cancellation, complete,
                                          annotation_context)) return false;
        }
    }
    return true;
}

[[nodiscard]] bool collect_page_content_streams(QpdfObject page_object,
                                               std::vector<PageContentStream>& streams,
                                               std::size_t maximum_streams,
                                               std::stop_token cancellation) {
    std::set<ObjectIdentity> identities;
    const auto add_stream = [&](const QpdfObject& stream, bool page_contents) {
        if (!stream.isStream() || streams.size() >= maximum_streams) return false;
        const auto identity = identity_of(stream);
        if (identity.first > 0 && !identities.insert(identity).second) return true;
        streams.push_back({stream, page_contents});
        return true;
    };
    const auto contents = page_object.getKey("/Contents");
    if (contents.isStream()) {
        if (!add_stream(contents, true)) return false;
    } else if (contents.isArray()) {
        const int count = contents.getArrayNItems();
        if (count < 0 || static_cast<std::size_t>(count) > maximum_streams) return false;
        for (int index = 0; index < count; ++index) {
            if (!add_stream(contents.getArrayItem(index), true)) return false;
        }
    } else if (!contents.isNull()) {
        return false;
    }
    try {
        QPDFPageObjectHelper page(page_object);
        bool complete = true;
        page.forEachXObject(true, [&](QpdfObject& object, QpdfObject&, const std::string&) {
            if (cancellation.stop_requested() || !add_stream(object, false)) complete = false;
        });
        return complete && !cancellation.stop_requested();
    } catch (...) {
        return false;
    }
}

[[nodiscard]] bool textual_attachment_subtype(const QpdfObject& stream) {
    const auto subtype = stream.getDict().getKey("/Subtype");
    if (!subtype.isName()) return false;
    const auto name = subtype.getName();
    return name.find("text#2F") != std::string::npos || name.find("/text/") != std::string::npos ||
           name.find("application#2Fjson") != std::string::npos ||
           name.find("application#2Fxml") != std::string::npos ||
           name.find("application/json") != std::string::npos ||
           name.find("application/xml") != std::string::npos;
}

[[nodiscard]] bool known_noncontent_stream(const QpdfObject& stream) {
    const auto dictionary = stream.getDict();
    const auto type = dictionary.getKey("/Type");
    const auto subtype = dictionary.getKey("/Subtype");
    if (type.isName() && (type.isNameAndEquals("/Metadata") || type.isNameAndEquals("/EmbeddedFile") ||
                          type.isNameAndEquals("/ObjStm") || type.isNameAndEquals("/XRef") ||
                          type.isNameAndEquals("/Font") || type.isNameAndEquals("/FontDescriptor"))) {
        return true;
    }
    return subtype.isNameAndEquals("/Image") || subtype.isNameAndEquals("/Type1C") ||
           subtype.isNameAndEquals("/CIDFontType0C") || subtype.isNameAndEquals("/OpenType") ||
           subtype.isNameAndEquals("/TrueType") || subtype.isNameAndEquals("/CIDFontType2");
}

} // namespace

OperationResult<TruePdfRedactionPdfInspection> inspect_true_pdf_redaction_pdf(
    std::span<const std::byte> source_pdf_bytes, const TruePdfRedactionQpdfBackendOptions& options,
    std::stop_token cancellation) {
    if (!valid_inspection_options(options) || source_pdf_bytes.empty() ||
        source_pdf_bytes.size() > options.maximum_input_bytes) return invalid_input();
    if (cancellation.stop_requested()) return cancelled();
    QPDF pdf;
    ParseFacts parsed;
    try {
        parse_pdf(pdf, source_pdf_bytes, options);
        if (!count_pdf_facts(pdf, source_pdf_bytes, options, parsed)) return parser_failure();
    } catch (...) {
        if (cancellation.stop_requested()) return cancelled();
        return parser_failure();
    }

    try {
        std::size_t name_tree_nodes = 0U;
        std::size_t name_tree_files = 0U;
        const auto tree = embedded_files_tree(parsed.root);
        if (!tree.isNull() && !named_tree_is_well_formed(tree, 0U, name_tree_nodes, name_tree_files)) {
            return fail(OperationErrorCode::unsupported,
                        "The embedded-file name tree is malformed or exceeds the traversal limit.");
        }
        parsed.inspection.embedded_file_count = std::max(parsed.inspection.embedded_file_count, name_tree_files);
        auto& attachments = parsed.inspection.source_facts.surfaces[5U];
        if (parsed.inspection.embedded_file_count == 0U) {
            attachments = {Surface::embedded_attachments, TruePdfRedactionSurfacePresence::absent, 0U};
        } else {
            attachments = {Surface::embedded_attachments, TruePdfRedactionSurfacePresence::present,
                           parsed.inspection.embedded_file_count};
        }
    } catch (...) {
        if (cancellation.stop_requested()) return cancelled();
        return parser_failure();
    }
    return std::move(parsed.inspection);
}

OperationResult<TruePdfRedactionSurfaceEvidence> inspect_true_pdf_redaction_evidence(
    std::span<const std::byte> source_pdf_bytes, const TruePdfRedactionQpdfBackendOptions& options,
    std::size_t maximum_evidence_records, std::size_t maximum_evidence_bytes,
    std::stop_token cancellation) {
    if (!valid_inspection_options(options) || source_pdf_bytes.empty() ||
        source_pdf_bytes.size() > options.maximum_input_bytes || maximum_evidence_records == 0U ||
        maximum_evidence_records > kPdfRedactionVerifierMaximumEvidenceRecords ||
        maximum_evidence_bytes == 0U || maximum_evidence_bytes > kPdfRedactionVerifierMaximumEvidenceBytes) {
        return invalid_input();
    }
    if (cancellation.stop_requested()) return cancelled();

    QPDF pdf;
    ParseFacts parsed;
    try {
        parse_pdf(pdf, source_pdf_bytes, options);
        if (!count_pdf_facts(pdf, source_pdf_bytes, options, parsed)) return parser_failure();
        std::size_t tree_nodes = 0U;
        std::size_t tree_files = 0U;
        const auto tree = embedded_files_tree(parsed.root);
        if (!tree.isNull() && !named_tree_is_well_formed(tree, 0U, tree_nodes, tree_files)) return parser_failure();
    } catch (...) {
        if (cancellation.stop_requested()) return cancelled();
        return parser_failure();
    }

    TruePdfRedactionSurfaceEvidence result;
    result.source_bytes = source_pdf_bytes.size();
    result.page_count = parsed.pages.size();
    result.qpdf_warnings_free = parsed.inspection.qpdf_warnings_free;
    result.limitations = {
        "Hidden text is identified only when page content explicitly uses text rendering mode 3 or 7; off-page, clipped, occluded, optional-content, and other non-visible text are not classified.",
        "Content-stream inspection covers page content and reachable XObject streams. Unreferenced streams are searched conservatively when decodable, but cannot be tied to a rendered page and keep coverage partial.",
        "Text drawn with custom-font character codes cannot be mapped to Unicode from content strings; affected pages remain incomplete.",
        "Only embedded attachments declared as UTF-8/UTF-16 text, JSON, or XML are searched. Binary and other file types remain incomplete.",
        "Encrypted PDFs require a password accepted by qpdf; unsupported or malformed object graphs remain inconclusive."};

    SurfaceEvidenceCollector collector(maximum_evidence_records, maximum_evidence_bytes);
    QpdfSearchBudget budget(options);
    bool metadata_complete = true;
    bool annotations_complete = true;
    bool attachments_complete = true;
    bool hidden_complete = true;
    bool content_complete = true;
    std::size_t metadata_expected = 0U;
    std::size_t metadata_examined = 0U;
    std::size_t annotations_expected = 0U;
    std::size_t annotations_examined = 0U;
    std::size_t attachments_expected = 0U;
    std::size_t attachments_examined = 0U;
    std::size_t hidden_examined = 0U;
    std::size_t content_expected = 0U;
    std::size_t content_examined = 0U;
    std::size_t unreferenced_streams_examined = 0U;
    std::set<ObjectIdentity> page_referenced_content_streams;

    const auto info = pdf.getTrailer().getKey("/Info");
    if (!info.isNull()) {
        ++metadata_expected;
        std::set<ObjectIdentity> visited;
        bool item_complete = true;
        if (collect_pdf_string_values(info, PdfRedactionSurface::metadata, collector, budget,
                                      visited, 0U, {}, cancellation, item_complete)) {
            ++metadata_examined;
        }
        metadata_complete = metadata_complete && item_complete;
    }
    const auto root_metadata = parsed.root.getKey("/Metadata");
    if (!root_metadata.isNull() && !root_metadata.isStreamOfType("/Metadata")) {
        ++metadata_expected;
        bool item_complete = false;
        if (root_metadata.isStream()) {
            try {
                QPDFObjectHandle metadata_stream = root_metadata;
                const auto data = metadata_stream.getStreamData(qpdf_dl_all);
                if (data && budget.consume_stream(data->getSize()) &&
                    data->getSize() <= kPdfRedactionVerifierMaximumEvidenceRecordBytes) {
                    const auto* chars = reinterpret_cast<const char*>(data->getBuffer());
                    const auto text = decode_embedded_text({chars, data->getSize()});
                    item_complete = text.has_value() && collector.add(PdfRedactionSurface::metadata, {},
                                                                        text.value_or(std::string{}));
                }
            } catch (...) {
                item_complete = false;
            }
        } else {
            std::set<ObjectIdentity> visited;
            item_complete = root_metadata.isDictionary() || root_metadata.isArray();
            if (item_complete) {
                item_complete = collect_pdf_string_values(root_metadata, PdfRedactionSurface::metadata,
                    collector, budget, visited, 0U, {}, cancellation, item_complete);
            }
        }
        if (item_complete) ++metadata_examined;
        metadata_complete = metadata_complete && item_complete;
    }
    for (const auto& object : parsed.objects) {
        if (cancellation.stop_requested()) return cancelled();
        if (!object.isStream() || !object.getDict().getKey("/Type").isNameAndEquals("/Metadata")) continue;
        ++metadata_expected;
        bool item_complete = true;
        try {
            QPDFObjectHandle metadata_stream = object;
            const auto data = metadata_stream.getStreamData(qpdf_dl_all);
            if (!data || !budget.consume_stream(data->getSize()) ||
                data->getSize() > kPdfRedactionVerifierMaximumEvidenceRecordBytes) {
                item_complete = false;
            } else {
                const auto* chars = reinterpret_cast<const char*>(data->getBuffer());
                const auto text = decode_embedded_text({chars, data->getSize()});
                if (!text || !collector.add(PdfRedactionSurface::metadata, {}, *text)) item_complete = false;
            }
        } catch (...) {
            item_complete = false;
        }
        if (item_complete) ++metadata_examined;
        metadata_complete = metadata_complete && item_complete;
    }

    for (std::size_t page_index = 0U; page_index < parsed.pages.size(); ++page_index) {
        if (cancellation.stop_requested()) return cancelled();
        const auto annotations = parsed.pages[page_index].getKey("/Annots");
        if (annotations.isNull()) continue;
        if (!annotations.isArray()) {
            annotations_complete = false;
            continue;
        }
        const int count = annotations.getArrayNItems();
        if (count < 0 || static_cast<std::size_t>(count) > options.maximum_objects) {
            annotations_complete = false;
            continue;
        }
        for (int index = 0; index < count; ++index) {
            ++annotations_expected;
            const auto annotation = annotations.getArrayItem(index);
            std::set<ObjectIdentity> visited;
            bool item_complete = true;
            const bool strings_complete = collect_pdf_string_values(
                annotation, PdfRedactionSurface::annotations, collector, budget, visited, 0U,
                static_cast<std::uint32_t>(page_index + 1U), cancellation, item_complete, true);
            const auto dictionary = annotation.isStream() ? annotation.getDict() : annotation;
            if (dictionary.isDictionary() &&
                (!dictionary.getKey("/AP").isNull() || !dictionary.getKey("/Parent").isNull() ||
                 !dictionary.getKey("/Popup").isNull() || !dictionary.getKey("/IRT").isNull())) {
                item_complete = false;
            }
            if (strings_complete && item_complete) ++annotations_examined;
            annotations_complete = annotations_complete && item_complete;
        }
    }

    std::set<ObjectIdentity> inspected_attachment_streams;
    std::set<ObjectIdentity> attachment_streams_with_file_spec;
    std::vector<QpdfObject> attachment_files;
    std::set<ObjectIdentity> attachment_file_ids;
    std::size_t name_tree_nodes = 0U;
    if (!collect_named_file_specs(embedded_files_tree(parsed.root), 0U, name_tree_nodes,
                                  attachment_files, attachment_file_ids)) {
        attachments_complete = false;
    }
    const auto associated_files = parsed.root.getKey("/AF");
    if (associated_files.isArray()) {
        const int count = associated_files.getArrayNItems();
        if (count < 0 || static_cast<std::size_t>(count) > options.maximum_objects) {
            attachments_complete = false;
        } else {
            for (int index = 0; index < count; ++index) {
                const auto file_spec = associated_files.getArrayItem(index);
                if (!file_spec.isDictionary()) { attachments_complete = false; continue; }
                const auto identity = identity_of(file_spec);
                if (identity.first > 0 && !attachment_file_ids.insert(identity).second) continue;
                attachment_files.push_back(file_spec);
            }
        }
    } else if (!associated_files.isNull()) {
        attachments_complete = false;
    }
    for (const auto& object : parsed.objects) {
        auto dictionary = object.isStream() ? object.getDict() : object;
        if (!dictionary.isDictionary()) continue;
        if (dictionary.getKey("/Type").isNameAndEquals("/Filespec")) {
            const auto identity = identity_of(object);
            if (identity.first <= 0 || attachment_file_ids.insert(identity).second)
                attachment_files.push_back(object);
        }
        const auto associated = dictionary.getKey("/AF");
        if (associated.isArray()) {
            const int count = associated.getArrayNItems();
            if (count < 0 || static_cast<std::size_t>(count) > options.maximum_objects) {
                attachments_complete = false;
            } else {
                for (int index = 0; index < count; ++index) {
                    const auto file_spec = associated.getArrayItem(index);
                    if (!file_spec.isDictionary()) { attachments_complete = false; continue; }
                    const auto identity = identity_of(file_spec);
                    if (identity.first > 0 && !attachment_file_ids.insert(identity).second) continue;
                    attachment_files.push_back(file_spec);
                }
            }
        } else if (!associated.isNull()) {
            attachments_complete = false;
        }
    }
    for (const auto& file_spec : attachment_files) {
        if (cancellation.stop_requested()) return cancelled();
        ++attachments_expected;
        bool item_complete = true;
        std::set<ObjectIdentity> visited;
        if (!collect_pdf_string_values(file_spec, PdfRedactionSurface::embedded_attachments, collector,
                                       budget, visited, 0U, {}, cancellation, item_complete)) {
            item_complete = false;
        }
        const auto dictionary = file_spec.isStream() ? file_spec.getDict() : file_spec;
        const auto embedded_files = dictionary.getKey("/EF");
        if (!embedded_files.isNull()) {
            if (!embedded_files.isDictionary()) {
                item_complete = false;
            } else {
                for (const auto& key : embedded_files.getKeys()) {
                    const auto embedded = embedded_files.getKey(key);
                    if (!embedded.isStream()) { item_complete = false; continue; }
                    const auto identity = identity_of(embedded);
                    if (identity.first > 0) attachment_streams_with_file_spec.insert(identity);
                    if (identity.first > 0 && !inspected_attachment_streams.insert(identity).second) continue;
                    bool payload_complete = false;
                    try {
                        QPDFObjectHandle attachment_stream = embedded;
                        const auto data = attachment_stream.getStreamData(qpdf_dl_all);
                        if (data && budget.consume_stream(data->getSize()) && textual_attachment_subtype(embedded) &&
                            data->getSize() <= kPdfRedactionVerifierMaximumEvidenceRecordBytes) {
                            const auto* chars = reinterpret_cast<const char*>(data->getBuffer());
                            const auto text = decode_embedded_text({chars, data->getSize()});
                            payload_complete = text.has_value() &&
                                collector.add(PdfRedactionSurface::embedded_attachments, {},
                                              text.value_or(std::string{}));
                        }
                    } catch (...) {
                        payload_complete = false;
                    }
                    item_complete = item_complete && payload_complete;
                }
            }
        }
        if (item_complete) ++attachments_examined;
        attachments_complete = attachments_complete && item_complete;
    }
    for (const auto& object : parsed.objects) {
        if (!object.isStream() || !object.getDict().getKey("/Type").isNameAndEquals("/EmbeddedFile")) continue;
        const auto identity = identity_of(object);
        if (identity.first > 0 && attachment_streams_with_file_spec.contains(identity)) continue;
        if (identity.first > 0 && !inspected_attachment_streams.insert(identity).second) continue;
        ++attachments_expected;
        ++attachments_examined;
        attachments_complete = false;
    }

    bool content_unit_limit_reached = false;
    for (std::size_t page_index = 0U; page_index < parsed.pages.size(); ++page_index) {
        if (cancellation.stop_requested()) return cancelled();
        if (content_unit_limit_reached) break;
        std::vector<PageContentStream> streams;
        if (!collect_page_content_streams(parsed.pages[page_index], streams, options.maximum_objects, cancellation)) {
            hidden_complete = false;
            content_complete = false;
            continue;
        }
        PdfContentText page_text;
        std::vector<PdfContentToken> operands;
        std::vector<int> graphics_modes;
        int render_mode = 0;
        bool in_text_object = false;
        bool page_complete = true;
        for (const auto& page_stream : streams) {
            if (cancellation.stop_requested()) return cancelled();
            const auto stream_identity = identity_of(page_stream.object);
            if (stream_identity.first > 0) page_referenced_content_streams.insert(stream_identity);
            if (content_expected >= kPdfRedactionVerifierMaximumPages) {
                content_unit_limit_reached = true;
                page_complete = false;
                content_complete = false;
                break;
            }
            ++content_expected;
            const auto& stream = page_stream.object;
            const auto dictionary = stream.getDict();
            if (dictionary.getKey("/Subtype").isNameAndEquals("/Image")) {
                ++content_examined;
                continue;
            }
            try {
                QPDFObjectHandle content_stream = stream;
                const auto data = content_stream.getStreamData(qpdf_dl_all);
                if (!data || !budget.consume_stream(data->getSize())) {
                    page_complete = false;
                    content_complete = false;
                    continue;
                }
                const auto* chars = reinterpret_cast<const char*>(data->getBuffer());
                if (page_stream.page_contents) {
                    const bool scanned = scan_pdf_content_stream({chars, data->getSize()}, cancellation,
                        page_text, operands, graphics_modes, render_mode, in_text_object);
                    if (scanned && page_text.complete) ++content_examined;
                    else { page_complete = false; content_complete = false; }
                } else {
                    PdfContentText xobject_text;
                    std::vector<PdfContentToken> xobject_operands;
                    std::vector<int> xobject_graphics_modes;
                    int xobject_render_mode = 0;
                    bool xobject_in_text_object = false;
                    const bool scanned = scan_pdf_content_stream({chars, data->getSize()}, cancellation,
                        xobject_text, xobject_operands, xobject_graphics_modes, xobject_render_mode,
                        xobject_in_text_object);
                    if (!xobject_graphics_modes.empty() || xobject_in_text_object) xobject_text.complete = false;
                    if (scanned && xobject_text.complete) ++content_examined;
                    else { page_complete = false; content_complete = false; }
                    if (!xobject_text.all_text.empty()) {
                        if (!page_text.all_text.empty() && !append_bounded(page_text.all_text, "\n"))
                            page_complete = false;
                        if (!append_bounded(page_text.all_text, xobject_text.all_text)) page_complete = false;
                    }
                    if (!xobject_text.hidden_text.empty()) {
                        page_text.had_hidden_text = true;
                        if (!page_text.hidden_text.empty() && !append_bounded(page_text.hidden_text, "\n"))
                            page_complete = false;
                        if (!append_bounded(page_text.hidden_text, xobject_text.hidden_text)) page_complete = false;
                    }
                }
            } catch (...) {
                page_complete = false;
                content_complete = false;
            }
        }
        if (!graphics_modes.empty() || in_text_object) page_complete = false;
        if (!page_text.all_text.empty() &&
            !collector.add(PdfRedactionSurface::content_streams,
                           static_cast<std::uint32_t>(page_index + 1U), std::move(page_text.all_text))) {
            page_complete = false;
            content_complete = false;
        }
        if (!page_text.hidden_text.empty() &&
            !collector.add(PdfRedactionSurface::hidden_text,
                           static_cast<std::uint32_t>(page_index + 1U), std::move(page_text.hidden_text))) {
            page_complete = false;
            hidden_complete = false;
        }
        if (page_complete) ++hidden_examined;
        hidden_complete = hidden_complete && page_complete;
    }

    // Scan otherwise-unreferenced streams as possible content evidence. A match here is useful
    // for discovery, but the stream cannot be assigned to a rendered page and the parser cannot
    // prove that every arbitrary stream encoding has been interpreted as PDF text. Keep the
    // surface partial even when tokenization succeeds so a no-match never overstates coverage.
    for (const auto& object : parsed.objects) {
        if (cancellation.stop_requested()) return cancelled();
        if (!object.isStream()) continue;
        if (known_noncontent_stream(object)) continue;
        const auto identity = identity_of(object);
        if (identity.first <= 0 || page_referenced_content_streams.contains(identity)) continue;
        if (content_expected >= kPdfRedactionVerifierMaximumPages) {
            content_complete = false;
            hidden_complete = false;
            content_unit_limit_reached = true;
            break;
        }
        ++content_expected;
        ++unreferenced_streams_examined;
        bool item_complete = false;
        PdfContentText stream_text;
        std::vector<PdfContentToken> stream_operands;
        std::vector<int> stream_graphics_modes;
        int stream_render_mode = 0;
        bool stream_in_text_object = false;
        try {
            QPDFObjectHandle content_stream = object;
            const auto data = content_stream.getStreamData(qpdf_dl_all);
            if (data && budget.consume_stream(data->getSize())) {
                const auto* chars = reinterpret_cast<const char*>(data->getBuffer());
                item_complete = scan_pdf_content_stream(
                    {chars, data->getSize()}, cancellation, stream_text, stream_operands,
                    stream_graphics_modes, stream_render_mode, stream_in_text_object) &&
                    stream_text.complete && stream_graphics_modes.empty() && !stream_in_text_object;
            }
        } catch (...) {
            item_complete = false;
        }
        if (cancellation.stop_requested()) return cancelled();
        if (item_complete) ++content_examined;
        if (!stream_text.all_text.empty() &&
            !collector.add(PdfRedactionSurface::content_streams, {}, std::move(stream_text.all_text))) {
            item_complete = false;
        }
        if (!stream_text.hidden_text.empty() &&
            !collector.add(PdfRedactionSurface::hidden_text, {}, std::move(stream_text.hidden_text))) {
            item_complete = false;
        }
        content_complete = false;
        hidden_complete = false;
    }

    if (parsed.inspection.source_facts.encrypted &&
        !parsed.inspection.source_facts.decryption_authorized) {
        metadata_complete = false;
        annotations_complete = false;
        attachments_complete = false;
        hidden_complete = false;
        result.limitations.push_back(
            "The encrypted PDF did not provide explicit password authorization; extracted qpdf evidence is retained only as a possible finding.");
    }

    if (collector.bytes() > maximum_evidence_bytes) return parser_failure();
    result.evidence = collector.take();
    const bool metadata_counts_fit = metadata_expected <= kPdfRedactionVerifierMaximumPages &&
                                     metadata_examined <= kPdfRedactionVerifierMaximumPages;
    const bool annotation_counts_fit = annotations_expected <= kPdfRedactionVerifierMaximumPages &&
                                       annotations_examined <= kPdfRedactionVerifierMaximumPages;
    const bool attachment_counts_fit = attachments_expected <= kPdfRedactionVerifierMaximumPages &&
                                       attachments_examined <= kPdfRedactionVerifierMaximumPages;
    const bool content_counts_fit = content_expected <= kPdfRedactionVerifierMaximumPages &&
                                    content_examined <= kPdfRedactionVerifierMaximumPages;
    result.coverage = {
        {PdfRedactionSurface::hidden_text, hidden_complete ? PdfCoverageState::complete : PdfCoverageState::partial,
         bounded_verifier_unit_count(parsed.pages.size()), bounded_verifier_unit_count(hidden_examined)},
        {PdfRedactionSurface::metadata,
         metadata_complete && metadata_counts_fit ? PdfCoverageState::complete : PdfCoverageState::partial,
         bounded_verifier_unit_count(metadata_expected), bounded_verifier_unit_count(metadata_examined)},
        {PdfRedactionSurface::annotations,
         annotations_complete && annotation_counts_fit ? PdfCoverageState::complete : PdfCoverageState::partial,
         bounded_verifier_unit_count(annotations_expected), bounded_verifier_unit_count(annotations_examined)},
        {PdfRedactionSurface::embedded_attachments,
         attachments_complete && attachment_counts_fit ? PdfCoverageState::complete : PdfCoverageState::partial,
         bounded_verifier_unit_count(attachments_expected), bounded_verifier_unit_count(attachments_examined)},
        {PdfRedactionSurface::content_streams,
         content_complete && content_counts_fit ? PdfCoverageState::complete : PdfCoverageState::partial,
         bounded_verifier_unit_count(content_expected), bounded_verifier_unit_count(content_examined)}};
    if (!metadata_complete) result.limitations.push_back(
        "One or more metadata values could not be decoded or fit the configured evidence bounds.");
    if (!annotations_complete) result.limitations.push_back(
        "One or more annotation appearance streams or annotation values could not be completely inspected.");
    if (!attachments_complete) result.limitations.push_back(
        "At least one attachment is binary, non-text, malformed, or outside the configured evidence bounds.");
    if (!hidden_complete) result.limitations.push_back(
        "At least one page's hidden-text classification was incomplete because a content stream or text encoding could not be safely inspected.");
    if (!content_complete) result.limitations.push_back(
        "At least one page content stream could not be completely tokenized or collected within the configured bounds.");
    if (unreferenced_streams_examined != 0U) result.limitations.push_back(
        "Unreferenced PDF streams were scanned as possible text evidence, but their page association and visibility could not be established.");
    if (!metadata_counts_fit || !annotation_counts_fit || !attachment_counts_fit || !content_counts_fit ||
        content_unit_limit_reached) {
        result.limitations.push_back(
            "One or more qpdf surface unit counts exceeded the verifier's bounded coverage-count limit.");
    }
    return result;
}

OperationResult<TruePdfRedactionReport> redact_pdf_true_with_qpdf(
    const TruePdfRedactionRequest& request, const TruePdfRedactionQpdfBackendOptions& backend_options,
    const TruePdfRedactionOptions& redaction_options, std::stop_token cancellation) {
    if (!valid_options(backend_options) || !has_pdfium_executable(backend_options) ||
        request.source_pdf_bytes.empty() || request.source_pdf_bytes.size() > backend_options.maximum_input_bytes ||
        request.source_pdf_bytes.size() > backend_options.pdfium.maximum_input_bytes ||
        request.source_pdf_bytes.size() > workers::kPdfiumWorkerMaximumInputBytes) return invalid_input();
    if (cancellation.stop_requested()) return cancelled();

    const auto inspected_result = inspect_true_pdf_redaction_pdf(request.source_pdf_bytes, backend_options, cancellation);
    if (const auto* error = std::get_if<OperationError>(&inspected_result)) return *error;
    const auto inspection = std::get<TruePdfRedactionPdfInspection>(inspected_result);
    if (!facts_equal(inspection.source_facts, request.source_facts)) {
        return fail(OperationErrorCode::invalid_input,
                    "Source PDF preflight facts do not match the exact bytes selected for redaction.");
    }
    if (!inspection.qpdf_warnings_free || inspection.page_count == 0U) return parser_failure();
    if (inspection.source_facts.encrypted && !inspection.source_facts.decryption_authorized) {
        return fail(OperationErrorCode::permission_denied,
                    "Encrypted source requires an explicitly authorized password before redaction.");
    }
    if (!inspection.source_facts.modification_permission_known ||
        !inspection.source_facts.modification_allowed) {
        return fail(OperationErrorCode::permission_denied,
                    "The source PDF does not permit modification or its permission state is unknown.");
    }

    auto initial_workspace_result = platform::PrivateTemporaryWorkspace::create(backend_options.private_temporary_root);
    if (const auto* error = std::get_if<OperationError>(&initial_workspace_result)) return *error;
    auto initial_workspace = std::get<platform::PrivateTemporaryWorkspace>(std::move(initial_workspace_result));
    auto source_view_result = create_pdfium_source_view(request.source_pdf_bytes, inspection, backend_options, cancellation);
    if (const auto* error = std::get_if<OperationError>(&source_view_result)) return *error;
    auto source_view_bytes = std::get<std::vector<std::byte>>(std::move(source_view_result));
    auto staged_source_result = stage_pdf(initial_workspace, source_view_bytes);
    if (const auto* error = std::get_if<OperationError>(&staged_source_result)) return *error;
    const auto staged_source = std::get<std::filesystem::path>(std::move(staged_source_result));
    workers::PdfiumWorkerClient initial_pdfium(backend_options.pdfium);

    RedactionPlan writer_plan;
    {
        QPDF source_pdf;
        ParseFacts source_parsed;
        try {
            parse_pdf(source_pdf, request.source_pdf_bytes, backend_options);
            if (!count_pdf_facts(source_pdf, request.source_pdf_bytes, backend_options, source_parsed) ||
                !facts_equal(source_parsed.inspection.source_facts, request.source_facts)) return parser_failure();
        } catch (...) { return parser_failure(); }
        auto resolved = [&]() -> OperationResult<RedactionPlan> {
            try {
                return resolve_plan(source_pdf, source_parsed, request.selections, initial_pdfium,
                                    initial_workspace, staged_source, backend_options, cancellation);
            } catch (...) {
                return cancellation.stop_requested() ? OperationResult<RedactionPlan>{cancelled()}
                                                     : OperationResult<RedactionPlan>{parser_failure()};
            }
        }();
        if (const auto* error = std::get_if<OperationError>(&resolved)) return *error;
        writer_plan = std::get<RedactionPlan>(std::move(resolved));
    }
    auto initial_cleanup = initial_workspace.cleanup();
    if (std::holds_alternative<OperationError>(initial_cleanup)) {
        return fail(OperationErrorCode::io_error, "Private source PDF staging data could not be removed.");
    }

    auto source_digest = sha256_hex(request.source_pdf_bytes);
    if (!source_digest || *source_digest != request.source_facts.source_sha256_hex) return invalid_input();
    const auto expected_source_digest = *source_digest;
    const auto expected_page_count = request.source_facts.page_count;
    const auto options_copy = backend_options;
    const auto selections_copy = request.selections;
    const auto writer_plan_copy = writer_plan;

    TruePdfRedactionWriter writer;
    writer.capabilities.writer_id = "qpdf-raster-scrub-v1";
    writer.capabilities.configured_for_local_only = true;
    writer.capabilities.performs_secure_content_removal = true;
    writer.capabilities.removes_selected_objects_from_reachability = true;
    writer.capabilities.rebuilds_affected_content_streams = true;
    writer.capabilities.supported_selection_kinds = {
        TruePdfRedactionSelectionKind::text, TruePdfRedactionSelectionKind::image_region,
        TruePdfRedactionSelectionKind::annotation, TruePdfRedactionSelectionKind::metadata_field,
        TruePdfRedactionSelectionKind::embedded_attachment, TruePdfRedactionSelectionKind::hidden_content};
    for (const auto surface : {Surface::rendered_page_appearance, Surface::extracted_text,
                               Surface::hidden_text, Surface::annotations, Surface::metadata,
                               Surface::embedded_attachments, Surface::content_streams}) {
        writer.capabilities.supported_surfaces.push_back(surface);
    }
    writer.write = [options_copy, expected_source_digest, expected_page_count, selections_copy, writer_plan_copy](
        std::span<const std::byte> source_bytes, std::span<const Selection> selections,
        const TruePdfRedactionOptions& options, std::stop_token stop) -> OperationResult<std::vector<std::byte>> {
        if (stop.stop_requested()) return cancelled();
        const auto actual_digest = sha256_hex(source_bytes);
        if (!actual_digest || *actual_digest != expected_source_digest ||
            selections.size() != selections_copy.size() ||
            selections.size() != writer_plan_copy.pages_by_selection.size())
            return invalid_input();
        for (std::size_t index = 0U; index < selections.size(); ++index) {
            if (!selections_equal(selections[index], selections_copy[index])) return invalid_input();
        }
        QPDF pdf;
        ParseFacts parsed;
        try {
            parse_pdf(pdf, source_bytes, options_copy);
            if (!count_pdf_facts(pdf, source_bytes, options_copy, parsed) ||
                parsed.pages.size() != expected_page_count || !parsed.inspection.qpdf_warnings_free) return parser_failure();
            for (const auto& [page_index, masks] : writer_plan_copy.image_masks) {
                (void)masks;
                if (page_index >= parsed.pages.size()) return invalid_input();
            }
            for (const auto page_index : writer_plan_copy.full_black_pages) {
                if (page_index >= parsed.pages.size()) return invalid_input();
                if (!redact_page_to_black(pdf, parsed.pages[page_index])) return writer_failure();
            }
            if (!writer_plan_copy.image_masks.empty()) {
                auto workspace_result = platform::PrivateTemporaryWorkspace::create(options_copy.private_temporary_root);
                if (const auto* error = std::get_if<OperationError>(&workspace_result)) return *error;
                auto workspace = std::get<platform::PrivateTemporaryWorkspace>(std::move(workspace_result));
                auto view_result = create_pdfium_source_view(source_bytes, parsed.inspection, options_copy, stop);
                if (const auto* error = std::get_if<OperationError>(&view_result)) return *error;
                const auto& view_bytes = std::get<std::vector<std::byte>>(view_result);
                auto path_result = stage_pdf(workspace, view_bytes);
                if (const auto* error = std::get_if<OperationError>(&path_result)) return *error;
                const auto source_path = std::get<std::filesystem::path>(std::move(path_result));
                workers::PdfiumWorkerClient pdfium(options_copy.pdfium);
                for (const auto& [page_index, masks] : writer_plan_copy.image_masks) {
                    if (stop.stop_requested()) return cancelled();
                    auto frame_result = render_rgb24(pdfium, workspace, source_path,
                                                     static_cast<std::uint32_t>(page_index), kRedactionDpi, stop);
                    if (const auto* error = std::get_if<OperationError>(&frame_result)) return *error;
                    auto frame = std::get<RgbFrame>(std::move(frame_result));
                    if (!mask_frame(frame, masks) || !redact_page_to_raster(pdf, parsed.pages[page_index], frame))
                        return writer_failure();
                }
                auto cleanup = workspace.cleanup();
                if (std::holds_alternative<OperationError>(cleanup))
                    return fail(OperationErrorCode::io_error, "Private page-render data could not be removed.");
            }
            if (!scrub_global_surfaces(pdf, parsed)) return writer_failure();
            if (stop.stop_requested()) return cancelled();
            return write_qpdf_to_memory(pdf, std::min({options.maximum_output_bytes,
                                                       options_copy.maximum_output_bytes,
                                                       options_copy.pdfium.maximum_input_bytes}));
        } catch (...) {
            if (stop.stop_requested()) return cancelled();
            return writer_failure();
        }
    };

    TruePdfRedactionOutputVerifier verifier;
    verifier.verifier_id = "pdfium-qpdf-independent-check-v1";
    verifier.verify = [options_copy, expected_page_count, selections_copy, writer_plan_copy](
        std::span<const std::byte> source_bytes, std::span<const std::byte> output_bytes,
        const TruePdfRedactionSourceFacts& source_facts, std::span<const Selection> selections,
        std::stop_token stop) -> OperationResult<TruePdfRedactionVerificationEvidence> {
        if (stop.stop_requested()) return cancelled();
        if (selections.size() != selections_copy.size()) return invalid_input();
        for (std::size_t index = 0U; index < selections.size(); ++index) {
            if (!selections_equal(selections[index], selections_copy[index])) return invalid_input();
        }
        auto workspace_result = platform::PrivateTemporaryWorkspace::create(options_copy.private_temporary_root);
        if (const auto* error = std::get_if<OperationError>(&workspace_result)) return *error;
        auto workspace = std::get<platform::PrivateTemporaryWorkspace>(std::move(workspace_result));
        auto output_path_result = stage_pdf(workspace, output_bytes);
        if (const auto* error = std::get_if<OperationError>(&output_path_result)) return *error;
        const auto output_path = std::get<std::filesystem::path>(std::move(output_path_result));

        QPDF source_pdf;
        ParseFacts source_parsed;
        QPDF output_pdf;
        ParseFacts output_parsed;
        try {
            parse_pdf(source_pdf, source_bytes, options_copy);
            if (!count_pdf_facts(source_pdf, source_bytes, options_copy, source_parsed) ||
                !facts_equal(source_parsed.inspection.source_facts, source_facts) ||
                source_parsed.pages.size() != expected_page_count) return parser_failure();
            TruePdfRedactionQpdfBackendOptions output_options = options_copy;
            output_options.decryption_password.clear();
            parse_pdf(output_pdf, output_bytes, output_options);
            if (!count_pdf_facts(output_pdf, output_bytes, output_options, output_parsed) ||
                !output_parsed.inspection.qpdf_warnings_free || output_pdf.isEncrypted() ||
                output_parsed.pages.size() != expected_page_count || !signature_free(output_parsed)) {
                return parser_failure();
            }
        } catch (...) { return parser_failure(); }

        std::size_t tree_nodes = 0U;
        std::size_t tree_files = 0U;
        const auto output_tree = embedded_files_tree(output_parsed.root);
        if ((!output_tree.isNull() && !named_tree_is_well_formed(output_tree, 0U, tree_nodes, tree_files)) ||
            tree_files != 0U || count_output_annotations(output_parsed.pages) != 0U ||
            output_parsed.inspection.embedded_file_count != 0U ||
            output_parsed.inspection.metadata_object_count != 0U ||
            !global_sensitive_references_removed(output_parsed) ||
            !output_parsed.trailer.getKey("/Info").isNull() || !output_parsed.root.getKey("/Metadata").isNull()) {
            return parser_failure();
        }

        auto source_view_result = create_pdfium_source_view(source_bytes, source_parsed.inspection,
                                                            options_copy, stop);
        if (const auto* error = std::get_if<OperationError>(&source_view_result)) return *error;
        auto source_view_bytes = std::get<std::vector<std::byte>>(std::move(source_view_result));
        auto source_path_result = stage_pdf(workspace, source_view_bytes);
        if (const auto* error = std::get_if<OperationError>(&source_path_result)) return *error;
        const auto source_path = std::get<std::filesystem::path>(std::move(source_path_result));
        workers::PdfiumWorkerClient pdfium(options_copy.pdfium);
        const auto source_doc_result = pdfium.inspect_document(source_path, request_id("verify-source"), stop);
        const auto output_doc_result = pdfium.inspect_document(output_path, request_id("verify-output"), stop);
        if (const auto* error = std::get_if<OperationError>(&source_doc_result)) return *error;
        if (const auto* error = std::get_if<OperationError>(&output_doc_result)) return *error;
        const auto& source_doc = std::get<workers::PdfiumDocumentInfo>(source_doc_result);
        const auto& output_doc = std::get<workers::PdfiumDocumentInfo>(output_doc_result);
        if (source_doc.page_count != expected_page_count || output_doc.page_count != expected_page_count ||
            output_doc.input_bytes != output_bytes.size()) return parser_failure();

        std::vector<workers::PdfiumPageText> output_text;
        output_text.reserve(output_doc.page_count);
        for (std::uint32_t page_index = 0U; page_index < output_doc.page_count; ++page_index) {
            if (stop.stop_requested()) return cancelled();
            auto text = pdfium.extract_page_text(output_path, page_index,
                                                 request_id("verify-text", page_index), stop);
            if (const auto* error = std::get_if<OperationError>(&text)) return *error;
            auto item = std::get<workers::PdfiumPageText>(std::move(text));
            if (item.page_index != page_index || item.page_count != output_doc.page_count || item.truncated ||
                item.input_bytes != output_bytes.size()) return parser_failure();
            output_text.push_back(std::move(item));
        }

        // Re-resolve every source selection in a fresh parser and PDFium pass. Writer plans are
        // not accepted as verification evidence, and a source/output hash binds the exact buffers.
        RedactionPlan verified_plan;
        {
        auto resolved = [&]() -> OperationResult<RedactionPlan> {
            try {
                return resolve_plan(source_pdf, source_parsed,
                                    std::vector<Selection>(selections.begin(), selections.end()),
                                    pdfium, workspace, source_path, options_copy, stop);
            } catch (...) {
                return stop.stop_requested() ? OperationResult<RedactionPlan>{cancelled()}
                                             : OperationResult<RedactionPlan>{parser_failure()};
            }
        }();
            if (const auto* error = std::get_if<OperationError>(&resolved)) return *error;
            verified_plan = std::get<RedactionPlan>(std::move(resolved));
        }
        if (verified_plan.full_black_pages != writer_plan_copy.full_black_pages ||
            verified_plan.image_masks.size() != writer_plan_copy.image_masks.size() ||
            verified_plan.pages_by_selection != writer_plan_copy.pages_by_selection ||
            verified_plan.sensitive_stream_hashes != writer_plan_copy.sensitive_stream_hashes) {
            return parser_failure();
        }

        std::size_t output_stream_bytes = 0U;
        std::set<std::string> output_stream_hashes;
        if (!collect_output_stream_hashes(output_parsed, options_copy, output_stream_hashes,
                                          output_stream_bytes, stop)) return parser_failure();
        for (const auto& digest : verified_plan.sensitive_stream_hashes) {
            if (output_stream_hashes.contains(digest)) return parser_failure();
        }

        bool residual_found = false;
        for (const auto& selection : selections) {
            bool complete = true;
            if (graph_contains_target(output_parsed, selection.selector_value, options_copy, stop, complete)) {
                residual_found = true;
            }
            if (!complete) return parser_failure();
            for (const auto& page : output_text) {
                if (page.text_utf8.find(selection.selector_value) != std::string::npos) residual_found = true;
            }
        }

        // Render every page with PDFium. Unredacted pages must remain pixel-identical; full-page
        // scrubs must render solid black; image regions must render black while preserving pixels
        // outside the explicit mask within a tight renderer tolerance.
        for (std::uint32_t page_index = 0U; page_index < output_doc.page_count; ++page_index) {
            if (stop.stop_requested()) return cancelled();
            auto output_frame_result = render_rgb24(pdfium, workspace, output_path, page_index, kRedactionDpi, stop);
            if (const auto* error = std::get_if<OperationError>(&output_frame_result)) return *error;
            const auto& output_frame = std::get<RgbFrame>(output_frame_result);
            if (verified_plan.full_black_pages.contains(page_index)) {
                if (!frame_is_black(output_frame)) return parser_failure();
            } else if (const auto found = verified_plan.image_masks.find(page_index);
                       found != verified_plan.image_masks.end()) {
                auto source_frame_result = render_rgb24(pdfium, workspace, source_path, page_index, kRedactionDpi, stop);
                if (const auto* error = std::get_if<OperationError>(&source_frame_result)) return *error;
                if (!masked_frame_matches(std::get<RgbFrame>(source_frame_result), output_frame, found->second))
                    return parser_failure();
            } else {
                auto source_frame_result = render_rgb24(pdfium, workspace, source_path, page_index, kRedactionDpi, stop);
                if (const auto* error = std::get_if<OperationError>(&source_frame_result)) return *error;
                if (!same_unredacted_frame(std::get<RgbFrame>(source_frame_result), output_frame))
                    return parser_failure();
            }
        }
        if (residual_found || !all_pages_have_complete_text(output_text, expected_page_count))
            return fail(OperationErrorCode::unsupported,
                        "The independent PDF scan found a possible residual or incomplete text surface.");

        auto source_hash = sha256_hex(source_bytes);
        auto output_hash = sha256_hex(output_bytes);
        if (!source_hash || !output_hash || *source_hash != source_facts.source_sha256_hex) return parser_failure();
        TruePdfRedactionVerificationEvidence evidence;
        evidence.verifier_id = "pdfium-qpdf-independent-check-v1";
        evidence.independent_of_writer = true;
        evidence.source_sha256_hex = *source_hash;
        evidence.output_sha256_hex = *output_hash;
        evidence.source_pdf_structurally_valid = source_parsed.inspection.source_facts.structurally_valid;
        evidence.output_pdf_structurally_valid = output_parsed.inspection.source_facts.structurally_valid;
        evidence.source_page_count = source_parsed.pages.size();
        evidence.output_page_count = output_parsed.pages.size();
        evidence.source_encrypted = source_facts.encrypted;
        evidence.source_decryption_authorized = source_facts.decryption_authorized;
        evidence.source_modification_permission_known = source_facts.modification_permission_known;
        evidence.source_modification_allowed = source_facts.modification_allowed;
        evidence.source_digital_signature_count = source_facts.digital_signature_count;
        evidence.output_digital_signature_count = output_parsed.inspection.source_facts.digital_signature_count;
        evidence.output_coverage = {
            coverage(Surface::rendered_page_appearance, output_doc.page_count),
            coverage(Surface::extracted_text, output_doc.page_count),
            coverage(Surface::hidden_text, output_doc.page_count),
            coverage(Surface::annotations, 0U),
            coverage(Surface::metadata, 0U),
            coverage(Surface::embedded_attachments, 0U),
            coverage(Surface::content_streams, output_parsed.inspection.stream_count)};
        evidence.selection_checks.reserve(selections.size());
        for (const auto& selection : selections) {
            const auto index = static_cast<std::size_t>(&selection - selections.data());
            const bool has_page_effect = !verified_plan.pages_by_selection[index].empty() ||
                selection.kind == TruePdfRedactionSelectionKind::metadata_field ||
                selection.kind == TruePdfRedactionSelectionKind::embedded_attachment;
            const bool page_scrubbed = std::all_of(verified_plan.pages_by_selection[index].begin(),
                verified_plan.pages_by_selection[index].end(), [&](std::size_t page) {
                    return verified_plan.full_black_pages.contains(page) || verified_plan.image_masks.contains(page);
                });
            evidence.selection_checks.push_back({selection.id, has_page_effect, !residual_found,
                true, page_scrubbed || selection.kind == TruePdfRedactionSelectionKind::metadata_field ||
                      selection.kind == TruePdfRedactionSelectionKind::embedded_attachment,
                selection.region.has_value(), !selection.region.has_value() ||
                    (verified_plan.full_black_pages.contains(*selection.page_number - 1U) ||
                     verified_plan.image_masks.contains(*selection.page_number - 1U))});
        }
        evidence.residual_findings.clear();
        auto cleanup = workspace.cleanup();
        if (std::holds_alternative<OperationError>(cleanup))
            return fail(OperationErrorCode::io_error, "Private PDF verification data could not be removed.");
        return evidence;
    };

    auto result = redact_pdf_true(request, writer, verifier, redaction_options, cancellation);
    if (auto* report = std::get_if<TruePdfRedactionReport>(&result)) {
        std::ostringstream limitations;
        limitations << "qpdf rebuilt page content and discarded unreferenced source objects; PDFium independently extracted page text and rendered all pages. ";
        for (std::size_t index = 0U; index < writer_plan.limitations.size(); ++index) {
            if (index != 0U) limitations << ' ';
            limitations << writer_plan.limitations[index];
        }
        report->limitations = limitations.str();
    }
    return result;
}

} // namespace nudglet::diagnostics
