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

#include "ai_provenance_inspector_workspace.h"

#include "nudglet/diagnostics/ai_provenance_inspector.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Progress.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace provenance = nudglet::diagnostics;

constexpr double kPollSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kReadChunkBytes = 1U << 20U;
constexpr std::size_t kFindingsPerPage = 32U;
constexpr std::size_t kDisplayedValueBytes = provenance::kAiProvenanceInspectorMaximumValueBytes;
constexpr std::size_t kMaximumSummaryBytes = 64U << 10U;

enum class Action { choose_file, inspect, cancel, clear, previous_page, next_page };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    bool success{};
    std::string status;
    std::string summary;
    std::optional<provenance::AiProvenanceInspectorReport> report;
};

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t limit = 2'048U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 31U> hidden{{
        {"\xD8\x9C", "\\u061C"}, {"\xE1\xA0\x8E", "\\u180E"},
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x80\xA8", "\\u2028"}, {"\xE2\x80\xA9", "\\u2029"},
        {"\xE2\x81\xA0", "\\u2060"}, {"\xE2\x81\xA1", "\\u2061"},
        {"\xE2\x81\xA2", "\\u2062"}, {"\xE2\x81\xA3", "\\u2063"},
        {"\xE2\x81\xA4", "\\u2064"}, {"\xE2\x81\xA5", "\\u2065"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xE2\x81\xAA", "\\u206A"}, {"\xE2\x81\xAB", "\\u206B"},
        {"\xE2\x81\xAC", "\\u206C"}, {"\xE2\x81\xAD", "\\u206D"},
        {"\xE2\x81\xAE", "\\u206E"}, {"\xE2\x81\xAF", "\\u206F"},
        {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    std::string output;
    output.reserve(std::min(input.size(), limit));
    std::size_t offset = 0U;
    for (; offset < input.size() && output.size() < limit;) {
        bool replaced = false;
        bool stop = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                if (replacement.size() > limit - output.size()) {
                    stop = true;
                    break;
                }
                output.append(replacement);
                offset += sequence.size();
                replaced = true;
                break;
            }
        }
        if (stop) break;
        if (replaced) continue;

        const auto byte = static_cast<unsigned char>(input[offset]);
        if (input[offset] == '\n') {
            output.push_back('\n');
            ++offset;
        } else if (input[offset] == '\r' || byte < 0x20U || byte == 0x7FU) {
            output.push_back(' ');
            ++offset;
        } else if (input[offset] == '@') {
            if (limit - output.size() < 4U) break;
            output.append("\\x40");
            ++offset;
        } else if (byte >= 0x80U) {
            std::size_t length{};
            if (byte >= 0xC2U && byte <= 0xDFU) length = 2U;
            else if (byte >= 0xE0U && byte <= 0xEFU) length = 3U;
            else if (byte >= 0xF0U && byte <= 0xF4U) length = 4U;
            bool valid = length != 0U && input.size() - offset >= length;
            for (std::size_t index = 1U; valid && index < length; ++index) {
                const auto continuation = static_cast<unsigned char>(input[offset + index]);
                valid = (continuation & 0xC0U) == 0x80U;
            }
            if (valid && length == 3U) {
                const auto second = static_cast<unsigned char>(input[offset + 1U]);
                valid = !(byte == 0xE0U && second < 0xA0U) && !(byte == 0xEDU && second >= 0xA0U);
            }
            if (valid && length == 4U) {
                const auto second = static_cast<unsigned char>(input[offset + 1U]);
                valid = !(byte == 0xF0U && second < 0x90U) && !(byte == 0xF4U && second >= 0x90U);
            }
            if (valid && output.size() + length <= limit) {
                output.append(input.substr(offset, length));
                offset += length;
            } else {
                if (limit - output.size() < 4U) break;
                constexpr char digits[] = "0123456789ABCDEF";
                output.append("\\x");
                output.push_back(digits[byte >> 4U]);
                output.push_back(digits[byte & 0x0FU]);
                ++offset;
            }
        } else {
            output.push_back(input[offset++]);
        }
    }
    if (offset < input.size() && limit - output.size() >= 3U) output.append("...");
    return output;
}

