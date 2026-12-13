// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/submission_package_validator_qpdf_backend.h"

#include <qpdf/QPDF.hh>
#include <qpdf/QPDFExc.hh>
#include <qpdf/QPDFObjectHandle.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>
#include <qpdf/QPDFPageObjectHelper.hh>
#include <qpdf/Pipeline.hh>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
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
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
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
using ObjectIdentity = std::pair<int, int>;

inline constexpr std::size_t kMaximumInputBytes = 256U << 20U;
inline constexpr std::size_t kMaximumQpdfObjects = 1'000'000U;
inline constexpr std::size_t kMaximumTraversalNodes = 100'000U;
inline constexpr std::size_t kMaximumSignatureCount = kSubmissionValidatorMaximumSignatures;
inline constexpr std::size_t kIoChunkBytes = 64U << 10U;
inline constexpr std::size_t kMaximumNestedPdfDepth = 64U;

[[nodiscard]] OperationError failure(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return failure(OperationErrorCode::cancelled, "Submission PDF inspection was cancelled.");
}

[[nodiscard]] OperationError unsupported(std::string message) {
    return failure(OperationErrorCode::unsupported, std::move(message));
}

[[nodiscard]] ObjectIdentity identity_of(const QpdfObject& object) noexcept;
[[nodiscard]] bool bounded_array_count(const QpdfObject& array, std::size_t maximum, std::size_t& count);

class BoundedAttachmentPipeline final : public Pipeline {
  public:
    BoundedAttachmentPipeline(std::size_t maximum_bytes, std::stop_token cancellation)
        : Pipeline("Nudglet bounded submission attachment", nullptr), maximum_bytes_(maximum_bytes),
          cancellation_(cancellation) {}
    ~BoundedAttachmentPipeline() override {
        volatile std::byte* data = output_.data();
        for (std::size_t index = 0U; index < output_.size(); ++index) data[index] = std::byte{0};
    }

    void write(const unsigned char* data, std::size_t length) override {
        if (length == 0U) return;
        if (cancellation_.stop_requested()) throw std::runtime_error("Submission attachment inspection cancelled.");
        if (length > maximum_bytes_ - std::min(maximum_bytes_, output_.size())) {
            exceeded_ = true;
            throw std::runtime_error("Submission attachment exceeded its decoded byte limit.");
        }
        const auto* begin = reinterpret_cast<const std::byte*>(data);
        output_.insert(output_.end(), begin, begin + static_cast<std::ptrdiff_t>(length));
    }

    void finish() override {}

    [[nodiscard]] bool exceeded() const noexcept { return exceeded_; }
    [[nodiscard]] std::vector<std::byte> take_output() noexcept { return std::move(output_); }

  private:
    std::size_t maximum_bytes_{};
    std::stop_token cancellation_;
    std::vector<std::byte> output_;
    bool exceeded_{};
};

class AttachmentBytesWiper final {
  public:
    explicit AttachmentBytesWiper(std::vector<std::byte>& bytes) noexcept : bytes_(bytes) {}
    ~AttachmentBytesWiper() {
        volatile std::byte* data = bytes_.data();
        for (std::size_t index = 0U; index < bytes_.size(); ++index) data[index] = std::byte{0};
    }
    AttachmentBytesWiper(const AttachmentBytesWiper&) = delete;
    AttachmentBytesWiper& operator=(const AttachmentBytesWiper&) = delete;

  private:
    std::vector<std::byte>& bytes_;
};

class PasswordStringWiper final {
  public:
    explicit PasswordStringWiper(std::string& password) noexcept : password_(password) {}
    ~PasswordStringWiper() {
        volatile char* data = password_.data();
        for (std::size_t index = 0U; index < password_.size(); ++index) data[index] = '\0';
        password_.clear();
    }
    PasswordStringWiper(const PasswordStringWiper&) = delete;
    PasswordStringWiper& operator=(const PasswordStringWiper&) = delete;

  private:
    std::string& password_;
};

enum class NestedPdfResult { valid, invalid, unavailable };

