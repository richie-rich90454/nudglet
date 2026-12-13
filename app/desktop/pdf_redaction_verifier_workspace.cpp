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

#include "pdf_redaction_verifier_workspace.h"

#include "nudglet/diagnostics/pdf_redaction_pdf_backend.h"
#include "nudglet/platform/process.h"
#include "nudglet/platform/user_directories.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Scroll.H>
#include <FL/Fl_Secret_Input.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

namespace nudglet::desktop {
namespace {

namespace pdf = nudglet::diagnostics;
using json = nlohmann::json;

constexpr double kPollSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumTessdataPathBytes = 16U << 10U;
constexpr std::size_t kMaximumLanguageListBytes = 4U << 10U;
constexpr std::size_t kMaximumReportBytes = 8U << 20U;
constexpr std::size_t kWriteChunkBytes = 64U << 10U;

#if defined(_WIN32)
using ExportDescriptor = HANDLE;
#else
using ExportDescriptor = int;
#endif

enum class Action { choose_pdf, choose_tessdata, analyze, cancel, export_report };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<pdf::PdfRedactionPdfBackendReport> report;
    std::string status;
    std::vector<std::string> ocr_language_ids;
};

struct SensitiveTargetWiper {
    std::vector<pdf::PdfRedactionTarget>& targets;
    ~SensitiveTargetWiper() {
        for (auto& target : targets) {
            volatile char* bytes = target.value.data();
            for (std::size_t index = 0U; index < target.value.size(); ++index) bytes[index] = '\0';
            target.value.clear();
        }
    }
};

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

[[nodiscard]] std::optional<std::filesystem::path> resolve_sibling_worker(std::string_view filename) {
    const auto application = nudglet::platform::current_executable_path();
    const auto* executable = std::get_if<std::filesystem::path>(&application);
    if (executable == nullptr || executable->empty() || !executable->is_absolute()) return std::nullopt;
    const auto worker = executable->parent_path() / path_from_utf8(filename);
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(worker, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(status) ||
        !std::filesystem::is_regular_file(status)) return std::nullopt;
    const auto normalized = worker.lexically_normal();
    if (normalized != worker || !normalized.is_absolute()) return std::nullopt;
    return normalized;
}

[[nodiscard]] std::string safe_display(std::string_view value, std::size_t maximum = 420U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 13U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string output;
    output.reserve(std::min(value.size(), maximum));
    for (std::size_t offset = 0U; offset < value.size() && output.size() < maximum;) {
        bool replaced = false;
        for (const auto& [sequence, escaped] : hidden) {
            if (sequence.size() <= value.size() - offset &&
                value.substr(offset, sequence.size()) == sequence) {
                if (escaped.size() <= maximum - output.size()) output.append(escaped);
                offset += sequence.size();
                replaced = true;
                break;
            }
        }
        if (replaced) continue;
        const auto byte = static_cast<unsigned char>(value[offset]);
        if (byte < 0x20U || byte == 0x7FU) {
            if (maximum - output.size() < 4U) break;
            output.append("\\x");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0FU]);
            ++offset;
            continue;
        }
        output.push_back(value[offset++]);
    }
    if (output.size() == maximum && value.size() > output.size() && maximum >= 3U) {
        output.resize(maximum - 3U);
        output.append("...");
    }
    return output;
}

[[nodiscard]] std::string_view trim(std::string_view text) noexcept {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' ||
                             text.front() == '\r' || text.front() == '\n'))
        text.remove_prefix(1U);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' ||
                             text.back() == '\r' || text.back() == '\n'))
        text.remove_suffix(1U);
    return text;
}

[[nodiscard]] bool valid_target_id(std::string_view id) noexcept {
    if (id.empty() || id.size() > 80U) return false;
    return std::all_of(id.begin(), id.end(), [](char character) {
        const auto byte = static_cast<unsigned char>(character);
        return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
               (byte >= '0' && byte <= '9') || byte == '_' || byte == '-' || byte == '.';
    });
}

[[nodiscard]] bool is_windows_remote_or_unclassified(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    if (root.empty()) return true;
    const UINT drive = GetDriveTypeW(root.c_str());
    return drive != DRIVE_FIXED && drive != DRIVE_REMOVABLE &&
           drive != DRIVE_CDROM && drive != DRIVE_RAMDISK;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] bool selected_pdf_is_bounded_local_file(const std::filesystem::path& path,
                                                       std::string& error) {
    if (path.empty() || path.filename().empty() ||
        path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
        error = "The selected path is empty or exceeds the local path limit.";
        return false;
    }
    if (is_windows_remote_or_unclassified(path)) {
        error = "Network and unclassified drive locations are not accepted. Select a local PDF.";
        return false;
    }
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(status) ||
        !std::filesystem::is_regular_file(status)) {
        error = "Select an ordinary local PDF file. Symbolic links and special files are not followed.";
        return false;
    }
    const auto size = std::filesystem::file_size(path, filesystem_error);
    if (filesystem_error || size == 0U || size > nudglet::workers::kPdfiumWorkerMaximumInputBytes) {
        error = "The selected PDF must be non-empty and within PDFium's bounded input limit.";
        return false;
    }
    return true;
}

