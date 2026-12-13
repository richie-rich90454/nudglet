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

#include "structured_data_workbench_workspace.h"

#include "nudglet/diagnostics/structured_data_workbench.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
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
#include <limits>
#include <memory>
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

namespace nudglet::desktop {
namespace {

namespace structured = nudglet::diagnostics;
constexpr double kPollSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 4U << 10U;
constexpr std::size_t kPreviewDisplayBytes = 1U << 20U;
constexpr std::size_t kFileChunkBytes = 64U << 10U;

enum class Action {
    open_primary,
    open_comparison,
    inspect,
    cancel,
    copy_preview,
    export_preview,
    primary_changed,
    comparison_changed,
    format_changed,
    compare_toggled
};

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::optional<structured::StructuredDataWorkbenchReport> report;
    std::optional<nudglet::OperationError> error;
};

struct FileResult {
    std::string text;
    std::string error;
};

struct WriteResult {
    bool succeeded{};
    std::string message;
};

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view text) {
    return std::filesystem::u8path(text.begin(), text.end());
}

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
    // Portable C++ cannot reliably identify a network-mounted POSIX path.
    return false;
#endif
}

[[nodiscard]] FileResult read_bounded_document(const std::filesystem::path& path) {
    FileResult result;
    if (path.empty() || path.filename().empty()) {
        result.error = "Choose a path with a filename.";
        return result;
    }
    if (path.native().size() * sizeof(std::filesystem::path::value_type) > kMaximumPathBytes) {
        result.error = "The selected path exceeds the 4 KiB path limit.";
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
        result.error = "The selected document could not be opened for local reading.";
        return result;
    }
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    LARGE_INTEGER size{};
    const bool ordinary = GetFileType(file) == FILE_TYPE_DISK &&
                          GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes,
                                                       sizeof(attributes)) != 0 &&
                          (attributes.FileAttributes &
                           (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0U &&
                          GetFileSizeEx(file, &size) != 0 && size.QuadPart >= 0 &&
                          static_cast<unsigned long long>(size.QuadPart) <=
                              structured::kStructuredDataMaximumInputBytes;
    if (!ordinary) {
        CloseHandle(file);
        result.error = "Choose an ordinary file no larger than 1 MiB.";
        return result;
    }
    result.text.reserve(static_cast<std::size_t>(size.QuadPart));
    std::array<char, kFileChunkBytes> chunk{};
    for (;;) {
        DWORD count{};
        if (ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &count, nullptr) == 0) {
            CloseHandle(file);
            result.text.clear();
            result.error = "The selected document could not be read completely.";
            return result;
        }
        if (count == 0U) break;
        if (count > structured::kStructuredDataMaximumInputBytes - result.text.size()) {
            CloseHandle(file);
            result.text.clear();
            result.error = "The document grew beyond 1 MiB while it was read.";
            return result;
        }
        result.text.append(chunk.data(), count);
    }
    CloseHandle(file);
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        result.error = "The selected document could not be opened without following its final path component.";
        return result;
    }
    struct stat information {};
    if (::fstat(descriptor, &information) != 0 || !S_ISREG(information.st_mode) || information.st_size < 0 ||
        static_cast<std::uintmax_t>(information.st_size) > structured::kStructuredDataMaximumInputBytes) {
        ::close(descriptor);
        result.error = "Choose an ordinary file no larger than 1 MiB.";
        return result;
    }
    result.text.reserve(static_cast<std::size_t>(information.st_size));
    std::array<char, kFileChunkBytes> chunk{};
    for (;;) {
        const auto count = ::read(descriptor, chunk.data(), chunk.size());
        if (count == 0) break;
        if (count < 0) {
            if (errno == EINTR) continue;
            ::close(descriptor);
            result.text.clear();
            result.error = "The selected document could not be read completely.";
            return result;
        }
        const auto amount = static_cast<std::size_t>(count);
        if (amount > structured::kStructuredDataMaximumInputBytes - result.text.size()) {
            ::close(descriptor);
            result.text.clear();
            result.error = "The document grew beyond 1 MiB while it was read.";
            return result;
        }
        result.text.append(chunk.data(), amount);
    }
    ::close(descriptor);