[[nodiscard]] bool has_pdf_header(std::span<const std::byte> bytes) noexcept {
    constexpr std::string_view header = "%PDF-";
    const auto limit = std::min(bytes.size(), std::size_t{1024U});
    if (limit < header.size()) return false;
    for (std::size_t offset = 0U; offset <= limit - header.size(); ++offset) {
        bool matches = true;
        for (std::size_t index = 0U; index < header.size(); ++index) {
            if (bytes[offset + index] != static_cast<std::byte>(header[index])) {
                matches = false;
                break;
            }
        }
        if (matches) return true;
    }
    return false;
}

[[nodiscard]] NestedPdfResult inspect_nested_page_tree(
    const QpdfObject& node, std::size_t depth, std::size_t maximum_pages,
    std::size_t& visited_count, std::size_t& page_count,
    std::set<ObjectIdentity>& visited_nodes, std::stop_token cancellation) {
    if (cancellation.stop_requested() || depth > kMaximumNestedPdfDepth ||
        visited_count >= kMaximumTraversalNodes) {
        return NestedPdfResult::unavailable;
    }
    ++visited_count;
    if (!node.isDictionary()) return NestedPdfResult::invalid;
    const auto identity = identity_of(node);
    if (identity.first > 0 && !visited_nodes.insert(identity).second) return NestedPdfResult::invalid;

    const auto type = node.getKey("/Type");
    if (type.isNameAndEquals("/Page")) {
        if (page_count >= maximum_pages) return NestedPdfResult::unavailable;
        ++page_count;
        return NestedPdfResult::valid;
    }
    if (!type.isNameAndEquals("/Pages")) return NestedPdfResult::invalid;

    const auto declared_count_object = node.getKey("/Count");
    int declared_count = 0;
    if (!declared_count_object.isInteger() || !declared_count_object.getValueAsInt(declared_count) ||
        declared_count < 0) {
        return NestedPdfResult::invalid;
    }
    if (static_cast<std::size_t>(declared_count) > maximum_pages) return NestedPdfResult::unavailable;

    const auto kids = node.getKey("/Kids");
    std::size_t child_count = 0U;
    if (!kids.isArray()) return NestedPdfResult::invalid;
    const int raw_child_count = kids.getArrayNItems();
    if (raw_child_count < 0) return NestedPdfResult::invalid;
    if (static_cast<std::size_t>(raw_child_count) > kMaximumTraversalNodes) return NestedPdfResult::unavailable;
    child_count = static_cast<std::size_t>(raw_child_count);
    const auto page_count_before = page_count;
    for (std::size_t index = 0U; index < child_count; ++index) {
        const auto result = inspect_nested_page_tree(kids.getArrayItem(static_cast<int>(index)), depth + 1U,
                                                      maximum_pages, visited_count, page_count, visited_nodes,
                                                      cancellation);
        if (result != NestedPdfResult::valid) return result;
    }
    return page_count - page_count_before == static_cast<std::size_t>(declared_count)
        ? NestedPdfResult::valid : NestedPdfResult::invalid;
}

[[nodiscard]] NestedPdfResult inspect_embedded_pdf(std::span<const std::byte> bytes,
                                                   std::size_t maximum_pages,
                                                   std::optional<bool>& encrypted,
                                                   std::optional<std::size_t>& page_count,
                                                   std::stop_token cancellation) {
    if (cancellation.stop_requested()) return NestedPdfResult::unavailable;
    if (!has_pdf_header(bytes)) return NestedPdfResult::invalid;
    QPDF nested_pdf;
    nested_pdf.setSuppressWarnings(true);
    nested_pdf.setMaxWarnings(256U);
    nested_pdf.setAttemptRecovery(false);
    try {
        nested_pdf.processMemoryFile("Nudglet embedded submission PDF",
                                     reinterpret_cast<const char*>(bytes.data()), bytes.size(), "");
    } catch (const QPDFExc& error) {
        if (error.getErrorCode() == qpdf_e_password) encrypted = true;
        return NestedPdfResult::invalid;
    } catch (...) {
        return NestedPdfResult::invalid;
    }
    if (cancellation.stop_requested()) return NestedPdfResult::unavailable;
    encrypted = nested_pdf.isEncrypted();
    const int object_count = nested_pdf.getObjectCount();
    if (object_count < 0 || static_cast<std::size_t>(object_count) > kMaximumQpdfObjects) {
        return NestedPdfResult::unavailable;
    }
    if (!nested_pdf.getWarnings().empty()) return NestedPdfResult::invalid;
    const auto root = nested_pdf.getRoot();
    if (!root.isDictionary()) return NestedPdfResult::invalid;
    const auto pages = root.getKey("/Pages");
    std::size_t visited_count = 0U;
    std::size_t count = 0U;
    std::set<ObjectIdentity> visited_nodes;
    const auto result = inspect_nested_page_tree(pages, 0U, maximum_pages,
                                                  visited_count, count, visited_nodes, cancellation);
    if (result == NestedPdfResult::valid) {
        if (count == 0U) return NestedPdfResult::invalid;
        page_count = count;
    }
    return result;
}

