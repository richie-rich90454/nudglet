// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "pdf_structure_doctor_workspace.h"

#include "nudglet/diagnostics/pdf_structure_doctor.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace pdf = nudglet::diagnostics;

constexpr double kPollSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kWriteChunkBytes = 1U << 20U;
std::atomic<std::uint64_t> g_temporary_sequence{};

enum class Action { choose_input, inspect, cancel, choose_output, save_candidate };
struct ActionContext { void* owner{}; Action action{}; };

struct Completion {
    std::optional<pdf::PdfStructureDoctorReport> report;
    bool save_finished{};
    bool save_succeeded{};
    std::string status;
};

struct ReadResult {
    std::vector<std::byte> bytes;
    std::string error;
    [[nodiscard]] explicit operator bool() const noexcept { return error.empty(); }
};

[[nodiscard]] std::string safe_text(std::string_view text, std::size_t maximum = 600U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 12U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA9", "\\u2069"},
    }};
    std::string result;
    result.reserve(std::min(text.size(), maximum));
    std::size_t offset = 0U;
    while (offset < text.size() && result.size() < maximum) {
        bool escaped = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (text.size() - offset >= sequence.size() && text.substr(offset, sequence.size()) == sequence) {
                if (replacement.size() <= maximum - result.size()) result.append(replacement);
                offset += sequence.size();
                escaped = true;
                break;
            }
        }
        if (escaped) continue;
        const auto byte = static_cast<unsigned char>(text[offset++]);
        if (byte < 0x20U || byte == 0x7fU || byte == '@') {
            constexpr char digits[] = "0123456789ABCDEF";
            if (maximum - result.size() < 4U) break;
            result.append("\\x");
            result.push_back(digits[byte >> 4U]);
            result.push_back(digits[byte & 0x0fU]);
        } else {
            result.push_back(static_cast<char>(byte));
        }
    }
    if (offset < text.size() && maximum - result.size() >= 3U) result.append("...");
    return result;
}

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] std::optional<std::filesystem::path> utf8_path(std::string_view value) {
    try { return std::filesystem::u8path(value.begin(), value.end()); }
    catch (const std::exception&) { return std::nullopt; }
}

[[nodiscard]] bool path_is_remote_or_unclassified(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path();
    if (root.empty()) return true;
    const auto type = GetDriveTypeW(root.c_str());
    return type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_CDROM && type != DRIVE_RAMDISK;
#else
    // Portable C++ has no reliable way to distinguish a local POSIX path from a network mount.
    (void)path;
    return false;
#endif
}

[[nodiscard]] ReadResult read_local_file(const std::filesystem::path& path,
                                         std::size_t maximum_bytes,
                                         std::stop_token cancellation) {
    ReadResult result;
    if (path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
        result.error = "The selected path exceeds the 16 KiB path limit.";
        return result;
    }
    if (path_is_remote_or_unclassified(path)) {
        result.error = "Network and unclassified Windows drives are not opened; choose a local drive.";
        return result;
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        result.error = "The selected file could not be opened for local reading.";
        return result;
    }
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    LARGE_INTEGER size{};
    const bool ordinary_file = GetFileType(file) == FILE_TYPE_DISK &&
        GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) != 0 &&
        (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0U &&
        (attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0U && GetFileSizeEx(file, &size) != 0 &&
        size.QuadPart > 0;
    if (!ordinary_file || static_cast<unsigned long long>(size.QuadPart) > maximum_bytes) {
        CloseHandle(file);
        result.error = "Choose an ordinary nonempty PDF within the fixed input-byte limit.";
        return result;
    }
    result.bytes.reserve(static_cast<std::size_t>(size.QuadPart));
    std::array<std::byte, kReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            result.bytes.clear();
            result.error = "PDF inspection was canceled while reading the file.";
            return result;
        }
        DWORD count{};
        if (ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &count, nullptr) == 0) {
            CloseHandle(file);
            result.bytes.clear();
            result.error = "The selected PDF could not be read completely.";
            return result;
        }
        if (count == 0U) break;
        if (count > maximum_bytes - result.bytes.size()) {
            CloseHandle(file);
            result.bytes.clear();
            result.error = "The PDF grew beyond the fixed byte limit while it was read.";
            return result;
        }
        const auto* first = chunk.data();
        result.bytes.insert(result.bytes.end(), first, first + count);
    }
    CloseHandle(file);
