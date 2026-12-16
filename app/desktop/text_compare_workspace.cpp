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

#include "text_compare_workspace.h"

#include "nudglet/diagnostics/text_compare.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <system_error>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace tc = nudglet::diagnostics;
constexpr double kPollSeconds = 0.10;
constexpr std::size_t kInputLimit = tc::kTextCompareMaximumInputBytes;
constexpr std::size_t kReportLimit = 1U << 20U;
constexpr std::size_t kSelectionLimit = 64U << 10U;
constexpr std::size_t kPathLimit = 16U << 10U;
constexpr std::size_t kExcerptLimit = 120U;

enum class Action {
    load_original, load_revision, load_base, load_local, load_incoming,
    compare, selective_preview, accept_all, reject_all, export_compare, copy_compare,
    merge_three_way, export_three_way, copy_three_way, cancel,
    compare_input_changed, three_way_input_changed, selection_changed,
    compare_option_changed, three_way_option_changed, three_way_ack_changed,
    three_way_preview_changed
};
struct ActionContext { void* owner{}; Action action{}; };
struct Completion {
    enum class Kind { none, load, compare, preview, three_way, export_compare, export_three_way };
    Kind kind{Kind::none};
    std::string status, report, preview, loaded_text;
    std::filesystem::path loaded_path;
    std::optional<tc::TextCompareReport> comparison;
    std::optional<tc::TextThreeWayMergeReport> merge;
    std::size_t load_slot{};
    bool load_is_three_way{};
    bool succeeded{};
};
using ReadResult = std::variant<std::string, nudglet::OperationError>;
using IdResult = std::variant<std::vector<std::size_t>, std::string>;

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto& native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::optional<std::filesystem::path> choose_path(bool output, std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title(output ? "Export reviewed text to a new file" : "Open a local UTF-8 text file");
    chooser.type(output ? Fl_Native_File_Chooser::BROWSE_SAVE_FILE
                        : Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("Text files\t*.{txt,md,markdown,csv,json,xml,html,log}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local file picker could not open.";
        return std::nullopt;
    }
    const char* name = chooser.filename();
    if (name == nullptr || name[0] == '\0') return std::nullopt;
    const std::string selected(name);
    if (selected.size() > kPathLimit) {
        error = "The selected path exceeds the supported path limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(selected);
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

[[nodiscard]] bool displayable_utf8(std::string_view text) noexcept {
    std::size_t i = 0U;
    while (i < text.size()) {
        const auto lead = static_cast<std::uint8_t>(text[i]);
        if (lead == 0U) return false;
        if (lead <= 0x7fU) { ++i; continue; }
        std::size_t length = 0U;
        std::uint8_t low = 0x80U, high = 0xbfU;
        if (lead >= 0xc2U && lead <= 0xdfU) length = 2U;
        else if (lead >= 0xe0U && lead <= 0xefU) {
            length = 3U;
            if (lead == 0xe0U) low = 0xa0U;
            if (lead == 0xedU) high = 0x9fU;
        } else if (lead >= 0xf0U && lead <= 0xf4U) {
            length = 4U;
            if (lead == 0xf0U) low = 0x90U;
            if (lead == 0xf4U) high = 0x8fU;
        } else return false;
        if (length > text.size() - i) return false;
        const auto second = static_cast<std::uint8_t>(text[i + 1U]);
        if (second < low || second > high) return false;
        for (std::size_t j = 2U; j < length; ++j) {
            const auto byte = static_cast<std::uint8_t>(text[i + j]);
            if (byte < 0x80U || byte > 0xbfU) return false;
        }
        i += length;
    }
    return true;
}

[[nodiscard]] ReadResult read_bounded_text(const std::filesystem::path& path,
                                           std::stop_token stop) {
    if (stop.stop_requested())
        return nudglet::OperationError{nudglet::OperationErrorCode::cancelled, "Text loading was canceled."};
    if (is_remote_path(path))
        return nudglet::OperationError{nudglet::OperationErrorCode::unsupported,
                                       "Network paths are not opened by this workspace."};
    std::string bytes;
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT |
                                  FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                       "Could not open the selected text file."};
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileInformationByHandle(file, &info) == 0 ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0U) {
        CloseHandle(file);
        return nudglet::OperationError{nudglet::OperationErrorCode::unsupported,
                                       "The input must be a regular file, not a directory or reparse point."};
    }
    ULARGE_INTEGER size{};
    size.HighPart = info.nFileSizeHigh;
    size.LowPart = info.nFileSizeLow;
    if (size.QuadPart > kInputLimit) {
        CloseHandle(file);
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "Each text input is limited to 1 MiB."};
    }
    bytes.resize(static_cast<std::size_t>(size.QuadPart));
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (stop.stop_requested()) {
            CloseHandle(file);
            return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                           "Text loading was canceled."};
        }
        const auto request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD received = 0U;
        if (ReadFile(file, bytes.data() + offset, request, &received, nullptr) == 0 || received == 0U) {
            CloseHandle(file);
            return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                           "Could not read the complete selected text file."};
        }
        offset += static_cast<std::size_t>(received);
    }
    char extra{};
    DWORD extra_read = 0U;
    const bool grew = ReadFile(file, &extra, 1U, &extra_read, nullptr) != 0 && extra_read != 0U;
    CloseHandle(file);
    if (grew)
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "The file grew past the 1 MiB limit while it was being read."};
#else
    int flags = O_RDONLY;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int file = ::open(path.c_str(), flags);
    if (file < 0)
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                       "Could not open the selected text file without following a symbolic link."};
    struct stat info {};
    if (::fstat(file, &info) != 0 || !S_ISREG(info.st_mode)) {
        (void)::close(file);
        return nudglet::OperationError{nudglet::OperationErrorCode::unsupported,
                                       "The selected input must be a regular file."};
    }
    if (info.st_size < 0 || static_cast<std::uintmax_t>(info.st_size) > kInputLimit) {
        (void)::close(file);
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "Each text input is limited to 1 MiB."};
    }
    bytes.resize(static_cast<std::size_t>(info.st_size));
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        if (stop.stop_requested()) {
            (void)::close(file);
            return nudglet::OperationError{nudglet::OperationErrorCode::cancelled, "Text loading was canceled."};
        }
        const auto count = ::read(file, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            (void)::close(file);
            return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                           "Could not read the complete selected text file."};
        }
        offset += static_cast<std::size_t>(count);
    }
    char extra{};
    ssize_t extra_read = 0;
    do { extra_read = ::read(file, &extra, 1U); } while (extra_read < 0 && errno == EINTR);
    (void)::close(file);
    if (extra_read > 0)
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "The file grew past the 1 MiB limit while it was being read."};
#endif
    if (!displayable_utf8(bytes))
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "Text files must contain valid displayable UTF-8 without NUL bytes."};
    return bytes;
}

