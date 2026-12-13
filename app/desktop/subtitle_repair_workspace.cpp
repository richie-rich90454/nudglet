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

#include "subtitle_repair_workspace.h"

#include "nudglet/diagnostics/subtitle_repair.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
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

namespace subtitle = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumReportBytes = 1U << 20U;
constexpr std::size_t kMaximumInputBytes = 4U << 20U;
constexpr std::size_t kMaximumPreviewBytes = 8U << 20U;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;

enum class Action { load, repair, cancel, export_file };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    std::string status;
    std::string diagnostics;
    std::string loaded_bytes;
    std::optional<subtitle::SubtitleRepairReport> report;
    bool loaded{};
    bool succeeded{};
};

[[nodiscard]] std::optional<std::filesystem::path> choose_subtitle_file(bool output,
                                                                         std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title(output ? "Export repaired subtitle to a new file"
                         : "Open a local SRT, WebVTT, or ASS file");
    chooser.type(output ? Fl_Native_File_Chooser::BROWSE_SAVE_FILE
                        : Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("Subtitle files\t*.{srt,vtt,ass}\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The local file picker could not open.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string selected(filename);
    if (selected.size() > kMaximumPathBytes) {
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

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) {
        return true;
    }
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::variant<std::string, nudglet::OperationError>
read_bounded_subtitle(const std::filesystem::path& path, std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                       "Subtitle loading was canceled."};
    }
    if (is_remote_path(path)) {
        return nudglet::OperationError{nudglet::OperationErrorCode::unsupported,
                                       "Network paths are not opened by this workspace."};
    }
    std::error_code file_error;
    const auto size = std::filesystem::file_size(path, file_error);
    if (file_error) {
        return nudglet::OperationError{file_error == std::errc::permission_denied
                                           ? nudglet::OperationErrorCode::permission_denied
                                           : nudglet::OperationErrorCode::io_error,
                                       "Could not read the selected subtitle file size."};
    }
    if (size > kMaximumInputBytes) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "Selected subtitle files are limited to 4 MiB."};
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                       "Could not open the selected subtitle file."};
    }
    const auto expected_size = static_cast<std::size_t>(size);
    std::string bytes(expected_size + 1U, '\0');
    input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    const auto read_count = input.gcount();
    if (read_count < 0) {
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                       "Could not read the selected subtitle file."};
    }
    const auto count = static_cast<std::size_t>(read_count);
    if (count != expected_size || (!input.eof() && input.fail())) {
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                       "The selected subtitle file changed or could not be read completely."};
    }
    bytes.resize(count);
    if (cancellation.stop_requested()) {
        return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                       "Subtitle loading was canceled."};
    }
    return bytes;
}

[[nodiscard]] std::string format_diagnostics(const subtitle::SubtitleRepairReport& report) {
    std::string text;
    text.reserve(4096U);
    bool truncated = false;
    const auto append = [&](std::string_view value) {
        if (truncated) return;
        if (value.size() > kMaximumReportBytes - std::min(text.size(), kMaximumReportBytes)) {
            truncated = true;
            return;
        }
        text.append(value);
    };
    append("Format: ");
    append(subtitle::to_string(report.format));
    append("\nDetected source encoding: ");
    append(subtitle::to_string(report.detected_encoding));
    append("\nCues inspected: ");
    append(std::to_string(report.cue_count));
    append("\nCues normalized: ");
    append(std::to_string(report.repaired_cue_count));
    append("\nPreview changed: ");
    append(report.output_changed ? "yes" : "no");
    append("\nErrors present: ");
    append(report.contains_errors ? "yes" : "no");
    append("\nPreview bytes: ");
    append(std::to_string(report.output_utf8.size()));
    append("\n\nDiagnostic values exclude subtitle cue text. The private subtitle preview is shown separately.\n");
    for (const auto& finding : report.findings) {
        append("\n[");
        append(subtitle::to_string(finding.severity));
        append("] ");
        append(finding.code);
        if (finding.line != 0U) {
            append(" | line ");
            append(std::to_string(finding.line));
        }
        if (finding.cue_index != 0U) {
            append(" | cue ");
            append(std::to_string(finding.cue_index));
        }
        append(": ");
        append(finding.message);
        append("\n");
        if (truncated) break;
    }
    if (report.findings_truncated != 0U) {
        append("\nAdditional findings omitted by the core limit: ");
        append(std::to_string(report.findings_truncated));
        append(".\n");
    }
    if (truncated) {
        constexpr std::string_view note = "\nThe diagnostic display was shortened to its 1 MiB UI limit.\n";
        if (text.size() + note.size() <= kMaximumReportBytes) text.append(note);
    }
    return text;
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label,
                                     bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 36, label);
    button->labelsize(13);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