#else
    const int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (file < 0) {
        result.error = "The selected file could not be opened without following its final path component.";
        return result;
    }
    struct stat information{};
    if (::fstat(file, &information) != 0 || !S_ISREG(information.st_mode) || information.st_size <= 0 ||
        static_cast<std::uintmax_t>(information.st_size) > maximum_bytes) {
        ::close(file);
        result.error = "Choose an ordinary nonempty PDF within the fixed input-byte limit.";
        return result;
    }
    result.bytes.reserve(static_cast<std::size_t>(information.st_size));
    std::array<std::byte, kReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(file);
            result.bytes.clear();
            result.error = "PDF inspection was canceled while reading the file.";
            return result;
        }
        const auto count = ::read(file, chunk.data(), chunk.size());
        if (count == 0) break;
        if (count < 0) {
            if (errno == EINTR) continue;
            ::close(file);
            result.bytes.clear();
            result.error = "The selected PDF could not be read completely.";
            return result;
        }
        const auto amount = static_cast<std::size_t>(count);
        if (amount > maximum_bytes - result.bytes.size()) {
            ::close(file);
            result.bytes.clear();
            result.error = "The PDF grew beyond the fixed byte limit while it was read.";
            return result;
        }
        result.bytes.insert(result.bytes.end(), chunk.begin(), chunk.begin() + count);
    }
    ::close(file);
#endif
    if (result.bytes.empty()) result.error = "The selected PDF is empty.";
    if (cancellation.stop_requested()) {
        result.bytes.clear();
        result.error = "PDF inspection was canceled after reading the file.";
    }
    return result;
}

[[nodiscard]] std::string finding_name(pdf::PdfStructureFindingKind kind) {
    switch (kind) {
    case pdf::PdfStructureFindingKind::broken_xref: return "Broken cross-reference table";
    case pdf::PdfStructureFindingKind::damaged_object_stream: return "Damaged object stream";
    case pdf::PdfStructureFindingKind::invalid_object_reference: return "Invalid object reference";
    case pdf::PdfStructureFindingKind::broken_trailer: return "Broken trailer or document root";
    case pdf::PdfStructureFindingKind::invalid_stream_length: return "Invalid stream length";
    case pdf::PdfStructureFindingKind::unsupported_version: return "Unsupported PDF version";
    case pdf::PdfStructureFindingKind::structural_inconsistency: return "Structural inconsistency";
    case pdf::PdfStructureFindingKind::parser_error: return "Parser error";
    }
    return "PDF structure finding";
}

[[nodiscard]] std::string repair_status_name(pdf::PdfStructureRepairStatus status) {
    switch (status) {
    case pdf::PdfStructureRepairStatus::not_requested: return "No rewrite candidate requested";
    case pdf::PdfStructureRepairStatus::no_repair_needed: return "No repair needed; completed checks found no eligible repair";
    case pdf::PdfStructureRepairStatus::unsupported: return "No candidate; the detected issues are not eligible for this conservative rewrite";
    case pdf::PdfStructureRepairStatus::candidate_ready: return "Candidate ready; qpdf independently reparsed the bounded rewrite";
    case pdf::PdfStructureRepairStatus::candidate_failed_validation: return "No candidate; the rewrite did not pass validation";
    case pdf::PdfStructureRepairStatus::candidate_output_limit_exceeded: return "No candidate; the rewritten output exceeded its hard byte limit";
    }
    return "Candidate status unavailable";
}