[[nodiscard]] std::vector<std::string> parse_languages(std::string_view text, std::string& error) {
    std::vector<std::string> languages;
    if (text.size() > kMaximumLanguageListBytes) {
        error = "The OCR language list exceeds its size limit.";
        return languages;
    }
    while (!text.empty()) {
        const auto comma = text.find(',');
        const auto item = trim(text.substr(0U, comma));
        if (item.empty()) {
            error = "Enter one or more explicit OCR language IDs, separated by commas.";
            return {};
        }
        if (item.size() > nudglet::workers::kTesseractOcrWorkerMaximumLanguageBytes ||
            !std::all_of(item.begin(), item.end(), [](char character) {
                const auto byte = static_cast<unsigned char>(character);
                return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') ||
                       (byte >= '0' && byte <= '9') || byte == '_' || byte == '-';
            })) {
            error = "OCR language IDs may contain only letters, digits, underscore, and hyphen.";
            return {};
        }
        std::string language(item);
        if (std::find(languages.begin(), languages.end(), language) != languages.end()) {
            error = "OCR language IDs must be unique.";
            return {};
        }
        languages.push_back(std::move(language));
        if (comma == std::string_view::npos) break;
        text.remove_prefix(comma + 1U);
    }
    if (languages.empty() || languages.size() > nudglet::workers::kTesseractOcrWorkerMaximumLanguages) {
        error = "Choose between one and the supported maximum number of OCR languages.";
        return {};
    }
    return languages;
}

[[nodiscard]] std::string status_text(pdf::PdfRedactionVerificationStatus status) {
    switch (status) {
    case pdf::PdfRedactionVerificationStatus::sensitive_content_found:
        return "MATCHES FOUND — review the PDF; sensitive content may remain.";
    case pdf::PdfRedactionVerificationStatus::incomplete_evidence:
        return "INCOMPLETE — evidence gaps prevent a conclusive no-match result.";
    case pdf::PdfRedactionVerificationStatus::no_match_in_declared_complete_evidence:
        return "NO MATCH IN DECLARED COMPLETE EVIDENCE — this does not prove redaction.";
    }
    return "INCOMPLETE — result status was not recognized.";
}

[[nodiscard]] std::string_view gap_reason_text(pdf::PdfRedactionCoverageGapReason reason) noexcept {
    switch (reason) {
    case pdf::PdfRedactionCoverageGapReason::coverage_not_reported: return "not reported";
    case pdf::PdfRedactionCoverageGapReason::coverage_not_complete: return "provider marked incomplete";
    case pdf::PdfRedactionCoverageGapReason::examined_unit_count_mismatch: return "expected/examined units differ";
    case pdf::PdfRedactionCoverageGapReason::page_coverage_mismatch: return "page coverage mismatch";
    case pdf::PdfRedactionCoverageGapReason::opaque_evidence_present: return "opaque evidence is unsearchable";
    case pdf::PdfRedactionCoverageGapReason::attachment_payload_not_scanned:
        return "attachment payload contents were not scanned";
    case pdf::PdfRedactionCoverageGapReason::attachment_inventory_incomplete:
        return "attachment inventory is incomplete or malformed";
    }
    return "unknown gap";
}

[[nodiscard]] std::string_view attachment_scan_state_text(pdf::PdfAttachmentScanState state) noexcept {
    switch (state) {
    case pdf::PdfAttachmentScanState::not_reported: return "not reported";
    case pdf::PdfAttachmentScanState::complete: return "complete descriptors";
    case pdf::PdfAttachmentScanState::partial: return "partial descriptors";
    }
    return "unknown";
}

[[nodiscard]] std::string_view attachment_source_text(
    pdf::PdfEmbeddedAttachmentSource source) noexcept {
    switch (source) {
    case pdf::PdfEmbeddedAttachmentSource::name_tree: return "name_tree";
    case pdf::PdfEmbeddedAttachmentSource::file_attachment_annotation:
        return "file_attachment_annotation";
    }
    return "unknown";
}

[[nodiscard]] std::string_view coverage_state_text(pdf::PdfCoverageState state) noexcept {
    switch (state) {
    case pdf::PdfCoverageState::complete: return "complete";
    case pdf::PdfCoverageState::partial: return "partial";
    case pdf::PdfCoverageState::unsupported: return "unsupported";
    case pdf::PdfCoverageState::failed: return "failed";
    }
    return "unknown";
}

[[nodiscard]] json report_json(const pdf::PdfRedactionPdfBackendReport& report,
                               const std::vector<std::string>& ocr_languages) {
    const auto& verification = report.verification;
    json result;
    result["schema"] = "nudglet.redaction-verifier-report.v1";
    result["claim"] = status_text(verification.status);
    result["warning"] =
        "This evidence review cannot prove that redaction succeeded or that all sensitive content was removed.";
    result["scope_notice"] = verification.scope_notice;
    result["document_id"] = verification.document_id;
    result["source_bytes"] = report.source_bytes;
    result["page_count"] = report.page_count;
    result["page_count_cross_checked"] = report.page_count_cross_checked;
    result["input_size_cross_checked"] = report.input_size_cross_checked;
    result["rendered_page_ocr_requested"] = !ocr_languages.empty();
    result["rendered_page_ocr_languages"] = ocr_languages;
    result["coverage_complete"] = verification.coverage_complete;
    result["evidence_record_count"] = verification.evidence_record_count;
    result["searchable_record_count"] = verification.searchable_record_count;
    result["evidence_bytes"] = verification.evidence_bytes;
    result["matched_target_record_pairs"] = verification.matched_target_record_pairs;
    result["total_occurrences"] = verification.total_occurrences;
    result["findings_truncated"] = verification.findings_truncated;
    result["findings"] = json::array();
    for (const auto& finding : verification.findings) {
        result["findings"].push_back({
            {"target_id", finding.target_id},
            {"surface", std::string(pdf::to_string(finding.surface))},
            {"page_number", finding.page_number ? json(*finding.page_number) : json(nullptr)},
            {"occurrences", finding.occurrence_count},
        });
    }
    result["coverage_gaps"] = json::array();
    for (const auto& gap : verification.coverage_gaps) {
        result["coverage_gaps"].push_back({
            {"surface", std::string(pdf::to_string(gap.surface))},
            {"reason", std::string(gap_reason_text(gap.reason))},
            {"reported_state", std::string(coverage_state_text(gap.reported_state))},
            {"expected_units", gap.expected_units},
            {"examined_units", gap.examined_units},
        });
    }
    const auto& attachments = verification.attachments;
    result["embedded_attachments"] = {
        {"scan_state", std::string(attachment_scan_state_text(attachments.scan_state))},
        {"attachment_count", attachments.attachment_count},
        {"entry_count", attachments.entry_count},
        {"name_matched_pairs", attachments.name_matched_pairs},
        {"name_match_occurrences", attachments.name_match_occurrences},
        {"entries_truncated", attachments.entries_truncated},
        {"duplicate_name_keys", attachments.duplicate_name_keys},
        {"name_tree_depth_exceeded", attachments.name_tree_depth_exceeded},
        {"malformed_tree", attachments.malformed_tree},
        {"malformed_entries", attachments.malformed_entries},
        {"payload_contents_scanned", false},
        {"entries", json::array()},
    };
    for (const auto& entry : attachments.entries) {
        result["embedded_attachments"]["entries"].push_back({
            {"source", std::string(attachment_source_text(entry.source))},
            {"declared_size", entry.declared_size ? json(*entry.declared_size) : json(nullptr)},
            {"stream_payload_present", entry.stream_payload_present},
            {"filter_names", entry.filter_names},
            {"matched_target_ids", entry.matched_target_ids},
            {"malformed", entry.malformed},
            {"filter_names_truncated", entry.filter_names_truncated},
            {"name_over_limit", entry.name_over_limit},
        });
    }
    result["attachment_names_included"] = false;
    result["attachment_payload_contents_included"] = false;
    result["limitations"] = report.limitations;
    result["sensitive_target_values_included"] = false;
    result["source_path_included"] = false;
    return result;
}

