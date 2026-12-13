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
#include <sys/types.h>
#include <unistd.h>
#endif

#include "csv_repair_workspace.h"

#include "nudglet/diagnostics/csv_repair.h"
#include "nudglet/utility/text_input.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {
void set_active(Fl_Widget* widget, bool active) {
    if (active) {
        widget->activate();
    } else {
        widget->deactivate();
    }
}
} // namespace
namespace nudglet::desktop {
namespace {

namespace csv = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumPreviewDisplayBytes = 1U << 20U;
constexpr std::size_t kMaximumExportBytes = csv::kCsvRepairMaximumInputBytes +
                                            csv::kCsvRepairMaximumCandidateBytes;

enum class Action {
    open,
    clear_source,
    inspect,
    cancel,
    accept_candidate,
    revert_candidate,
    copy_preview,
    export_preview,
    finding_selected,
    row_selected,
    source_changed,
    options_changed
};

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    enum class Kind { loaded, inspected, exported } kind{Kind::inspected};
    bool succeeded{};
    std::string status;
    std::string loaded_bytes;
    std::filesystem::path source_path;
    std::optional<csv::CsvRepairReport> report;
};

struct FileReadResult {
    std::string bytes;
    std::string error;
};

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) {
        return true;
    }
    const auto root = path.root_path();
    if (root.empty()) return true;
    const UINT type = GetDriveTypeW(root.c_str());
    return type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_CDROM && type != DRIVE_RAMDISK;
#else
    (void)path;
    // Portable C++ cannot reliably distinguish a local mount from a network mount.
    return false;
#endif
}

[[nodiscard]] std::optional<std::filesystem::path> choose_path(bool output, std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title(output ? "Export CSV preview to a new file" : "Open a local CSV file");
    chooser.type(output ? Fl_Native_File_Chooser::BROWSE_SAVE_FILE : Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("CSV files\t*.csv\nText files\t*.txt\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local file picker could not open.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string value(selected);
    if (value.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the 16 KiB path limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(value);
        if (path.empty() || path.filename().empty()) {
            error = "Choose a path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] FileReadResult read_bounded_csv(const std::filesystem::path& path,
                                              std::stop_token cancellation) {
    FileReadResult result;
    if (path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
        result.error = "The selected path exceeds the 16 KiB path limit.";
        return result;
    }
    if (is_remote_path(path)) {
        result.error = "Network and unclassified Windows drives are not opened; choose a local drive.";
        return result;
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        result.error = "The selected CSV file could not be opened for local reading.";
        return result;
    }
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    LARGE_INTEGER size{};
    const bool ordinary = GetFileType(file) == FILE_TYPE_DISK &&
        GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) != 0 &&
        (attributes.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0U &&
        GetFileSizeEx(file, &size) != 0 && size.QuadPart >= 0 &&
        static_cast<unsigned long long>(size.QuadPart) <= csv::kCsvRepairMaximumInputBytes;
    if (!ordinary) {
        CloseHandle(file);
        result.error = "Choose an ordinary CSV file no larger than 1 MiB.";
        return result;
    }
    result.bytes.reserve(static_cast<std::size_t>(size.QuadPart));
    std::array<char, 16U << 10U> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            result.bytes.clear();
            result.error = "CSV loading was canceled.";
            return result;
        }
        DWORD count{};
        if (ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &count, nullptr) == 0) {
            CloseHandle(file);
            result.bytes.clear();
            result.error = "The selected CSV file could not be read completely.";
            return result;
        }
        if (count == 0U) break;
        if (count > csv::kCsvRepairMaximumInputBytes - result.bytes.size()) {
            CloseHandle(file);
            result.bytes.clear();
            result.error = "The CSV file grew beyond 1 MiB while it was read.";
            return result;
        }
        result.bytes.append(chunk.data(), count);
    }
    CloseHandle(file);
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        result.error = "The selected CSV file could not be opened without following its final path component.";
        return result;
    }
    struct stat information {};
    if (::fstat(descriptor, &information) != 0 || !S_ISREG(information.st_mode) || information.st_size < 0 ||
        static_cast<std::uintmax_t>(information.st_size) > csv::kCsvRepairMaximumInputBytes) {
        ::close(descriptor);
        result.error = "Choose an ordinary CSV file no larger than 1 MiB.";
        return result;
    }
    result.bytes.reserve(static_cast<std::size_t>(information.st_size));
    std::array<char, 16U << 10U> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(descriptor);
            result.bytes.clear();
            result.error = "CSV loading was canceled.";
            return result;
        }
        const auto count = ::read(descriptor, chunk.data(), chunk.size());
        if (count == 0) break;
        if (count < 0) {
            if (errno == EINTR) continue;
            ::close(descriptor);
            result.bytes.clear();
            result.error = "The selected CSV file could not be read completely.";
            return result;
        }
        const auto amount = static_cast<std::size_t>(count);
        if (amount > csv::kCsvRepairMaximumInputBytes - result.bytes.size()) {
            ::close(descriptor);
            result.bytes.clear();
            result.error = "The CSV file grew beyond 1 MiB while it was read.";
            return result;
        }
        result.bytes.append(chunk.data(), amount);
    }
    ::close(descriptor);
#endif
    if (cancellation.stop_requested()) {
        result.bytes.clear();
        result.error = "CSV loading was canceled.";
    }
    return result;
}