Fl_Box* make_caption(int x, int y, int width, const char* label) {
    auto* caption = new Fl_Box(x, y, width, 22, label);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(13);
    return caption;
}

Fl_Multiline_Input* make_multiline(int x, int y, int width, int height,
                                   std::size_t maximum_bytes) {
    auto* input = new Fl_Multiline_Input(x, y, width, height);
    input->textsize(12);
    input->maximum_size(static_cast<int>(maximum_bytes));
    input->readonly(1);
    input->wrap(1);
    return input;
}

[[nodiscard]] std::string_view expected_extension(subtitle::SubtitleFormat format) noexcept {
    switch (format) {
    case subtitle::SubtitleFormat::srt: return ".srt";
    case subtitle::SubtitleFormat::vtt: return ".vtt";
    case subtitle::SubtitleFormat::ass: return ".ass";
    case subtitle::SubtitleFormat::automatic: return {};
    }
    return {};
}

[[nodiscard]] std::string lowercase_ascii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch);
    });
    return value;
}

[[nodiscard]] bool normalize_output_extension(std::filesystem::path& path,
                                              subtitle::SubtitleFormat format,
                                              std::string& error) {
    const auto expected = expected_extension(format);
    if (expected.empty()) {
        error = "The detected subtitle format does not have a supported export extension.";
        return false;
    }
    const auto current = path.extension().string();
    if (current.empty()) {
        path += std::string(expected);
        return true;
    }
    if (lowercase_ascii(current) != expected) {
        error = "Choose a filename ending in the detected subtitle format " + std::string(expected) + ".";
        return false;
    }
    return true;
}

[[nodiscard]] bool write_new_subtitle_file(const std::filesystem::path& input_path,
                                           const std::filesystem::path& output_path,
                                           std::string_view bytes,
                                           std::stop_token cancellation,
                                           std::string& error) {
    if (cancellation.stop_requested()) {
        error = "Export was canceled before a new file was created.";
        return false;
    }
    if (output_path.filename().empty() || is_remote_path(output_path)) {
        error = "Choose a local output filename; network paths are not supported.";
        return false;
    }
    std::error_code filesystem_error;
    if (std::filesystem::equivalent(input_path, output_path, filesystem_error)) {
        error = "The output must not replace the selected input file.";
        return false;
    }
    if (filesystem_error && filesystem_error != std::errc::no_such_file_or_directory) {
        error = "Could not safely compare the input and output paths.";
        return false;
    }
    filesystem_error.clear();
    const auto parent = output_path.parent_path().empty()
        ? std::filesystem::path(".") : output_path.parent_path();
    if (!std::filesystem::is_directory(parent, filesystem_error) || filesystem_error) {
        error = "The output directory must already exist.";
        return false;
    }

#if defined(_WIN32)
    HANDLE file = CreateFileW(output_path.c_str(), GENERIC_WRITE, 0U, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        error = code == ERROR_FILE_EXISTS || code == ERROR_ALREADY_EXISTS
            ? "The output path already exists; choose a new filename."
            : "Could not create the new output file.";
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
        DWORD written = 0U;
        if (WriteFile(file, bytes.data() + position, request, &written, nullptr) == 0 || written == 0U) {
            error = "Could not write the complete repaired subtitle.";
            succeeded = false;
            break;
        }
        position += written;
    }
    if (succeeded && cancellation.stop_requested()) {
        error = "Export was canceled; the incomplete new file will be removed.";
        succeeded = false;
    }
    if (succeeded && FlushFileBuffers(file) == 0) {
        error = "Could not flush the new subtitle file to disk.";
        succeeded = false;
    }
    if (!succeeded) {
        FILE_DISPOSITION_INFO disposition{TRUE};
        (void)SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition));
    }
    if (CloseHandle(file) == 0 && succeeded) {
        error = "Could not close the new subtitle file cleanly.";
        succeeded = false;
    }
    return succeeded;
#else
    const int descriptor = ::open(output_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        error = errno == EEXIST ? "The output path already exists; choose a new filename."
                                : "Could not create the new output file.";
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
        const auto requested = std::min<std::size_t>(bytes.size() - position, 1U << 20U);
        const auto written = ::write(descriptor, bytes.data() + position, requested);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) {
            error = "Could not write the complete repaired subtitle.";
            succeeded = false;
            break;
        }
        position += static_cast<std::size_t>(written);
    }
    if (succeeded && cancellation.stop_requested()) {
        error = "Export was canceled; the incomplete new file will be removed.";
        succeeded = false;
    }
    if (succeeded && ::fsync(descriptor) != 0) {
        error = "Could not flush the new subtitle file to disk.";
        succeeded = false;
    }
    if (::close(descriptor) != 0 && succeeded) {
        error = "Could not close the new subtitle file cleanly.";
        succeeded = false;
    }
    if (!succeeded) (void)::unlink(output_path.c_str());
    return succeeded;