[[nodiscard]] std::string file_label(const std::filesystem::path& path) {
    try { return safe_text(path_to_utf8(path.filename()), 256U); }
    catch (const std::exception&) { return "[selected PDF]"; }
}

[[nodiscard]] std::string candidate_size(std::size_t bytes) {
    return std::to_string(bytes) + " bytes";
}

struct WriteResult { bool success{}; std::string message; };

[[nodiscard]] WriteResult write_verified_new_file(const std::filesystem::path& destination,
                                                  std::span<const std::byte> bytes,
                                                  std::stop_token cancellation) {
    if (bytes.empty() || bytes.size() > pdf::kPdfStructureDoctorMaximumOutputBytes) {
        return {false, "The candidate is empty or exceeds the 64 MiB output limit."};
    }
    if (destination.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes ||
        path_is_remote_or_unclassified(destination)) {
        return {false, "Choose a destination on a local drive with a path no longer than 16 KiB."};
    }
    auto extension = destination.extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char character) {
        return static_cast<char>(character >= 'A' && character <= 'Z' ? character + ('a' - 'A') : character);
    });
    if (extension != ".pdf" || destination.filename().empty()) {
        return {false, "Choose a new destination whose filename ends in .pdf."};
    }
    std::error_code error;
    const auto parent = destination.has_parent_path() ? destination.parent_path() : std::filesystem::path(".");
    if (!std::filesystem::is_directory(parent, error) || error) {
        return {false, "The destination folder does not exist or is not an ordinary accessible directory."};
    }
    if (cancellation.stop_requested()) return {false, "Saving the rewrite candidate was canceled before writing."};

    const auto stamp = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto sequence = g_temporary_sequence.fetch_add(1U, std::memory_order_relaxed);
    const auto temporary_name = "nudglet-pdf-structure-" + std::to_string(stamp) + "-" +
                                std::to_string(sequence) + ".tmp";
    const auto temporary = parent / std::filesystem::u8path(temporary_name);
    if (temporary.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
        return {false, "The destination folder path leaves too little room for a safe temporary filename."};
    }

#if defined(_WIN32)
    HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE | DELETE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {false, "A unique temporary candidate file could not be created."};
    bool published = false;
    std::string failure;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) { failure = "Saving was canceled before publication."; break; }
        const auto amount = static_cast<DWORD>(std::min(kWriteChunkBytes, bytes.size() - offset));
        DWORD written{};
        if (WriteFile(file, bytes.data() + offset, amount, &written, nullptr) == 0 || written != amount) {
            failure = "The candidate could not be written completely.";
            break;
        }
        offset += written;
    }
    if (failure.empty() && FlushFileBuffers(file) == 0) failure = "The candidate could not be flushed to storage.";
    if (failure.empty() && cancellation.stop_requested()) failure = "Saving was canceled before publication.";
    if (failure.empty()) {
        if (MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH) == 0) {
            failure = GetLastError() == ERROR_ALREADY_EXISTS || GetLastError() == ERROR_FILE_EXISTS
                ? "The destination already exists; no file was replaced. Choose a new filename."
                : "The candidate could not be published at the selected destination.";
        } else published = true;
    }
    if (!published) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        (void)SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    }
    CloseHandle(file);
    if (!published) return {false, std::move(failure)};