[[nodiscard]] std::string safe_single_line(std::string_view input, std::size_t limit = 2'048U) {
    const auto base_limit = limit > 3U ? limit / 2U : limit;
    auto output = safe_display(input, base_limit);
    for (std::size_t offset = 0U; (offset = output.find('\n', offset)) != std::string::npos;) {
        output.replace(offset, 1U, "\\n");
        offset += 2U;
    }
    return output;
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] std::optional<std::filesystem::path> path_from_input(const Fl_Input& input,
                                                                    std::string& error) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') {
        error = "Choose a local image file first.";
        return std::nullopt;
    }
    if (std::string_view(raw).size() > kMaximumPathBytes) {
        error = "The selected file path exceeds 16 KiB.";
        return std::nullopt;
    }
    try {
        auto path = path_from_utf8(raw);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a file path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::string basename_display(const std::filesystem::path& path) {
    try {
        return safe_display(path_to_utf8(path.filename()), 512U);
    } catch (const std::exception&) {
        return "[selected image]";
    }
}

[[nodiscard]] bool is_remote_windows_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto& native = path.native();
    if (native.rfind(L"\\\\", 0U) == 0U) return true;
    const auto root = path.root_path();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

using ProgressSink = std::function<void(double, std::string_view)>;

void emit_progress(const ProgressSink& progress, double fraction, std::string_view stage) noexcept {
    if (!progress) return;
    try {
        progress(fraction, stage);
    } catch (...) {
        // Progress display must not interfere with bounded file reading or parser cancellation.
    }
}

[[nodiscard]] std::optional<std::string> read_bounded_image(const std::filesystem::path& path,
                                                             std::stop_token cancellation,
                                                             std::string& error,
                                                             const ProgressSink& progress) {
    constexpr auto maximum_bytes = provenance::kAiProvenanceInspectorMaximumInputBytes;
    if (is_remote_windows_path(path)) {
        error = "UNC paths and mapped network drives are not accepted; choose an ordinary local file.";
        return std::nullopt;
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = "The selected image could not be opened as an ordinary local file.";
        return std::nullopt;
    }
    BY_HANDLE_FILE_INFORMATION before{};
    LARGE_INTEGER size{};
    const bool valid = GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &before) != 0 &&
                       (before.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
                       GetFileSizeEx(file, &size) != 0 && size.QuadPart > 0 &&
                       static_cast<std::uint64_t>(size.QuadPart) <= maximum_bytes;
    if (!valid) {
        CloseHandle(file);
        error = "Choose a non-empty ordinary image file within the 64 MiB input limit; folders and links are rejected.";
        return std::nullopt;
    }
    std::string bytes;
    try {
        bytes.resize(static_cast<std::size_t>(size.QuadPart));
    } catch (...) {
        CloseHandle(file);
        error = "There is not enough memory for the bounded image input.";
        return std::nullopt;
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            error = "Image reading was cancelled.";
            return std::nullopt;
        }
        const DWORD request = static_cast<DWORD>(std::min(kReadChunkBytes, bytes.size() - offset));
        DWORD count = 0U;
        if (ReadFile(file, bytes.data() + offset, request, &count, nullptr) == 0 || count == 0U) {
            CloseHandle(file);
            error = "The image changed or could not be read completely.";
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(count);
        emit_progress(progress, 0.18 * static_cast<double>(offset) / static_cast<double>(bytes.size()),
                      "Reading selected image locally");
    }
    char trailing{};
    DWORD trailing_count = 0U;
    BY_HANDLE_FILE_INFORMATION after{};
    const bool stable = ReadFile(file, &trailing, 1U, &trailing_count, nullptr) != 0 && trailing_count == 0U &&
                        GetFileInformationByHandle(file, &after) != 0 &&
                        after.dwVolumeSerialNumber == before.dwVolumeSerialNumber &&
                        after.nFileIndexHigh == before.nFileIndexHigh && after.nFileIndexLow == before.nFileIndexLow &&
                        after.nFileSizeHigh == before.nFileSizeHigh && after.nFileSizeLow == before.nFileSizeLow &&
                        after.ftLastWriteTime.dwHighDateTime == before.ftLastWriteTime.dwHighDateTime &&
                        after.ftLastWriteTime.dwLowDateTime == before.ftLastWriteTime.dwLowDateTime;
    CloseHandle(file);
    if (!stable || cancellation.stop_requested()) {
        error = cancellation.stop_requested() ? "Image reading was cancelled."
                                              : "The image changed while it was being read.";
        return std::nullopt;
    }
    return bytes;
#else
    int flags = O_RDONLY | O_CLOEXEC;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int file = ::open(path.c_str(), flags);
    if (file < 0) {
        error = "The selected image could not be opened as an ordinary local file; symbolic links are rejected.";
        return std::nullopt;
    }
    struct stat before {};
    if (::fstat(file, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size <= 0 ||
        static_cast<std::uint64_t>(before.st_size) > maximum_bytes) {
        ::close(file);
        error = "Choose a non-empty ordinary image file within the 64 MiB input limit.";
        return std::nullopt;
    }
    std::string bytes;
    try {
        bytes.resize(static_cast<std::size_t>(before.st_size));
    } catch (...) {
        ::close(file);
        error = "There is not enough memory for the bounded image input.";
        return std::nullopt;
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) {
            ::close(file);
            error = "Image reading was cancelled.";
            return std::nullopt;
        }
        const auto request = std::min(kReadChunkBytes, bytes.size() - offset);
        const auto count = ::read(file, bytes.data() + offset, request);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            ::close(file);
            error = "The image changed or could not be read completely.";
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(count);
        emit_progress(progress, 0.18 * static_cast<double>(offset) / static_cast<double>(bytes.size()),
                      "Reading selected image locally");
    }
    char trailing{};
    ssize_t trailing_count = 0;
    do {
        trailing_count = ::read(file, &trailing, 1U);
    } while (trailing_count < 0 && errno == EINTR);
    struct stat after {};
    const bool stable = trailing_count == 0 && ::fstat(file, &after) == 0 && S_ISREG(after.st_mode) &&
                        after.st_size == before.st_size && after.st_dev == before.st_dev &&
                        after.st_ino == before.st_ino && after.st_mtime == before.st_mtime;
    ::close(file);
    if (!stable || cancellation.stop_requested()) {
        error = cancellation.stop_requested() ? "Image reading was cancelled."
                                              : "The image changed while it was being read.";
        return std::nullopt;
    }
    return bytes;
#endif
}

[[nodiscard]] std::string finding_row(const provenance::AiProvenanceFinding& finding,
                                      bool show_values) {
    std::string row = "[";
    row.append(provenance::to_string(finding.status)).append("] ")
       .append(provenance::to_string(finding.kind)).append(" | ")
       .append(safe_single_line(finding.source, 160U));
    if (!finding.property.empty()) row.append(" / ").append(safe_single_line(finding.property, 160U));
    if (finding.byte_spans.empty()) {
        row.append(" | source location unavailable");
    } else if (finding.byte_spans.size() == 1U) {
        row.append(" | byte ").append(std::to_string(finding.byte_offset))
           .append(" + ").append(std::to_string(finding.byte_count));
    } else {
        row.append(" | source spans");
        const auto shown = std::min<std::size_t>(finding.byte_spans.size(), 8U);
        for (std::size_t index = 0U; index < shown; ++index) {
            const auto& span = finding.byte_spans[index];
            row.append(" ").append(std::to_string(span.byte_offset)).append("+")
               .append(std::to_string(span.byte_count));
        }
        if (shown < finding.byte_spans.size()) {
            row.append(" (").append(std::to_string(finding.byte_spans.size() - shown)).append(" more)");
        }
    }
    if (finding.value.empty()) {
        row.append(" | value: [not provided]");
    } else if (show_values) {
        row.append(" | value: ").append(safe_single_line(finding.value, kDisplayedValueBytes));
    } else {
        row.append(" | value: [redacted]");
    }
    return safe_display(row, 1'400U);
}

[[nodiscard]] std::string report_summary(const provenance::AiProvenanceInspectorReport& report,
                                         std::string_view source_name) {
    std::string summary = "Source: ";
    summary.append(safe_single_line(source_name, 512U));
    summary.append("\nContainer: ").append(provenance::to_string(report.container));
    summary.append("\nC2PA credential status: ").append(provenance::to_string(report.c2pa_credential_status));
    summary.append("; signature status: ").append(provenance::to_string(report.signature_status));
    summary.append("\nGeneration metadata: ").append(provenance::to_string(report.generation_metadata_status));
    summary.append("; editing information: ").append(provenance::to_string(report.editing_information_status));
    summary.append("; embedded tool identifiers: ").append(provenance::to_string(report.embedded_tool_identifier_status));
    summary.append("\nMetadata scan: ").append(report.metadata_scan_complete ? "complete within supported scope" : "limited/incomplete");
    summary.append("\nImage size: ").append(std::to_string(report.input_bytes)).append(" bytes; findings: ")
           .append(std::to_string(report.findings.size())).append("; C2PA-like blocks: ")
           .append(std::to_string(report.c2pa_manifest_blocks.size()));
    summary.append("\nCryptographic verification: ")
           .append(report.cryptographic_verification_performed ? "reported performed by configured verifier" : "not performed");
    if (!report.verifier.empty()) summary.append("; verifier: ").append(safe_single_line(report.verifier, 256U));
    if (!report.verifier_explanation.empty()) summary.append("\nVerifier note: ").append(safe_single_line(report.verifier_explanation, 1'000U));
    summary.append("\nPixel content decoded: ").append(report.pixel_content_decoded ? "yes" : "no");
    summary.append("\n\nImportant: metadata records claims only. A detected C2PA block is not proof of authenticity, signer trust, or binding to these pixels. This workspace does not configure a verifier. Missing metadata does not establish whether an image was AI-generated or human-created.");
    summary.append("\nMetadata values may contain identifying information; they are redacted in the findings list until you opt in.");
    if (!report.limitations.empty()) {
        summary.append("\n\nParser limitations:");
        for (const auto& limitation : report.limitations) {
            if (summary.size() + limitation.size() + 4U > kMaximumSummaryBytes) {
                summary.append("\n• Further limitation details were omitted to keep this report bounded.");
                break;
            }
            summary.append("\n• ").append(safe_single_line(limitation, 1'000U));
        }
    }
    if (summary.size() > kMaximumSummaryBytes) summary.resize(kMaximumSummaryBytes);
    return summary;
}

[[nodiscard]] std::string inspection_error_text(const nudglet::OperationError& error) {
    switch (error.code) {
    case nudglet::OperationErrorCode::cancelled:
        return "Inspection was cancelled; no metadata report was retained.";
    case nudglet::OperationErrorCode::unsupported:
        return "Unsupported input: choose JPEG, PNG, WebP, TIFF, or SVG within the 64 MiB limit.";
    case nudglet::OperationErrorCode::invalid_input:
        return "The selected image is malformed or exceeds a parser structural bound. No complete report was produced.";
    default:
        return "The bounded metadata inspection could not complete safely.";
    }
}

} // namespace

class AiProvenanceInspectorWorkspace::Impl final {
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
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->perform(context->action);
        }
    }

    static void input_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->clear_report("Inputs changed. Inspect the selected image to create a new report.");
        self->set_status("Input changed; the previous report and its metadata values were cleared from this page.");
    }

    static void reveal_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->refresh_findings();
        self->set_status(self->show_values_->value() != 0
            ? "Metadata values are visible on this page and may contain identifying information."
            : "Metadata values are redacted in the findings list.");
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        std::optional<Completion> completed;
        double fraction{};
        std::string stage;
        {
            std::lock_guard lock(self->mutex_);
            if (self->completion_.has_value()) {
                completed = std::move(self->completion_);
                self->completion_.reset();
            }
            fraction = self->progress_fraction_;
            stage = self->progress_stage_;
        }
        self->progress_->value(static_cast<float>(fraction * 100.0));
        if (self->busy_) self->set_status(stage.empty() ? "Working locally…" : stage);
        if (completed.has_value()) {
            if (self->worker_.joinable()) self->worker_.join();
            self->busy_ = false;
            self->set_controls(true);
            self->apply_completion(std::move(*completed));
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
        const int full = std::max(120, width - 28);

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "AI Provenance Inspector");
        page_->begin();
        auto* title = new Fl_Box(left, y + 8, full, 28, "AI Provenance Inspector");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 36, full, 84,
            "Read-only metadata inspection for JPEG, PNG, WebP, TIFF, and SVG (maximum 64 MiB; parser caps: 8,192 blocks, 4,096 findings, 512 bytes/value). No pixels are decoded, files are never changed, and this page makes no network-service calls. It does not configure a C2PA verifier: manifest presence is not signature, trust, or image-binding verification. Status meanings: verified is possible only with an external verifier that checks the manifest, signature, signer trust, and image binding; unverified means a claim was detected but not authenticated; missing means none was found within a complete supported scan; unsupported means the format, property, or verification could not be evaluated. Missing metadata does not establish image origin. Windows UNC/mapped drives are rejected; POSIX network mounts may not be distinguishable from local paths.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(11);

        image_path_ = new Fl_Input(left + 96, y + 124, std::max(100, full - 214), 27, "Image file");
        image_path_->align(FL_ALIGN_LEFT);
        image_path_->maximum_size(static_cast<int>(kMaximumPathBytes));
        choose_button_ = add_button(left + full - 112, y + 124, 112, "Choose image…", Action::choose_file);
        image_path_->callback(input_changed_callback, this);

        inspect_button_ = add_button(left, y + 158, 128, "Inspect metadata", Action::inspect, true);
        cancel_button_ = add_button(left + 136, y + 158, 92, "Cancel", Action::cancel);
        cancel_button_->deactivate();
        clear_button_ = add_button(left + 236, y + 158, 88, "Clear report", Action::clear);
        show_values_ = new Fl_Check_Button(left + 340, y + 159, std::max(160, full - 340), 26,
            "Show metadata values (may identify you)");
        show_values_->value(0);
        show_values_->callback(reveal_changed_callback, this);
        progress_ = new Fl_Progress(left, y + 191, full, 18);
        progress_->minimum(0.0F);
        progress_->maximum(100.0F);
        progress_->value(0.0F);
        status_ = new Fl_Box(left, y + 214, full, 28, "Choose a supported image to inspect locally.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        auto* result_heading = new Fl_Box(left, y + 246, full, 22,
            "Metadata findings — values are redacted unless explicitly shown above");
        result_heading->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        result_heading->labelfont(FL_BOLD);
        findings_ = new Fl_Hold_Browser(left, y + 270, full, std::max(80, height - 418));
        findings_->textsize(11);

        previous_ = add_button(left, y + height - 140, 100, "Previous", Action::previous_page);
        page_label_ = new Fl_Box(left + 110, y + height - 140, 260, 30, "No report loaded");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_ = add_button(left + 378, y + height - 140, 100, "Next", Action::next_page);
        summary_ = new Fl_Multiline_Output(left, y + height - 102, full, 90, "Inspection report");
        summary_->align(FL_ALIGN_TOP_LEFT);
        summary_->value("No image has been inspected.");

        page_->end();
        parent_->end();
        set_controls(true);
        clear_report("No image has been inspected.");
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action,
                          bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 29, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        auto* context = new ActionContext{this, action};
        contexts_.push_back(context);
        button->callback(action_callback, context);
        return button;
    }

    void set_status(std::string_view text) {
        const auto value = safe_display(text, 360U);
        status_->copy_label(value.c_str());
    }

    void set_controls(bool active) {
        for (auto* widget : {static_cast<Fl_Widget*>(image_path_), static_cast<Fl_Widget*>(choose_button_),
                             static_cast<Fl_Widget*>(inspect_button_), static_cast<Fl_Widget*>(clear_button_),
                             static_cast<Fl_Widget*>(show_values_), static_cast<Fl_Widget*>(previous_),
                             static_cast<Fl_Widget*>(next_)}) {
            if (widget == nullptr) continue;
            if (active) widget->activate(); else widget->deactivate();
        }
        if (!active) {
            cancel_button_->activate();
            return;
        }
        cancel_button_->deactivate();
        update_navigation();
    }

    void update_navigation() {
        const std::size_t count = report_.has_value() ? report_->findings.size() : 0U;
        if (count == 0U) {
            previous_->deactivate();
            next_->deactivate();
            page_label_->copy_label(report_.has_value() ? "No findings reported" : "No report loaded");
            return;
        }
        const auto pages = (count + kFindingsPerPage - 1U) / kFindingsPerPage;
        const std::string label = "Page " + std::to_string(page_index_ + 1U) + " of " +
                                  std::to_string(pages) + "  —  " + std::to_string(count) + " finding(s)";
        page_label_->copy_label(label.c_str());
        if (page_index_ == 0U) previous_->deactivate(); else previous_->activate();
        if (page_index_ + 1U >= pages) next_->deactivate(); else next_->activate();
    }

    void refresh_findings() {
        findings_->clear();
        if (!report_.has_value()) {
            update_navigation();
            return;
        }
        const auto start = page_index_ * kFindingsPerPage;
        const auto end = std::min(report_->findings.size(), start + kFindingsPerPage);
        for (std::size_t index = start; index < end; ++index) {
            const auto row = finding_row(report_->findings[index], show_values_->value() != 0);
            findings_->add(row.c_str());
        }
        update_navigation();
    }

    void clear_report(std::string_view message) {
        report_.reset();
        page_index_ = 0U;
        findings_->clear();
        show_values_->value(0);
        summary_->value(safe_display(message, 4'096U).c_str());
        progress_->value(0.0F);
        update_navigation();
    }

    void choose_file() {
        Fl_Native_File_Chooser chooser;
        chooser.title("Select a local image for metadata inspection");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.options(0);
        chooser.filter("Supported images\t*.{jpg,jpeg,png,webp,tif,tiff,svg}\nAll files\t*");
        if (chooser.show() != 0 || chooser.filename() == nullptr) {
            if (chooser.errmsg() != nullptr) set_status("The local file picker could not open.");
            return;
        }
        const std::string selected(chooser.filename());
        if (selected.empty() || selected.size() > kMaximumPathBytes) {
            set_status("The selected path is empty or exceeds 16 KiB.");
            return;
        }
        image_path_->value(selected.c_str());
        clear_report("Image selected. Inspect to create a bounded metadata report.");
        set_status("Selected image path. No network service or external verifier will be called.");
    }

    void inspect() {
        std::string path_error;
        auto path = path_from_input(*image_path_, path_error);
        if (!path.has_value()) {
            set_status(path_error);
            return;
        }
        const auto name = basename_display(*path);
        clear_report("Inspection is starting…");
        launch([this, path = *path, name](std::stop_token cancellation) {
            const ProgressSink progress = [this](double fraction, std::string_view stage) {
                publish_progress(fraction, stage);
            };
            publish_progress(0.0, "Reading selected image locally");
            std::string read_error;
            auto bytes = read_bounded_image(path, cancellation, read_error, progress);
            if (!bytes.has_value()) {
                return Completion{false, std::move(read_error), {}, std::nullopt};
            }
            if (cancellation.stop_requested()) {
                return Completion{false, "Inspection was cancelled before metadata scanning.", {}, std::nullopt};
            }

            provenance::AiProvenanceInspectorOptions options;
            options.maximum_input_bytes = provenance::kAiProvenanceInspectorMaximumInputBytes;
            options.maximum_blocks = provenance::kAiProvenanceInspectorMaximumBlocks;
            options.maximum_findings = provenance::kAiProvenanceInspectorMaximumFindings;
            options.maximum_value_bytes = provenance::kAiProvenanceInspectorMaximumValueBytes;
            // Deliberately leave c2pa_signature_verifier empty: this workspace performs no external verification.
            publish_progress(0.18, "Scanning bounded metadata locally; parser checks cancellation during the scan");
            const auto input = std::as_bytes(std::span<const char>(bytes->data(), bytes->size()));
            auto inspected = provenance::inspect_ai_image_provenance(input, options, cancellation);
            if (cancellation.stop_requested()) {
                return Completion{false, "Inspection was cancelled; no metadata report was retained.", {}, std::nullopt};
            }
            if (const auto* error = std::get_if<nudglet::OperationError>(&inspected)) {
                return Completion{false, inspection_error_text(*error), {}, std::nullopt};
            }
            auto report = std::get<provenance::AiProvenanceInspectorReport>(std::move(inspected));
            auto summary = report_summary(report, name);
            const auto status = report.metadata_scan_complete
                ? "Metadata scan completed within the parser's supported scope; review limitations and statuses."
                : "Metadata scan is incomplete within parser bounds; review the listed limitations.";
            publish_progress(1.0, "Metadata scan finished");
            return Completion{true, status, std::move(summary), std::move(report)};
        });
    }

    template <typename Work>
    void launch(Work work) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
            progress_fraction_ = 0.0;
            progress_stage_ = "Starting local inspection";
        }
        busy_ = true;
        set_controls(false);
        cancel_button_->activate();
        progress_->value(0.0F);
        worker_ = std::jthread([this, work = std::move(work)](std::stop_token cancellation) mutable {
            Completion result;
            try {
                result = work(cancellation);
            } catch (const std::exception&) {
                result = {false, "Inspection failed safely; no report was retained.", {}, std::nullopt};
            } catch (...) {
                result = {false, "Inspection failed with an unknown safe diagnostic.", {}, std::nullopt};
            }
            {
                std::lock_guard lock(mutex_);
                completion_ = std::move(result);
            }
        });
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void publish_progress(double fraction, std::string_view stage) {
        std::lock_guard lock(mutex_);
        progress_fraction_ = std::clamp(fraction, 0.0, 1.0);
        progress_stage_ = safe_display(stage, 300U);
    }

    void apply_completion(Completion completion) {
        set_status(completion.status);
        if (!completion.success || !completion.report.has_value()) {
            clear_report(completion.status);
            set_status(completion.status);
            return;
        }
        report_ = std::move(completion.report);
        page_index_ = 0U;
        summary_->value(safe_display(completion.summary, kMaximumSummaryBytes).c_str());
        refresh_findings();
        set_status(completion.status);
        progress_->value(100.0F);
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_file: choose_file(); break;
        case Action::inspect: inspect(); break;
        case Action::cancel:
            if (worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested. File reading and metadata scanning stop at safe points.");
            }
            break;
        case Action::clear:
            clear_report("Report, findings, and retained metadata values were cleared from this page.");
            set_status("Report cleared from workspace memory; the selected source file was not changed.");
            set_controls(true);
            break;
        case Action::previous_page:
            if (page_index_ > 0U) --page_index_;
            refresh_findings();
            break;
        case Action::next_page:
            if (report_.has_value() && (page_index_ + 1U) * kFindingsPerPage < report_->findings.size()) {
                ++page_index_;
            }
            refresh_findings();
            break;
        }
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Input* image_path_{};
    Fl_Check_Button* show_values_{};
    Fl_Hold_Browser* findings_{};
    Fl_Multiline_Output* summary_{};
    Fl_Progress* progress_{};
    Fl_Box* status_{};
    Fl_Box* page_label_{};
    Fl_Button* choose_button_{};
    Fl_Button* inspect_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* previous_{};
    Fl_Button* next_{};
    std::vector<ActionContext*> contexts_;
    std::optional<provenance::AiProvenanceInspectorReport> report_;
    std::size_t page_index_{};
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    double progress_fraction_{};
    std::string progress_stage_;
    bool busy_{};
};

AiProvenanceInspectorWorkspace::AiProvenanceInspectorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

AiProvenanceInspectorWorkspace::~AiProvenanceInspectorWorkspace() = default;

} // namespace nudglet::desktop