[[nodiscard]] bool write_all(ExportDescriptor descriptor, std::string_view bytes,
                             std::stop_token cancellation, std::string& error) {
#if defined(_WIN32)
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            error = "Report export was canceled while writing; the incomplete output is removed.";
            return false;
        }
        const DWORD count = static_cast<DWORD>(std::min(kWriteChunkBytes, bytes.size() - offset));
        DWORD written{};
        if (!WriteFile(descriptor, bytes.data() + offset, count,
                       &written, nullptr) || written == 0U) {
            error = "The report could not be written completely.";
            return false;
        }
        offset += written;
    }
#else
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            error = "Report export was canceled while writing; the incomplete output is removed.";
            return false;
        }
        const auto amount = std::min(kWriteChunkBytes, bytes.size() - offset);
        const auto written = ::write(descriptor, bytes.data() + offset, amount);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            error = "The report could not be written completely.";
            return false;
        }
        offset += static_cast<std::size_t>(written);
    }
#endif
    return true;
}

[[nodiscard]] bool read_back_and_compare(ExportDescriptor descriptor, std::string_view expected,
                                         std::stop_token cancellation, std::string& error) {
#if defined(_WIN32)
    LARGE_INTEGER beginning{};
    if (!SetFilePointerEx(descriptor, beginning, nullptr, FILE_BEGIN)) {
        error = "The report could not be rewound for saved-byte verification.";
        return false;
    }
#else
    if (::lseek(descriptor, 0, SEEK_SET) < 0) {
        error = "The report could not be rewound for saved-byte verification.";
        return false;
    }
#endif
    std::array<char, kWriteChunkBytes> buffer{};
    std::size_t offset = 0U;
    while (offset < expected.size()) {
        if (cancellation.stop_requested()) {
            error = "Report export was canceled during saved-byte verification; the output is removed.";
            return false;
        }
        const auto wanted = std::min(buffer.size(), expected.size() - offset);
#if defined(_WIN32)
        DWORD received{};
        if (!ReadFile(descriptor, buffer.data(),
                      static_cast<DWORD>(wanted), &received, nullptr) || received == 0U) {
            error = "The saved report could not be read back completely.";
            return false;
        }
        const auto count = static_cast<std::size_t>(received);
#else
        const auto received = ::read(descriptor, buffer.data(), wanted);
        if (received < 0 && errno == EINTR) continue;
        if (received <= 0) {
            error = "The saved report could not be read back completely.";
            return false;
        }
        const auto count = static_cast<std::size_t>(received);
#endif
        if (count > expected.size() - offset ||
            !std::equal(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(count),
                        expected.begin() + static_cast<std::ptrdiff_t>(offset))) {
            error = "The saved report differs from the exact report bytes prepared for export.";
            return false;
        }
        offset += count;
    }
#if defined(_WIN32)
    char extra{};
    DWORD extra_count{};
    if (!ReadFile(descriptor, &extra, 1U, &extra_count, nullptr) || extra_count != 0U) {
        error = "The saved report contains an unexpected byte after the verified report.";
        return false;
    }
#else
    char extra{};
    const auto extra_count = ::read(descriptor, &extra, 1U);
    if (extra_count != 0) {
        error = "The saved report contains an unexpected byte after the verified report.";
        return false;
    }
#endif
    return true;
}

[[nodiscard]] bool export_no_overwrite_and_verify(const std::filesystem::path& path,
                                                  std::string_view bytes,
                                                  std::stop_token cancellation,
                                                  std::string& error) {
    if (path.empty() || path.filename().empty() ||
        path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes ||
        !path.is_absolute() || bytes.empty() || bytes.size() > kMaximumReportBytes) {
        error = "The report path or serialized report exceeds supported export limits.";
        return false;
    }
#if defined(_WIN32)
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0U, nullptr,
                                CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        error = GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS
            ? "The chosen report path already exists. Choose a new path; existing files are never replaced."
            : "The report could not be created at the chosen path.";
        return false;
    }
    bool success = write_all(handle, bytes, cancellation, error) && FlushFileBuffers(handle) != FALSE &&
                   read_back_and_compare(handle, bytes, cancellation, error);
    if (!success && error.empty()) error = "The report could not be durably saved and verified.";
    if (!success) {
        FILE_DISPOSITION_INFO disposition{};
        disposition.DeleteFile = TRUE;
        SetFileInformationByHandle(handle, FileDispositionInfo, &disposition, sizeof(disposition));
    }
    CloseHandle(handle);
    return success;
