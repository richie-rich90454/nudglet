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

#include "csv_locale_normalizer_workspace.h"

#include "nudglet/diagnostics/csv_locale_normalizer.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>
#include <FL/fl_draw.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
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

constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumReadChunkBytes = 16U << 10U;
constexpr std::size_t kMaximumPolicyTextBytes = 64U << 10U;
constexpr std::size_t kMaximumDisplayTextBytes = 64U << 10U;
constexpr std::size_t kPageSize = 25U;
constexpr std::size_t kMaximumCombinedPreviewBytes =
    csv::kCsvLocaleMaximumInputBytes + csv::kCsvLocaleMaximumPreviewBytes;
constexpr double kPollSeconds = 0.10;

enum class Action { open, analyze, cancel, previous_rows, next_rows, previous_findings, next_findings,
                    export_preview, source_changed, options_changed, row_selected, finding_selected };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    enum class Kind { loaded, analyzed, exported } kind{Kind::analyzed};
    std::optional<csv::CsvLocaleNormalizerReport> report;
    std::string source;
    std::string combined_preview;
    std::string status;
    bool succeeded{};
};

struct ReadResult {
    std::string contents;
    std::string error;
};

struct ParsedPolicy {
    csv::CsvColumnPolicy value;
};

[[nodiscard]] std::optional<std::filesystem::path> choose_path(bool output, std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title(output ? "Export normalized CSV as a new file" : "Open a local CSV text file");
    chooser.type(output ? Fl_Native_File_Chooser::BROWSE_SAVE_FILE : Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("CSV and text files\t*.{csv,tsv,txt}\nAll files\t*");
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

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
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

[[nodiscard]] ReadResult read_bounded_csv(const std::filesystem::path& path, std::stop_token cancellation) {
    ReadResult result;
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
        static_cast<unsigned long long>(size.QuadPart) <= csv::kCsvLocaleMaximumInputBytes;
    if (!ordinary) {
        CloseHandle(file);
        result.error = "Choose an ordinary local CSV/text file no larger than 1 MiB.";
        return result;
    }
    result.contents.reserve(static_cast<std::size_t>(size.QuadPart));
    std::array<char, kMaximumReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            result.contents.clear();
            result.error = "CSV loading was canceled.";
            return result;
        }
        DWORD count{};
        if (ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &count, nullptr) == 0) {
            CloseHandle(file);
            result.contents.clear();
            result.error = "The selected CSV file could not be read completely.";
            return result;
        }
        if (count == 0U) break;
        if (count > csv::kCsvLocaleMaximumInputBytes - result.contents.size()) {
            CloseHandle(file);
            result.contents.clear();
            result.error = "The file grew beyond the 1 MiB CSV limit while it was read.";
            return result;
        }
        result.contents.append(chunk.data(), count);
    }
    CloseHandle(file);
#else
    int flags = O_RDONLY | O_CLOEXEC;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(path.c_str(), flags);
    if (descriptor < 0) {
        result.error = "The selected CSV file could not be opened for local reading.";
        return result;
    }
    struct stat details {};
    if (::fstat(descriptor, &details) != 0 || !S_ISREG(details.st_mode) || details.st_size < 0 ||
        static_cast<unsigned long long>(details.st_size) > csv::kCsvLocaleMaximumInputBytes) {
        ::close(descriptor);
        result.error = "Choose an ordinary local CSV/text file no larger than 1 MiB.";
        return result;
    }
    result.contents.reserve(static_cast<std::size_t>(details.st_size));
    std::array<char, kMaximumReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(descriptor);
            result.contents.clear();
            result.error = "CSV loading was canceled.";
            return result;
        }
        const auto count = ::read(descriptor, chunk.data(), chunk.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) {
            ::close(descriptor);
            result.contents.clear();
            result.error = "The selected CSV file could not be read completely.";
            return result;
        }
        if (count == 0) break;
        const auto amount = static_cast<std::size_t>(count);
        if (amount > csv::kCsvLocaleMaximumInputBytes - result.contents.size()) {
            ::close(descriptor);
            result.contents.clear();
            result.error = "The file grew beyond the 1 MiB CSV limit while it was read.";
            return result;
        }
        result.contents.append(chunk.data(), amount);
    }
    ::close(descriptor);
#endif
    if (result.contents.find('\0') != std::string::npos) {
        result.contents.clear();
        result.error = "The selected file contains a NUL byte and is not accepted as CSV text.";
        return result;
    }
    if (cancellation.stop_requested()) {
        result.contents.clear();
        result.error = "CSV loading was canceled.";
    }
    return result;
}

[[nodiscard]] std::optional<csv::CsvLocale> parse_locale(int value, bool allow_automatic) {
    using csv::CsvLocale;
    if (allow_automatic) {
        switch (value) {
        case 0: return CsvLocale::automatic;
        case 1: return CsvLocale::english_us;
        case 2: return CsvLocale::english_uk;
        case 3: return CsvLocale::german;
        case 4: return CsvLocale::french;
        case 5: return CsvLocale::spanish;
        case 6: return CsvLocale::italian;
        case 7: return CsvLocale::portuguese;
        case 8: return CsvLocale::dutch;
        default: return std::nullopt;
        }
    }
    switch (value) {
    case 0: return CsvLocale::english_us;
    case 1: return CsvLocale::english_uk;
    case 2: return CsvLocale::german;
    case 3: return CsvLocale::french;
    case 4: return CsvLocale::spanish;
    case 5: return CsvLocale::italian;
    case 6: return CsvLocale::portuguese;
    case 7: return CsvLocale::dutch;
    default: return std::nullopt;
    }
}