#else
    const int directory = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) return {false, "The destination directory could not be opened safely."};
    const auto temp_name = temporary.filename();
    const int file = ::openat(directory, temp_name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                              S_IRUSR | S_IWUSR);
    if (file < 0) {
        ::close(directory);
        return {false, "A unique temporary candidate file could not be created."};
    }
    bool published = false;
    std::string failure;
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (cancellation.stop_requested()) { failure = "Saving was canceled before publication."; break; }
        const auto amount = std::min(kWriteChunkBytes, bytes.size() - offset);
        const auto written = ::write(file, bytes.data() + offset, amount);
        if (written < 0) {
            if (errno == EINTR) continue;
            failure = "The candidate could not be written completely.";
            break;
        }
        if (written == 0) { failure = "The candidate could not be written completely."; break; }
        offset += static_cast<std::size_t>(written);
    }
    if (failure.empty() && ::fsync(file) != 0) failure = "The candidate could not be flushed to storage.";
    if (failure.empty() && cancellation.stop_requested()) failure = "Saving was canceled before publication.";
    if (failure.empty()) {
        if (::linkat(directory, temp_name.c_str(), directory,
                     destination.filename().c_str(), 0) != 0) {
            failure = errno == EEXIST
                ? "The destination already exists; no file was replaced. Choose a new filename."
                : "The candidate could not be published at the selected destination.";
        } else published = true;
    }
    if (published) {
        (void)::unlinkat(directory, temp_name.c_str(), 0);
        (void)::fsync(directory);
    } else {
        struct stat opened{};
        struct stat named{};
        if (::fstat(file, &opened) == 0 && ::fstatat(directory, temp_name.c_str(), &named, AT_SYMLINK_NOFOLLOW) == 0 &&
            opened.st_dev == named.st_dev && opened.st_ino == named.st_ino) {
            (void)::unlinkat(directory, temp_name.c_str(), 0);
        }
    }
    ::close(file);
    ::close(directory);
    if (!published) return {false, std::move(failure)};
#endif

    if (cancellation.stop_requested()) {
        return {false, "The candidate was created, but cancellation arrived before readback verification. The new file was not overwritten."};
    }
    auto readback = read_local_file(destination, pdf::kPdfStructureDoctorMaximumOutputBytes, {});
    if (!readback) {
        return {false, "The new candidate file was created but could not be read back for verification."};
    }
    if (readback.bytes.size() != bytes.size() || !std::equal(readback.bytes.begin(), readback.bytes.end(), bytes.begin())) {
        return {false, "The new candidate file was created, but readback did not match the verified candidate bytes."};
    }
    return {true, "The candidate was written to a new file, flushed, and read back byte-for-byte."};
}

} // namespace

class PdfStructureDoctorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }
    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) { worker_.request_stop(); worker_.join(); }
        for (auto* context : contexts_) delete context;
        if (page_ != nullptr && parent_ != nullptr) { parent_->remove(page_); delete page_; }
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
            if (self->completion_) { completed = std::move(self->completion_); self->completion_.reset(); }
        }
        if (completed) {
            if (self->worker_.joinable()) self->worker_.join();
            self->busy_ = false;
            self->set_controls(true);
            self->set_status(completed->status);
            if (completed->report) self->apply_report(std::move(*completed->report));
            if (completed->save_finished) {
                self->save_status_->value(safe_text(completed->status, 900U).c_str());
                self->save_status_->redraw();
                if (completed->save_succeeded) self->review_acknowledged_ = false;
                self->update_save_controls();
            }
        }
        if (self->busy_) Fl::repeat_timeout(kPollSeconds, poll_callback, self);
    }