#endif
    if (result.text.find('\0') != std::string::npos) {
        result.text.clear();
        result.error = "The selected document contains a NUL byte and cannot be safely displayed in the editor.";
        return result;
    }
    return result;
}

[[nodiscard]] std::string normalized_path_key(const std::filesystem::path& path) {
    std::error_code error;
    auto absolute = std::filesystem::absolute(path, error);
    if (error) absolute = path;
    auto key = path_to_utf8(absolute.lexically_normal());
#if defined(_WIN32)
    for (auto& character : key) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte >= 'A' && byte <= 'Z') character = static_cast<char>(byte - 'A' + 'a');
    }
#endif
    return key;
}

[[nodiscard]] WriteResult write_new_document(const std::filesystem::path& destination,
                                             std::string_view content,
                                             const std::filesystem::path& primary_source,
                                             const std::filesystem::path& comparison_source) {
    if (destination.empty() || destination.filename().empty()) {
        return {false, "Choose a destination with a filename."};
    }
    if (path_to_utf8(destination).size() > kMaximumPathBytes) {
        return {false, "The destination path exceeds the 4 KiB path limit."};
    }
    if (content.size() > structured::kStructuredDataMaximumOutputBytes) {
        return {false, "The canonical preview exceeds the 8 MiB export limit."};
    }
    if (is_remote_path(destination)) {
        return {false, "Network and unclassified Windows drives are not used for export."};
    }
    const auto destination_key = normalized_path_key(destination);
    if ((!primary_source.empty() && destination_key == normalized_path_key(primary_source)) ||
        (!comparison_source.empty() && destination_key == normalized_path_key(comparison_source))) {
        return {false, "The destination matches an opened source path. Choose a different new filename."};
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(destination.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const auto error = GetLastError();
        if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS) {
            return {false, "That file already exists. The workbench never overwrites files."};
        }
        return {false, "The new output file could not be created on the selected local drive."};
    }
    std::size_t offset = 0U;
    bool succeeded = true;
    while (offset < content.size()) {
        const auto amount = static_cast<DWORD>(
            std::min(content.size() - offset, static_cast<std::size_t>(std::numeric_limits<DWORD>::max())));
        DWORD written{};
        if (WriteFile(file, content.data() + offset, amount, &written, nullptr) == 0 || written == 0U) {
            succeeded = false;
            break;
        }
        offset += written;
    }
    if (succeeded && FlushFileBuffers(file) == 0) succeeded = false;
    CloseHandle(file);
    if (!succeeded) {
        return {false, "Writing the new file failed; a partial new file may remain. The source was not changed."};
    }
#else
    const int descriptor = ::open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                                  S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        if (errno == EEXIST) {
            return {false, "That file already exists. The workbench never overwrites files."};
        }
        return {false, "The new output file could not be created on the selected local path."};
    }
    std::size_t offset = 0U;
    bool succeeded = true;
    while (offset < content.size()) {
        const auto amount = ::write(descriptor, content.data() + offset, content.size() - offset);
        if (amount < 0) {
            if (errno == EINTR) continue;
            succeeded = false;
            break;
        }
        if (amount == 0) {
            succeeded = false;
            break;
        }
        offset += static_cast<std::size_t>(amount);
    }
    if (succeeded && ::fsync(descriptor) != 0) succeeded = false;
    if (::close(descriptor) != 0) succeeded = false;
    if (!succeeded) {
        return {false, "Writing the new file failed; a partial new file may remain. The source was not changed."};
    }
#endif
    return {true, "Canonical output was written to a new file. Existing files and source documents were preserved."};
}