[[nodiscard]] bool is_pdf_filename(std::string_view name) noexcept {
    if (name.size() < 4U || name[name.size() - 4U] != '.') return false;
    constexpr std::string_view extension = "pdf";
    for (std::size_t index = 0U; index < extension.size(); ++index) {
        const auto value = static_cast<unsigned char>(name[name.size() - 3U + index]);
        const auto folded = value >= 'A' && value <= 'Z' ? value + ('a' - 'A') : value;
        if (folded != static_cast<unsigned char>(extension[index])) return false;
    }
    return true;
}

[[nodiscard]] bool read_bounded_pdf(const std::filesystem::path& path, std::size_t maximum_bytes,
                                    std::stop_token cancellation, std::vector<std::byte>& bytes) {
    bytes.clear();
    if (path.empty() || maximum_bytes == 0U) return false;
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER size{};
    const bool regular = GetFileType(file) == FILE_TYPE_DISK &&
                         GetFileInformationByHandle(file, &info) != 0 &&
                         (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
                         GetFileSizeEx(file, &size) != 0 && size.QuadPart > 0 &&
                         static_cast<unsigned long long>(size.QuadPart) <= maximum_bytes;
    if (!regular) {
        CloseHandle(file);
        return false;
    }
    bytes.reserve(static_cast<std::size_t>(size.QuadPart));
    std::array<std::byte, kIoChunkBytes> buffer{};
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            bytes.clear();
            return false;
        }
        DWORD read = 0U;
        if (ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr) == 0) {
            CloseHandle(file);
            bytes.clear();
            return false;
        }
        if (read == 0U) break;
        if (read > maximum_bytes - bytes.size()) {
            CloseHandle(file);
            bytes.clear();
            return false;
        }
        bytes.insert(bytes.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(read));
    }
    CloseHandle(file);
    return bytes.size() == static_cast<std::size_t>(size.QuadPart);
#else
    const int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (file < 0) return false;
    struct stat info{};
    if (::fstat(file, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size <= 0 ||
        static_cast<unsigned long long>(info.st_size) > maximum_bytes) {
        ::close(file);
        return false;
    }
    bytes.reserve(static_cast<std::size_t>(info.st_size));
    std::array<std::byte, kIoChunkBytes> buffer{};
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(file);
            bytes.clear();
            return false;
        }
        const auto count = ::read(file, buffer.data(), buffer.size());
        if (count < 0) {
            if (errno == EINTR) continue;
            ::close(file);
            bytes.clear();
            return false;
        }
        if (count == 0) break;
        const auto amount = static_cast<std::size_t>(count);
        if (amount > maximum_bytes - bytes.size()) {
            ::close(file);
            bytes.clear();
            return false;
        }
        bytes.insert(bytes.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(amount));
    }
    ::close(file);
    return bytes.size() == static_cast<std::size_t>(info.st_size);
#endif
}

[[nodiscard]] ObjectIdentity identity_of(const QpdfObject& object) noexcept {
    return {object.getObjectID(), object.getGeneration()};
}

[[nodiscard]] bool bounded_array_count(const QpdfObject& array, std::size_t maximum, std::size_t& count) {
    if (!array.isArray()) return false;
    const int item_count = array.getArrayNItems();
    if (item_count < 0 || static_cast<std::size_t>(item_count) > maximum) return false;
    count = static_cast<std::size_t>(item_count);
    return true;
}