[[nodiscard]] std::optional<std::string> write_new_text(
    const std::filesystem::path& path, std::string_view bytes,
    const std::vector<std::filesystem::path>& sources, std::stop_token stop) {
    if (stop.stop_requested()) return "Export was canceled before a new file was created.";
    if (path.filename().empty() || is_remote_path(path))
        return "Choose a local output filename; network paths are not supported.";
    std::error_code ec;
    for (const auto& source : sources) {
        if (source.empty()) continue;
        ec.clear();
        if (std::filesystem::equivalent(source, path, ec))
            return "The output path must differ from every selected source file.";
        if (ec && ec != std::errc::no_such_file_or_directory && ec != std::errc::file_exists)
            return "Could not safely compare the output path with the selected sources.";
    }
    const auto parent = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
    ec.clear();
    if (!std::filesystem::is_directory(parent, ec) || ec)
        return "The output directory must already exist.";
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS
                   ? "The output path already exists; choose a new filename."
                   : "Could not create the new output file.";
    bool ok = true;
    std::size_t offset = 0U;
    while (ok && offset < bytes.size()) {
        if (stop.stop_requested()) { ok = false; break; }
        const auto request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD count = 0U;
        if (WriteFile(file, bytes.data() + offset, request, &count, nullptr) == 0 || count != request) {
            ok = false;
            break;
        }
        offset += static_cast<std::size_t>(count);
    }
    if (ok && stop.stop_requested()) ok = false;
    if (ok && FlushFileBuffers(file) == 0) ok = false;
    if (CloseHandle(file) == 0) ok = false;
    if (!ok) {
        (void)DeleteFileW(path.c_str());
        return stop.stop_requested() ? "Export was canceled; the incomplete new file was removed."
                                     : "The complete result could not be written; the incomplete file was removed.";
    }
#else
    int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int file = ::open(path.c_str(), flags, S_IRUSR | S_IWUSR);
    if (file < 0)
        return errno == EEXIST ? "The output path already exists; choose a new filename."
                               : "Could not create the new output file.";
    bool ok = true;
    std::size_t offset = 0U;
    while (ok && offset < bytes.size()) {
        if (stop.stop_requested()) { ok = false; break; }
        const auto count = ::write(file, bytes.data() + offset, bytes.size() - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) { ok = false; break; }
        offset += static_cast<std::size_t>(count);
    }
    if (ok && stop.stop_requested()) ok = false;
    if (ok && ::fsync(file) != 0) ok = false;
    if (::close(file) != 0) ok = false;
    if (!ok) {
        (void)::unlink(path.c_str());
        return stop.stop_requested() ? "Export was canceled; the incomplete new file was removed."
                                     : "The complete result could not be written; the incomplete file was removed.";
    }
#endif
    return std::nullopt;
}

[[nodiscard]] std::string excerpt(std::string_view text) {
    std::string result;
    result.reserve(kExcerptLimit + 8U);
    std::size_t pos = 0U;
    bool clipped = false;
    while (pos < text.size()) {
        const auto byte = static_cast<std::uint8_t>(text[pos]);
        if (byte == '\n' || byte == '\r' || byte == '\t') {
            const auto escaped = byte == '\n' ? "\\n" : byte == '\r' ? "\\r" : "\\t";
            if (result.size() + 2U > kExcerptLimit) { clipped = true; break; }
            result.append(escaped);
            ++pos;
        } else if (byte < 0x20U || byte == 0x7fU) {
            constexpr char hex[] = "0123456789ABCDEF";
            if (result.size() + 4U > kExcerptLimit) { clipped = true; break; }
            result.append("\\x");
            result.push_back(hex[(byte >> 4U) & 15U]);
            result.push_back(hex[byte & 15U]);
            ++pos;
        } else {
            const std::size_t width = byte >= 0xf0U ? 4U : byte >= 0xe0U ? 3U : byte >= 0xc0U ? 2U : 1U;
            if (width > text.size() - pos || result.size() + width > kExcerptLimit) {
                clipped = true;
                break;
            }
            result.append(text.substr(pos, width));
            pos += width;
        }
    }
    if (pos < text.size()) clipped = true;
    if (clipped) result.append("…");
    return result;
}

void append_bounded(std::string& target, std::string_view text, bool& clipped) {
    if (clipped) return;
    if (text.size() > kReportLimit - std::min(target.size(), kReportLimit)) {
        constexpr std::string_view marker = "\n[Additional rows hidden to keep this report within 1 MiB.]\n";
        if (target.size() + marker.size() <= kReportLimit) target.append(marker);
        clipped = true;
    } else target.append(text);
}

[[nodiscard]] std::string format_comparison(const tc::TextCompareReport& report) {
    std::string result;
    bool clipped = false;
    std::ostringstream summary;
    summary << "Granularity: " << tc::to_string(report.granularity) << "\nOriginal: "
            << report.original_bytes << " bytes; revision: " << report.revision_bytes
            << " bytes\nChanges: " << report.changes.size() << "; groups: " << report.group_count
            << "\nOffsets are zero-based UTF-8 byte offsets. Excerpts escape line breaks and controls."
            << "\nSelect IDs or ranges, for example 2,4-6. Group IDs can also be accepted.\n";
    append_bounded(result, summary.str(), clipped);
    for (const auto& change : report.changes) {
        std::ostringstream row;
        row << "\nChange " << change.id << " | group " << change.group_id << " | "
            << tc::to_string(change.kind) << "\n  Original bytes " << change.original_offset << ".."
            << change.original_offset + change.original_length << ": "
            << (change.original_text.empty() ? "[empty]" : "\"" + excerpt(change.original_text) + "\"")
            << "\n  Revision bytes " << change.revision_offset << ".."
            << change.revision_offset + change.revision_length << ": "
            << (change.revision_text.empty() ? "[empty]" : "\"" + excerpt(change.revision_text) + "\"")
            << "\n";
        append_bounded(result, row.str(), clipped);
        if (clipped) break;
    }
    return result;
}