[[nodiscard]] std::optional<std::filesystem::path> choose_path(bool output, structured::StructuredDataFormat format,
                                                               std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title(output ? "Save canonical document as a new file" : "Open a local structured data document");
    chooser.type(output ? Fl_Native_File_Chooser::BROWSE_SAVE_FILE : Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    const char* filter = "Structured data\t*.{json,yaml,yml,toml,xml,ini}\nAll files\t*";
    switch (format) {
    case structured::StructuredDataFormat::json: filter = "JSON files\t*.json\nAll files\t*"; break;
    case structured::StructuredDataFormat::yaml: filter = "YAML files\t*.{yaml,yml}\nAll files\t*"; break;
    case structured::StructuredDataFormat::toml: filter = "TOML files\t*.toml\nAll files\t*"; break;
    case structured::StructuredDataFormat::xml: filter = "XML files\t*.xml\nAll files\t*"; break;
    case structured::StructuredDataFormat::ini: filter = "INI files\t*.ini\nAll files\t*"; break;
    }
    chooser.filter(filter);
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local file picker could not open.";
        return std::nullopt;
    }
    const char* selected = chooser.filename();
    if (selected == nullptr || selected[0] == '\0') return std::nullopt;
    const std::string path_text(selected);
    if (path_text.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the 4 KiB path limit.";
        return std::nullopt;
    }
    try {
        auto path = path_from_utf8(path_text);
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

[[nodiscard]] structured::StructuredDataFormat selected_format(int value) noexcept {
    switch (value) {
    case 1: return structured::StructuredDataFormat::yaml;
    case 2: return structured::StructuredDataFormat::toml;
    case 3: return structured::StructuredDataFormat::xml;
    case 4: return structured::StructuredDataFormat::ini;
    default: return structured::StructuredDataFormat::json;
    }
}

[[nodiscard]] std::string_view format_name(structured::StructuredDataFormat format) noexcept {
    return structured::to_string(format);
}

[[nodiscard]] std::string error_text(const structured::StructuredDataError& error) {
    return "line " + std::to_string(error.location.line) + ", column " +
           std::to_string(error.location.column) + " (UTF-8 byte " +
           std::to_string(error.location.byte_offset) + "): " + error.message;
}

} // namespace

class StructuredDataWorkbenchWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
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
    static void callback(Fl_Widget*, void* raw) {
        auto* context = static_cast<ActionContext*>(raw);
        static_cast<Impl*>(context->owner)->perform(context->action);
    }

    static void poll_callback(void* raw) { static_cast<Impl*>(raw)->poll(); }

    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 14;
        const int full = std::max(180, width - 28);

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Structured Data Workbench");
        page_->begin();

        auto* title = new Fl_Box(left, y + 7, full, 28, "Structured Data Workbench");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 34, full, 38,
            "Inspect local JSON, YAML, TOML, XML, or INI. Canonical formatting may normalize syntax or omit comments; inputs stay in memory and source files are never edited.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        format_ = new Fl_Choice(left, y + 78, 118, 28, "Format");
        format_->add("JSON");
        format_->add("YAML");
        format_->add("TOML");
        format_->add("XML");
        format_->add("INI");
        format_->value(0);
        bind(format_, Action::format_changed);
        open_primary_ = add_button(left + 132, y + 78, 128, "Open primary…", Action::open_primary);
        open_comparison_ = add_button(left + 268, y + 78, 150, "Open comparison…", Action::open_comparison);
        compare_enabled_ = new Fl_Check_Button(left + 426, y + 78, 126, 28, "Compare document");
        compare_enabled_->value(0);
        bind(compare_enabled_, Action::compare_toggled);
        inspect_ = add_button(left + 560, y + 78, 126, "Inspect / format", Action::inspect, true);
        cancel_ = add_button(left + 694, y + 78, 82, "Cancel", Action::cancel);
        cancel_->deactivate();

        primary_ = new Fl_Multiline_Input(left, y + 130, full, 126, "Primary document");
        primary_->align(FL_ALIGN_TOP_LEFT);
        primary_->maximum_size(static_cast<int>(structured::kStructuredDataMaximumInputBytes));
        primary_->when(FL_WHEN_CHANGED);
        bind(primary_, Action::primary_changed);

        comparison_ = new Fl_Multiline_Input(left, y + 282, full, 82, "Comparison document");
        comparison_->align(FL_ALIGN_TOP_LEFT);
        comparison_->maximum_size(static_cast<int>(structured::kStructuredDataMaximumInputBytes));
        comparison_->when(FL_WHEN_CHANGED);
        bind(comparison_, Action::comparison_changed);
        comparison_->deactivate();

        status_ = new Fl_Box(left, y + 370, full, 24, "Choose a format and enter or open a document.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_ = new Fl_Multiline_Input(left, y + 396, full, 56, "Validation and comparison");
        summary_->align(FL_ALIGN_TOP_LEFT);
        summary_->readonly(1);

        auto* preview_label = new Fl_Box(left, y + 456, full, 20, "Canonical preview — copy or export is enabled only for a valid primary document");
        preview_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        preview_label->labelsize(11);
        preview_ = new Fl_Multiline_Input(left, y + 478, full, std::max(70, height - 536), "Canonical output");
        preview_->align(FL_ALIGN_TOP_LEFT);
        preview_->readonly(1);

        copy_ = add_button(left, y + height - 44, 144, "Copy canonical output", Action::copy_preview);
        export_ = add_button(left + 154, y + height - 44, 172, "Save as new file…", Action::export_preview);
        copy_->deactivate();
        export_->deactivate();

        page_->end();
        parent_->end();
    }

    void bind(Fl_Widget* widget, Action action) {
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        widget->callback(callback, context.get());
        contexts_.push_back(std::move(context));
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 28, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        bind(button, action);
        return button;
    }

    void set_status(std::string_view text) {
        const std::string label = "Status: " + std::string(text);
        status_->copy_label(label.c_str());
    }

    [[nodiscard]] std::string editor_text(const Fl_Multiline_Input* editor) const {
        const char* value = editor->value();
        return value == nullptr ? std::string{} : std::string(value);
    }

    void invalidate_result(std::string_view reason) {
        if (busy_) return;
        report_.reset();
        summary_->value("");
        preview_->value("No canonical preview. Inspect a document to build one.");
        copy_->deactivate();
        export_->deactivate();
        set_status(reason);
    }

    void open_document(bool comparison) {
        std::string error;
        const auto selected = choose_path(false, selected_format(format_->value()), error);
        if (!error.empty()) set_status(error);
        if (!selected) return;
        invalidate_result("Loading a selected local document; the previous preview was cleared.");
        auto read = read_bounded_document(*selected);
        if (!read.error.empty()) {
            set_status(read.error);
            return;
        }
        auto* editor = comparison ? comparison_ : primary_;
        editor->value(read.text.c_str());
        if (comparison) comparison_path_ = *selected;
        else primary_path_ = *selected;
        invalidate_result(comparison ? "Comparison document loaded locally. The source remains unchanged."
                                     : "Primary document loaded locally. The source remains unchanged.");
    }

    void set_controls(bool enabled) {
        const std::array<Fl_Widget*, 7U> inputs{format_, open_primary_, open_comparison_, compare_enabled_,
                                                primary_, comparison_, inspect_};
        for (auto* widget : inputs) {
            if (enabled && (widget != comparison_ || compare_enabled_->value() != 0)) widget->activate();
            else widget->deactivate();
        }
        if (enabled) cancel_->deactivate();
        else cancel_->activate();
    }

    void start_inspection() {
        if (busy_) return;
        auto primary = editor_text(primary_);
        auto comparison = editor_text(comparison_);
        const bool compare = compare_enabled_->value() != 0;
        if (primary.size() > structured::kStructuredDataMaximumInputBytes) {
            set_status("Primary input exceeds the 1 MiB UTF-8 byte limit; shorten it before inspecting.");
            return;
        }
        if (compare && comparison.size() > structured::kStructuredDataMaximumInputBytes) {
            set_status("Comparison input exceeds the 1 MiB UTF-8 byte limit; shorten it before comparing.");
            return;
        }
        if (primary.empty()) {
            set_status("Enter or open a primary document before inspecting.");
            return;
        }
        const auto format = selected_format(format_->value());
        const std::optional<std::string> comparison_value = compare
            ? std::optional<std::string>(std::move(comparison))
            : std::nullopt;
        report_.reset();
        summary_->value("");
        preview_->value("Inspecting document locally…");
        copy_->deactivate();
        export_->deactivate();
        busy_ = true;
        set_controls(false);
        set_status("Parsing locally. The source is preserved; no data is transmitted.");
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
        }
        worker_ = std::jthread([this, primary = std::move(primary), comparison_value, format](std::stop_token token) {
            Completion completed;
            try {
                const auto comparison_text = comparison_value.has_value()
                    ? std::optional<std::string_view>(*comparison_value)
                    : std::nullopt;
                auto result = structured::inspect_structured_data(primary, format, comparison_text, token);
                if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                    completed.error = *error;
                } else {
                    completed.report = std::get<structured::StructuredDataWorkbenchReport>(std::move(result));
                }
            } catch (const std::exception&) {
                completed.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "Structured data inspection stopped after a processing error."};
            } catch (...) {
                completed.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "Structured data inspection stopped after an unknown processing error."};
            }
            {
                std::lock_guard lock(mutex_);
                completion_ = std::move(completed);
            }
        });
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void poll() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(mutex_);
            if (completion_) {
                completed = std::move(completion_);
                completion_.reset();
            }
        }
        if (!completed) {
            Fl::repeat_timeout(kPollSeconds, poll_callback, this);
            return;
        }
        if (worker_.joinable()) worker_.join();
        busy_ = false;
        set_controls(true);
        if (completed->error) {
            summary_->value("");
            preview_->value("No canonical preview was produced.");
            set_status(completed->error->message);
            return;
        }
        if (!completed->report) {
            set_status("The parser returned no report.");
            return;
        }
        report_ = std::move(completed->report);
        render_report();
    }

    void render_report() {
        if (!report_) return;
        const auto& report = *report_;
        std::string summary = std::string(format_name(report.format)) + ": ";
        summary.append(report.valid ? "valid" : "invalid");
        summary.append("  |  Input: ").append(std::to_string(report.input_bytes)).append(" bytes");
        if (report.valid) {
            summary.append("  |  Canonical output: ").append(std::to_string(report.canonical_bytes)).append(" bytes");
        }
        if (report.error) {
            summary.append("\nPrimary error — ").append(error_text(*report.error));
        }
        if (report.comparison_requested) {
            summary.append("\nComparison input: ").append(std::to_string(report.comparison_input_bytes)).append(" bytes");
            if (report.comparison_error) {
                summary.append(" — error: ").append(error_text(*report.comparison_error));
            } else if (report.semantically_equal.has_value()) {
                summary.append(*report.semantically_equal ? " — semantically equal" : " — not semantically equal");
            } else {
                summary.append(" — semantic comparison unavailable");
            }
        }
        summary.append("\nCoverage: bounded to 1 MiB per input, 8 MiB canonical output, 100,000 nodes, and 256 levels.");
        if (report.format == structured::StructuredDataFormat::ini) {
            summary.append(" INI uses the documented conservative profile: case-sensitive keys, literal values, and no interpolation.");
        }
#if !defined(_WIN32)
        summary.append(" POSIX cannot reliably distinguish a mounted network filesystem; choose local paths only.");
#endif
        summary_->value(summary.c_str());

        if (report.valid) {
            if (report.canonical_text.size() <= kPreviewDisplayBytes) {
                preview_->value(report.canonical_text.c_str());
            } else {
                std::string shortened(report.canonical_text.substr(0U, kPreviewDisplayBytes));
                shortened.append("\n\n[Preview display shortened. Copy and export use the complete bounded canonical output.]");
                preview_->value(shortened.c_str());
            }
            copy_->activate();
            export_->activate();
            set_status(report.comparison_error
                           ? "Primary document is valid. Comparison syntax or encoding needs review; the primary source is unchanged."
                           : "Inspection complete. Review parser locations and canonical output; the source is unchanged.");
        } else {
            preview_->value("No canonical preview is available because the primary document is invalid.");
            copy_->deactivate();
            export_->deactivate();
            set_status("The primary document is invalid. Correct the reported line and column, then inspect again.");
        }
    }

    void copy_preview() {
        if (!report_ || !report_->valid) {
            set_status("Inspect a valid primary document before copying canonical output.");
            return;
        }
        if (report_->canonical_text.size() > structured::kStructuredDataMaximumOutputBytes ||
            report_->canonical_text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            set_status("Canonical output exceeds the safe clipboard size limit.");
            return;
        }
        Fl::copy(report_->canonical_text.data(), static_cast<int>(report_->canonical_text.size()), 1);
        set_status("The complete canonical output was copied. The source document remains unchanged.");
    }

    void export_preview() {
        if (!report_ || !report_->valid) {
            set_status("Inspect a valid primary document before exporting canonical output.");
            return;
        }
        std::string error;
        const auto destination = choose_path(true, report_->format, error);
        if (!error.empty()) set_status(error);
        if (!destination) return;
        const auto written = write_new_document(*destination, report_->canonical_text, primary_path_, comparison_path_);
        set_status(written.message);
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::open_primary:
            open_document(false);
            break;
        case Action::open_comparison:
            open_document(true);
            break;
        case Action::inspect:
            start_inspection();
            break;
        case Action::cancel:
            if (worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested; waiting for the bounded parser to stop.");
            }
            break;
        case Action::copy_preview:
            copy_preview();
            break;
        case Action::export_preview:
            export_preview();
            break;
        case Action::primary_changed:
            invalidate_result("Primary input changed. Inspect again to refresh validation and preview.");
            break;
        case Action::comparison_changed:
            invalidate_result("Comparison input changed. Inspect again to refresh the semantic comparison.");
            break;
        case Action::format_changed:
            invalidate_result("Format changed. Inspect again using the selected parser.");
            break;
        case Action::compare_toggled:
            if (compare_enabled_->value() != 0) comparison_->activate();
            else comparison_->deactivate();
            invalidate_result(compare_enabled_->value() != 0
                                  ? "Comparison enabled. Inspect to compare both documents."
                                  : "Comparison disabled. Inspect to validate the primary document only.");
            break;
        }
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Choice* format_{};
    Fl_Check_Button* compare_enabled_{};
    Fl_Multiline_Input* primary_{};
    Fl_Multiline_Input* comparison_{};
    Fl_Multiline_Input* summary_{};
    Fl_Multiline_Input* preview_{};
    Fl_Box* status_{};
    Fl_Button* open_primary_{};
    Fl_Button* open_comparison_{};
    Fl_Button* inspect_{};
    Fl_Button* cancel_{};
    Fl_Button* copy_{};
    Fl_Button* export_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
    std::filesystem::path primary_path_;
    std::filesystem::path comparison_path_;
    std::optional<structured::StructuredDataWorkbenchReport> report_;
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
};

StructuredDataWorkbenchWorkspace::StructuredDataWorkbenchWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

StructuredDataWorkbenchWorkspace::~StructuredDataWorkbenchWorkspace() = default;

} // namespace nudglet::desktop