void inspect_attachment_content(const std::string& name, const QpdfObject& file_spec,
                               const SubmissionDocumentInspectionLimits& limits,
                               SubmissionDocumentFacts& facts, std::size_t& total_decoded_bytes,
                               std::stop_token cancellation) {
    if (!is_pdf_filename(name)) return;
    SubmissionDocumentFacts::AttachmentContent content;
    content.name = name;

    const auto embedded_files = file_spec.getKey("/EF");
    QpdfObject embedded_stream;
    if (embedded_files.isDictionary()) {
        embedded_stream = embedded_files.getKey("/UF");
        if (!embedded_stream.isStream()) embedded_stream = embedded_files.getKey("/F");
        if (!embedded_stream.isStream()) embedded_stream = embedded_files.getKey("/DOS");
        if (!embedded_stream.isStream()) embedded_stream = embedded_files.getKey("/Mac");
        if (!embedded_stream.isStream()) embedded_stream = embedded_files.getKey("/Unix");
    }

    const auto remaining_total = limits.maximum_total_attachment_content_bytes -
        std::min(limits.maximum_total_attachment_content_bytes, total_decoded_bytes);
    const auto allowed_bytes = std::min(limits.maximum_attachment_content_bytes, remaining_total);
    if (embedded_stream.isStream() && allowed_bytes != 0U && !cancellation.stop_requested()) {
        BoundedAttachmentPipeline pipeline(allowed_bytes, cancellation);
        bool decoded = false;
        try {
            decoded = embedded_stream.pipeStreamData(&pipeline, nullptr, 0, qpdf_dl_generalized, true, false);
            pipeline.finish();
        } catch (...) {
            decoded = false;
        }
        if (decoded && !pipeline.exceeded() && !cancellation.stop_requested()) {
            auto bytes = pipeline.take_output();
            AttachmentBytesWiper wipe_bytes(bytes);
            content.decoded_size_bytes = bytes.size();
            content.content_available = true;
            total_decoded_bytes += bytes.size();
            std::optional<bool> encrypted;
            std::optional<std::size_t> page_count;
            const auto result = inspect_embedded_pdf(std::span<const std::byte>{bytes},
                                                     limits.maximum_pages, encrypted, page_count, cancellation);
            if (result != NestedPdfResult::unavailable) {
                content.pdf_structure_valid = result == NestedPdfResult::valid;
            }
            content.encrypted = encrypted;
            content.page_count = page_count;
        }
    }
    facts.attachment_content.push_back(std::move(content));
}

[[nodiscard]] bool append_attachment_name(const QpdfObject& file_spec,
                                          const SubmissionDocumentInspectionLimits& limits,
                                          SubmissionDocumentFacts& facts,
                                          std::set<ObjectIdentity>& visited_file_specs,
                                          std::size_t& traversal_nodes,
                                          std::size_t& total_decoded_bytes,
                                          std::stop_token cancellation) {
    if (!file_spec.isDictionary() || !file_spec.getKey("/EF").isDictionary()) return false;
    if (++traversal_nodes > kMaximumTraversalNodes) return false;
    const auto identity = identity_of(file_spec);
    if (identity.first > 0 && !visited_file_specs.insert(identity).second) return true;
    if (facts.attachment_names.size() >= limits.maximum_attachments) return false;

    auto name = file_spec.getKey("/UF");
    if (!name.isString()) name = file_spec.getKey("/F");
    if (!name.isString()) return false;
    std::string utf8_name;
    try {
        utf8_name = name.getUTF8Value();
    } catch (...) {
        return false;
    }
    if (utf8_name.empty() || utf8_name.size() > limits.maximum_attachment_name_bytes ||
        std::any_of(utf8_name.begin(), utf8_name.end(), [](unsigned char byte) {
            return byte == 0U || byte < 0x20U || byte == 0x7fU;
        })) {
        return false;
    }
    const auto embedded_files = file_spec.getKey("/EF");
    const bool has_content_stream = embedded_files.getKey("/UF").isStream() ||
        embedded_files.getKey("/F").isStream() || embedded_files.getKey("/DOS").isStream() ||
        embedded_files.getKey("/Mac").isStream() || embedded_files.getKey("/Unix").isStream();
    if (!has_content_stream) return false;
    facts.attachment_names.push_back(utf8_name);
    inspect_attachment_content(utf8_name, file_spec, limits, facts, total_decoded_bytes, cancellation);
    return true;
}