[[nodiscard]] std::optional<csv::CsvColumnPolicy> parse_policy_line(std::string_view line) {
    if (line.empty()) return std::nullopt;
    std::array<std::string_view, 4U> parts{};
    std::size_t count = 0U;
    while (true) {
        if (count == parts.size()) return std::nullopt;
        const auto colon = line.find(':');
        parts[count++] = line.substr(0U, colon);
        if (colon == std::string_view::npos) break;
        line.remove_prefix(colon + 1U);
    }
    if (count < 2U || parts[0].empty() || parts[1].empty()) return std::nullopt;
    std::size_t index{};
    const auto [end, error] = std::from_chars(parts[0].data(), parts[0].data() + parts[0].size(), index);
    if (error != std::errc{} || end != parts[0].data() + parts[0].size() ||
        index >= csv::kCsvLocaleMaximumFieldsPerRow) return std::nullopt;

    csv::CsvColumnPolicy policy;
    policy.column_index = index;
    if (parts[1] == "text") policy.type = csv::CsvColumnType::text;
    else if (parts[1] == "number") policy.type = csv::CsvColumnType::number;
    else if (parts[1] == "date") policy.type = csv::CsvColumnType::date;
    else if (parts[1] == "boolean") policy.type = csv::CsvColumnType::boolean;
    else if (parts[1] == "identifier") policy.type = csv::CsvColumnType::identifier;
    else return std::nullopt;

    if (count >= 3U) {
        if (policy.type == csv::CsvColumnType::date) {
            if (parts[2] == "auto") policy.date_order = csv::CsvDateOrder::automatic;
            else if (parts[2] == "dmy") policy.date_order = csv::CsvDateOrder::day_month_year;
            else if (parts[2] == "mdy") policy.date_order = csv::CsvDateOrder::month_day_year;
            else if (parts[2] == "ymd") policy.date_order = csv::CsvDateOrder::year_month_day;
            else return std::nullopt;
            if (count != 3U) return std::nullopt;
        } else if (policy.type == csv::CsvColumnType::number && parts[2] == "allow-id" && count == 3U) {
            policy.allow_identifier_conversion = true;
        } else {
            return std::nullopt;
        }
    }
    return policy;
}

[[nodiscard]] std::optional<std::vector<csv::CsvColumnPolicy>> parse_policies(std::string_view text,
                                                                               std::string& error) {
    if (text.size() > kMaximumPolicyTextBytes) {
        error = "Column policies exceed the 64 KiB configuration limit.";
        return std::nullopt;
    }
    std::vector<csv::CsvColumnPolicy> policies;
    while (!text.empty()) {
        const auto newline = text.find('\n');
        auto line = text.substr(0U, newline);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1U);
        if (!line.empty()) {
            if (policies.size() >= csv::kCsvLocaleMaximumPolicies) {
                error = "Enter no more than 4,096 column policies.";
                return std::nullopt;
            }
            const auto parsed = parse_policy_line(line);
            if (!parsed) {
                error = "Use one policy per line: INDEX:text|number|date|boolean|identifier, with optional date order (auto/dmy/mdy/ymd) or number:allow-id.";
                return std::nullopt;
            }
            if (std::any_of(policies.begin(), policies.end(), [&](const auto& existing) {
                    return existing.column_index == parsed->column_index;
                })) {
                error = "Each zero-based column index may have only one policy.";
                return std::nullopt;
            }
            policies.push_back(*parsed);
        }
        if (newline == std::string_view::npos) break;
        text.remove_prefix(newline + 1U);
    }
    std::sort(policies.begin(), policies.end(), [](const auto& left, const auto& right) {
        return left.column_index < right.column_index;
    });
    return policies;
}