#else
    const int descriptor = ::open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (descriptor < 0) {
        error = errno == EEXIST
            ? "The chosen report path already exists. Choose a new path; existing files are never replaced."
            : "The report could not be created at the chosen path.";
        return false;
    }
    struct stat created{};
    const bool identity_available = ::fstat(descriptor, &created) == 0 && S_ISREG(created.st_mode) &&
                                   created.st_nlink == 1 && (created.st_mode & 0777) == 0600;
    bool success = identity_available && write_all(descriptor, bytes, cancellation, error);
    if (!success && error.empty()) error = "The report file did not retain a private regular-file identity.";
    if (success && ::fsync(descriptor) != 0) {
        error = "The report could not be durably saved.";
        success = false;
    }
    if (success) success = read_back_and_compare(descriptor, bytes, cancellation, error);
    struct stat after_read{};
    if (success && (::fstat(descriptor, &after_read) != 0 || after_read.st_size < 0 ||
                    static_cast<std::uint64_t>(after_read.st_size) != bytes.size() ||
                    after_read.st_dev != created.st_dev || after_read.st_ino != created.st_ino)) {
        error = "The saved report's file identity or exact byte count changed during verification.";
        success = false;
    }
    ::close(descriptor);
    if (!success && identity_available) {
        struct stat current{};
        if (::lstat(path.c_str(), &current) == 0 && S_ISREG(current.st_mode) &&
            current.st_dev == created.st_dev && current.st_ino == created.st_ino)
            (void)::unlink(path.c_str());
    }
    return success;
#endif
}

[[nodiscard]] std::vector<pdf::PdfRedactionTarget> collect_targets(
    const std::vector<Fl_Input*>& ids, const std::vector<Fl_Secret_Input*>& values,
    const std::vector<Fl_Choice*>& modes, std::string& error) {
    std::vector<pdf::PdfRedactionTarget> targets;
    for (std::size_t index = 0U; index < ids.size(); ++index) {
        const std::string_view identifier(ids[index]->value() == nullptr ? "" : ids[index]->value());
        const std::string_view literal(values[index]->value() == nullptr ? "" : values[index]->value());
        if (trim(identifier).empty() && literal.empty()) continue;
        if (!valid_target_id(trim(identifier)) || literal.empty()) {
            error = "Each used target row needs a unique safe ID and a non-empty sensitive literal.";
            return {};
        }
        pdf::PdfSensitiveMatchMode mode{};
        switch (modes[index]->value()) {
        case 0: mode = pdf::PdfSensitiveMatchMode::exact_bytes; break;
        case 1: mode = pdf::PdfSensitiveMatchMode::ascii_case_insensitive; break;
        case 2: mode = pdf::PdfSensitiveMatchMode::ascii_case_and_whitespace_insensitive; break;
        default:
            error = "Select a supported matching mode for every used target.";
            return {};
        }
        targets.push_back({std::string(trim(identifier)), std::string(literal), mode});
        if (targets.size() > pdf::kPdfRedactionVerifierMaximumTargets) {
            error = "The target count exceeds the verifier's fixed maximum.";
            return {};
        }
    }
    if (targets.empty()) {
        error = "Enter at least one sensitive literal in the masked target fields.";
        return {};
    }
    for (std::size_t index = 0U; index < targets.size(); ++index) {
        if (std::any_of(targets.begin(), targets.begin() + static_cast<std::ptrdiff_t>(index),
                        [&](const auto& previous) { return previous.id == targets[index].id; })) {
            error = "Target IDs must be unique.";
            return {};
        }
    }
    return targets;
}

} // namespace

class PdfRedactionVerifierWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        for (auto* context : contexts_) delete context;
        if (page_ != nullptr && parent_ != nullptr) {
            parent_->remove(page_);
            delete page_;
        }
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->perform(context->action);
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        std::optional<Completion> completed;
        {
            std::lock_guard lock(self->mutex_);
            if (self->completion_) {
                completed = std::move(self->completion_);
                self->completion_.reset();
            }
        }
        if (completed) {
            if (self->worker_.joinable()) self->worker_.join();
            self->busy_ = false;
            self->set_controls(true);
            self->set_status(completed->status);
            if (completed->report) {
                self->report_ = std::move(*completed->report);
                self->ocr_language_ids_ = std::move(completed->ocr_language_ids);
                self->refresh_report();
                self->workspace_tabs_->value(self->report_tab_);
            } else {
                self->report_.reset();
                self->ocr_language_ids_.clear();
                self->clear_report(completed->status);
            }
        }
        if (self->busy_) Fl::repeat_timeout(kPollSeconds, poll_callback, self);
    }