[[nodiscard]] bool walk_embedded_file_name_tree(const QpdfObject& node, std::size_t depth,
                                                const SubmissionDocumentInspectionLimits& limits,
                                                SubmissionDocumentFacts& facts,
                                                std::set<ObjectIdentity>& visited_nodes,
                                                std::set<ObjectIdentity>& visited_file_specs,
                                                std::size_t& traversal_nodes,
                                                std::size_t& total_decoded_bytes,
                                                std::stop_token cancellation) {
    if (depth > 64U || !node.isDictionary() || ++traversal_nodes > kMaximumTraversalNodes) return false;
    const auto identity = identity_of(node);
    if (identity.first > 0 && !visited_nodes.insert(identity).second) return false;

    const auto names = node.getKey("/Names");
    if (!names.isNull()) {
        std::size_t pair_items = 0U;
        if (!bounded_array_count(names, kMaximumTraversalNodes, pair_items) || pair_items % 2U != 0U) return false;
        for (std::size_t index = 0U; index < pair_items; index += 2U) {
            const auto key = names.getArrayItem(static_cast<int>(index));
            const auto file_spec = names.getArrayItem(static_cast<int>(index + 1U));
            if (!key.isString() ||
                !append_attachment_name(file_spec, limits, facts, visited_file_specs, traversal_nodes,
                                        total_decoded_bytes, cancellation)) return false;
        }
    }

    const auto kids = node.getKey("/Kids");
    if (!kids.isNull()) {
        std::size_t child_count = 0U;
        if (!bounded_array_count(kids, kMaximumTraversalNodes, child_count)) return false;
        for (std::size_t index = 0U; index < child_count; ++index) {
            if (!walk_embedded_file_name_tree(kids.getArrayItem(static_cast<int>(index)), depth + 1U,
                                              limits, facts, visited_nodes, visited_file_specs,
                                              traversal_nodes, total_decoded_bytes, cancellation)) return false;
        }
    }
    return true;
}

[[nodiscard]] bool inspect_attachments(const QpdfObject& catalog,
                                      const SubmissionDocumentInspectionLimits& limits,
                                      SubmissionDocumentFacts& facts,
                                      std::stop_token cancellation) {
    std::set<ObjectIdentity> visited_nodes;
    std::set<ObjectIdentity> visited_file_specs;
    std::size_t traversal_nodes = 0U;
    std::size_t total_decoded_bytes = 0U;
    const auto names = catalog.getKey("/Names");
    if (!names.isNull() && !names.isDictionary()) return false;
    const auto embedded_files = names.isDictionary() ? names.getKey("/EmbeddedFiles") : QpdfObject::newNull();
    if (!embedded_files.isNull() &&
        !walk_embedded_file_name_tree(embedded_files, 0U, limits, facts,
                                      visited_nodes, visited_file_specs, traversal_nodes,
                                      total_decoded_bytes, cancellation)) return false;

    const auto associated_files = catalog.getKey("/AF");
    if (!associated_files.isNull()) {
        std::size_t count = 0U;
        if (!bounded_array_count(associated_files, limits.maximum_attachments, count)) return false;
        for (std::size_t index = 0U; index < count; ++index) {
            const auto file_spec = associated_files.getArrayItem(static_cast<int>(index));
            if (!append_attachment_name(file_spec, limits, facts, visited_file_specs, traversal_nodes,
                                        total_decoded_bytes, cancellation)) return false;
        }
    }
    return true;
}