#endif
}

} // namespace

class SubtitleRepairWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) { build_page(); }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (page_ != nullptr) {
            parent_tabs_->remove(page_);
            delete page_;
        }
    }

private:
    using Job = std::function<Completion(std::stop_token)>;

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_completion();
        if (self->busy_) Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void build_page() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        const int left = x + 22;
        const int full = std::max(100, width - 44);
        constexpr int gap = 12;

        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Subtitle Repair");
        page_->begin();

        auto* intro = new Fl_Box(left, y + 35, full, 44,
            "Decode and repair a bounded SRT, WebVTT, or ASS file on this device. Review diagnostics and the UTF-8 preview before exporting to a new file; the selected input is never replaced.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(13);
        intro->labelcolor(fl_rgb_color(79U, 91U, 96U));

        load_button_ = make_button(left, y + 83, 190, "Open subtitle file...");
        status_ = new Fl_Box(left + 202, y + 83, std::max(100, full - 202), 36,
                             "No file selected. Input is limited to 4 MiB.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        const int format_width = 220;
        const int encoding_width = 240;
        make_caption(left, y + 124, format_width, "Subtitle format");
        format_choice_ = new Fl_Choice(left, y + 146, format_width, 31);
        format_choice_->add("Detect automatically");
        format_choice_->add("SRT");
        format_choice_->add("WebVTT");
        format_choice_->add("ASS / SSA");
        format_choice_->value(0);

        const int encoding_x = left + format_width + gap;
        make_caption(encoding_x, y + 124, encoding_width, "Source text encoding");
        encoding_choice_ = new Fl_Choice(encoding_x, y + 146, encoding_width, 31);
        encoding_choice_->add("Detect byte-order mark / UTF-8");
        encoding_choice_->add("UTF-8");
        encoding_choice_->add("UTF-16 little-endian");
        encoding_choice_->add("UTF-16 big-endian");
        encoding_choice_->add("Windows-1252");
        encoding_choice_->add("ISO-8859-1");
        encoding_choice_->value(0);

        keep_numbers_ = new Fl_Check_Button(encoding_x + encoding_width + gap, y + 146,
                                            std::max(100, full - format_width - encoding_width - 2 * gap),
                                            31, "Keep SRT cue numbers");
        keep_numbers_->value(0);
        keep_numbers_->tooltip("By default, SRT cues are renumbered in their existing order. This option preserves their original numbering.");

        repair_button_ = make_button(left, y + 190, 190, "Build repair preview", true);
        repair_button_->deactivate();
        cancel_button_ = make_button(left + 202, y + 190, 112, "Cancel");
        cancel_button_->deactivate();
        export_button_ = make_button(left + 326, y + 190, 204, "Export preview to new file...");
        export_button_->deactivate();
        auto* limits = new Fl_Box(left + 542, y + 190, std::max(100, full - 542), 36,
            "UTF-8 preview cap: 8 MiB. Malformed entries stay visible with findings.");
        limits->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        limits->labelsize(12);

        const int column_gap = 16;
        const int column_width = (full - column_gap) / 2;
        const int right_x = left + column_width + column_gap;
        make_caption(left, y + 235, column_width, "Repair diagnostics (subtitle text is excluded)");
        diagnostics_ = make_multiline(left, y + 257, column_width,
                                      std::max(100, height - 296), kMaximumReportBytes);
        diagnostics_->value("Open a subtitle, choose format and encoding overrides if needed, then build a review preview.");

        make_caption(right_x, y + 235, column_width, "Repaired UTF-8 preview (private subtitle text)");
        preview_ = make_multiline(right_x, y + 257, column_width,
                                  std::max(100, height - 296), kMaximumPreviewBytes);
        preview_->value("No preview has been generated.");

        bind(load_button_, Action::load, 0U);
        bind(repair_button_, Action::repair, 1U);
        bind(cancel_button_, Action::cancel, 2U);
        bind(export_button_, Action::export_file, 3U);

        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string_view value) {
        const std::string copy(value);
        status_->copy_label(copy.c_str());
    }

    void set_busy(bool busy) {
        busy_ = busy;
        set_active(load_button_, (busy ? 0 : 1) != 0);
        set_active(format_choice_, (busy ? 0 : 1) != 0);
        set_active(encoding_choice_, (busy ? 0 : 1) != 0);
        set_active(keep_numbers_, (busy ? 0 : 1) != 0);
        set_active(repair_button_, (!busy && source_loaded_ ? 1 : 0) != 0);
        set_active(cancel_button_, (busy ? 1 : 0) != 0);
        set_active(export_button_, (!busy && preview_available_ ? 1 : 0) != 0);
    }

    void launch(std::string status, Job job) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        set_busy(true);
        set_status(status);
        try {
            worker_ = std::jthread([this, token, job = std::move(job)](std::stop_token thread_stop) mutable {
                Completion result;
                try {
                    result = job(token);
                } catch (...) {
                    result.status = "The bounded local operation stopped after an internal processing error.";
                    result.diagnostics = "No source subtitle was changed or exported.";
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    result = Completion{"Operation canceled. Its partial result was discarded.",
                                        "No partial output is applied or exported.", {}, {}, false, false};
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(result);
            });
            Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
        } catch (const std::exception&) {
            set_busy(false);
            set_status("The local operation worker could not be started.");
        }
    }

    void begin_load() {
        if (busy_) return;
        std::string chooser_error;
        const auto selected = choose_subtitle_file(false, chooser_error);
        if (!selected) {
            if (!chooser_error.empty()) set_status(chooser_error);
            return;
        }
        pending_input_path_ = *selected;
        source_bytes_.clear();
        source_loaded_ = false;
        preview_available_ = false;
        latest_report_.reset();
        export_button_->deactivate();
        diagnostics_->value("Reading the explicitly selected local subtitle file…");
        preview_->value("No preview is available until the selected file is decoded.");
        const auto path = pending_input_path_;
        launch("Reading the selected subtitle file locally…", [path](std::stop_token token) {
            const auto loaded = read_bounded_subtitle(path, token);
            if (const auto* failure = std::get_if<nudglet::OperationError>(&loaded)) {
                return Completion{"Could not load the selected subtitle file (" +
                                      nudglet::to_string(failure->code) + ").",
                                  failure->message};
            }
            Completion result;
            result.status = "Subtitle loaded locally. Select any format or encoding override, then build a preview.";
            result.loaded_bytes = std::get<std::string>(loaded);
            result.loaded = true;
            result.succeeded = true;
            return result;
        });
    }

    [[nodiscard]] std::optional<subtitle::SubtitleRepairOptions> read_options(std::string& error) const {
        subtitle::SubtitleRepairOptions options;
        switch (format_choice_->value()) {
        case 1: options.format = subtitle::SubtitleFormat::srt; break;
        case 2: options.format = subtitle::SubtitleFormat::vtt; break;
        case 3: options.format = subtitle::SubtitleFormat::ass; break;
        default: options.format = subtitle::SubtitleFormat::automatic; break;
        }
        switch (encoding_choice_->value()) {
        case 1: options.source_encoding = subtitle::SubtitleEncoding::utf8; break;
        case 2: options.source_encoding = subtitle::SubtitleEncoding::utf16_little_endian; break;
        case 3: options.source_encoding = subtitle::SubtitleEncoding::utf16_big_endian; break;
        case 4: options.source_encoding = subtitle::SubtitleEncoding::windows_1252; break;
        case 5: options.source_encoding = subtitle::SubtitleEncoding::iso_8859_1; break;
        default: options.source_encoding = subtitle::SubtitleEncoding::automatic; break;
        }
        options.maximum_input_bytes = kMaximumInputBytes;
        options.maximum_output_bytes = kMaximumPreviewBytes;
        options.maximum_cues = 25'000U;
        options.maximum_line_bytes = 256U << 10U;
        options.maximum_findings = 10'000U;
        options.renumber_srt_cues = keep_numbers_->value() == 0;
        if (source_bytes_.size() > options.maximum_input_bytes) {
            error = "The selected subtitle exceeds the 4 MiB repair limit.";
            return std::nullopt;
        }
        return options;
    }

    void repair() {
        if (busy_ || !source_loaded_) {
            if (!source_loaded_) set_status("Open a local subtitle file before building a preview.");
            return;
        }
        std::string options_error;
        auto options = read_options(options_error);
        if (!options) {
            set_status(options_error);
            return;
        }
        auto source = source_bytes_;
        preview_available_ = false;
        latest_report_.reset();
        export_button_->deactivate();
        diagnostics_->value("Decoding the selected source encoding and repairing the bounded subtitle…");
        preview_->value("Working locally…");
        launch("Building a bounded local subtitle repair preview…",
               [source = std::move(source), options = *options](std::stop_token token) {
            auto result = subtitle::repair_subtitle(source, options, token);
            if (const auto* failure = std::get_if<nudglet::OperationError>(&result)) {
                return Completion{"Subtitle repair could not complete (" +
                                      nudglet::to_string(failure->code) + ").",
                                  failure->message};
            }
            Completion completion;
            completion.report = std::get<subtitle::SubtitleRepairReport>(std::move(result));
            completion.diagnostics = format_diagnostics(*completion.report);
            completion.status = completion.report->contains_errors
                ? "Preview ready with error findings. Review the preserved malformed entries before deciding whether to export."
                : "Preview ready. Review the findings and complete UTF-8 subtitle before exporting.";
            completion.succeeded = completion.report->output_utf8.size() <= kMaximumPreviewBytes;
            return completion;
        });
    }

    void export_file() {
        if (busy_ || !preview_available_ || !latest_report_) {
            set_status("Build and review a complete repair preview before exporting.");
            return;
        }
        std::string chooser_error;
        auto selected = choose_subtitle_file(true, chooser_error);
        if (!selected) {
            if (!chooser_error.empty()) set_status(chooser_error);
            return;
        }
        auto output_path = *selected;
        if (!normalize_output_extension(output_path, latest_report_->format, chooser_error)) {
            set_status(chooser_error);
            return;
        }
        const auto input_path = input_path_;
        const auto output = latest_report_->output_utf8;
        const auto format = latest_report_->format;
        launch("Creating a new UTF-8 subtitle file without replacing existing files…",
               [input_path, output_path, output, format](std::stop_token token) {
            std::string write_error;
            if (!write_new_subtitle_file(input_path, output_path, output, token, write_error)) {
                return Completion{"The repaired subtitle preview was not exported.", write_error};
            }
            Completion result;
            result.status = "Reviewed UTF-8 preview exported to a new file. The selected source remains unchanged.";
            result.diagnostics = "Format: " + std::string(subtitle::to_string(format)) +
                "\nExported bytes: " + std::to_string(output.size()) +
                "\nExisting output paths are never replaced.";
            result.succeeded = true;
            return result;
        });
    }

    void cancel() {
        if (!busy_) return;
        cancellation_.request_stop();
        if (worker_.joinable()) worker_.request_stop();
        cancel_button_->deactivate();
        set_status("Cancellation requested. Any partial result will be discarded.");
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::load: begin_load(); break;
        case Action::repair: repair(); break;
        case Action::cancel: cancel(); break;
        case Action::export_file: export_file(); break;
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
        if (completed->loaded) {
            source_bytes_ = std::move(completed->loaded_bytes);
            source_loaded_ = true;
            input_path_ = pending_input_path_;
            latest_report_.reset();
            preview_available_ = false;
            diagnostics_->value("Subtitle loaded. Choose the format and source encoding, then build a review preview.");
            preview_->value("No preview has been generated.");
        } else if (completed->report) {
            latest_report_ = std::move(completed->report);
            preview_available_ = completed->succeeded && latest_report_->output_utf8.size() <= kMaximumPreviewBytes;
            diagnostics_->value(completed->diagnostics.c_str());
            if (preview_available_) preview_->value(latest_report_->output_utf8.c_str());
            else preview_->value("No complete preview is available within the configured output limit.");
        } else if (!completed->diagnostics.empty()) {
            diagnostics_->value(completed->diagnostics.c_str());
            if (!preview_available_) {
                preview_->value("No complete preview is available for this input and option set.");
            }
        }
        set_busy(false);
        set_status(completed->status);
        page_->redraw();
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Button* load_button_{};
    Fl_Button* repair_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* export_button_{};
    Fl_Box* status_{};
    Fl_Choice* format_choice_{};
    Fl_Choice* encoding_choice_{};
    Fl_Check_Button* keep_numbers_{};
    Fl_Multiline_Input* diagnostics_{};
    Fl_Multiline_Input* preview_{};
    std::filesystem::path pending_input_path_;
    std::filesystem::path input_path_;
    std::string source_bytes_;
    bool source_loaded_{};
    std::optional<subtitle::SubtitleRepairReport> latest_report_;
    bool preview_available_{};
    bool busy_{};
    std::array<ActionContext, 4U> contexts_{};
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
};

SubtitleRepairWorkspace::SubtitleRepairWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

SubtitleRepairWorkspace::~SubtitleRepairWorkspace() = default;

} // namespace nudglet::desktop