[[nodiscard]] std::string format_merge(const tc::TextThreeWayMergeReport& report,
                                       std::size_t base_bytes, std::size_t local_bytes,
                                       std::size_t incoming_bytes) {
    std::string result;
    bool clipped = false;
    std::ostringstream summary;
    summary << "Base: " << base_bytes << " bytes; local: " << local_bytes << " bytes; incoming: "
            << incoming_bytes << " bytes\nApplied local changes: " << report.applied_local_change_count
            << "; applied incoming changes: " << report.applied_incoming_change_count
            << "; Conflicts: " << report.conflicts.size()
            << "\nNon-conflicting changes are in the preview. Base text remains in conflict spans until you edit it.\n";
    append_bounded(result, summary.str(), clipped);
    for (std::size_t i = 0U; i < report.conflicts.size(); ++i) {
        const auto& conflict = report.conflicts[i];
        std::ostringstream row;
        row << "\nConflict " << i + 1U << " | base bytes " << conflict.original_offset << ".."
            << conflict.original_offset + conflict.original_length << "\n  Base: "
            << (conflict.original_text.empty() ? "[empty]" : "\"" + excerpt(conflict.original_text) + "\"")
            << "\n  Local change " << conflict.local_change_id << ": "
            << (conflict.local_text.empty() ? "[empty]" : "\"" + excerpt(conflict.local_text) + "\"")
            << "\n  Incoming change " << conflict.incoming_change_id << ": "
            << (conflict.incoming_text.empty() ? "[empty]" : "\"" + excerpt(conflict.incoming_text) + "\"")
            << "\n";
        append_bounded(result, row.str(), clipped);
        if (clipped) break;
    }
    return result;
}

[[nodiscard]] IdResult parse_ids(std::string_view input, std::size_t maximum,
                                 std::string_view label) {
    std::vector<std::size_t> ids;
    if (input.empty()) return ids;
    if (input.size() > kSelectionLimit) return std::string(label) + " exceeds the 64 KiB limit.";
    auto number = [](std::string_view token, std::size_t& value) {
        if (token.empty()) return false;
        const auto [end, error] = std::from_chars(token.data(), token.data() + token.size(), value);
        return error == std::errc{} && end == token.data() + token.size();
    };
    std::size_t pos = 0U;
    while (pos < input.size()) {
        while (pos < input.size() && (input[pos] == ',' || input[pos] == ' ' || input[pos] == '\t')) ++pos;
        if (pos == input.size()) break;
        const auto start = pos;
        while (pos < input.size() && input[pos] != ',' && input[pos] != ' ' && input[pos] != '\t') ++pos;
        const auto item = input.substr(start, pos - start);
        const auto dash = item.find('-');
        std::size_t first = 0U, last = 0U;
        if (dash == std::string_view::npos) {
            if (!number(item, first)) return std::string(label) + " must contain IDs or ranges such as 2,4-6.";
            last = first;
        } else if (item.find('-', dash + 1U) != std::string_view::npos ||
                   !number(item.substr(0U, dash), first) || !number(item.substr(dash + 1U), last)) {
            return std::string(label) + " must contain IDs or ranges such as 2,4-6.";
        }
        if (first == 0U || last < first || last > maximum)
            return std::string(label) + " contains an ID outside the available 1-" +
                   std::to_string(maximum) + " range.";
        if (last - first + 1U > tc::kTextCompareMaximumChanges -
                                       std::min(ids.size(), tc::kTextCompareMaximumChanges))
            return std::string(label) + " selects more than 10,000 IDs.";
        for (std::size_t id = first; id <= last; ++id) ids.push_back(id);
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    return ids;
}

[[nodiscard]] std::string_view input_value(const Fl_Input* input) {
    return input == nullptr || input->value() == nullptr ? std::string_view{} : std::string_view(input->value());
}

void label(Fl_Box* box, std::string_view text) {
    if (box != nullptr) box->copy_label(std::string(text).c_str());
}

Fl_Box* caption(int x, int y, int width, const char* text) {
    auto* box = new Fl_Box(x, y, width, 20, text);
    box->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    box->labelfont(FL_HELVETICA_BOLD);
    box->labelsize(12);
    return box;
}

Fl_Button* button(int x, int y, int width, const char* text, bool primary = false) {
    auto* result = new Fl_Button(x, y, width, 34, text);
    result->labelsize(12);
    if (primary) result->labelfont(FL_HELVETICA_BOLD);
    return result;
}

Fl_Multiline_Input* text_area(int x, int y, int width, int height,
                              std::size_t max_bytes, bool read_only = false) {
    auto* result = new Fl_Multiline_Input(x, y, width, height);
    result->textsize(12);
    result->maximum_size(static_cast<int>(max_bytes));
    result->readonly(read_only ? 1 : 0);
    result->wrap(1);
    return result;
}

[[nodiscard]] tc::TextCompareGranularity granularity(int value) noexcept {
    if (value == 1) return tc::TextCompareGranularity::sentence;
    if (value == 2) return tc::TextCompareGranularity::paragraph;
    return tc::TextCompareGranularity::word;
}

[[nodiscard]] bool parse_gap(const Fl_Int_Input* input, std::size_t& result) noexcept {
    if (input == nullptr || input->value() == nullptr) return false;
    const std::string_view value(input->value());
    if (value.empty()) return false;
    unsigned long long parsed = 0U;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
    if (error != std::errc{} || end != value.data() + value.size() ||
        parsed > tc::kTextCompareMaximumTokens) return false;
    result = static_cast<std::size_t>(parsed);
    return true;
}

} // namespace

class TextCompareWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& tabs, TextCompareOutputPathChooser output_path_chooser)
        : parent_(&tabs), output_path_chooser_(std::move(output_path_chooser)) { build(); }
    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) { worker_.request_stop(); worker_.join(); }
        if (page_ != nullptr) { parent_->remove(page_); delete page_; }
    }