private:
    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 14;
        const int full = std::max(180, width - 28);

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Redaction Verifier");
        page_->begin();
        auto* title = new Fl_Box(left, y + 8, full, 28, "Redaction Verifier");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(16);
        auto* warning = new Fl_Box(left, y + 36, full, 40,
            "This tool searches selected local PDF evidence for your target literals. A match check cannot prove that redaction succeeded or all copies were removed.");
        warning->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        warning->labelsize(12);

        choose_pdf_ = add_button(left, y + 80, 162, "Choose local PDF…", Action::choose_pdf, false);
        selected_label_ = new Fl_Box(left + 172, y + 80, std::max(90, full - 172), 28,
                                     "No PDF selected; paths are hidden");
        selected_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        analyze_ = add_button(left, y + 112, 174, "Inspect evidence", Action::analyze, true);
        cancel_ = add_button(left + 184, y + 112, 82, "Cancel", Action::cancel, false);
        cancel_->deactivate();
        status_ = new Fl_Box(left + 278, y + 110, std::max(100, full - 278), 34,
                             "Choose a PDF and enter targets.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        workspace_tabs_ = new Fl_Tabs(left, y + 151, full, std::max(160, height - 163));
        workspace_tabs_->begin();
        targets_tab_ = new Fl_Group(left, y + 174, full, std::max(130, height - 186), "Targets & OCR");
        targets_tab_->begin();
        build_target_controls(left, y + 174, full, height - 186);
        targets_tab_->end();
        report_tab_ = new Fl_Group(left, y + 174, full, std::max(130, height - 186), "Evidence Report");
        report_tab_->begin();
        build_report_controls(left, y + 174, full, height - 186);
        report_tab_->end();
        workspace_tabs_->end();
        page_->end();
        parent_->end();
        set_controls(true);
        clear_report("No local PDF has been analyzed.");
        workspace_tabs_->value(targets_tab_);
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary) {
        auto* button = new Fl_Button(x, y, width, 30, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        auto* context = new ActionContext{this, action};
        contexts_.push_back(context);
        button->callback(action_callback, context);
        return button;
    }

    void build_target_controls(int x, int y, int width, int height) {
        auto* help = new Fl_Box(x + 10, y + 4, std::max(120, width - 20), 42,
            "Enter up to 32 literals. Target fields are masked and target values are never shown in findings or exported reports. Blank rows are ignored.");
        help->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        help->labelsize(11);

        ocr_enabled_ = new Fl_Check_Button(x + 12, y + 50, std::max(220, width - 24), 26,
            "Also OCR rendered pages (explicit local Tesseract setup required)");
        tessdata_path_ = new Fl_Input(x + 12, y + 86, std::max(140, width - 188), 40,
                                      "Local tessdata directory");
        tessdata_path_->align(FL_ALIGN_TOP_LEFT);
        tessdata_path_->maximum_size(static_cast<int>(kMaximumTessdataPathBytes));
        choose_tessdata_ = add_button(x + width - 164, y + 88, 152, "Choose tessdata…",
                                      Action::choose_tessdata, false);
        languages_ = new Fl_Input(x + 12, y + 132, std::max(150, width - 24), 40,
                                  "Explicit installed OCR language IDs (comma-separated; no language is inferred)");
        languages_->align(FL_ALIGN_TOP_LEFT);
        languages_->maximum_size(static_cast<int>(kMaximumLanguageListBytes));

        targets_scroll_ = new Fl_Scroll(x + 8, y + 180, std::max(130, width - 16),
                                        std::max(110, height - 188));
        targets_scroll_->begin();
        const int id_width = std::max(105, std::min(170, width / 5));
        const int mode_width = std::max(205, std::min(270, width / 3));
        const int value_width = std::max(120, width - id_width - mode_width - 64);
        for (std::size_t index = 0U; index < pdf::kPdfRedactionVerifierMaximumTargets; ++index) {
            const int row_y = y + 188 + static_cast<int>(index) * 42;
            auto* id = new Fl_Input(x + 10, row_y, id_width, 35);
            id->maximum_size(80);
            id->copy_label(("Target " + std::to_string(index + 1U) + " ID").c_str());
            id->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
            auto* value = new Fl_Secret_Input(x + 20 + id_width, row_y,
                value_width, 35, "Sensitive literal");
            value->maximum_size(static_cast<int>(pdf::kPdfRedactionVerifierMaximumTargetBytes));
            value->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
            auto* mode = new Fl_Choice(x + 30 + id_width + value_width, row_y, mode_width, 35, "Match mode");
            mode->add("Exact bytes");
            mode->add("ASCII case-insensitive");
            mode->add("ASCII case + whitespace-insensitive");
            mode->value(0);
            ids_.push_back(id);
            values_.push_back(value);
            modes_.push_back(mode);
        }
        targets_scroll_->end();
        targets_scroll_->type(Fl_Scroll::VERTICAL);
        if (height < 300) {
            targets_scroll_->resize(x + 8, y + 180, std::max(130, width - 16), std::max(100, height - 188));
        }
    }

    void build_report_controls(int x, int y, int width, int height) {
        result_label_ = new Fl_Box(x + 10, y + 4, std::max(120, width - 20), 34,
                                   "INCOMPLETE — no evidence report");
        result_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        result_label_->labelfont(FL_BOLD);
        result_label_->labelsize(14);
        report_summary_ = new Fl_Multiline_Output(x + 10, y + 42, std::max(120, width - 20), 124,
                                                   "Evidence summary");
        report_summary_->align(FL_ALIGN_TOP_LEFT);
        report_summary_->value(
            "No report is available. Matched sensitive literals are never rendered here.\n"
            "Even a complete no-match result does not prove that redaction succeeded.");
        export_ = add_button(x + 10, y + 171, 186, "Export report…", Action::export_report, false);
        export_->deactivate();
        coverage_ = new Fl_Browser(x + 10, y + 210, std::max(120, width - 20),
                                   std::max(70, height - 322), "Per-surface coverage");
        coverage_->textsize(11);
        findings_ = new Fl_Browser(x + 10, y + 222 + std::max(70, height - 322),
                                   std::max(120, width - 20), 82, "Matches (literal values hidden)");
        findings_->textsize(11);
        (void)height;
    }

    void set_status(std::string_view text) {
        const auto label = "Status: " + safe_display(text, 260U);
        status_->copy_label(label.c_str());
    }

    void set_controls(bool active) {
        for (auto* control : {static_cast<Fl_Widget*>(choose_pdf_), static_cast<Fl_Widget*>(analyze_),
                              static_cast<Fl_Widget*>(ocr_enabled_), static_cast<Fl_Widget*>(tessdata_path_),
                              static_cast<Fl_Widget*>(choose_tessdata_), static_cast<Fl_Widget*>(languages_)}) {
            if (active) control->activate(); else control->deactivate();
        }
        for (auto* widget : ids_) { if (active) widget->activate(); else widget->deactivate(); }
        for (auto* widget : values_) { if (active) widget->activate(); else widget->deactivate(); }
        for (auto* widget : modes_) { if (active) widget->activate(); else widget->deactivate(); }
        if (active) cancel_->deactivate(); else cancel_->activate();
        if (active && report_) export_->activate(); else export_->deactivate();
    }

    void choose_pdf() {
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose a local PDF for redaction evidence review");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.options(0);
        chooser.filter("PDF documents\t*.pdf\nAll files\t*");
        const int result = chooser.show();
        if (result != 0) {
            if (result < 0) set_status("The native PDF picker could not open.");
            return;
        }
        if (chooser.filename() == nullptr) return;
        const std::string path(chooser.filename());
        if (path.size() > kMaximumPathBytes) {
            set_status("The selected path exceeds the supported path length.");
            return;
        }
        try {
            selected_path_ = path_from_utf8(path);
        } catch (const std::exception&) {
            selected_path_.clear();
            set_status("The selected path could not be represented safely.");
            return;
        }
        std::string error;
        if (!selected_pdf_is_bounded_local_file(selected_path_, error)) {
            selected_path_.clear();
            selected_label_->copy_label("No PDF selected; paths are hidden");
            set_status(error);
            return;
        }
        selected_label_->copy_label("Local PDF selected (path hidden)");
        report_.reset();
        ocr_language_ids_.clear();
        clear_report("PDF selected. Enter target literals and choose whether to enable local OCR.");
        set_controls(true);
        set_status("Local PDF selected read-only. No source bytes are modified.");
    }

    void choose_tessdata() {
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose a local Tesseract tessdata directory");
        chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
        chooser.options(0);
        const int result = chooser.show();
        if (result != 0) {
            if (result < 0) set_status("The native directory picker could not open.");
            return;
        }
        if (chooser.filename() == nullptr) return;
        const std::string path(chooser.filename());
        if (path.size() > kMaximumTessdataPathBytes) {
            set_status("The selected tessdata path exceeds the supported path limit.");
            return;
        }
        tessdata_path_->value(path.c_str());
        set_status("Local OCR data directory selected. Choose installed language IDs explicitly.");
    }

    void analyze() {
        if (selected_path_.empty()) {
            set_status("Choose a local PDF first; its path stays hidden.");
            return;
        }
        std::string error;
        auto targets = collect_targets(ids_, values_, modes_, error);
        if (!error.empty()) {
            set_status(error);
            return;
        }
        std::optional<pdf::PdfRedactionPdfBackendOcrOptions> ocr;
        if (ocr_enabled_->value() != 0) {
            const std::string_view tessdata_text(tessdata_path_->value() == nullptr ? "" : tessdata_path_->value());
            if (trim(tessdata_text).empty() || tessdata_text.size() > kMaximumTessdataPathBytes) {
                set_status("Optional OCR needs an explicit local tessdata directory and language IDs.");
                return;
            }
            std::vector<std::string> languages = parse_languages(
                languages_->value() == nullptr ? "" : languages_->value(), error);
            if (!error.empty()) {
                set_status(error);
                return;
            }
            try {
                ocr.emplace();
                ocr->tessdata_directory = path_from_utf8(trim(tessdata_text));
                ocr->selected_languages = std::move(languages);
                ocr->dpi = 200U;
            } catch (const std::exception&) {
                set_status("The local tessdata path could not be represented safely.");
                return;
            }
        }
        std::string path_error;
        if (!selected_pdf_is_bounded_local_file(selected_path_, path_error)) {
            set_status(path_error);
            return;
        }
        const auto path = selected_path_;
        std::vector<std::string> requested_ocr_languages;
        if (ocr) requested_ocr_languages = ocr->selected_languages;
        report_.reset();
        ocr_language_ids_.clear();
        clear_report("Evidence review is running. Target values are masked and are not included in the report.");
        set_controls(false);
        launch([path, targets = std::move(targets), ocr = std::move(ocr),
                requested_ocr_languages = std::move(requested_ocr_languages)](std::stop_token token) mutable {
            SensitiveTargetWiper wipe_targets{targets};
            pdf::PdfRedactionPdfBackendOptions options;
            std::string_view pdf_worker_name;
#if defined(_WIN32)
            pdf_worker_name = "nudglet-worker-pdf.exe";
#else
            pdf_worker_name = "nudglet-worker-pdf";
#endif
            const auto pdf_worker = resolve_sibling_worker(pdf_worker_name);
            if (!pdf_worker)
                return Completion{{}, "The isolated PDFium worker was not found as a local sibling of the desktop application."};
            options.pdfium.executable = *pdf_worker;
            options.pdfium.maximum_input_bytes = nudglet::workers::kPdfiumWorkerMaximumInputBytes;
            options.maximum_pages = pdf::kPdfRedactionPdfBackendMaximumPages;
            options.maximum_page_text_bytes = pdf::kPdfRedactionPdfBackendMaximumPageTextBytes;
            options.maximum_evidence_bytes = pdf::kPdfRedactionVerifierMaximumEvidenceBytes;
            options.maximum_evidence_records = pdf::kPdfRedactionVerifierMaximumEvidenceRecords;
            if (ocr) {
#if defined(_WIN32)
                constexpr std::string_view ocr_worker_name = "nudglet-worker-ocr.exe";
#else
                constexpr std::string_view ocr_worker_name = "nudglet-worker-ocr";
#endif
                const auto ocr_worker = resolve_sibling_worker(ocr_worker_name);
                if (!ocr_worker)
                    return Completion{{}, "Optional OCR could not start because its isolated local worker is unavailable."};
                ocr->worker.executable = *ocr_worker;
                auto root = nudglet::platform::ensure_user_application_directory(
                    nudglet::platform::ApplicationDirectoryKind::cache);
                if (const auto* directory = std::get_if<std::filesystem::path>(&root)) {
                    ocr->private_temporary_root = *directory;
                    options.ocr = std::move(ocr);
                } else {
                    // Do not silently substitute a system temporary directory. OCR remains disabled
                    // for this operation and the evidence report states that coverage is incomplete.
                    return Completion{{}, "OCR could not start because a private per-user cache directory is unavailable."};
                }
            }
            auto result = pdf::verify_pdf_file_redaction_evidence(
                path, "selected-pdf", targets, options, nullptr, token);
            if (const auto* report = std::get_if<pdf::PdfRedactionPdfBackendReport>(&result)) {
                return Completion{*report, status_text(report->verification.status),
                                  std::move(requested_ocr_languages)};
            }
            const auto& failure = std::get<nudglet::OperationError>(result);
            if (failure.code == nudglet::OperationErrorCode::cancelled)
                return Completion{{}, "Evidence review was canceled. No partial report is shown."};
            if (failure.code == nudglet::OperationErrorCode::invalid_input)
                return Completion{{}, "The selected PDF or target configuration is outside supported bounds."};
            return Completion{{}, "Local PDF evidence extraction could not complete. No redaction conclusion is available."};
        }, "Reading selected local PDF evidence within bounded limits…");
    }

    template <typename Work>
    void launch(Work work, std::string_view initial_status) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
        }
        busy_ = true;
        cancel_->activate();
        set_status(initial_status);
        worker_ = std::jthread([this, work = std::move(work)](std::stop_token token) mutable {
            Completion result;
            try {
                result = work(token);
            } catch (const std::exception&) {
                result = {{}, "Evidence review stopped after an internal processing error. No conclusion is available."};
            } catch (...) {
                result = {{}, "Evidence review stopped after an internal processing error. No conclusion is available."};
            }
            {
                std::lock_guard lock(mutex_);
                completion_ = std::move(result);
            }
        });
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void clear_report(std::string_view message) {
        result_label_->copy_label("INCOMPLETE — no evidence report");
        report_summary_->value(std::string(message).c_str());
        coverage_->clear();
        findings_->clear();
        export_->deactivate();
    }

    void refresh_report() {
        if (!report_) {
            clear_report("No completed evidence report is available. A missing report is not a clear result.");
            return;
        }
        const auto& report = *report_;
        const auto& verification = report.verification;
        const std::string label = status_text(verification.status);
        result_label_->copy_label(label.c_str());
        std::string summary;
        summary.append("Document: selected local PDF (path hidden)\nPages: ")
            .append(std::to_string(report.page_count))
            .append("; source bytes: ").append(std::to_string(report.source_bytes))
            .append("; page count cross-check: ").append(report.page_count_cross_checked ? "yes" : "no")
            .append("; input-size cross-check: ").append(report.input_size_cross_checked ? "yes" : "no")
            .append("\nSearchable evidence records: ").append(std::to_string(verification.searchable_record_count))
            .append(" / ").append(std::to_string(verification.evidence_record_count))
            .append("; matched target/record pairs: ").append(std::to_string(verification.matched_target_record_pairs))
            .append("; occurrences: ").append(std::to_string(verification.total_occurrences));
        summary.append("\nRendered-page OCR: ");
        if (ocr_language_ids_.empty()) {
            summary.append("not requested");
        } else {
            summary.append("requested with explicit language IDs: ");
            for (std::size_t index = 0U; index < ocr_language_ids_.size(); ++index) {
                if (index != 0U) summary.append(", ");
                summary.append(safe_display(ocr_language_ids_[index], 64U));
            }
        }
        summary.append("\nEmbedded attachments: ")
            .append(std::to_string(verification.attachments.attachment_count))
            .append(" inventoried; payload contents were not scanned");
        if (verification.attachments.name_matched_pairs > 0U) {
            summary.append("; ").append(std::to_string(verification.attachments.name_matched_pairs))
                .append(" attachment-name target match(es)");
        }
        if (verification.attachments.scan_state != pdf::PdfAttachmentScanState::complete) {
            summary.append("; descriptor inventory is incomplete");
        }
        if (verification.findings_truncated) summary.append("\nWARNING: match findings were truncated by a safety limit.");
        summary.append("\n\nCANNOT PROVE REDACTION: this report searches only the evidence and surfaces listed below. It does not prove that a PDF is safe or that every copy of sensitive content was removed.");
        summary.append("\nSensitive target values and source path are excluded from this report.");
        if (!report.limitations.empty()) {
            summary.append("\n\nLimitations:");
            for (const auto& limitation : report.limitations) {
                summary.append("\n• ").append(safe_display(limitation, 380U));
            }
        }
        report_summary_->value(summary.c_str());

        coverage_->clear();
        static constexpr std::array<pdf::PdfRedactionSurface, 7U> surfaces{{
            pdf::PdfRedactionSurface::extracted_text,
            pdf::PdfRedactionSurface::hidden_text,
            pdf::PdfRedactionSurface::rendered_page_ocr,
            pdf::PdfRedactionSurface::metadata,
            pdf::PdfRedactionSurface::annotations,
            pdf::PdfRedactionSurface::embedded_attachments,
            pdf::PdfRedactionSurface::content_streams,
        }};
        for (const auto surface : surfaces) {
            std::vector<const pdf::PdfRedactionCoverageGap*> gaps;
            for (const auto& gap : verification.coverage_gaps) {
                if (gap.surface == surface) gaps.push_back(&gap);
            }
            if (gaps.empty()) {
                std::string row(pdf::to_string(surface));
                row.append(" — COMPLETE (no coverage gap reported)");
                if (surface == pdf::PdfRedactionSurface::extracted_text ||
                    surface == pdf::PdfRedactionSurface::rendered_page_ocr) {
                    row.append("; pages ").append(std::to_string(report.page_count)).append("/")
                        .append(std::to_string(report.page_count));
                } else {
                    row.append("; document-level unit count not provided by backend");
                }
                coverage_->add(row.c_str());
                continue;
            }
            for (const auto* gap : gaps) {
                std::string row(pdf::to_string(surface));
                row.append(" — ").append(coverage_state_text(gap->reported_state))
                    .append("; units ").append(std::to_string(gap->examined_units)).append("/")
                    .append(std::to_string(gap->expected_units))
                    .append("; gap: ").append(gap_reason_text(gap->reason));
                if (surface == pdf::PdfRedactionSurface::embedded_attachments) {
                    row.append(" (descriptors only; payload contents were not scanned)");
                } else if (surface == pdf::PdfRedactionSurface::hidden_text ||
                           surface == pdf::PdfRedactionSurface::metadata ||
                           surface == pdf::PdfRedactionSurface::annotations ||
                           surface == pdf::PdfRedactionSurface::content_streams) {
                    row.append(" (not inspected by this backend)");
                }
                coverage_->add(row.c_str());
            }
        }
        findings_->clear();
        for (const auto& finding : verification.findings) {
            std::string row("MATCH — target ");
            row.append(safe_display(finding.target_id, 80U)).append("; ")
                .append(pdf::to_string(finding.surface));
            if (finding.page_number) row.append("; page ").append(std::to_string(*finding.page_number));
            row.append("; ").append(std::to_string(finding.occurrence_count)).append(" occurrence(s). Literal hidden.");
            findings_->add(row.c_str());
        }
        for (const auto& entry : verification.attachments.entries) {
            for (const auto& target_id : entry.matched_target_ids) {
                std::string row("MATCH (attachment name) — target ");
                row.append(safe_display(target_id, 80U))
                    .append("; embedded attachment name matched a target literal. Name and literal hidden.");
                findings_->add(row.c_str());
            }
        }
        if (verification.findings.empty() && verification.attachments.name_matched_pairs == 0U)
            findings_->add("No target match was reported in collected searchable evidence. This is not proof of removal.");
        export_->activate();
    }

    void export_report() {
        if (!report_) {
            set_status("Run an evidence review before exporting a report.");
            return;
        }
        Fl_Native_File_Chooser chooser;
        chooser.title("Export redaction evidence report (new file only)");
        chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
        chooser.options(0);
        chooser.filter("JSON report\t*.json");
        chooser.preset_file("redaction-evidence-report.json");
        const int result = chooser.show();
        if (result != 0) {
            if (result < 0) set_status("The native report-save picker could not open.");
            return;
        }
        if (chooser.filename() == nullptr) return;
        std::filesystem::path output;
        try {
            output = path_from_utf8(chooser.filename());
        } catch (const std::exception&) {
            set_status("The chosen report path could not be represented safely.");
            return;
        }
        std::string serialized;
        try {
            serialized = report_json(*report_, ocr_language_ids_).dump(2);
            serialized.push_back('\n');
        } catch (const json::exception&) {
            set_status("The evidence report could not be serialized safely.");
            return;
        }
        if (serialized.size() > kMaximumReportBytes) {
            set_status("The report exceeds the fixed export size limit.");
            return;
        }
        set_controls(false);
        launch([output, serialized = std::move(serialized)](std::stop_token token) mutable {
            if (token.stop_requested()) return Completion{{}, "Report export was canceled before creating a file."};
            std::string error;
            if (!export_no_overwrite_and_verify(output, serialized, token, error))
                return Completion{{}, std::move(error)};
            return Completion{{}, "Report created without replacement and verified byte-for-byte after saving."};
        }, "Creating a new report file and verifying the saved bytes…");
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_pdf: choose_pdf(); break;
        case Action::choose_tessdata: choose_tessdata(); break;
        case Action::analyze: analyze(); break;
        case Action::cancel:
            if (worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested. The active local worker will stop at its cancellation boundary.");
            }
            break;
        case Action::export_report: export_report(); break;
        }
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Button* choose_pdf_{};
    Fl_Button* analyze_{};
    Fl_Button* cancel_{};
    Fl_Box* selected_label_{};
    Fl_Box* status_{};
    Fl_Tabs* workspace_tabs_{};
    Fl_Group* targets_tab_{};
    Fl_Group* report_tab_{};
    Fl_Scroll* targets_scroll_{};
    Fl_Check_Button* ocr_enabled_{};
    Fl_Input* tessdata_path_{};
    Fl_Button* choose_tessdata_{};
    Fl_Input* languages_{};
    std::vector<Fl_Input*> ids_;
    std::vector<Fl_Secret_Input*> values_;
    std::vector<Fl_Choice*> modes_;
    Fl_Box* result_label_{};
    Fl_Multiline_Output* report_summary_{};
    Fl_Button* export_{};
    Fl_Browser* coverage_{};
    Fl_Browser* findings_{};

    std::vector<ActionContext*> contexts_;
    std::filesystem::path selected_path_;
    std::optional<pdf::PdfRedactionPdfBackendReport> report_;
    std::vector<std::string> ocr_language_ids_;
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
};

PdfRedactionVerifierWorkspace::PdfRedactionVerifierWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

PdfRedactionVerifierWorkspace::~PdfRedactionVerifierWorkspace() = default;

} // namespace nudglet::desktop