private:
    void build_ui() {
        const int x = parent_->x(), y = parent_->y(), width = parent_->w(), height = parent_->h();
        const int left = x + 14, full = std::max(140, width - 28);
        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "PDF Structure Doctor");
        page_->begin();
        auto* title = new Fl_Box(left, y + 8, full, 28, "PDF Structure Doctor");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); title->labelfont(FL_BOLD); title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 37, full, 47,
            "Inspect a local PDF for bounded trailer, cross-reference, reference, object-stream, and stream-length issues. qpdf checks are useful structural diagnostics, not a complete ISO 32000 conformance audit.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); intro->labelsize(12);
        input_ = new Fl_Input(left + 92, y + 89, std::max(80, full - 204), 28, "Local PDF");
        input_->align(FL_ALIGN_LEFT); input_->maximum_size(static_cast<int>(kMaximumPathBytes));
        choose_input_ = add_button(left + full - 104, y + 89, 104, "Choose PDF…", Action::choose_input);
        prepare_candidate_ = new Fl_Check_Button(left, y + 121, full, 26,
            "Prepare an eligible conservative qpdf rewrite candidate for review");
        prepare_candidate_->tooltip("Only bounded cross-reference or stream-length recovery candidates are eligible. Saving is a separate reviewed action.");
        inspect_ = add_button(left, y + 153, 150, "Inspect PDF", Action::inspect, true);
        cancel_ = add_button(left + 158, y + 153, 86, "Cancel", Action::cancel);
        cancel_->deactivate();
        status_ = new Fl_Box(left + 252, y + 153, std::max(100, full - 252), 34, "Choose one local PDF, up to 32 MiB.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); status_->labelsize(11);

        const int tabs_y = y + 194;
        const int tabs_height = std::max(170, height - 205);
        workspace_tabs_ = new Fl_Tabs(left, tabs_y, full, tabs_height);
        workspace_tabs_->begin();
        report_tab_ = new Fl_Group(left, tabs_y + 23, full, tabs_height - 23, "Inspection report");
        report_tab_->begin();
        auto* findings_label = new Fl_Box(left + 10, tabs_y + 29, full - 20, 22,
            "Findings — parser messages are hidden; rows show type, severity, and explicit object IDs only");
        findings_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); findings_label->labelfont(FL_BOLD);
        findings_ = new Fl_Browser(left + 10, tabs_y + 54, full - 20, std::max(72, tabs_height - 169));
        findings_->textsize(11);
        summary_ = new Fl_Multiline_Output(left + 10, tabs_y + tabs_height - 105, full - 20, 82, "Inspection coverage");
        summary_->align(FL_ALIGN_TOP_LEFT); summary_->value("No PDF has been inspected.");
        report_tab_->end();
        repair_tab_ = new Fl_Group(left, tabs_y + 23, full, tabs_height - 23, "Repair candidate");
        repair_tab_->begin();
        candidate_status_ = new Fl_Box(left + 12, tabs_y + 31, full - 24, 44, "No rewrite candidate is available.");
        candidate_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); candidate_status_->labelfont(FL_BOLD);
        auto* candidate_help = new Fl_Box(left + 12, tabs_y + 80, full - 24, 82,
            "The candidate is a qpdf rewrite for narrowly eligible cross-reference or stream-length recovery. It is not an in-place edit, and you can choose whether to save it. Rewriting changes PDF bytes and can invalidate digital signatures or affect features outside these checks.");
        candidate_help->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); candidate_help->labelsize(11);
        output_ = new Fl_Input(left + 92, tabs_y + 172, std::max(80, full - 204), 28, "New PDF");
        output_->align(FL_ALIGN_LEFT); output_->maximum_size(static_cast<int>(kMaximumPathBytes));
        choose_output_ = add_button(left + full - 104, tabs_y + 172, 104, "Choose path…", Action::choose_output);
        review_ = new Fl_Check_Button(left + 12, tabs_y + 207, full - 24, 42,
            "I reviewed the findings and accept this qpdf rewrite candidate for a new output file");
        review_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        save_candidate_ = add_button(left + 12, tabs_y + 256, 200, "Save verified new PDF", Action::save_candidate, true);
        save_status_ = new Fl_Multiline_Output(left + 224, tabs_y + 256, std::max(100, full - 248), 66, "Output status");
        save_status_->align(FL_ALIGN_TOP_LEFT); save_status_->value("Saving is available only for a ready candidate after review acknowledgment.");
        auto* output_limit = new Fl_Box(left + 12, tabs_y + 330, full - 24, 38,
            "Output cap: 64 MiB. The destination is created exclusively; existing files are never replaced. Readback must match the core-validated candidate byte-for-byte.");
        output_limit->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); output_limit->labelsize(10);
        repair_tab_->end();
        workspace_tabs_->end();
        page_->end(); parent_->end();

        input_->callback(changed_callback, this);
        prepare_candidate_->callback(changed_callback, this);
        output_->callback(output_changed_callback, this);
        review_->callback(review_callback, this);
        findings_->deactivate();
        set_controls(true);
        clear_report("No PDF has been inspected.");
        update_save_controls();
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 30, label); button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        auto* context = new ActionContext{this, action}; contexts_.push_back(context);
        button->callback(action_callback, context);
        return button;
    }

    static void changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->review_acknowledged_ = false;
        self->clear_report("Inputs changed. Inspect the selected PDF again to replace the previous report.");
        self->set_status("Inputs changed; the previous report and any candidate were cleared.");
        self->update_save_controls();
    }
    static void output_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->update_save_controls();
    }
    static void review_callback(Fl_Widget* widget, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->review_acknowledged_ = static_cast<Fl_Check_Button*>(widget)->value() != 0;
        self->update_save_controls();
    }

    void set_status(std::string_view text) {
        const auto value = "Status: " + safe_text(text, 260U);
        status_->copy_label(value.c_str());
    }
    void set_controls(bool active) {
        for (auto* widget : {static_cast<Fl_Widget*>(input_), static_cast<Fl_Widget*>(choose_input_),
                             static_cast<Fl_Widget*>(prepare_candidate_), static_cast<Fl_Widget*>(inspect_),
                             static_cast<Fl_Widget*>(findings_), static_cast<Fl_Widget*>(output_),
                             static_cast<Fl_Widget*>(choose_output_)}) {
            if (active) widget->activate(); else widget->deactivate();
        }
        if (active) cancel_->deactivate(); else cancel_->activate();
        if (active) review_->activate(); else review_->deactivate();
        if (active) update_save_controls(); else save_candidate_->deactivate();
        if (!active) { input_->deactivate(); choose_input_->deactivate(); prepare_candidate_->deactivate(); inspect_->deactivate(); choose_output_->deactivate(); output_->deactivate(); }
    }
    void update_save_controls() {
        const bool ready = candidate_ != nullptr && !candidate_->empty() && report_.has_value() &&
                           report_->repair_status == pdf::PdfStructureRepairStatus::candidate_ready;
        const bool has_output = output_->value() != nullptr && output_->value()[0] != '\0';
        if (ready) review_->activate(); else { review_->value(0); review_acknowledged_ = false; review_->deactivate(); }
        if (!busy_ && ready && review_acknowledged_ && has_output) save_candidate_->activate();
        else save_candidate_->deactivate();
        if (!ready) choose_output_->deactivate();
        else if (!busy_) choose_output_->activate();
    }

    void choose_input() {
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose one local PDF to inspect");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.options(0);
        chooser.filter("PDF documents\t*.pdf\nAll files\t*");
        if (chooser.show() != 0 || chooser.filename() == nullptr) return;
        const std::string selected(chooser.filename());
        if (selected.empty() || selected.size() > kMaximumPathBytes) {
            set_status("The chosen path is empty or exceeds 16 KiB.");
            return;
        }
        input_->value(selected.c_str());
        review_acknowledged_ = false;
        clear_report("The selected PDF changed. Run Inspect PDF to produce a fresh report.");
        set_status("One PDF selected. Its basename may appear in this workspace; no file is uploaded.");
        update_save_controls();
    }
    void choose_output() {
        if (!candidate_) { set_status("No ready candidate is available to save."); return; }
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose a new PDF destination; existing files are never overwritten");
        chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
        chooser.options(0);
        chooser.filter("PDF documents\t*.pdf");
        if (chooser.show() != 0 || chooser.filename() == nullptr) return;
        const std::string selected(chooser.filename());
        if (selected.empty() || selected.size() > kMaximumPathBytes) {
            set_status("The chosen output path is empty or exceeds 16 KiB.");
            return;
        }
        output_->value(selected.c_str());
        save_status_->value("Review the findings and candidate limits, then acknowledge the checkbox before saving.");
        update_save_controls();
    }
    [[nodiscard]] std::optional<std::filesystem::path> selected_path(const Fl_Input& input) {
        const char* raw = input.value();
        if (raw == nullptr || raw[0] == '\0') return std::nullopt;
        return utf8_path(raw);
    }

    void inspect() {
        const auto path = selected_path(*input_);
        if (!path) { set_status("Choose a local PDF to inspect."); return; }
        pdf::PdfStructureDoctorOptions options;
        options.prepare_repair_candidate = prepare_candidate_->value() != 0;
        clear_report("Inspection is running; no PDF changes are made by this operation.");
        const auto basename = file_label(*path);
        launch([path = *path, options, basename](std::stop_token token) {
            auto input = read_local_file(path, pdf::kPdfStructureDoctorMaximumInputBytes, token);
            if (!input) return Completion{{}, false, false, input.error};
            if (token.stop_requested()) return Completion{{}, false, false, "PDF inspection was canceled before structural analysis."};
            auto result = pdf::inspect_pdf_structure(input.bytes, options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                if (error->code == nudglet::OperationErrorCode::cancelled)
                    return Completion{{}, false, false, "PDF inspection was canceled. No partial report is shown."};
                return Completion{{}, false, false, "PDF inspection could not complete. The source was not changed."};
            }
            auto report = std::get<pdf::PdfStructureDoctorReport>(std::move(result));
            const auto status = "Inspection completed for " + basename + ". Review coverage, findings, and any candidate status.";
            return Completion{std::move(report), false, false, status};
        }, "Reading the local PDF and running bounded qpdf structure checks…");
    }

    void save_candidate() {
        if (!candidate_ || !report_ || report_->repair_status != pdf::PdfStructureRepairStatus::candidate_ready ||
            !review_acknowledged_) {
            set_status("A ready candidate and explicit review acknowledgment are required before saving.");
            return;
        }
        const auto destination = selected_path(*output_);
        if (!destination) { set_status("Choose a new local .pdf output path."); return; }
        const auto bytes = candidate_;
        launch([destination = *destination, bytes](std::stop_token token) {
            const auto result = write_verified_new_file(destination, *bytes, token);
            return Completion{{}, true, result.success, result.message};
        }, "Writing the candidate to a new exclusive temporary file, then verifying readback…");
    }

    template <typename Work>
    void launch(Work work, std::string_view message) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        { std::lock_guard lock(mutex_); completion_.reset(); }
        busy_ = true;
        set_controls(false);
        set_status(message);
        worker_ = std::jthread([this, work = std::move(work)](std::stop_token token) mutable {
            Completion result;
            try { result = work(token); }
            catch (const std::exception&) { result = {{}, false, false, "The PDF operation ended after an internal processing error."}; }
            catch (...) { result = {{}, false, false, "The PDF operation ended after an internal processing error."}; }
            { std::lock_guard lock(mutex_); completion_ = std::move(result); }
        });
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void perform(Action action) {
        switch (action) {
        case Action::choose_input: choose_input(); break;
        case Action::inspect: inspect(); break;
        case Action::cancel:
            if (worker_.joinable()) { worker_.request_stop(); set_status("Cancellation requested. Active qpdf library calls finish before cancellation is observed."); }
            break;
        case Action::choose_output: choose_output(); break;
        case Action::save_candidate: save_candidate(); break;
        }
    }

    void clear_report(std::string_view message) {
        report_.reset(); candidate_.reset();
        findings_->clear();
        findings_->add("No inspection findings are loaded.");
        summary_->value(safe_text(message, 4'000U).c_str());
        candidate_status_->copy_label("No rewrite candidate is available.");
        save_status_->value("Saving is available only for a ready candidate after review acknowledgment.");
        review_->value(0); review_acknowledged_ = false;
        update_save_controls();
    }

    void apply_report(pdf::PdfStructureDoctorReport report) {
        if (!report.repair_candidate_pdf.empty()) {
            candidate_ = std::make_shared<const std::vector<std::byte>>(std::move(report.repair_candidate_pdf));
        } else candidate_.reset();
        report_ = std::move(report);
        const auto& value = *report_;
        std::string summary;
        summary.append("Input: ").append(std::to_string(value.input_bytes)).append(" bytes");
        summary.append("\nPDF version: ").append(safe_text(value.pdf_version, 20U));
        summary.append("\nObjects: ").append(std::to_string(value.enumerated_object_count)).append(" enumerated / ")
            .append(std::to_string(value.indexed_object_count)).append(" indexed; ")
            .append(std::to_string(value.stream_object_count)).append(" streams, ")
            .append(std::to_string(value.object_stream_count)).append(" object streams");
        summary.append("\nCoverage: parse ").append(value.parsing_completed ? "complete" : "incomplete")
            .append(", trailer ").append(value.trailer_checked ? "checked" : "not checked")
            .append(", references ").append(value.references_checked ? "checked" : "incomplete")
            .append(", object streams ").append(value.object_streams_checked ? "checked" : "incomplete")
            .append(", stream lengths ").append(value.stream_length_fields_checked ? "checked" : "incomplete");
        summary.append("\nqpdf structure checks: ").append(value.qpdf_structure_checks_complete ? "complete" : "incomplete")
            .append("; qpdf warnings: ").append(std::to_string(value.qpdf_warning_count));
        if (value.findings_truncated) summary.append("; findings truncated");
        if (value.messages_truncated) summary.append("; parser messages truncated");
        if (value.unsupported_pdf_version) summary.append("\nThis PDF version is outside the supported inspection range.");
        summary.append("\nLimits: qpdf recovery warnings are evidence, not proof all defects were found. Raw parser messages and metadata values are hidden. This is not a complete ISO 32000 conformance audit.");
        summary_->value(safe_text(summary, 4'000U).c_str());

        findings_->clear();
        for (const auto& finding : value.findings) {
            std::string row = "[";
            row.append(safe_text(pdf::to_string(finding.severity), 24U)).append("] ")
                .append(finding_name(finding.kind));
            if (finding.object_number != 0U) row.append(" — object ").append(std::to_string(finding.object_number));
            findings_->add(row.c_str());
        }
        if (value.findings.empty()) findings_->add("No findings reported by the completed checks.");
        const auto candidate_text = repair_status_name(value.repair_status) +
            (candidate_ ? " (" + candidate_size(candidate_->size()) + ")" : std::string{});
        candidate_status_->copy_label(safe_text(candidate_text, 700U).c_str());
        workspace_tabs_->value(report_tab_);
        update_save_controls();
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Tabs* workspace_tabs_{};
    Fl_Group* report_tab_{};
    Fl_Group* repair_tab_{};
    Fl_Input* input_{};
    Fl_Input* output_{};
    Fl_Button* choose_input_{};
    Fl_Button* inspect_{};
    Fl_Button* cancel_{};
    Fl_Button* choose_output_{};
    Fl_Button* save_candidate_{};
    Fl_Check_Button* prepare_candidate_{};
    Fl_Check_Button* review_{};
    Fl_Box* status_{};
    Fl_Box* candidate_status_{};
    Fl_Browser* findings_{};
    Fl_Multiline_Output* summary_{};
    Fl_Multiline_Output* save_status_{};
    std::vector<ActionContext*> contexts_;
    std::optional<pdf::PdfStructureDoctorReport> report_;
    std::shared_ptr<const std::vector<std::byte>> candidate_;
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
    bool review_acknowledged_{};
};

PdfStructureDoctorWorkspace::PdfStructureDoctorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}
PdfStructureDoctorWorkspace::~PdfStructureDoctorWorkspace() = default;

} // namespace nudglet::desktop