[[nodiscard]] bool page_sizes(const std::vector<QPDFPageObjectHelper>& pages,
                              const SubmissionDocumentInspectionLimits& limits,
                              SubmissionDocumentFacts& facts) {
    if (pages.empty() || pages.size() > limits.maximum_pages) return false;
    std::vector<SubmissionPageSize> sizes;
    sizes.reserve(pages.size());
    for (const auto& page : pages) {
        auto page_helper = page;
        const auto media_box = page_helper.getMediaBox();
        if (!media_box.isArray() || media_box.getArrayNItems() != 4) return false;
        std::array<double, 4U> coordinates{};
        for (int index = 0; index < 4; ++index) {
            const auto coordinate = media_box.getArrayItem(index);
            if (!coordinate.isNumber() || !coordinate.getValueAsNumber(coordinates[static_cast<std::size_t>(index)]) ||
                !std::isfinite(coordinates[static_cast<std::size_t>(index)])) return false;
        }
        double user_unit = 1.0;
        const auto user_unit_object = page.getObjectHandle().getKey("/UserUnit");
        if (!user_unit_object.isNull() &&
            (!user_unit_object.isNumber() || !user_unit_object.getValueAsNumber(user_unit) ||
             !std::isfinite(user_unit) || user_unit <= 0.0 || user_unit > 75'000.0)) return false;
        const double width = std::abs(coordinates[2U] - coordinates[0U]) * user_unit;
        const double height = std::abs(coordinates[3U] - coordinates[1U]) * user_unit;
        if (!std::isfinite(width) || !std::isfinite(height) || width <= 0.0 || height <= 0.0 ||
            width > 100'000'000.0 || height > 100'000'000.0) return false;
        sizes.push_back({width, height});
    }
    facts.page_sizes = std::move(sizes);
    return true;
}

[[nodiscard]] bool add_signature_dictionary(const QpdfObject& signature,
                                            SubmissionDocumentFacts& facts,
                                            std::set<ObjectIdentity>& visited_signatures) {
    if (!signature.isDictionary()) return false;
    const auto identity = identity_of(signature);
    if (identity.first > 0 && !visited_signatures.insert(identity).second) return true;
    if (facts.signature_count.value_or(0U) >= kMaximumSignatureCount) return false;
    facts.signature_count = facts.signature_count.value_or(0U) + 1U;
    return true;
}

[[nodiscard]] bool walk_signature_fields(const QpdfObject& fields, bool inherited_signature,
                                         std::size_t depth, std::size_t& nodes,
                                         SubmissionDocumentFacts& facts,
                                         std::set<ObjectIdentity>& visited_fields,
                                         std::set<ObjectIdentity>& visited_signatures) {
    if (depth > 64U || !fields.isDictionary() || ++nodes > kMaximumTraversalNodes) return false;
    const auto identity = identity_of(fields);
    if (identity.first > 0 && !visited_fields.insert(identity).second) return false;
    const auto field_type = fields.getKey("/FT");
    const bool signature_field = inherited_signature || field_type.isNameAndEquals("/Sig");
    const auto value = fields.getKey("/V");
    if (signature_field && !value.isNull() && !add_signature_dictionary(value, facts, visited_signatures)) return false;

    const auto kids = fields.getKey("/Kids");
    if (kids.isNull()) return true;
    std::size_t count = 0U;
    if (!bounded_array_count(kids, kMaximumTraversalNodes, count)) return false;
    for (std::size_t index = 0U; index < count; ++index) {
        if (!walk_signature_fields(kids.getArrayItem(static_cast<int>(index)), signature_field,
                                   depth + 1U, nodes, facts, visited_fields,
                                   visited_signatures)) return false;
    }
    return true;
}

[[nodiscard]] bool inspect_signatures(const QpdfObject& catalog, SubmissionDocumentFacts& facts) {
    facts.signature_count = 0U;
    std::set<ObjectIdentity> visited_fields;
    std::set<ObjectIdentity> visited_signatures;
    std::size_t nodes = 0U;
    const auto acro_form = catalog.getKey("/AcroForm");
    if (!acro_form.isNull() && !acro_form.isDictionary()) return false;
    if (acro_form.isDictionary()) {
        const auto fields = acro_form.getKey("/Fields");
        std::size_t count = 0U;
        if (!bounded_array_count(fields, kMaximumTraversalNodes, count)) return false;
        for (std::size_t index = 0U; index < count; ++index) {
            if (!walk_signature_fields(fields.getArrayItem(static_cast<int>(index)), false, 0U,
                                       nodes, facts, visited_fields, visited_signatures)) return false;
        }
    }
    const auto permissions = catalog.getKey("/Perms");
    if (!permissions.isNull() && !permissions.isDictionary()) return false;
    if (permissions.isDictionary()) {
        const auto doc_mdp = permissions.getKey("/DocMDP");
        if (!doc_mdp.isNull() && !add_signature_dictionary(doc_mdp, facts, visited_signatures)) return false;
    }
    return true;
}

[[nodiscard]] bool valid_limits(const SubmissionDocumentInspectionLimits& limits) noexcept {
    return limits.maximum_file_bytes > 0U && limits.maximum_pages > 0U &&
           limits.maximum_pages <= kSubmissionValidatorMaximumDocumentPages &&
           limits.maximum_attachments > 0U &&
           limits.maximum_attachments <= kSubmissionValidatorMaximumAttachments &&
           limits.maximum_attachment_name_bytes > 0U &&
           limits.maximum_attachment_name_bytes <= kSubmissionValidatorMaximumPathBytes &&
           limits.maximum_attachment_content_bytes > 0U &&
           limits.maximum_attachment_content_bytes <= kSubmissionValidatorMaximumAttachmentContentBytes &&
           limits.maximum_total_attachment_content_bytes > 0U &&
           limits.maximum_total_attachment_content_bytes <= kSubmissionValidatorMaximumTotalAttachmentContentBytes;
}

} // namespace

OperationResult<SubmissionDocumentFacts>
inspect_submission_pdf_with_qpdf(const std::filesystem::path& file,
                                const SubmissionDocumentInspectionLimits& limits,
                                std::stop_token cancellation,
                                std::string_view user_password) {
    if (!valid_limits(limits)) {
        return failure(OperationErrorCode::invalid_input,
                       "Submission PDF inspection limits are outside the supported bounds.");
    }
    if (user_password.size() > kSubmissionValidatorMaximumPasswordBytes ||
        user_password.find('\0') != std::string_view::npos) {
        return failure(OperationErrorCode::invalid_input,
                       "The supplied PDF password exceeds the supported bounds or contains unsupported input.");
    }
    if (cancellation.stop_requested()) return cancelled();

    const auto maximum_bytes = std::min(limits.maximum_file_bytes, kMaximumInputBytes);
    std::vector<std::byte> bytes;
    if (!read_bounded_pdf(file, maximum_bytes, cancellation, bytes)) {
        if (cancellation.stop_requested()) return cancelled();
        return unsupported("The selected PDF could not be read as a regular, bounded, non-symbolic-link file.");
    }
    if (bytes.size() > maximum_bytes) {
        return unsupported("The selected PDF exceeds the local qpdf inspection byte limit.");
    }
    if (cancellation.stop_requested()) return cancelled();

    QPDF pdf;
    pdf.setSuppressWarnings(true);
    pdf.setMaxWarnings(256U);
    pdf.setAttemptRecovery(false);
    std::string password_copy{user_password};
    PasswordStringWiper wipe_password{password_copy};
    try {
        const auto* data = reinterpret_cast<const char*>(bytes.data());
        // The first inspection pass uses an empty password; a later pass may use the caller-supplied value.
        pdf.processMemoryFile("Nudglet Submission Package Validator", data, bytes.size(), password_copy.c_str());
    } catch (const QPDFExc& error) {
        if (error.getErrorCode() == qpdf_e_password) {
            SubmissionDocumentFacts facts;
            facts.encrypted = true;
            facts.password_required = true;
            return facts;
        }
        return unsupported("qpdf could not inspect the selected PDF without recovery.");
    } catch (...) {
        return unsupported("qpdf could not inspect the selected PDF without recovery.");
    }
    if (cancellation.stop_requested()) return cancelled();

    SubmissionDocumentFacts facts;
    facts.encrypted = pdf.isEncrypted();
    facts.password_required = false;
    const int object_count = pdf.getObjectCount();
    if (object_count < 0 || static_cast<std::size_t>(object_count) > kMaximumQpdfObjects) return facts;
    if (!pdf.getWarnings().empty()) return facts;

    std::vector<QPDFPageObjectHelper> pages;
    try {
        pages = QPDFPageDocumentHelper::get(pdf).getAllPages();
    } catch (...) {
        return facts;
    }
    if (cancellation.stop_requested()) return cancelled();
    facts.page_sizes_available = page_sizes(pages, limits, facts);
    if (!facts.page_sizes_available) facts.page_sizes.clear();

    const auto catalog = pdf.getRoot();
    if (catalog.isDictionary()) {
        try {
            facts.attachment_names_available = inspect_attachments(catalog, limits, facts, cancellation);
        } catch (...) {
            facts.attachment_names_available = false;
        }
        if (!facts.attachment_names_available) {
            facts.attachment_names.clear();
            facts.attachment_content.clear();
        }
        const bool signatures_complete = inspect_signatures(catalog, facts);
        if (!signatures_complete) facts.signature_count.reset();
    }
    if (cancellation.stop_requested()) return cancelled();
    return facts;
}

} // namespace nudglet::diagnostics