[[nodiscard]] bool write_new_csv(const std::filesystem::path& source,
                                 const std::filesystem::path& destination,
                                 std::string_view bytes,
                                 std::stop_token cancellation,
                                 std::string& error) {
    if (bytes.size() > kMaximumExportBytes) {
        error = "The combined CSV preview exceeds the 2 MiB export limit.";
        return false;
    }
    if (cancellation.stop_requested()) {
        error = "Export was canceled before a file was created.";
        return false;
    }
    if (destination.filename().empty() || is_remote_path(destination)) {
        error = "Choose a local output path with a filename.";
        return false;
    }
    std::error_code compare_error;
    if (!source.empty() && std::filesystem::equivalent(source, destination, compare_error)) {
        error = "Export to a new path. The original CSV is never replaced.";
        return false;
    }
    if (compare_error && compare_error != std::errc::no_such_file_or_directory) {
        error = "The source and output paths could not be compared safely.";
        return false;
    }
    const auto parent = destination.parent_path().empty() ? std::filesystem::path(".") : destination.parent_path();
    std::error_code directory_error;
    if (!std::filesystem::is_directory(parent, directory_error) || directory_error) {
        error = "The output directory must already exist.";
        return false;
    }

#if defined(_WIN32)
    HANDLE file = CreateFileW(destination.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        error = code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
                    ? "The destination already exists. Choose a different name; existing files are never replaced."
                    : "A new CSV output file could not be created.";
        return false;
    }
    bool succeeded = true;
    std::size_t position = 0U;
    while (succeeded && position < bytes.size()) {
        if (cancellation.stop_requested()) {
            error = "Export was canceled; the incomplete new file will be removed.";
            succeeded = false;
            break;
        }
        const DWORD request = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - position, 1U << 20U));
        DWORD written{};
        if (WriteFile(file, bytes.data() + position, request, &written, nullptr) == 0 || written == 0U) {
            error = "The complete CSV preview could not be written.";
            succeeded = false;
            break;
        }
        position += written;
    }
    if (succeeded && (cancellation.stop_requested() || FlushFileBuffers(file) == 0)) {
        error = cancellation.stop_requested() ? "Export was canceled; the incomplete new file will be removed."
                                              : "The new CSV file could not be flushed to disk.";
        succeeded = false;
    }
    if (!succeeded) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        (void)SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    }
    if (CloseHandle(file) == 0 && succeeded) {
        error = "The new CSV file could not be closed cleanly.";
        succeeded = false;
    }
    return succeeded;
#else
    const int descriptor = ::open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                                  S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        error = errno == EEXIST ?
            "The destination already exists. Choose a different name; existing files are never replaced." :
            "A new CSV output file could not be created.";
        return false;
    }
    bool succeeded = true;
    std::size_t position = 0U;
    while (succeeded && position < bytes.size()) {
        if (cancellation.stop_requested()) {
            error = "Export was canceled; the incomplete new file will be removed.";
            succeeded = false;
            break;
        }
        const auto written = ::write(descriptor, bytes.data() + position,
                                     std::min<std::size_t>(bytes.size() - position, 1U << 20U));
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            error = "The complete CSV preview could not be written.";
            succeeded = false;
            break;
        }
        position += static_cast<std::size_t>(written);
    }
    if (succeeded && (cancellation.stop_requested() || ::fsync(descriptor) != 0)) {
        error = cancellation.stop_requested() ? "Export was canceled; the incomplete new file will be removed."
                                              : "The new CSV file could not be flushed to disk.";
        succeeded = false;
    }
    if (::close(descriptor) != 0 && succeeded) {
        error = "The new CSV file could not be closed cleanly.";
        succeeded = false;
    }
    if (!succeeded) (void)::unlink(destination.c_str());
    return succeeded;
#endif
}

[[nodiscard]] std::size_t utf8_sequence_length(std::string_view text, std::size_t offset) noexcept {
    if (offset >= text.size()) return 0U;
    const auto first = static_cast<unsigned char>(text[offset]);
    if (first <= 0x7FU) return 1U;
    if (first >= 0xC2U && first <= 0xDFU && offset + 1U < text.size()) {
        const auto second = static_cast<unsigned char>(text[offset + 1U]);
        return second >= 0x80U && second <= 0xBFU ? 2U : 0U;
    }
    if (first >= 0xE0U && first <= 0xEFU && offset + 2U < text.size()) {
        const auto second = static_cast<unsigned char>(text[offset + 1U]);
        const auto third = static_cast<unsigned char>(text[offset + 2U]);
        const bool valid_second = first == 0xE0U ? second >= 0xA0U && second <= 0xBFU :
                                  first == 0xEDU ? second >= 0x80U && second <= 0x9FU :
                                                   second >= 0x80U && second <= 0xBFU;
        return valid_second && third >= 0x80U && third <= 0xBFU ? 3U : 0U;
    }
    if (first >= 0xF0U && first <= 0xF4U && offset + 3U < text.size()) {
        const auto second = static_cast<unsigned char>(text[offset + 1U]);
        const auto third = static_cast<unsigned char>(text[offset + 2U]);
        const auto fourth = static_cast<unsigned char>(text[offset + 3U]);
        const bool valid_second = first == 0xF0U ? second >= 0x90U && second <= 0xBFU :
                                  first == 0xF4U ? second >= 0x80U && second <= 0x8FU :
                                                   second >= 0x80U && second <= 0xBFU;
        return valid_second && third >= 0x80U && third <= 0xBFU && fourth >= 0x80U && fourth <= 0xBFU
                   ? 4U
                   : 0U;
    }
    return 0U;
}