[[nodiscard]] std::optional<char> parse_delimiter(const Fl_Choice& choice, const Fl_Input& custom,
                                                   std::string& error) {
    switch (choice.value()) {
    case 0: return std::nullopt;
    case 1: return ',';
    case 2: return ';';
    case 3: return '\t';
    case 4: return '|';
    case 5: {
        const char* raw = custom.value();
        if (raw == nullptr || raw[0] == '\0' || raw[1] != '\0') {
            error = "Enter exactly one printable ASCII custom delimiter.";
            return std::nullopt;
        }
        const auto byte = static_cast<unsigned char>(raw[0]);
        if (byte < 0x20U || byte > 0x7eU || byte == '"') {
            error = "Custom delimiter must be one printable ASCII character other than a quote.";
            return std::nullopt;
        }
        return raw[0];
    }
    default:
        error = "Choose a supported CSV delimiter.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<csv::CsvLocaleNormalizerOptions> read_options(
    const Fl_Choice& delimiter_choice, const Fl_Input& custom_delimiter, const Fl_Choice& source_locale,
    const Fl_Choice& target_locale, const Fl_Choice& date_format, const Fl_Choice& boolean_format,
    const Fl_Check_Button& header, const Fl_Multiline_Input& policies_input, std::string& error) {
    csv::CsvLocaleNormalizerOptions options;
    const int delimiter_index = delimiter_choice.value();
    auto delimiter = parse_delimiter(delimiter_choice, custom_delimiter, error);
    if (!error.empty()) return std::nullopt;
    if (delimiter_index != 0) options.delimiter = *delimiter;

    const auto source = parse_locale(source_locale.value(), true);
    const auto target = parse_locale(target_locale.value(), false);
    if (!source || !target) {
        error = "Choose valid source and target locales.";
        return std::nullopt;
    }
    options.source_locale = *source;
    options.target_locale = *target;
    options.first_row_is_header = header.value() != 0;
    switch (date_format.value()) {
    case 0: options.target_date_format = csv::CsvDateFormat::iso_8601; break;
    case 1: options.target_date_format = csv::CsvDateFormat::day_month_year_slash; break;
    case 2: options.target_date_format = csv::CsvDateFormat::month_day_year_slash; break;
    case 3: options.target_date_format = csv::CsvDateFormat::year_month_day_dash; break;
    case 4: options.target_date_format = csv::CsvDateFormat::day_month_year_dot; break;
    default: error = "Choose a target date format."; return std::nullopt;
    }
    switch (boolean_format.value()) {
    case 0: options.boolean_format = csv::CsvBooleanFormat::localized; break;
    case 1: options.boolean_format = csv::CsvBooleanFormat::lowercase_true_false; break;
    case 2: options.boolean_format = csv::CsvBooleanFormat::title_case_true_false; break;
    case 3: options.boolean_format = csv::CsvBooleanFormat::uppercase_true_false; break;
    default: error = "Choose a boolean output format."; return std::nullopt;
    }
    const char* raw_policies = policies_input.value();
    auto policies = parse_policies(raw_policies == nullptr ? std::string_view{} : std::string_view(raw_policies), error);
    if (!policies) return std::nullopt;
    options.columns = std::move(*policies);
    return options;
}

[[nodiscard]] std::optional<std::string> build_combined_preview(
    std::string_view source, const csv::CsvLocaleNormalizerReport& report, std::stop_token cancellation,
    std::string& error) {
    if (report.preview_text != source || report.input_bytes != source.size()) {
        error = "The normalizer did not return the exact source snapshot; export is disabled.";
        return std::nullopt;
    }
    std::string preview;
    preview.reserve(std::min(kMaximumCombinedPreviewBytes, source.size() + report.candidate_count * 16U));
    std::size_t cursor = 0U;
    for (const auto& row : report.rows) {
        if (cancellation.stop_requested()) {
            error = "Candidate preview assembly was canceled.";
            return std::nullopt;
        }
        if (row.byte_offset < cursor || row.byte_offset > source.size() ||
            row.byte_length > source.size() - row.byte_offset) {
            error = "A row candidate fell outside the source snapshot; export is disabled.";
            return std::nullopt;
        }
        const auto unchanged = source.substr(cursor, row.byte_offset - cursor);
        if (unchanged.size() > kMaximumCombinedPreviewBytes - preview.size()) {
            error = "The combined normalized preview exceeds the 3 MiB display/export limit.";
            return std::nullopt;
        }
        preview.append(unchanged);
        const auto row_text = row.suggested_text.has_value()
            ? std::string_view(*row.suggested_text)
            : source.substr(row.byte_offset, row.byte_length);
        if (row_text.size() > kMaximumCombinedPreviewBytes - preview.size()) {
            error = "The combined normalized preview exceeds the 3 MiB display/export limit.";
            return std::nullopt;
        }
        preview.append(row_text);
        cursor = row.byte_offset + row.byte_length;
    }
    const auto tail = source.substr(cursor);
    if (tail.size() > kMaximumCombinedPreviewBytes - preview.size()) {
        error = "The combined normalized preview exceeds the 3 MiB display/export limit.";
        return std::nullopt;
    }
    preview.append(tail);
    return preview;
}

[[nodiscard]] bool write_new_csv(const std::filesystem::path& source,
                                 const std::filesystem::path& destination,
                                 std::string_view contents, std::stop_token cancellation,
                                 std::string& error) {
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
        error = "Choose a new output path. The source CSV is never replaced.";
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
        error = GetLastError() == ERROR_FILE_EXISTS || GetLastError() == ERROR_ALREADY_EXISTS
            ? "That output already exists. Choose another name; existing files are never replaced."
            : "A new normalized CSV file could not be created.";
        return false;
    }
    bool succeeded = true;
    std::size_t position = 0U;
    while (succeeded && position < contents.size()) {
        if (cancellation.stop_requested()) {
            error = "Export was canceled; the incomplete new file will be removed.";
            succeeded = false;
            break;
        }
        const DWORD request = static_cast<DWORD>(std::min<std::size_t>(contents.size() - position, 1U << 20U));
        DWORD written{};
        if (WriteFile(file, contents.data() + position, request, &written, nullptr) == 0 || written == 0U) {
            error = "The complete normalized preview could not be written.";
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
    int flags = O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC;
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(destination.c_str(), flags, S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        error = errno == EEXIST ? "That output already exists. Choose another name; existing files are never replaced."
                                : "A new normalized CSV file could not be created.";
        return false;
    }
    bool succeeded = true;
    std::size_t position = 0U;
    while (succeeded && position < contents.size()) {
        if (cancellation.stop_requested()) {
            error = "Export was canceled; the incomplete new file will be removed.";
            succeeded = false;
            break;
        }
        const auto written = ::write(descriptor, contents.data() + position,
                                     std::min<std::size_t>(contents.size() - position, 1U << 20U));
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            error = "The complete normalized preview could not be written.";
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

[[nodiscard]] std::string escaped_display(std::string_view input, std::size_t maximum = 24U << 10U) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string output;
    output.reserve(std::min(input.size() + 32U, maximum + 32U));
    for (std::size_t offset = 0U; offset < input.size();) {
        if (output.size() >= maximum) {
            output.append("\n[display truncated]");
            break;
        }
        const auto byte_value = input[offset];
        const auto byte = static_cast<unsigned char>(byte_value);
        if (byte == '\n') { output.append("\\n"); ++offset; }
        else if (byte == '\r') { output.append("\\r"); ++offset; }
        else if (byte == '\t') { output.append("\\t"); ++offset; }
        else if (byte < 0x20U || byte == 0x7fU) {
            output.append("\\x");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0fU]);
            ++offset;
        } else {
            std::size_t width = 1U;
            if ((byte & 0xe0U) == 0xc0U) width = 2U;
            else if ((byte & 0xf0U) == 0xe0U) width = 3U;
            else if ((byte & 0xf8U) == 0xf0U) width = 4U;
            if (width > input.size() - offset || width > maximum - std::min(output.size(), maximum)) {
                output.append("\n[display truncated]");
                break;
            }
            output.append(input.substr(offset, width));
            offset += width;
        }
    }
    return output;
}

void make_caption(int x, int y, int width, const char* text) {
    auto* box = new Fl_Box(x, y, width, 21, text);
    box->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    box->labelfont(FL_HELVETICA_BOLD);
    box->labelsize(13);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* text, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 34, text);
    button->labelsize(13);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

} // namespace

class CsvLocaleNormalizerWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) {
        build_page();
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        parent_tabs_->remove(page_);
        delete page_;
    }

private:
    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_completion();
        Fl::repeat_timeout(kPollSeconds, poll_callback, self);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    void bind(Fl_Widget* widget, Action action, std::size_t index) {
        contexts_[index] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[index]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = std::max(parent_tabs_->w(), 360);
        const int height = std::max(parent_tabs_->h(), 700);
        const int left = x + 18;
        const int full = width - 36;
        const int gap = 14;
        const int left_width = std::max(150, (full - gap) * 53 / 100);
        const int right_x = left + left_width + gap;
        const int right_width = std::max(120, full - left_width - gap);

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "CSV Locale Normalizer");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 18, full, 48,
            "Normalize explicitly selected CSV columns locally. Review row candidates and validation findings, then export a separate candidate file. Identifier-like values remain text unless you explicitly allow conversion for that number column. The source is never modified.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(13);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        open_button_ = make_button(left, y + 72, 190, "Open local CSV…");
        analyze_button_ = make_button(left + 200, y + 72, 210, "Build normalization preview", true);
        cancel_button_ = make_button(left + 420, y + 72, 100, "Cancel");
        cancel_button_->deactivate();
        export_button_ = make_button(left + 530, y + 72, 230, "Export preview as new file…");
        export_button_->deactivate();
        status_ = new Fl_Box(left, y + 110, full, 28, "Paste UTF-8 CSV text or open a local file. Input limit: 1 MiB.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        make_caption(left, y + 143, left_width, "Source CSV (editable; original is preserved)");
        source_ = new Fl_Multiline_Input(left, y + 166, left_width, 220);
        source_->maximum_size(static_cast<int>(csv::kCsvLocaleMaximumInputBytes));
        source_->textsize(12);
        source_->wrap(1);
        source_->when(FL_WHEN_CHANGED);

        make_caption(right_x, y + 143, right_width, "Dialect, locale, and output settings");
        make_caption(right_x, y + 166, 118, "Delimiter");
        delimiter_choice_ = new Fl_Choice(right_x, y + 188, 132, 30);
        delimiter_choice_->add("Auto|Comma|Semicolon|Tab|Pipe|Custom ASCII");
        delimiter_choice_->value(0);
        custom_delimiter_ = new Fl_Input(right_x + 144, y + 188, std::max(50, right_width - 144), 30);
        custom_delimiter_->maximum_size(1);
        custom_delimiter_->value("|");
        custom_delimiter_->deactivate();

        make_caption(right_x, y + 222, 105, "Source locale");
        source_locale_ = new Fl_Choice(right_x, y + 244, std::max(105, right_width / 2 - 8), 30);
        source_locale_->add("Auto|en-US|en-GB|de-DE|fr-FR|es-ES|it-IT|pt-PT|nl-NL");
        source_locale_->value(0);
        const int target_x = right_x + std::max(105, right_width / 2 - 8) + 10;
        make_caption(target_x, y + 222, std::max(105, right_width - (target_x - right_x)), "Target locale");
        target_locale_ = new Fl_Choice(target_x, y + 244, std::max(105, right_width - (target_x - right_x)), 30);
        target_locale_->add("en-US|en-GB|de-DE|fr-FR|es-ES|it-IT|pt-PT|nl-NL");
        target_locale_->value(0);

        make_caption(right_x, y + 278, std::max(110, right_width / 2 - 8), "Date output");
        date_format_ = new Fl_Choice(right_x, y + 300, std::max(110, right_width / 2 - 8), 30);
        date_format_->add("ISO 8601|DMY slash|MDY slash|YMD dash|DMY dot");
        date_format_->value(0);
        const int boolean_x = right_x + std::max(110, right_width / 2 - 8) + 10;
        make_caption(boolean_x, y + 278, std::max(100, right_width - (boolean_x - right_x)), "Boolean output");
        boolean_format_ = new Fl_Choice(boolean_x, y + 300, std::max(100, right_width - (boolean_x - right_x)), 30);
        boolean_format_->add("Localized|lowercase|Title case|UPPERCASE");
        boolean_format_->value(0);
        header_ = new Fl_Check_Button(right_x, y + 334, right_width, 26, "First row is a header (preserved, not converted)");
        header_->value(1);

        make_caption(right_x, y + 361, right_width,
                     "Column policies, one per line: INDEX:type[:date-order or allow-id]");
        policies_ = new Fl_Multiline_Input(right_x, y + 384, right_width, 64);
        policies_->maximum_size(static_cast<int>(kMaximumPolicyTextBytes));
        policies_->textsize(12);
        policies_->value("1:number\n2:date:auto\n3:boolean");

        const int review_y = y + 398;
        const int review_height = 108;
        make_caption(left, review_y, left_width, "Logical rows and candidate status");
        rows_ = new Fl_Browser(left, review_y + 22, left_width, review_height);
        rows_->type(FL_HOLD_BROWSER);
        rows_->textsize(11);
        rows_->callback(action_callback, &contexts_[11]);
        make_caption(right_x, review_y, right_width, "Validation and anomaly findings");
        findings_ = new Fl_Browser(right_x, review_y + 22, right_width, review_height);
        findings_->type(FL_HOLD_BROWSER);
        findings_->textsize(11);
        findings_->callback(action_callback, &contexts_[12]);

        previous_rows_ = make_button(left, review_y + review_height + 26, 114, "Previous rows");
        next_rows_ = make_button(left + 124, review_y + review_height + 26, 104, "Next rows");
        page_rows_status_ = new Fl_Box(left + 238, review_y + review_height + 26,
                                       std::max(80, left_width - 238), 34, "No rows.");
        page_rows_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_rows_status_->labelsize(11);
        previous_findings_ = make_button(right_x, review_y + review_height + 26, 132, "Previous findings");
        next_findings_ = make_button(right_x + 142, review_y + review_height + 26, 126, "Next findings");
        page_findings_status_ = new Fl_Box(right_x + 276, review_y + review_height + 26,
                                           std::max(70, right_width - 276), 34, "No findings.");
        page_findings_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        page_findings_status_->labelsize(11);
        previous_rows_->deactivate();
        next_rows_->deactivate();
        previous_findings_->deactivate();
        next_findings_->deactivate();

        const int detail_y = review_y + review_height + 66;
        make_caption(left, detail_y, full, "Selected row detail (capped display; candidate preview retains bounded full content)");
        row_detail_ = new Fl_Multiline_Input(left, detail_y + 22, full, 62);
        row_detail_->readonly(1);
        row_detail_->textsize(11);
        row_detail_->maximum_size(static_cast<int>(kMaximumDisplayTextBytes));
        row_detail_->value("Select a row for its original and suggested text, with display-safe control character escaping.");

        const int preview_y = detail_y + 90;
        make_caption(left, preview_y, full, "Combined normalization candidate — unchanged rows and source bytes are preserved");
        preview_ = new Fl_Multiline_Input(left, preview_y + 22, full,
                                          std::max(56, height - (preview_y - y) - 28));
        preview_->readonly(1);
        preview_->textsize(11);
        preview_->maximum_size(static_cast<int>(kMaximumCombinedPreviewBytes));
        preview_->wrap(1);
        preview_->value("No candidate preview yet. Analysis never changes the source; only reviewed suggestions appear in this output.");

        bind(open_button_, Action::open, 0U);
        bind(analyze_button_, Action::analyze, 1U);
        bind(cancel_button_, Action::cancel, 2U);
        bind(previous_rows_, Action::previous_rows, 3U);
        bind(next_rows_, Action::next_rows, 4U);
        bind(previous_findings_, Action::previous_findings, 5U);
        bind(next_findings_, Action::next_findings, 6U);
        bind(export_button_, Action::export_preview, 7U);
        bind(source_, Action::source_changed, 8U);
        bind(delimiter_choice_, Action::options_changed, 9U);
        bind(custom_delimiter_, Action::options_changed, 10U);
        bind(rows_, Action::row_selected, 11U);
        bind(findings_, Action::finding_selected, 12U);
        bind(source_locale_, Action::options_changed, 13U);
        bind(target_locale_, Action::options_changed, 14U);
        bind(date_format_, Action::options_changed, 15U);
        bind(boolean_format_, Action::options_changed, 16U);
        bind(header_, Action::options_changed, 17U);
        bind(policies_, Action::options_changed, 18U);
        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string_view value) {
        const auto bounded = std::string(value.substr(0U, 1U << 10U));
        status_->copy_label(bounded.c_str());
        status_->redraw();
    }

    template <typename Work>
    void launch(std::string_view label, Work work) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        set_busy(true);
        set_status(label);
        try {
            worker_ = std::jthread([this, token, work = std::move(work)](std::stop_token thread_stop) mutable {
                (void)thread_stop;
                Completion result;
                try {
                    result = work(token);
                } catch (const std::exception&) {
                    result.status = "The bounded local operation stopped after a processing error.";
                } catch (...) {
                    result.status = "The bounded local operation stopped after an unknown processing error.";
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(result);
            });
        } catch (const std::exception&) {
            set_busy(false);
            set_status("A local worker could not be started.");
        }
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void set_busy(bool busy) {
        busy_ = busy;
        set_active(source_, (busy ? 0 : 1) != 0);
        set_active(policies_, (busy ? 0 : 1) != 0);
        set_active(delimiter_choice_, (busy ? 0 : 1) != 0);
        set_active(custom_delimiter_, (busy ? 0 : 1) != 0);
        set_active(source_locale_, (busy ? 0 : 1) != 0);
        set_active(target_locale_, (busy ? 0 : 1) != 0);
        set_active(date_format_, (busy ? 0 : 1) != 0);
        set_active(boolean_format_, (busy ? 0 : 1) != 0);
        set_active(header_, (busy ? 0 : 1) != 0);
        set_active(open_button_, (busy ? 0 : 1) != 0);
        set_active(analyze_button_, (busy ? 0 : 1) != 0);
        set_active(cancel_button_, (busy ? 1 : 0) != 0);
        set_active(rows_, (busy ? 0 : 1) != 0);
        set_active(findings_, (busy ? 0 : 1) != 0);
        set_active(export_button_, (!busy && report_.has_value() ? 1 : 0) != 0);
        if (busy) {
            previous_rows_->deactivate();
            next_rows_->deactivate();
            previous_findings_->deactivate();
            next_findings_->deactivate();
        } else {
            update_page_controls();
        }
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(completion_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completed->kind == Completion::Kind::loaded) {
            if (!completed->succeeded) {
                set_status(completed->status);
                return;
            }
            source_->value(completed->source.c_str());
            source_path_ = std::move(pending_source_path_);
            invalidate_preview("CSV loaded locally. The source remains unchanged; configure and analyze to review candidates.");
            return;
        }
        if (completed->kind == Completion::Kind::analyzed) {
            if (!completed->succeeded || !completed->report) {
                report_.reset();
                combined_preview_.clear();
                update_page_controls();
                export_button_->deactivate();
                preview_->value("No complete candidate preview is available. Correct the input or configuration and analyze again.");
                set_status(completed->status);
                return;
            }
            report_ = std::move(completed->report);
            combined_preview_ = std::move(completed->combined_preview);
            row_page_ = 0U;
            finding_page_ = 0U;
            render_rows();
            render_findings();
            row_detail_->value("Select a row to compare its original and suggested text.");
            preview_->value(combined_preview_.c_str());
            std::string summary = "Analysis complete: " + std::to_string(report_->rows.size()) +
                " logical row(s), " + std::to_string(report_->candidate_count) + " row candidate(s), " +
                std::to_string(report_->findings.size()) + " finding(s). Delimiter: ";
            summary.append(report_->delimiter == '\t' ? "tab" : std::string(1U, report_->delimiter));
            summary.append(report_->delimiter_was_detected ? " (detected)" : " (selected)");
            if (report_->delimiter_detection_ambiguous) summary.append("; detection is ambiguous");
            if (report_->findings_truncated) summary.append("; findings reached the core limit");
            status_->copy_label(summary.c_str());
            export_button_->activate();
            return;
        }
        set_status(completed->status);
    }

    void render_rows() {
        rows_->clear();
        if (!report_ || report_->rows.empty()) {
            page_rows_status_->copy_label("No parsed rows.");
            return;
        }
        const auto first = row_page_ * kPageSize;
        const auto last = std::min(report_->rows.size(), first + kPageSize);
        for (std::size_t index = first; index < last; ++index) {
            const auto& row = report_->rows[index];
            std::string label = "Row " + std::to_string(row.row_number) + "  lines " +
                std::to_string(row.physical_line_start) + "–" + std::to_string(row.physical_line_end) +
                (row.structurally_valid ? "  valid" : "  malformed; preserved") +
                (row.suggested_text ? "  candidate" : "");
            rows_->add(label.c_str());
        }
        const std::string page = "Rows " + std::to_string(first + 1U) + "–" +
            std::to_string(last) + " of " + std::to_string(report_->rows.size());
        page_rows_status_->copy_label(page.c_str());
    }

    void render_findings() {
        findings_->clear();
        if (!report_ || report_->findings.empty()) {
            page_findings_status_->copy_label("No findings.");
            return;
        }
        const auto first = finding_page_ * kPageSize;
        const auto last = std::min(report_->findings.size(), first + kPageSize);
        for (std::size_t index = first; index < last; ++index) {
            const auto& finding = report_->findings[index];
            const std::string label = "[" + std::string(csv::to_string(finding.severity)) + "] row " +
                std::to_string(finding.row_number) + " col " + std::to_string(finding.column_index) +
                "  " + std::string(csv::to_string(finding.kind));
            findings_->add(label.c_str());
        }
        const std::string page = "Findings " + std::to_string(first + 1U) + "–" +
            std::to_string(last) + " of " + std::to_string(report_->findings.size());
        page_findings_status_->copy_label(page.c_str());
    }

    void show_selected_row() {
        if (!report_ || rows_->value() <= 0) return;
        const auto index = row_page_ * kPageSize + static_cast<std::size_t>(rows_->value() - 1);
        if (index >= report_->rows.size()) return;
        const auto& row = report_->rows[index];
        std::string detail = "Row " + std::to_string(row.row_number) + ", physical lines " +
            std::to_string(row.physical_line_start) + "–" + std::to_string(row.physical_line_end) +
            (row.structurally_valid ? "; structure valid" : "; malformed and left unchanged") +
            "; original: ";
        detail.append(escaped_display(row.original_text));
        detail.append("\nCandidate: ");
        detail.append(row.suggested_text ? escaped_display(*row.suggested_text) : "(no change)");
        row_detail_->value(detail.c_str());
    }

    void show_selected_finding() {
        if (!report_ || findings_->value() <= 0) return;
        const auto index = finding_page_ * kPageSize + static_cast<std::size_t>(findings_->value() - 1);
        if (index >= report_->findings.size()) return;
        const auto& finding = report_->findings[index];
        std::string detail = "[" + std::string(csv::to_string(finding.severity)) + "] " +
            std::string(csv::to_string(finding.kind)) + " — row " + std::to_string(finding.row_number) +
            ", column " + std::to_string(finding.column_index) + ", source byte range [" +
            std::to_string(finding.byte_offset) + ", " +
            std::to_string(finding.byte_offset + finding.byte_length) + "): " + finding.explanation;
        page_findings_status_->copy_label(detail.c_str());
    }

    void update_page_controls() {
        const auto rows = report_ ? report_->rows.size() : 0U;
        const auto findings = report_ ? report_->findings.size() : 0U;
        if (busy_ || row_page_ == 0U || rows <= kPageSize) previous_rows_->deactivate();
        else previous_rows_->activate();
        if (busy_ || (row_page_ + 1U) * kPageSize >= rows) next_rows_->deactivate();
        else next_rows_->activate();
        if (busy_ || finding_page_ == 0U || findings <= kPageSize) previous_findings_->deactivate();
        else previous_findings_->activate();
        if (busy_ || (finding_page_ + 1U) * kPageSize >= findings) next_findings_->deactivate();
        else next_findings_->activate();
    }

    void invalidate_preview(std::string_view reason) {
        report_.reset();
        combined_preview_.clear();
        rows_->clear();
        findings_->clear();
        row_detail_->value("Configuration or source changed. Analyze again to create a current preview.");
        preview_->value("No current candidate preview. The source is never modified.");
        page_rows_status_->copy_label("No rows.");
        page_findings_status_->copy_label("No findings.");
        row_page_ = 0U;
        finding_page_ = 0U;
        export_button_->deactivate();
        update_page_controls();
        set_status(reason);
    }

    void handle_action(Action action) {
        if (action == Action::cancel) {
            if (busy_) {
                cancellation_.request_stop();
                if (worker_.joinable()) worker_.request_stop();
                set_status("Cancellation requested; waiting for the bounded local operation to stop.");
            }
            return;
        }
        if (action == Action::source_changed || action == Action::options_changed) {
            if (!busy_) invalidate_preview(action == Action::source_changed
                ? "Source changed. Analyze again before exporting."
                : "Configuration changed. Analyze again before exporting.");
            if (action == Action::options_changed && delimiter_choice_->value() == 5) custom_delimiter_->activate();
            else if (action == Action::options_changed) custom_delimiter_->deactivate();
            return;
        }
        if (action == Action::row_selected) { show_selected_row(); return; }
        if (action == Action::finding_selected) { show_selected_finding(); return; }
        if (action == Action::previous_rows) {
            if (row_page_ > 0U) { --row_page_; render_rows(); update_page_controls(); }
            return;
        }
        if (action == Action::next_rows) {
            if (report_ && (row_page_ + 1U) * kPageSize < report_->rows.size()) {
                ++row_page_; render_rows(); update_page_controls();
            }
            return;
        }
        if (action == Action::previous_findings) {
            if (finding_page_ > 0U) { --finding_page_; render_findings(); update_page_controls(); }
            return;
        }
        if (action == Action::next_findings) {
            if (report_ && (finding_page_ + 1U) * kPageSize < report_->findings.size()) {
                ++finding_page_; render_findings(); update_page_controls();
            }
            return;
        }
        if (busy_) return;
        if (action == Action::open) {
            std::string error;
            const auto selected = choose_path(false, error);
            if (!error.empty()) set_status(error);
            if (!selected) return;
            pending_source_path_ = *selected;
            const auto path = *selected;
            launch("Reading the selected local CSV file…", [path](std::stop_token token) {
                Completion result;
                result.kind = Completion::Kind::loaded;
                auto loaded = read_bounded_csv(path, token);
                result.succeeded = loaded.error.empty();
                result.source = std::move(loaded.contents);
                result.status = result.succeeded ? "CSV loaded locally; the source file was not modified."
                                                 : std::move(loaded.error);
                return result;
            });
            return;
        }
        if (action == Action::analyze) {
            const char* raw = source_->value();
            const std::string source = raw == nullptr ? std::string{} : std::string(raw);
            if (source.size() > csv::kCsvLocaleMaximumInputBytes) {
                set_status("Input exceeds the core 1 MiB limit. Reduce the source before analysis.");
                return;
            }
            std::string option_error;
            auto options = read_options(*delimiter_choice_, *custom_delimiter_, *source_locale_, *target_locale_,
                                        *date_format_, *boolean_format_, *header_, *policies_, option_error);
            if (!options) { set_status(option_error); return; }
            report_.reset();
            combined_preview_.clear();
            rows_->clear();
            findings_->clear();
            preview_->value("Analyzing locally. The complete candidate preview appears after parsing finishes.");
            const auto source_path = source_path_;
            launch("Analyzing CSV rows and building review candidates locally…",
                   [source, options = std::move(*options), source_path](std::stop_token token) {
                Completion result;
                result.kind = Completion::Kind::analyzed;
                const auto normalized = csv::normalize_csv_locale(source, options, token);
                if (const auto* error = std::get_if<nudglet::OperationError>(&normalized)) {
                    result.status = error->message;
                    return result;
                }
                result.report = std::get<csv::CsvLocaleNormalizerReport>(normalized);
                std::string preview_error;
                auto combined = build_combined_preview(source, *result.report, token, preview_error);
                if (!combined) {
                    result.report.reset();
                    result.status = std::move(preview_error);
                    return result;
                }
                result.combined_preview = std::move(*combined);
                result.succeeded = true;
                result.status = "Normalization candidates are ready. Review row changes and findings; the original remains unchanged.";
                return result;
            });
            return;
        }
        if (action == Action::export_preview) {
            if (!report_ || (combined_preview_.empty() && report_->input_bytes != 0U)) {
                set_status("Build and review a complete candidate preview before exporting.");
                return;
            }
            std::string error;
            const auto selected = choose_path(true, error);
            if (!error.empty()) set_status(error);
            if (!selected) return;
            const auto destination = *selected;
            const auto source_path = source_path_;
            const auto contents = combined_preview_;
            launch("Creating a new normalized CSV candidate file…", [source_path, destination, contents](std::stop_token token) {
                Completion result;
                result.kind = Completion::Kind::exported;
                std::string write_error;
                result.succeeded = write_new_csv(source_path, destination, contents, token, write_error);
                result.status = result.succeeded
                    ? "Candidate preview exported as a new file. The source and any existing output were preserved."
                    : std::move(write_error);
                return result;
            });
        }
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* open_button_{};
    Fl_Button* analyze_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* export_button_{};
    Fl_Button* previous_rows_{};
    Fl_Button* next_rows_{};
    Fl_Button* previous_findings_{};
    Fl_Button* next_findings_{};
    Fl_Box* status_{};
    Fl_Box* page_rows_status_{};
    Fl_Box* page_findings_status_{};
    Fl_Multiline_Input* source_{};
    Fl_Choice* delimiter_choice_{};
    Fl_Input* custom_delimiter_{};
    Fl_Choice* source_locale_{};
    Fl_Choice* target_locale_{};
    Fl_Choice* date_format_{};
    Fl_Choice* boolean_format_{};
    Fl_Check_Button* header_{};
    Fl_Multiline_Input* policies_{};
    Fl_Browser* rows_{};
    Fl_Browser* findings_{};
    Fl_Multiline_Input* row_detail_{};
    Fl_Multiline_Input* preview_{};
    std::array<ActionContext, 19U> contexts_{};
    std::filesystem::path source_path_;
    std::filesystem::path pending_source_path_;
    std::optional<csv::CsvLocaleNormalizerReport> report_;
    std::string combined_preview_;
    std::size_t row_page_{};
    std::size_t finding_page_{};
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::stop_source cancellation_;
    std::jthread worker_;
    bool busy_{};
};

CsvLocaleNormalizerWorkspace::CsvLocaleNormalizerWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

CsvLocaleNormalizerWorkspace::~CsvLocaleNormalizerWorkspace() = default;

} // namespace nudglet::desktop