private:
    using Job = std::function<Completion(std::stop_token)>;

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_scheduled_ = false;
        self->poll();
        if (self->busy_) self->schedule_poll();
    }
    void schedule_poll() {
        if (poll_scheduled_) return;
        poll_scheduled_ = true;
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }
    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr)
            static_cast<Impl*>(context->owner)->handle(context->action);
    }
    void bind(Fl_Widget* widget, Action action) {
        if (next_context_ >= contexts_.size()) return;
        auto& item = contexts_[next_context_++];
        item = ActionContext{this, action};
        widget->callback(action_callback, &item);
    }
    void lockable(Fl_Widget* widget) { lockables_.push_back(widget); }

    void build() {
        const int x = parent_->x(), y = parent_->y(), w = parent_->w(), h = parent_->h();
        parent_->begin();
        page_ = new Fl_Group(x, y, w, h, "Text Compare & Merge");
        page_->begin();
        tabs_ = new Fl_Tabs(x, y, w, h);
        tabs_->begin();
        compare_page_ = new Fl_Group(x, y + 24, w, h - 24, "Compare revisions");
        compare_page_->begin();
        build_compare(x + 10, y + 24, std::max(120, w - 20), std::max(180, h - 24));
        compare_page_->end();
        merge_page_ = new Fl_Group(x, y + 24, w, h - 24, "Three-way merge");
        merge_page_->begin();
        build_three_way(x + 10, y + 24, std::max(120, w - 20), std::max(180, h - 24));
        merge_page_->end();
        tabs_->end();
        page_->end();
        parent_->end();
        refresh();
    }

    void build_compare(int x, int y, int w, int h) {
        const int left = x + 12, full = std::max(100, w - 24);
        auto* intro = new Fl_Box(left, y + 5, full, 36,
            "Compare UTF-8 locally at word, sentence, or paragraph granularity; inputs are limited to 1 MiB; bounded token and edit-distance limits can reject complex diffs. Windows network paths are rejected; some mounted network volumes may not be identifiable.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));
        const int open_width = std::max(130, std::min(190, (full - 240) / 2));
        compare_open_[0] = button(left, y + 47, open_width, "Open original text...");
        compare_open_[1] = button(left + open_width + 8, y + 47, open_width, "Open revision text...");
        compare_status_ = new Fl_Box(left + 2 * (open_width + 8), y + 47,
                                     std::max(100, full - 2 * (open_width + 8)), 34,
                                     "Paste or open UTF-8 text files (1 MiB each).");
        compare_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        compare_status_->labelsize(11);
        const int opt_y = y + 87;
        caption(left, opt_y, 154, "Change granularity");
        compare_granularity_ = new Fl_Choice(left, opt_y + 19, 154, 28);
        compare_granularity_->add("Word"); compare_granularity_->add("Sentence");
        compare_granularity_->add("Paragraph"); compare_granularity_->value(0);
        caption(left + 166, opt_y, 132, "Grouping gap (tokens)");
        compare_gap_ = new Fl_Int_Input(left + 166, opt_y + 19, 90, 28);
        compare_gap_->value("3");
        compare_button_ = button(left + 270, opt_y + 15, 150, "Compare revisions", true);
        compare_cancel_ = button(left + 428, opt_y + 15, 94, "Cancel");
        compare_cancel_->deactivate();

        const int gap = 12, col = (full - gap) / 2;
        const int input_caption_y = y + 124, input_y = input_caption_y + 20;
        const int input_h = std::clamp(h / 5, 100, 155);
        caption(left, input_caption_y, col, "Original revision");
        caption(left + col + gap, input_caption_y, col, "Comparison revision");
        compare_inputs_[0] = text_area(left, input_y, col, input_h, kInputLimit);
        compare_inputs_[1] = text_area(left + col + gap, input_y, col, input_h, kInputLimit);
        for (auto* input : compare_inputs_) {
            input->when(FL_WHEN_CHANGED);
            bind(input, Action::compare_input_changed);
            lockable(input);
        }
        int row_y = input_y + input_h + 5;
        caption(left, row_y, full, "Changes and groups — byte spans and escaped excerpts");
        compare_report_ = text_area(left, row_y + 20, full, std::clamp(h / 7, 78, 125),
                                    kReportLimit, true);
        compare_report_->value("No comparison has been run.");
        row_y += 26 + compare_report_->h();
        const int half = (full - 12) / 2;
        caption(left, row_y, half, "Accept change IDs/ranges (blank rejects all)");
        caption(left + half + 12, row_y, half, "Accept group IDs/ranges (blank accepts none)");
        change_ids_ = new Fl_Input(left, row_y + 19, half, 28);
        group_ids_ = new Fl_Input(left + half + 12, row_y + 19, half, 28);
        change_ids_->maximum_size(static_cast<int>(kSelectionLimit));
        group_ids_->maximum_size(static_cast<int>(kSelectionLimit));
        change_ids_->when(FL_WHEN_CHANGED); group_ids_->when(FL_WHEN_CHANGED);
        bind(change_ids_, Action::selection_changed); bind(group_ids_, Action::selection_changed);
        row_y += 52;
        accept_all_ = button(left, row_y, 140, "Accept all changes");
        reject_all_ = button(left + 148, row_y, 140, "Reject all changes");
        selective_preview_ = button(left + 296, row_y, 158, "Build merge preview", true);
        copy_compare_ = button(left + 462, row_y, 118, "Copy preview");
        export_compare_ = button(left + 588, row_y, 190, "Export to a new file...");
        row_y += 39;
        caption(left, row_y, full, "Editable merge preview — review and edit before export");
        const int preview_y = row_y + 20;
        compare_preview_ = text_area(left, preview_y, full,
                                     std::max(64, y + h - 43 - preview_y), kInputLimit);
        compare_preview_->value("Compare revisions, select changes or groups, and build a preview.");
        bind(compare_open_[0], Action::load_original); bind(compare_open_[1], Action::load_revision);
        bind(compare_button_, Action::compare); bind(compare_cancel_, Action::cancel);
        bind(compare_granularity_, Action::compare_option_changed);
        bind(compare_gap_, Action::compare_option_changed);
        bind(accept_all_, Action::accept_all); bind(reject_all_, Action::reject_all);
        bind(selective_preview_, Action::selective_preview); bind(copy_compare_, Action::copy_compare);
        bind(export_compare_, Action::export_compare);
        for (Fl_Widget* widget : std::initializer_list<Fl_Widget*>{
                 compare_open_[0], compare_open_[1], compare_button_, compare_granularity_, compare_gap_,
                 accept_all_, reject_all_, selective_preview_, copy_compare_, export_compare_, change_ids_,
                 group_ids_, compare_preview_})
            lockable(widget);
        copy_compare_->deactivate(); export_compare_->deactivate();
    }

    void build_three_way(int x, int y, int w, int h) {
        const int left = x + 12, full = std::max(100, w - 24);
        auto* intro = new Fl_Box(left, y + 5, full, 36,
            "Merge base, local, and incoming UTF-8 revisions (1 MiB each). Non-conflicting changes are previewed; inspect each conflict and edit the result before exporting. Network mounts may not be identifiable on every platform.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12); intro->labelcolor(fl_rgb_color(79U, 91U, 96U));
        const int load_w = std::max(105, std::min(155, (full - 240) / 3));
        for (std::size_t i = 0; i < 3U; ++i)
            merge_open_[i] = button(left + static_cast<int>(i) * (load_w + 6), y + 47, load_w,
                                    i == 0U ? "Open base..." : i == 1U ? "Open local..." : "Open incoming...");
        merge_status_ = new Fl_Box(left + 3 * (load_w + 6), y + 47,
                                   std::max(100, full - 3 * (load_w + 6)), 34,
                                   "Paste or open UTF-8 text files (1 MiB each).");
        merge_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        merge_status_->labelsize(11);
        const int opt_y = y + 87;
        caption(left, opt_y, 154, "Change granularity");
        merge_granularity_ = new Fl_Choice(left, opt_y + 19, 154, 28);
        merge_granularity_->add("Word"); merge_granularity_->add("Sentence");
        merge_granularity_->add("Paragraph"); merge_granularity_->value(0);
        merge_button_ = button(left + 170, opt_y + 15, 164, "Build three-way merge", true);
        merge_cancel_ = button(left + 342, opt_y + 15, 94, "Cancel");
        merge_cancel_->deactivate();
        const int gap = 10, col = (full - 2 * gap) / 3;
        const int cap_y = y + 124, input_y = cap_y + 20, input_h = std::clamp(h / 5, 94, 140);
        constexpr std::array<const char*, 3> names{"Base revision", "Local revision", "Incoming revision"};
        for (std::size_t i = 0; i < 3U; ++i) {
            const int ix = left + static_cast<int>(i) * (col + gap);
            caption(ix, cap_y, col, names[i]);
            merge_inputs_[i] = text_area(ix, input_y, col, input_h, kInputLimit);
            merge_inputs_[i]->when(FL_WHEN_CHANGED);
            bind(merge_inputs_[i], Action::three_way_input_changed);
            lockable(merge_inputs_[i]);
        }
        int row_y = input_y + input_h + 5;
        caption(left, row_y, full, "Conflict report — base text remains in conflict spans until you edit the preview");
        merge_report_ = text_area(left, row_y + 20, full, std::clamp(h / 7, 76, 120),
                                  kReportLimit, true);
        merge_report_->value("No three-way merge has been run.");
        row_y += 25 + merge_report_->h();
        merge_ack_ = new Fl_Check_Button(left, row_y, full, 27,
            "I reviewed every conflict and approve this result, including any base text I chose to keep.");
        merge_ack_->value(0); merge_ack_->deactivate();
        bind(merge_ack_, Action::three_way_ack_changed);
        row_y += 29;
        caption(left, row_y, full, "Editable merged result — resolve conflicts here before export");
        const int preview_y = row_y + 20;
        merge_preview_ = text_area(left, preview_y, full, std::max(64, y + h - 43 - preview_y), kInputLimit);
        merge_preview_->value("Build a three-way merge to create a review preview.");
        merge_preview_->when(FL_WHEN_CHANGED);
        bind(merge_preview_, Action::three_way_preview_changed);
        const int actions_y = y + h - 39;
        copy_merge_ = button(left, actions_y, 124, "Copy result");
        export_merge_ = button(left + 132, actions_y, 190, "Export to a new file...");
        copy_merge_->deactivate(); export_merge_->deactivate();
        for (std::size_t i = 0; i < 3U; ++i) {
            bind(merge_open_[i], i == 0U ? Action::load_base : i == 1U ? Action::load_local : Action::load_incoming);
            lockable(merge_open_[i]);
        }
        bind(merge_granularity_, Action::three_way_option_changed);
        bind(merge_button_, Action::merge_three_way); bind(merge_cancel_, Action::cancel);
        bind(copy_merge_, Action::copy_three_way); bind(export_merge_, Action::export_three_way);
        lockable(merge_granularity_); lockable(merge_button_); lockable(copy_merge_);
        lockable(export_merge_); lockable(merge_ack_); lockable(merge_preview_);
    }

    void status(std::string_view message) {
        label(compare_status_, message);
        label(merge_status_, message);
    }

    void status(std::string_view message, bool three_way) {
        label(three_way ? merge_status_ : compare_status_, message);
    }

    void set_busy(bool value) {
        busy_ = value;
        for (auto* widget : lockables_) {
            if (widget == nullptr) continue;
            if (value) widget->deactivate(); else widget->activate();
        }
        if (compare_cancel_ != nullptr) { if (value) compare_cancel_->activate(); else compare_cancel_->deactivate(); }
        if (merge_cancel_ != nullptr) { if (value) merge_cancel_->activate(); else merge_cancel_->deactivate(); }
        refresh();
    }

    void refresh() {
        if (busy_) return;
        const bool has_diff = comparison_.has_value();
        if (selective_preview_ != nullptr) { if (has_diff) selective_preview_->activate(); else selective_preview_->deactivate(); }
        if (accept_all_ != nullptr) { if (has_diff) accept_all_->activate(); else accept_all_->deactivate(); }
        if (reject_all_ != nullptr) { if (has_diff) reject_all_->activate(); else reject_all_->deactivate(); }
        if (copy_compare_ != nullptr) { if (compare_preview_ready_) copy_compare_->activate(); else copy_compare_->deactivate(); }
        if (export_compare_ != nullptr) { if (compare_preview_ready_) export_compare_->activate(); else export_compare_->deactivate(); }
        const bool has_merge = merge_.has_value();
        if (copy_merge_ != nullptr) { if (has_merge) copy_merge_->activate(); else copy_merge_->deactivate(); }
        if (merge_ack_ != nullptr) {
            if (has_merge && !merge_->conflicts.empty()) merge_ack_->activate();
            else merge_ack_->deactivate();
        }
        if (export_merge_ != nullptr) {
            const bool allowed = has_merge && (merge_->conflicts.empty() || merge_ack_->value() != 0);
            if (allowed) export_merge_->activate(); else export_merge_->deactivate();
        }
    }

    void invalidate_compare(std::string_view message) {
        comparison_.reset();
        compare_preview_ready_ = false;
        change_ids_->value(""); group_ids_->value("");
        compare_report_->value(std::string(message).c_str());
        compare_preview_->value("Inputs or options changed. Compare revisions again.");
        refresh();
    }
    void invalidate_merge(std::string_view message) {
        merge_.reset(); merge_ack_->value(0);
        merge_report_->value(std::string(message).c_str());
        merge_preview_->value("Inputs or options changed. Build a new three-way merge.");
        refresh();
    }

    void launch(bool three_way, std::string message, Job job) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        { std::lock_guard lock(completion_mutex_); completion_.reset(); }
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        set_busy(true); status(message, three_way);
        try {
            worker_ = std::jthread([this, token, job = std::move(job)](std::stop_token thread_stop) mutable {
                Completion result;
                try { result = job(token); }
                catch (...) { result.status = "The bounded local operation stopped after an internal processing error."; }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    result = Completion{};
                    result.status = "Operation canceled. Its partial result was discarded.";
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(result);
            });
            schedule_poll();
        } catch (const std::exception&) {
            set_busy(false); status("The local operation worker could not be started.", three_way);
        }
    }

    void load(bool is_merge, std::size_t slot) {
        if (busy_) return;
        std::string error;
        const auto path = choose_path(false, error);
        if (!path) { if (!error.empty()) status(error, is_merge); return; }
        const auto selected = *path;
        launch(is_merge, "Reading selected local UTF-8 text…", [selected, is_merge, slot](std::stop_token stop) {
            Completion result;
            result.kind = Completion::Kind::load;
            result.load_is_three_way = is_merge;
            result.load_slot = slot;
            result.loaded_path = selected;
            auto read = read_bounded_text(selected, stop);
            if (const auto* error_value = std::get_if<nudglet::OperationError>(&read)) {
                result.status = "Text file could not be loaded (" +
                    std::string(nudglet::to_string(error_value->code)) + "). " + error_value->message;
                return result;
            }
            result.loaded_text = std::get<std::string>(std::move(read));
            result.status = "Local UTF-8 text loaded. Nothing has been changed on disk.";
            result.succeeded = true;
            return result;
        });
    }

    [[nodiscard]] std::optional<tc::TextCompareOptions> options(bool three_way, std::string& error) const {
        tc::TextCompareOptions result;
        result.granularity = granularity(three_way ? merge_granularity_->value()
                                                   : compare_granularity_->value());
        if (!three_way && !parse_gap(compare_gap_, result.grouping_gap_tokens)) {
            error = "Grouping gap must be a whole number from 0 to 100,000.";
            return std::nullopt;
        }
        return result;
    }

    void compare() {
        if (busy_) return;
        std::string error;
        auto selected_options = options(false, error);
        if (!selected_options) { status(error, false); return; }
        comparison_.reset(); compare_preview_ready_ = false;
        compare_report_->value("Comparing bounded UTF-8 revisions locally…");
        compare_preview_->value("Comparison is running.");
        auto original = compare_text_[0], revision = compare_text_[1];
        launch(false, "Comparing revisions locally…", [original = std::move(original), revision = std::move(revision),
                                                  opts = *selected_options](std::stop_token stop) mutable {
            opts.cancellation = stop;
            auto result = tc::compare_text_revisions(original, revision, opts);
            Completion done; done.kind = Completion::Kind::compare;
            if (const auto* issue = std::get_if<nudglet::OperationError>(&result)) {
                done.status = "Comparison could not complete (" + std::string(nudglet::to_string(issue->code)) +
                              "). " + issue->message;
                return done;
            }
            done.comparison = std::get<tc::TextCompareReport>(std::move(result));
            done.report = format_comparison(*done.comparison);
            done.status = "Comparison complete. Select change and group IDs, then build a preview.";
            done.succeeded = true;
            return done;
        });
    }

    void build_selective_preview() {
        if (busy_ || !comparison_) return;
        auto changes_result = parse_ids(input_value(change_ids_), comparison_->changes.size(), "Change IDs");
        if (const auto* issue = std::get_if<std::string>(&changes_result)) { status(*issue, false); return; }
        auto groups_result = parse_ids(input_value(group_ids_), comparison_->group_count, "Group IDs");
        if (const auto* issue = std::get_if<std::string>(&groups_result)) { status(*issue, false); return; }
        auto changes = std::get<std::vector<std::size_t>>(std::move(changes_result));
        auto groups = std::get<std::vector<std::size_t>>(std::move(groups_result));
        auto original = compare_text_[0];
        auto revision = compare_text_[1];
        auto report = *comparison_;
        compare_preview_ready_ = false;
        compare_preview_->value("Building a selective preview locally…");
        launch(false, "Building selective merge preview…",
               [original = std::move(original), revision = std::move(revision), report = std::move(report),
                changes = std::move(changes), groups = std::move(groups)](std::stop_token stop) mutable {
            Completion done; done.kind = Completion::Kind::preview;
            if (stop.stop_requested()) { done.status = "Selective preview was canceled."; return done; }
            auto result = tc::preview_text_merge(original, revision, report, changes, groups);
            if (stop.stop_requested()) { done.status = "Selective preview was canceled; result discarded."; return done; }
            if (const auto* issue = std::get_if<nudglet::OperationError>(&result)) {
                done.status = "Selective preview could not complete (" +
                    std::string(nudglet::to_string(issue->code)) + "). " + issue->message;
                return done;
            }
            auto preview = std::get<tc::TextMergePreview>(std::move(result));
            if (preview.merged_text.size() > kInputLimit || !displayable_utf8(preview.merged_text)) {
                done.status = "The result exceeds the 1 MiB displayable UTF-8 preview limit.";
                return done;
            }
            done.preview = std::move(preview.merged_text);
            done.status = "Preview ready: " + std::to_string(preview.accepted_change_count) +
                          " accepted and " + std::to_string(preview.rejected_change_count) +
                          " rejected change(s). Review or edit before export.";
            done.succeeded = true;
            return done;
        });
    }

    void merge_three_way() {
        if (busy_) return;
        std::string error;
        auto selected_options = options(true, error);
        if (!selected_options) { status(error, true); return; }
        merge_.reset(); merge_ack_->value(0);
        merge_report_->value("Building a bounded three-way merge locally…");
        merge_preview_->value("Three-way merge is running.");
        auto base = merge_text_[0], local = merge_text_[1], incoming = merge_text_[2];
        const auto base_size = base.size(), local_size = local.size(), incoming_size = incoming.size();
        launch(true, "Building three-way merge locally…",
               [base = std::move(base), local = std::move(local), incoming = std::move(incoming),
                opts = *selected_options, base_size, local_size, incoming_size](std::stop_token stop) mutable {
            opts.cancellation = stop;
            auto result = tc::merge_text_revisions(base, local, incoming, opts);
            Completion done; done.kind = Completion::Kind::three_way;
            if (const auto* issue = std::get_if<nudglet::OperationError>(&result)) {
                done.status = "Three-way merge could not complete (" +
                    std::string(nudglet::to_string(issue->code)) + "). " + issue->message;
                return done;
            }
            done.merge = std::get<tc::TextThreeWayMergeReport>(std::move(result));
            done.report = format_merge(*done.merge, base_size, local_size, incoming_size);
            done.preview = done.merge->merged_preview;
            if (done.preview.size() > kInputLimit || !displayable_utf8(done.preview)) {
                done.merge.reset(); done.report.clear(); done.preview.clear();
                done.status = "The result exceeds the 1 MiB displayable UTF-8 preview limit.";
                return done;
            }
            done.status = done.merge->conflicts.empty()
                ? "Three-way preview ready with no conflicts. Review or edit before export."
                : "Three-way preview ready with " + std::to_string(done.merge->conflicts.size()) +
                      " conflict(s). Review each side, edit the result, and acknowledge review before export.";
            done.succeeded = true;
            return done;
        });
    }

    void export_text(bool three_way) {
        if (busy_) return;
        if (three_way) {
            if (!merge_ || (!merge_->conflicts.empty() && merge_ack_->value() == 0)) {
                status("Build a merge and explicitly review every conflict before exporting.", true);
                return;
            }
        } else if (!comparison_ || !compare_preview_ready_) {
            status("Build and review a selective preview before exporting.", false);
            return;
        }
        auto* editor = three_way ? merge_preview_ : compare_preview_;
        const char* value = editor->value();
        const std::string preview = value == nullptr ? "" : value;
        if (preview.size() > kInputLimit || !displayable_utf8(preview)) {
            status("The edited preview must be valid displayable UTF-8 and no larger than 1 MiB.", three_way);
            return;
        }
        std::string error;
        const auto path = output_path_chooser_
            ? output_path_chooser_(error)
            : choose_path(true, error);
        if (!path) { if (!error.empty()) status(error, three_way); return; }
        std::vector<std::filesystem::path> sources;
        if (three_way) sources.assign(merge_paths_.begin(), merge_paths_.end());
        else sources.assign(compare_paths_.begin(), compare_paths_.end());
        launch(three_way, "Writing reviewed text to a new local file…",
               [path = *path, preview, sources = std::move(sources), three_way](std::stop_token stop) {
            Completion done;
            done.kind = three_way ? Completion::Kind::export_three_way : Completion::Kind::export_compare;
            if (const auto issue = write_new_text(path, preview, sources, stop)) {
                done.status = "The reviewed result was not exported. " + *issue;
                return done;
            }
            done.status = "Reviewed UTF-8 result exported to a new file. Selected sources remain unchanged.";
            done.succeeded = true;
            return done;
        });
    }

    void handle(Action action) {
        switch (action) {
        case Action::load_original: load(false, 0U); break;
        case Action::load_revision: load(false, 1U); break;
        case Action::load_base: load(true, 0U); break;
        case Action::load_local: load(true, 1U); break;
        case Action::load_incoming: load(true, 2U); break;
        case Action::compare: compare(); break;
        case Action::selective_preview: build_selective_preview(); break;
        case Action::accept_all:
            if (comparison_ && !comparison_->changes.empty()) {
                const auto count = comparison_->changes.size();
                const auto value = count == 1U ? std::string("1") : "1-" + std::to_string(count);
                change_ids_->value(value.c_str()); group_ids_->value("");
                compare_preview_ready_ = false; refresh();
                status("All change IDs selected. Build the preview to review the result.", false);
            }
            break;
        case Action::reject_all:
            change_ids_->value(""); group_ids_->value(""); compare_preview_ready_ = false;
            refresh(); status("All changes are rejected. Build a preview to review the original text.", false);
            break;
        case Action::export_compare: export_text(false); break;
        case Action::copy_compare:
            if (compare_preview_ready_ && compare_preview_->value() != nullptr) {
                const char* value = compare_preview_->value();
                Fl::copy(value, static_cast<int>(std::char_traits<char>::length(value)), 1);
                status("Reviewed selective preview copied to the clipboard.", false);
            }
            break;
        case Action::merge_three_way: merge_three_way(); break;
        case Action::export_three_way: export_text(true); break;
        case Action::copy_three_way:
            if (merge_ && merge_preview_->value() != nullptr) {
                const char* value = merge_preview_->value();
                Fl::copy(value, static_cast<int>(std::char_traits<char>::length(value)), 1);
                status("Reviewed three-way result copied to the clipboard.", true);
            }
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                compare_cancel_->deactivate(); merge_cancel_->deactivate();
                status("Cancellation requested. Any partial result will be discarded.");
            }
            break;
        case Action::compare_input_changed:
            if (!updating_) {
                for (std::size_t i = 0U; i < compare_inputs_.size(); ++i) {
                    const char* value = compare_inputs_[i]->value();
                    compare_text_[i] = value == nullptr ? "" : value;
                }
                invalidate_compare("Inputs changed. Compare revisions again.");
                status("Inputs changed. Run Compare revisions again before accepting changes.", false);
            }
            break;
        case Action::three_way_input_changed:
            if (!updating_) {
                for (std::size_t i = 0U; i < merge_inputs_.size(); ++i) {
                    const char* value = merge_inputs_[i]->value();
                    merge_text_[i] = value == nullptr ? "" : value;
                }
                invalidate_merge("Inputs changed. Build a new three-way merge.");
                status("Three-way inputs changed. Build a new merge before reviewing or exporting.", true);
            }
            break;
        case Action::selection_changed:
            compare_preview_ready_ = false;
            compare_preview_->value("Selection changed. Build a new selective preview.");
            refresh();
            break;
        case Action::compare_option_changed:
            if (!updating_) { invalidate_compare("Comparison options changed. Compare revisions again."); status("Comparison options changed. Compare again.", false); }
            break;
        case Action::three_way_option_changed:
            if (!updating_) { invalidate_merge("Granularity changed. Build a new merge."); status("Granularity changed. Build a new three-way merge.", true); }
            break;
        case Action::three_way_ack_changed: refresh(); break;
        case Action::three_way_preview_changed:
            if (!updating_ && merge_ && !merge_->conflicts.empty()) {
                merge_ack_->value(0);
                refresh();
                status("The merged result changed. Review it again and re-acknowledge the conflicts before export.", true);
            }
            break;
        }
    }

    void poll() {
        std::optional<Completion> result;
        {
            std::lock_guard lock(completion_mutex_);
            if (!completion_) return;
            result = std::move(completion_);
            completion_.reset();
        }
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (!result) return;
        switch (result->kind) {
        case Completion::Kind::load:
            if (result->succeeded) {
                updating_ = true;
                if (result->load_is_three_way) {
                    merge_text_[result->load_slot] = result->loaded_text;
                    merge_paths_[result->load_slot] = result->loaded_path;
                    merge_inputs_[result->load_slot]->value(result->loaded_text.c_str());
                    invalidate_merge("A source was loaded. Build a new three-way merge.");
                } else {
                    compare_text_[result->load_slot] = result->loaded_text;
                    compare_paths_[result->load_slot] = result->loaded_path;
                    compare_inputs_[result->load_slot]->value(result->loaded_text.c_str());
                    invalidate_compare("A source was loaded. Compare revisions to refresh results.");
                }
                updating_ = false;
            } else if (result->load_is_three_way) invalidate_merge(result->status);
            else invalidate_compare(result->status);
            break;
        case Completion::Kind::compare:
            if (result->succeeded && result->comparison) {
                comparison_ = std::move(result->comparison);
                compare_report_->value(result->report.c_str());
                change_ids_->value(""); group_ids_->value("");
                compare_preview_->value("Select change/group IDs, then build a review preview.");
            } else {
                comparison_.reset(); compare_preview_ready_ = false;
                compare_report_->value(result->status.c_str());
                compare_preview_->value("No selective preview is available.");
            }
            break;
        case Completion::Kind::preview:
            if (result->succeeded) {
                updating_ = true; compare_preview_->value(result->preview.c_str()); updating_ = false;
                compare_preview_ready_ = true;
            } else {
                compare_preview_ready_ = false;
                compare_preview_->value("No complete selective preview is available.");
            }
            break;
        case Completion::Kind::three_way:
            if (result->succeeded && result->merge) {
                merge_ = std::move(result->merge);
                merge_report_->value(result->report.c_str());
                updating_ = true; merge_preview_->value(result->preview.c_str()); updating_ = false;
                merge_ack_->value(0);
            } else {
                merge_.reset(); merge_report_->value(result->status.c_str());
                merge_preview_->value("No complete three-way preview is available.");
            }
            break;
        case Completion::Kind::export_compare:
        case Completion::Kind::export_three_way:
            break;
        case Completion::Kind::none:
            break;
        }
        const bool three_way_result = result->kind == Completion::Kind::three_way ||
            result->kind == Completion::Kind::export_three_way ||
            (result->kind == Completion::Kind::load && result->load_is_three_way);
        status(result->status, three_way_result);
        refresh();
        page_->redraw();
    }

    Fl_Tabs* parent_{};
    Fl_Group *page_{}, *compare_page_{}, *merge_page_{};
    Fl_Tabs* tabs_{};
    std::array<Fl_Multiline_Input*, 2U> compare_inputs_{};
    std::array<Fl_Multiline_Input*, 3U> merge_inputs_{};
    std::array<std::string, 2U> compare_text_{};
    std::array<std::string, 3U> merge_text_{};
    std::array<std::filesystem::path, 2U> compare_paths_{};
    std::array<std::filesystem::path, 3U> merge_paths_{};
    Fl_Box *compare_status_{}, *merge_status_{};
    Fl_Choice *compare_granularity_{}, *merge_granularity_{};
    Fl_Int_Input* compare_gap_{};
    Fl_Input *change_ids_{}, *group_ids_{};
    Fl_Multiline_Input *compare_report_{}, *compare_preview_{}, *merge_report_{}, *merge_preview_{};
    Fl_Check_Button* merge_ack_{};
    std::array<Fl_Button*, 2U> compare_open_{};
    std::array<Fl_Button*, 3U> merge_open_{};
    Fl_Button *compare_button_{}, *compare_cancel_{}, *accept_all_{}, *reject_all_{},
        *selective_preview_{}, *copy_compare_{}, *export_compare_{};
    Fl_Button *merge_button_{}, *merge_cancel_{}, *copy_merge_{}, *export_merge_{};
    std::vector<Fl_Widget*> lockables_;
    TextCompareOutputPathChooser output_path_chooser_;
    std::array<ActionContext, 32U> contexts_{};
    std::size_t next_context_{};
    std::optional<tc::TextCompareReport> comparison_;
    std::optional<tc::TextThreeWayMergeReport> merge_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    bool compare_preview_ready_{};
    bool busy_{};
    bool poll_scheduled_{};
    bool updating_{};
};

TextCompareWorkspace::TextCompareWorkspace(Fl_Tabs& parent_tabs,
                                           TextCompareOutputPathChooser output_path_chooser)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(output_path_chooser))) {}
TextCompareWorkspace::~TextCompareWorkspace() = default;

} // namespace nudglet::desktop