[[nodiscard]] bool safe_text_for_editor(std::string_view text) noexcept {
    for (std::size_t offset = 0U; offset < text.size();) {
        const auto length = utf8_sequence_length(text, offset);
        if (length == 0U) return false;
        if (length == 1U) {
            const auto byte = static_cast<unsigned char>(text[offset]);
            if (byte == 0U || (byte < 0x20U && byte != '\t' && byte != '\r' && byte != '\n') || byte == 0x7fU) {
                return false;
            }
        }
        offset += length;
    }
    return true;
}

[[nodiscard]] std::string safe_byte_preview(std::string_view text, std::size_t maximum_bytes) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string output;
    output.reserve(std::min(text.size(), maximum_bytes));
    bool clipped = false;
    for (std::size_t offset = 0U; offset < text.size();) {
        const auto byte = static_cast<unsigned char>(text[offset]);
        const auto length = utf8_sequence_length(text, offset);
        if (length == 0U || (length == 1U && (byte == 0U || (byte < 0x20U && byte != '\t' && byte != '\r' && byte != '\n') || byte == 0x7fU))) {
            if (output.size() + 4U > maximum_bytes) {
                clipped = true;
                break;
            }
            output.append("\\x");
            output.push_back(hex[(byte >> 4U) & 0x0fU]);
            output.push_back(hex[byte & 0x0fU]);
            ++offset;
            continue;
        }
        const auto amount = length == 0U ? 1U : length;
        if (output.size() + amount > maximum_bytes) {
            clipped = true;
            break;
        }
        output.append(text.substr(offset, amount));
        offset += amount;
    }
    if (clipped) output.append("\n[Display shortened; original bytes remain available for preview/export.]");
    return output;
}

[[nodiscard]] std::string finding_label(const csv::CsvFinding& finding, std::size_t index) {
    std::ostringstream text;
    text << index + 1U << "  [" << csv::to_string(finding.severity) << '/' << csv::to_string(finding.kind) << "] ";
    if (finding.row_number == 0U) text << "input";
    else text << "row " << finding.row_number;
    text << "  lines " << finding.physical_line_start << '-' << finding.physical_line_end
         << "  byte " << finding.byte_offset;
    return text.str();
}

[[nodiscard]] std::string row_label(const csv::CsvRowPreview& row, bool accepted) {
    std::ostringstream text;
    text << "Row " << row.row_number << "  lines " << row.physical_line_start << '-' << row.physical_line_end
         << "  " << row.field_count << " field(s)";
    if (!row.structurally_valid) text << "  [malformed]";
    if (row.contains_embedded_newline) text << "  [embedded newline]";
    if (row.suggested_text.has_value()) text << (accepted ? "  [candidate accepted]" : "  [candidate available]");
    return text.str();
}

[[nodiscard]] std::string format_summary(const csv::CsvRepairReport& report) {
    std::ostringstream summary;
    summary << "Input bytes: " << report.input_bytes << "\nPreview bytes: " << report.preview_bytes
            << "\nLogical rows: " << report.rows.size() << "\nDelimiter: ";
    if (report.delimiter == '\t') summary << "tab";
    else summary << '\'' << report.delimiter << '\'';
    summary << (report.delimiter_was_detected ? " (detected)" : " (selected)")
            << "\nUTF-8 valid: " << (report.valid_utf8 ? "yes" : "no")
            << "\nParsing skipped: " << (report.parsing_skipped ? "yes" : "no")
            << "\nCandidates: " << report.candidate_count
            << "\nFindings: " << report.findings.size();
    if (report.findings_truncated) summary << " (core limit reached; additional findings omitted)";
    summary << "\nOnly explicitly accepted row candidates appear in the output preview.";
    return summary.str();
}

[[nodiscard]] std::string build_selected_preview(const csv::CsvRepairReport& report,
                                                 const std::vector<bool>& accepted,
                                                 bool remove_bom) {
    if (report.rows.empty()) return report.preview_text;
    std::string output;
    output.reserve(std::min<std::size_t>(kMaximumExportBytes, report.preview_bytes + report.candidate_count * 2U));
    for (std::size_t index = 0U; index < report.rows.size(); ++index) {
        const auto& row = report.rows[index];
        const bool use_candidate = index < accepted.size() && accepted[index] && row.suggested_text.has_value();
        std::string_view bytes = use_candidate ? std::string_view(*row.suggested_text)
                                               : std::string_view(row.original_text);
        if (index == 0U && remove_bom && !use_candidate && bytes.size() >= 3U &&
            static_cast<unsigned char>(bytes[0]) == 0xefU &&
            static_cast<unsigned char>(bytes[1]) == 0xbbU &&
            static_cast<unsigned char>(bytes[2]) == 0xbfU) {
            bytes.remove_prefix(3U);
        }
        if (bytes.size() > kMaximumExportBytes - std::min(output.size(), kMaximumExportBytes)) {
            return {};
        }
        output.append(bytes);
    }
    return output;
}

} // namespace

class CsvRepairWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (page_ != nullptr) {
            if (page_->parent() != nullptr) page_->parent()->remove(page_);
            delete page_;
        }
    }

private:
    static void widget_callback(Fl_Widget*, void* raw) {
        auto* context = static_cast<ActionContext*>(raw);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->perform(context->action);
        }
    }

    void bind(Fl_Widget* widget, Action action) {
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        widget->callback(widget_callback, context.get());
        contexts_.push_back(std::move(context));
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action,
                          bool primary = false) {
        auto* button = new Fl_Button(x, y, std::max(72, width), 30, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_HELVETICA_BOLD);
        bind(button, action);
        return button;
    }

    Fl_Multiline_Input* add_read_only(int x, int y, int width, int height, std::size_t max_bytes) {
        auto* field = new Fl_Multiline_Input(x, y, width, height);
        field->readonly(1);
        field->maximum_size(static_cast<int>(max_bytes));
        field->textsize(11);
        field->wrap(1);
        return field;
    }

    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = std::max(parent_->w(), 360);
        const int height = std::max(parent_->h(), 500);
        const int left = x + 14;
        const int full = width - 28;

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "CSV Repair");
        page_->begin();

        auto* title = new Fl_Box(left, y + 6, full, 28, "CSV Repair");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_HELVETICA_BOLD);
        title->labelsize(17);
        auto* disclosure = new Fl_Box(
            left, y + 35, full, 34,
            "Inspect CSV bytes locally, review row-level findings and candidates, then copy or export a separate preview. The source file is never changed.");
        disclosure->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        disclosure->labelsize(11);

        open_button_ = add_button(left, y + 74, 102, "Open CSV…", Action::open);
        inspect_button_ = add_button(left + 108, y + 74, 126, "Build preview", Action::inspect, true);
        cancel_button_ = add_button(left + 240, y + 74, 82, "Cancel", Action::cancel);
        cancel_button_->deactivate();
        clear_button_ = add_button(left + 328, y + 74, 80, "Clear source", Action::clear_source);
        copy_button_ = add_button(left + 414, y + 74, 126, "Copy preview", Action::copy_preview);
        copy_button_->deactivate();
        export_button_ = add_button(left + 546, y + 74, 166, "Export as new file…", Action::export_preview);
        export_button_->deactivate();
        status_ = new Fl_Box(left + 718, y + 74, std::max(110, full - 718), 31,
                             "Paste delimited text or open a local CSV file.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(11);

        auto* settings_caption = new Fl_Box(left, y + 108, 66, 24, "Settings:");
        settings_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        settings_caption->labelfont(FL_HELVETICA_BOLD);
        delimiter_choice_ = new Fl_Choice(left + 66, y + 108, 115, 25, "Delimiter");
        delimiter_choice_->add("Auto|Comma|Semicolon|Tab|Pipe|Custom");
        delimiter_choice_->value(0);
        custom_delimiter_ = new Fl_Input(left + 191, y + 108, 45, 25, "Custom");
        custom_delimiter_->maximum_size(4);
        custom_delimiter_->value(";");
        header_check_ = new Fl_Check_Button(left + 244, y + 108, 128, 25, "First row is header");
        header_check_->value(1);
        bom_check_ = new Fl_Check_Button(left + 380, y + 108, 210, 25, "Remove leading UTF-8 BOM");
        bom_check_->value(0);
        embedded_newline_check_ = new Fl_Check_Button(left + 598, y + 108, 250, 25,
                                                       "Report quoted embedded newlines");
        embedded_newline_check_->value(1);
        bind(delimiter_choice_, Action::options_changed);
        bind(custom_delimiter_, Action::options_changed);
        bind(header_check_, Action::options_changed);
        bind(bom_check_, Action::options_changed);
        bind(embedded_newline_check_, Action::options_changed);

        const int source_y = y + 140;
        const int source_height = std::max(100, (height - 174) * 30 / 100);
        auto* source_caption = new Fl_Box(left, source_y, full, 20,
                                          "Source bytes — editable when safe UTF-8; encoding-issue files remain byte-preserved and read-only");
        source_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        source_caption->labelfont(FL_HELVETICA_BOLD);
        source_ = new Fl_Multiline_Input(left, source_y + 22, full, source_height);
        source_->maximum_size(static_cast<int>(csv::kCsvRepairMaximumInputBytes));
        source_->textsize(11);
        source_->wrap(1);
        source_->when(FL_WHEN_CHANGED);
        source_->callback(source_changed_callback, this);

        const int tabs_y = source_y + source_height + 8;
        const int tabs_height = std::max(170, height - source_height - 178);
        views_ = new Fl_Tabs(left, tabs_y, full, tabs_height);
        views_->begin();

        rows_page_ = new Fl_Group(left, tabs_y + 24, full, tabs_height - 24, "Rows and preview");
        rows_page_->begin();
        const int inside_y = tabs_y + 30;
        const int inside_height = tabs_height - 38;
        const int row_column = std::max(210, full * 31 / 100);
        const int inner_gap = 10;
        row_list_ = new Fl_Browser(left, inside_y, row_column, inside_height);
        row_list_->textsize(10);
        row_list_->when(FL_WHEN_CHANGED);
        bind(row_list_, Action::row_selected);
        const int review_x = left + row_column + inner_gap;
        const int review_width = std::max(180, full - row_column - inner_gap);
        const int button_y = inside_y;
        accept_button_ = add_button(review_x, button_y, 190, "Include selected candidate", Action::accept_candidate);
        accept_button_->deactivate();
        revert_button_ = add_button(review_x + 198, button_y, 138, "Use original row", Action::revert_candidate);
        revert_button_->deactivate();
        auto* row_detail_caption = new Fl_Box(review_x, inside_y + 34, review_width, 18,
                                               "Selected logical row and review candidate");
        row_detail_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        row_detail_caption->labelfont(FL_HELVETICA_BOLD);
        row_detail_ = add_read_only(review_x, inside_y + 54, review_width,
                                    std::max(70, inside_height * 35 / 100), 16U << 10U);
        row_detail_->value("Select a row to compare exact source bytes with any candidate.");
        auto* preview_caption = new Fl_Box(review_x, inside_y + 58 + std::max(70, inside_height * 35 / 100),
                                           review_width, 18, "Output preview — only explicitly accepted row candidates are included");
        preview_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        preview_caption->labelfont(FL_HELVETICA_BOLD);
        preview_ = add_read_only(review_x,
                                 inside_y + 78 + std::max(70, inside_height * 35 / 100),
                                 review_width,
                                 std::max(55, inside_height - (78 + std::max(70, inside_height * 35 / 100))),
                                 kMaximumPreviewDisplayBytes + 128U);
        preview_->value("No preview generated.");
        rows_page_->end();

        findings_page_ = new Fl_Group(left, tabs_y + 24, full, tabs_height - 24, "Findings and validation");
        findings_page_->begin();
        findings_summary_ = new Fl_Box(left, inside_y, full, 34, "No CSV report yet.");
        findings_summary_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        findings_summary_->labelsize(11);
        const int findings_width = std::max(220, full * 43 / 100);
        findings_ = new Fl_Browser(left, inside_y + 38, findings_width, std::max(70, inside_height - 38));
        findings_->textsize(10);
        findings_->when(FL_WHEN_CHANGED);
        bind(findings_, Action::finding_selected);
        const int finding_detail_x = left + findings_width + inner_gap;
        finding_detail_ = add_read_only(finding_detail_x, inside_y + 38,
                                        std::max(180, full - findings_width - inner_gap),
                                        std::max(70, inside_height - 38), 16U << 10U);
        finding_detail_->value("Build a preview to see exact byte offsets, logical row numbers, physical line spans, and explanations.");
        findings_page_->end();

        views_->end();
        page_->end();
        parent_->end();
    }

    static void source_changed_callback(Fl_Widget*, void* raw) {
        auto* self = static_cast<Impl*>(raw);
        if (self != nullptr && !self->busy_ && !self->suppress_source_callback_) {
            self->source_changed();
        }
    }

    static void poll_callback(void* raw) {
        auto* self = static_cast<Impl*>(raw);
        if (self == nullptr) return;
        self->poll_scheduled_ = false;
        self->poll_completion();
        if (self->busy_) self->schedule_poll();
    }

    void schedule_poll() {
        if (poll_scheduled_) return;
        poll_scheduled_ = true;
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    void set_status(std::string_view text) {
        const auto safe = safe_byte_preview(text, 900U);
        status_->copy_label(safe.c_str());
        status_->redraw();
    }

    [[nodiscard]] std::string editor_text() const {
        const char* raw = source_->value();
        return raw == nullptr ? std::string{} : std::string(raw);
    }

    [[nodiscard]] csv::CsvRepairOptions options() const {
        csv::CsvRepairOptions result;
        result.first_row_is_header = header_check_->value() != 0;
        result.remove_utf8_bom_in_preview = bom_check_->value() != 0;
        result.report_valid_embedded_newlines = embedded_newline_check_->value() != 0;
        switch (delimiter_choice_->value()) {
        case 0:
            break;
        case 1:
            result.delimiter = ',';
            break;
        case 2:
            result.delimiter = ';';
            break;
        case 3:
            result.delimiter = '\t';
            break;
        case 4:
            result.delimiter = '|';
            break;
        case 5: {
            const char* raw = custom_delimiter_->value();
            const std::string value = raw == nullptr ? std::string{} : std::string(raw);
            if (value.size() != 1U) {
                throw std::invalid_argument("Choose exactly one printable ASCII custom delimiter.");
            }
            result.delimiter = value.front();
            break;
        }
        default:
            throw std::invalid_argument("Choose a supported delimiter option.");
        }
        return result;
    }

    void invalidate_report(std::string_view reason) {
        report_.reset();
        accepted_candidates_.clear();
        output_preview_.clear();
        findings_->clear();
        findings_summary_->copy_label("No current CSV report.");
        row_list_->clear();
        row_detail_->value("Build a preview, then select a logical row to review it.");
        finding_detail_->value("No current findings. Run CSV Repair after changing the source or settings.");
        preview_->value("The previous output preview was cleared.");
        copy_button_->deactivate();
        export_button_->deactivate();
        accept_button_->deactivate();
        revert_button_->deactivate();
        set_status(reason);
    }

    void source_changed() {
        source_bytes_ = editor_text();
        source_path_.clear();
        source_read_only_ = false;
        invalidate_report("Source changed. Build a new preview before copying or exporting.");
    }

    void begin_open() {
        if (busy_) return;
        std::string error;
        const auto selected = choose_path(false, error);
        if (!error.empty()) set_status(error);
        if (!selected) return;
        invalidate_report("Loading a bounded local CSV file…");
        const auto path = *selected;
        launch("Reading the selected CSV locally…", [path](std::stop_token token) {
            Completion completion;
            completion.kind = Completion::Kind::loaded;
            const auto result = read_bounded_csv(path, token);
            completion.succeeded = result.error.empty();
            completion.status = result.error.empty() ?
                "CSV loaded locally. The source file has not been changed." : result.error;
            completion.loaded_bytes = result.bytes;
            completion.source_path = path;
            return completion;
        });
    }

    void begin_inspect() {
        if (busy_) return;
        if (!source_read_only_) source_bytes_ = editor_text();
        if (source_bytes_.size() > csv::kCsvRepairMaximumInputBytes) {
            set_status("CSV Repair accepts at most 1 MiB of source bytes.");
            return;
        }
        csv::CsvRepairOptions selected_options;
        try {
            selected_options = options();
        } catch (const std::invalid_argument& error) {
            set_status(error.what());
            return;
        }
        invalidate_report("Inspecting bounded CSV input locally…");
        const auto source = source_bytes_;
        launch("Building a cancellable local row preview…", [source, selected_options](std::stop_token token) {
            Completion completion;
            completion.kind = Completion::Kind::inspected;
            const auto result = csv::repair_csv(source, selected_options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                completion.status = "CSV preview could not complete (" + nudglet::to_string(error->code) +
                                    "): " + error->message;
                return completion;
            }
            completion.report = std::get<csv::CsvRepairReport>(result);
            completion.succeeded = true;
            completion.status = "Preview ready. Source bytes are unchanged; select row candidates to include them.";
            if (completion.report->findings_truncated) {
                completion.status.append(" Additional findings were omitted at the core limit.");
            }
            return completion;
        });
    }

    void launch(std::string status, std::function<Completion(std::stop_token)> job) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        busy_ = true;
        open_button_->deactivate();
        clear_button_->deactivate();
        inspect_button_->deactivate();
        cancel_button_->activate();
        copy_button_->deactivate();
        export_button_->deactivate();
        source_->deactivate();
        delimiter_choice_->deactivate();
        custom_delimiter_->deactivate();
        header_check_->deactivate();
        bom_check_->deactivate();
        embedded_newline_check_->deactivate();
        accept_button_->deactivate();
        revert_button_->deactivate();
        set_status(status);
        try {
            worker_ = std::jthread([this, token, job = std::move(job)](std::stop_token thread_stop) mutable {
                Completion completion;
                try {
                    completion = job(token);
                } catch (const std::exception&) {
                    completion.status = "The bounded CSV operation stopped after an internal processing error.";
                } catch (...) {
                    completion.status = "The bounded CSV operation stopped after an internal processing error.";
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completion.succeeded = false;
                    completion.status = "Cancellation was requested; the operation result was discarded.";
                    completion.loaded_bytes.clear();
                    completion.report.reset();
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(completion);
            });
            schedule_poll();
        } catch (const std::exception&) {
            busy_ = false;
            restore_controls();
            set_status("The local CSV worker could not be started.");
        }
    }

    void restore_controls() {
        open_button_->activate();
        clear_button_->activate();
        inspect_button_->activate();
        cancel_button_->deactivate();
        set_active(source_, (source_read_only_ ? 0 : 1) != 0);
        delimiter_choice_->activate();
        set_active(custom_delimiter_, (delimiter_choice_->value() == 5 ? 1 : 0) != 0);
        header_check_->activate();
        bom_check_->activate();
        embedded_newline_check_->activate();
        update_candidate_controls();
        update_export_controls();
    }

    void perform(Action action) {
        switch (action) {
        case Action::open:
            begin_open();
            break;
        case Action::clear_source:
            if (!busy_) {
                source_bytes_.clear();
                source_path_.clear();
                source_read_only_ = false;
                source_->readonly(0);
                source_->activate();
                suppress_source_callback_ = true;
                source_->value("");
                suppress_source_callback_ = false;
                invalidate_report("Source cleared. Paste text or open another local CSV file.");
            }
            break;
        case Action::inspect:
            begin_inspect();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                cancel_button_->deactivate();
                set_status("Cancellation requested. Waiting for the bounded operation to discard its result.");
            }
            break;
        case Action::accept_candidate:
            accept_selected_candidate();
            break;
        case Action::revert_candidate:
            revert_selected_candidate();
            break;
        case Action::copy_preview:
            copy_preview();
            break;
        case Action::export_preview:
            export_preview();
            break;
        case Action::finding_selected:
            display_selected_finding();
            break;
        case Action::row_selected:
            display_selected_row();
            break;
        case Action::source_changed:
            source_changed();
            break;
        case Action::options_changed:
            if (!busy_) invalidate_report("CSV settings changed. Build a new preview before copying or exporting.");
            set_active(custom_delimiter_, (delimiter_choice_->value() == 5 ? 1 : 0) != 0);
            break;
        }
    }

    void update_output_preview() {
        if (!report_) return;
        output_preview_ = build_selected_preview(*report_, accepted_candidates_, bom_check_->value() != 0);
        if (output_preview_.empty() && !report_->rows.empty()) {
            set_status("The selected candidates exceed the bounded 2 MiB output limit.");
            copy_button_->deactivate();
            export_button_->deactivate();
            preview_->value("The selected candidates exceeded the bounded output limit.");
            return;
        }
        std::string display = safe_byte_preview(output_preview_, kMaximumPreviewDisplayBytes);
        if (output_preview_.size() > kMaximumPreviewDisplayBytes) {
            display.append("\n\n[Preview display shortened. Copy and export use the complete bounded output.]");
        }
        preview_->value(display.c_str());
        update_export_controls();
    }

    void update_export_controls() {
        if (!report_ || busy_) {
            copy_button_->deactivate();
            export_button_->deactivate();
            return;
        }
        set_active(copy_button_, (safe_text_for_editor(output_preview_) ? 1 : 0) != 0);
        set_active(export_button_, (output_preview_.size() <= kMaximumExportBytes ? 1 : 0) != 0);
    }

    void refresh_rows() {
        row_list_->clear();
        if (!report_) return;
        accepted_candidates_.resize(report_->rows.size(), false);
        for (std::size_t index = 0U; index < report_->rows.size(); ++index) {
            const auto label = row_label(report_->rows[index], accepted_candidates_[index]);
            row_list_->add(label.c_str());
        }
        if (!report_->rows.empty()) row_list_->select(1);
        update_candidate_controls();
    }

    [[nodiscard]] std::optional<std::size_t> selected_row_index() const {
        if (row_list_->value() <= 0) return std::nullopt;
        const auto index = static_cast<std::size_t>(row_list_->value() - 1);
        if (!report_ || index >= report_->rows.size()) return std::nullopt;
        return index;
    }

    void display_selected_row() {
        const auto selected = selected_row_index();
        if (!selected.has_value()) {
            update_candidate_controls();
            return;
        }
        const auto index = *selected;
        const auto& row = report_->rows[index];
        std::ostringstream detail;
        detail << "Logical row " << row.row_number << "\nPhysical lines " << row.physical_line_start
               << "-" << row.physical_line_end << "\nByte offset " << row.byte_offset
               << ", length " << row.byte_length << "\nField count " << row.field_count
               << "\nStructurally valid: " << (row.structurally_valid ? "yes" : "no")
               << "\nContains quoted embedded newline: " << (row.contains_embedded_newline ? "yes" : "no")
               << "\n\nOriginal row bytes:\n" << safe_byte_preview(row.original_text, 4'000U);
        if (row.suggested_text.has_value()) {
            detail << "\n\nCandidate (review only):\n" << safe_byte_preview(*row.suggested_text, 4'000U)
                   << "\n\n" << row.suggestion_reason;
        } else {
            detail << "\n\nNo safe row candidate is available. The source row remains unchanged.";
        }
        row_detail_->value(detail.str().c_str());
        update_candidate_controls();
    }

    void update_candidate_controls() {
        if (busy_ || !report_) {
            accept_button_->deactivate();
            revert_button_->deactivate();
            return;
        }
        const auto selected = selected_row_index();
        if (!selected.has_value()) {
            accept_button_->deactivate();
            revert_button_->deactivate();
            return;
        }
        const auto index = *selected;
        const bool has_candidate = report_->rows[index].suggested_text.has_value();
        set_active(accept_button_, (has_candidate && !accepted_candidates_[index] ? 1 : 0) != 0);
        set_active(revert_button_, (accepted_candidates_[index] ? 1 : 0) != 0);
    }

    void accept_selected_candidate() {
        const auto selected = selected_row_index();
        if (!selected.has_value() || !report_ || !report_->rows[*selected].suggested_text.has_value()) return;
        accepted_candidates_[*selected] = true;
        const auto label = row_label(report_->rows[*selected], true);
        row_list_->text(static_cast<int>(*selected + 1U), label.c_str());
        display_selected_row();
        update_output_preview();
        set_status("Candidate included in the separate output preview. Source bytes remain unchanged.");
    }

    void revert_selected_candidate() {
        const auto selected = selected_row_index();
        if (!selected.has_value() || !report_) return;
        accepted_candidates_[*selected] = false;
        const auto label = row_label(report_->rows[*selected], false);
        row_list_->text(static_cast<int>(*selected + 1U), label.c_str());
        display_selected_row();
        update_output_preview();
        set_status("The selected row's original bytes are restored in the output preview.");
    }

    void display_selected_finding() {
        if (!report_ || findings_->value() <= 0) return;
        const auto index = static_cast<std::size_t>(findings_->value() - 1);
        if (index >= report_->findings.size()) return;
        const auto& finding = report_->findings[index];
        std::ostringstream detail;
        detail << csv::to_string(finding.severity) << '/' << csv::to_string(finding.kind)
               << "\nByte offset " << finding.byte_offset << ", length " << finding.byte_length
               << " bytes\nLogical row " << (finding.row_number == 0U ? "unavailable" : std::to_string(finding.row_number))
               << "\nPhysical lines " << finding.physical_line_start << '-' << finding.physical_line_end
               << "\n\n" << finding.explanation;
        finding_detail_->value(detail.str().c_str());
    }

    void display_report(const csv::CsvRepairReport& report) {
        const auto summary = format_summary(report);
        findings_summary_->copy_label(summary.c_str());
        findings_->clear();
        for (std::size_t index = 0U; index < report.findings.size(); ++index) {
            const auto label = finding_label(report.findings[index], index);
            findings_->add(label.c_str());
        }
        finding_detail_->value(report.findings.empty()
                                   ? "No structural findings were reported for these settings."
                                   : "Select a finding to inspect its exact byte location, logical row, physical lines, and explanation.");
        refresh_rows();
        update_output_preview();
    }

    void copy_preview() {
        if (!report_ || !safe_text_for_editor(output_preview_)) {
            set_status("Clipboard copy requires valid UTF-8 output without NUL or unsafe control bytes. Use new-file export to preserve raw bytes.");
            return;
        }
        if (output_preview_.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            set_status("The output is too large for the clipboard API. Export it as a new file.");
            return;
        }
        Fl::copy(output_preview_.data(), static_cast<int>(output_preview_.size()), 1);
        set_status("The reviewed preview was copied. The source file remains unchanged.");
    }

    void export_preview() {
        if (!report_ || output_preview_.size() > kMaximumExportBytes) {
            set_status("Build a bounded preview before export.");
            return;
        }
        std::string error;
        const auto selected = choose_path(true, error);
        if (!error.empty()) set_status(error);
        if (!selected.has_value()) return;
        const auto destination = *selected;
        const auto source = source_path_;
        const auto bytes = output_preview_;
        launch("Creating a new CSV output file…", [source, destination, bytes](std::stop_token token) {
            Completion completion;
            completion.kind = Completion::Kind::exported;
            std::string write_error;
            completion.succeeded = write_new_csv(source, destination, bytes, token, write_error);
            completion.status = completion.succeeded
                ? "Preview exported to a new file. The source and existing files were preserved."
                : std::move(write_error);
            return completion;
        });
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(completion_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        if (!completed) return;
        if (worker_.joinable()) worker_.join();
        busy_ = false;
        restore_controls();
        if (completed->kind == Completion::Kind::loaded && completed->succeeded) {
            source_bytes_ = std::move(completed->loaded_bytes);
            source_path_ = std::move(completed->source_path);
            source_read_only_ = !safe_text_for_editor(source_bytes_);
            const auto display = safe_byte_preview(source_bytes_, csv::kCsvRepairMaximumInputBytes);
            suppress_source_callback_ = true;
            source_->value(display.c_str());
            source_->readonly(source_read_only_ ? 1 : 0);
            suppress_source_callback_ = false;
            invalidate_report("CSV loaded locally. Encoding bytes are preserved; build a preview to inspect them.");
            set_active(source_, (source_read_only_ ? 0 : 1) != 0);
        } else if (completed->kind == Completion::Kind::inspected && completed->succeeded && completed->report) {
            report_ = std::move(completed->report);
            accepted_candidates_.assign(report_->rows.size(), false);
            display_report(*report_);
            if (!report_->valid_utf8 || report_->parsing_skipped) {
                completed->status.append(" Encoding issues were preserved; conversion and row parsing were skipped where unsafe.");
            }
        } else if (completed->kind == Completion::Kind::exported && completed->succeeded) {
            set_status(completed->status);
            return;
        } else if (completed->kind == Completion::Kind::inspected) {
            report_.reset();
            accepted_candidates_.clear();
            output_preview_.clear();
            findings_->clear();
            row_list_->clear();
            row_detail_->value(completed->status.c_str());
            finding_detail_->value("The preview could not be built. Correct the settings or reduce the source size, then try again.");
            preview_->value("No preview generated.");
        }
        set_status(completed->status);
        page_->redraw();
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Tabs* views_{};
    Fl_Group* rows_page_{};
    Fl_Group* findings_page_{};
    Fl_Button* open_button_{};
    Fl_Button* clear_button_{};
    Fl_Button* inspect_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* accept_button_{};
    Fl_Button* revert_button_{};
    Fl_Button* copy_button_{};
    Fl_Button* export_button_{};
    Fl_Choice* delimiter_choice_{};
    Fl_Input* custom_delimiter_{};
    Fl_Check_Button* header_check_{};
    Fl_Check_Button* bom_check_{};
    Fl_Check_Button* embedded_newline_check_{};
    Fl_Box* status_{};
    Fl_Box* findings_summary_{};
    Fl_Multiline_Input* source_{};
    Fl_Browser* row_list_{};
    Fl_Multiline_Input* row_detail_{};
    Fl_Multiline_Input* preview_{};
    Fl_Browser* findings_{};
    Fl_Multiline_Input* finding_detail_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
    std::filesystem::path source_path_;
    std::string source_bytes_;
    std::string output_preview_;
    std::vector<bool> accepted_candidates_;
    std::optional<csv::CsvRepairReport> report_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::stop_source cancellation_;
    std::jthread worker_;
    bool source_read_only_{};
    bool suppress_source_callback_{};
    bool busy_{};
    bool poll_scheduled_{};
};

CsvRepairWorkspace::CsvRepairWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

CsvRepairWorkspace::~CsvRepairWorkspace() = default;

} // namespace nudglet::desktop
