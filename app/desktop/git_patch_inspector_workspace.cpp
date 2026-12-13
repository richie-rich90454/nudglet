// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "git_patch_inspector_workspace.h"

#include "nudglet/diagnostics/git_patch_inspector.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#if !defined(_WIN32)
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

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

namespace patch = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kFilePageSize = 24U;
constexpr std::size_t kFindingPageSize = 30U;
constexpr std::size_t kMaximumDisplayedPreviewBytes = 1U << 20U;

enum class Action {
    patch_mode_changed,
    choose_patch,
    choose_source,
    add_source,
    remove_source,
    input_changed,
    analyze,
    cancel,
    clear,
    previous_files,
    next_files,
    previous_findings,
    next_findings,
    select_file,
    select_finding,
    reveal_paths_changed,
    preview_changed,
};

struct ActionContext {
    void* owner{};
    Action action{};
};

struct SourceSelection {
    std::filesystem::path disk_path;
    std::string repository_path;
};

struct Completion {
    std::optional<patch::GitPatchInspectorReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] nudglet::OperationError make_error(nudglet::OperationErrorCode code,
                                                  std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t maximum_bytes = 2'048U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 17U> hidden{{
        {"\xD8\x9C", "\\u061C"}, {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"}, {"\xE2\x80\x8F", "\\u200F"},
        {"\xE2\x80\xAA", "\\u202A"}, {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"}, {"\xE2\x80\xA8", "\\u2028"},
        {"\xE2\x80\xA9", "\\u2029"}, {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
    }};
    std::string output;
    output.reserve(std::min(input.size(), maximum_bytes));
    std::size_t offset = 0U;
    while (offset < input.size() && output.size() < maximum_bytes) {
        bool escaped = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                output.append(replacement);
                offset += sequence.size();
                escaped = true;
                break;
            }
        }
        if (escaped) continue;
        const auto byte = static_cast<unsigned char>(input[offset]);
        if (byte < 0x20U || byte == 0x7fU) output.push_back(' ');
        else if (input[offset] == '@') output.append("\\x40");
        else output.push_back(input[offset]);
        ++offset;
    }
    if (offset < input.size()) output.append("...");
    return output;
}

[[nodiscard]] std::string safe_preview(std::string_view input, std::size_t maximum_bytes) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 17U> hidden{{
        {"\xD8\x9C", "\\u061C"}, {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"}, {"\xE2\x80\x8F", "\\u200F"},
        {"\xE2\x80\xAA", "\\u202A"}, {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"}, {"\xE2\x80\xA8", "\\u2028"},
        {"\xE2\x80\xA9", "\\u2029"}, {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
    }};
    std::string output;
    output.reserve(std::min(input.size(), maximum_bytes));
    std::size_t offset = 0U;
    while (offset < input.size() && output.size() < maximum_bytes) {
        bool escaped = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                output.append(replacement);
                offset += sequence.size();
                escaped = true;
                break;
            }
        }
        if (escaped) continue;
        const auto byte = static_cast<unsigned char>(input[offset]);
        if (byte < 0x80U) {
            if (byte == '\n' || byte == '\r' || byte == '\t') output.push_back(static_cast<char>(byte));
            else if (byte < 0x20U || byte == 0x7fU) output.push_back(' ');
            else if (input[offset] == '@') output.append("\\x40");
            else output.push_back(input[offset]);
            ++offset;
            continue;
        }
        const std::size_t width = byte <= 0xDFU ? 2U : byte <= 0xEFU ? 3U : 4U;
        if (width > input.size() - offset || output.size() + width > maximum_bytes) break;
        output.append(input.substr(offset, width));
        offset += width;
    }
    if (offset < input.size()) output.append("\n[Preview display truncated]");
    return output;
}

[[nodiscard]] bool valid_repository_path(std::string_view value) noexcept {
    if (value.empty() || value.size() > 4'096U || value.front() == '/' || value.front() == '\\' ||
        value.find('\\') != std::string_view::npos || value.find(':') != std::string_view::npos ||
        value.find('\0') != std::string_view::npos || value.find('\n') != std::string_view::npos ||
        value.find('\r') != std::string_view::npos) return false;
    std::size_t start = 0U;
    while (start <= value.size()) {
        const auto end = value.find('/', start);
        const auto component = value.substr(start, end == std::string_view::npos ? value.size() - start : end - start);
        if (component.empty() || component == "." || component == "..") return false;
        if (end == std::string_view::npos) break;
        start = end + 1U;
    }
    return true;
}

#if defined(_WIN32)
class FileHandle final {
public:
    explicit FileHandle(HANDLE handle) noexcept : handle_(handle) {}
    ~FileHandle() { if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_); }
    FileHandle(const FileHandle&) = delete;
    FileHandle& operator=(const FileHandle&) = delete;
    [[nodiscard]] HANDLE get() const noexcept { return handle_; }
private:
    HANDLE handle_;
};
#else
class FileDescriptor final {
public:
    explicit FileDescriptor(int descriptor) noexcept : descriptor_(descriptor) {}
    ~FileDescriptor() { if (descriptor_ >= 0) ::close(descriptor_); }
    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    [[nodiscard]] int get() const noexcept { return descriptor_; }
private:
    int descriptor_;
};
#endif

[[nodiscard]] nudglet::OperationResult<std::string>
read_bounded_local_file(const std::filesystem::path& path, std::size_t maximum_bytes,
                        std::stop_token cancellation) {
    if (cancellation.stop_requested())
        return make_error(nudglet::OperationErrorCode::cancelled, "File reading was cancelled.");
    std::string bytes;
    bytes.reserve(std::min(maximum_bytes, kReadChunkBytes));
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/'))
        return make_error(nudglet::OperationErrorCode::unsupported, "Network and UNC paths are not accepted.");
    const auto root = path.root_path().native();
    if (root.empty() || GetDriveTypeW(root.c_str()) == DRIVE_REMOTE)
        return make_error(nudglet::OperationErrorCode::unsupported, "Remote-drive paths are not accepted.");
    FileHandle handle(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (handle.get() == INVALID_HANDLE_VALUE)
        return make_error(nudglet::OperationErrorCode::io_error, "A selected source could not be opened.");
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(handle.get()) != FILE_TYPE_DISK || !GetFileInformationByHandle(handle.get(), &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0U)
        return make_error(nudglet::OperationErrorCode::unsupported,
                          "Selected sources must be regular files, not directories or reparse points.");
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle.get(), &size) || size.QuadPart < 0 ||
        static_cast<unsigned long long>(size.QuadPart) > static_cast<unsigned long long>(maximum_bytes))
        return make_error(nudglet::OperationErrorCode::invalid_input, "A selected file exceeds the remaining input limit.");
    std::array<char, kReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested())
            return make_error(nudglet::OperationErrorCode::cancelled, "File reading was cancelled.");
        const auto remaining = maximum_bytes - std::min(maximum_bytes, bytes.size());
        const auto requested = std::min(chunk.size(), remaining == chunk.size() ? chunk.size() : remaining + 1U);
        DWORD count{};
        if (!ReadFile(handle.get(), chunk.data(), static_cast<DWORD>(requested), &count, nullptr))
            return make_error(nudglet::OperationErrorCode::io_error, "A selected source could not be read.");
        if (count == 0U) break;
        if (static_cast<std::size_t>(count) > remaining)
            return make_error(nudglet::OperationErrorCode::invalid_input, "A selected file grew beyond the input limit while reading.");
        bytes.append(chunk.data(), static_cast<std::size_t>(count));
    }
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0)
        return make_error(nudglet::OperationErrorCode::io_error, "A selected source could not be opened without following links.");
    FileDescriptor file(descriptor);
    struct stat metadata {};
    if (::fstat(file.get(), &metadata) != 0 || !S_ISREG(metadata.st_mode))
        return make_error(nudglet::OperationErrorCode::unsupported, "Selected sources must be regular files.");
    if (metadata.st_size < 0 || static_cast<std::uintmax_t>(metadata.st_size) > maximum_bytes)
        return make_error(nudglet::OperationErrorCode::invalid_input, "A selected file exceeds the remaining input limit.");
    std::array<char, kReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested())
            return make_error(nudglet::OperationErrorCode::cancelled, "File reading was cancelled.");
        const auto remaining = maximum_bytes - std::min(maximum_bytes, bytes.size());
        const auto requested = std::min(chunk.size(), remaining == chunk.size() ? chunk.size() : remaining + 1U);
        const auto count = ::read(file.get(), chunk.data(), requested);
        if (count < 0) {
            if (errno == EINTR) continue;
            return make_error(nudglet::OperationErrorCode::io_error, "A selected source could not be read.");
        }
        if (count == 0) break;
        const auto amount = static_cast<std::size_t>(count);
        if (amount > remaining)
            return make_error(nudglet::OperationErrorCode::invalid_input, "A selected file grew beyond the input limit while reading.");
        bytes.append(chunk.data(), amount);
    }
#endif
    return bytes;
}

} // namespace

class GitPatchInspectorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent, GitPatchInspectorWorkspaceDependencies dependencies)
        : parent_(&parent), dependencies_(std::move(dependencies)) { build_ui(); }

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

    void add_callback(Fl_Widget& widget, Action action) {
        auto context = std::make_unique<ActionContext>();
        context->owner = this;
        context->action = action;
        widget.callback(callback, context.get());
        contexts_.push_back(std::move(context));
    }

    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 12;
        const int full = std::max(220, width - 24);
        const int split = std::max(160, (full - 16) / 2);
        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Git Patch Inspector");
        page_->begin();

        auto* title = new Fl_Box(left, y + 8, full, 28, "Git Patch & Conflict Inspector");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 36, full, 42,
            "Review a unified patch against explicitly selected source files. The dry-run stays in memory; no Git process runs and no files are changed. POSIX network mounts may appear local.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        patch_mode_ = new Fl_Choice(left, y + 82, 190, 26, "Patch input");
        patch_mode_->add("Pasted patch");
        patch_mode_->add("Selected patch file");
        patch_mode_->value(0);
        add_callback(*patch_mode_, Action::patch_mode_changed);
        choose_patch_button_ = new Fl_Button(left + 205, y + 82, 142, 26, "Choose patch file...");
        choose_patch_button_->deactivate();
        add_callback(*choose_patch_button_, Action::choose_patch);
        patch_file_label_ = new Fl_Box(left + 355, y + 82, std::max(100, full - 355), 26, "No patch file selected");
        patch_file_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        patch_text_ = new Fl_Multiline_Input(left, y + 112, full, 106, "Patch text");
        patch_text_->maximum_size(static_cast<int>(patch::kGitPatchInspectorMaximumPatchBytes));
        patch_text_->when(FL_WHEN_CHANGED);
        add_callback(*patch_text_, Action::input_changed);

        auto* source_label = new Fl_Box(left, y + 222, full, 22,
            "Source context files: map each selected local file to the repository-relative patch path it represents.");
        source_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        choose_source_button_ = new Fl_Button(left, y + 248, 156, 26, "Choose source file...");
        add_callback(*choose_source_button_, Action::choose_source);
        repository_path_ = new Fl_Input(left + 166, y + 248, std::max(180, full - 360), 26, "Patch path");
        repository_path_->align(FL_ALIGN_LEFT);
        add_source_button_ = new Fl_Button(left + full - 184, y + 248, 86, 26, "Add mapping");
        remove_source_button_ = new Fl_Button(left + full - 92, y + 248, 92, 26, "Remove map");
        add_callback(*add_source_button_, Action::add_source);
        add_callback(*remove_source_button_, Action::remove_source);
        source_file_label_ = new Fl_Box(left, y + 276, full, 20, "No source file selected");
        source_file_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        sources_ = new Fl_Browser(left, y + 298, full, 40, "Selected local files and patch paths");
        sources_->type(FL_HOLD_BROWSER);
        expected_binary_paths_ = new Fl_Multiline_Input(left, y + 340, full, 42,
            "Expected binary patch paths (one safe repository-relative path per line)");
        expected_binary_paths_->maximum_size(64 * 1024);
        expected_binary_paths_->when(FL_WHEN_CHANGED);
        add_callback(*expected_binary_paths_, Action::input_changed);

        analyze_button_ = new Fl_Button(left, y + 388, 116, 28, "Inspect patch");
        cancel_button_ = new Fl_Button(left + 124, y + 388, 84, 28, "Cancel");
        clear_button_ = new Fl_Button(left + 216, y + 388, 72, 28, "Clear");
        cancel_button_->deactivate();
        add_callback(*analyze_button_, Action::analyze);
        add_callback(*cancel_button_, Action::cancel);
        add_callback(*clear_button_, Action::clear);
        status_ = new Fl_Box(left + 298, y + 388, std::max(100, full - 298), 28, "Ready. No files are changed.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);

        files_ = new Fl_Browser(left, y + 422, split, 112, "Patch files");
        files_->type(FL_HOLD_BROWSER);
        files_->when(FL_WHEN_CHANGED);
        add_callback(*files_, Action::select_file);
        findings_ = new Fl_Browser(left + split + 16, y + 422, split, 112, "Findings");
        findings_->type(FL_HOLD_BROWSER);
        findings_->when(FL_WHEN_CHANGED);
        add_callback(*findings_, Action::select_finding);
        previous_files_button_ = new Fl_Button(left, y + 538, 90, 24, "Previous files");
        next_files_button_ = new Fl_Button(left + 96, y + 538, 90, 24, "Next files");
        file_page_label_ = new Fl_Box(left + 192, y + 538, std::max(60, split - 192), 24, "Page 1");
        file_page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        previous_findings_button_ = new Fl_Button(left + split + 16, y + 538, 96, 24, "Previous findings");
        next_findings_button_ = new Fl_Button(left + split + 118, y + 538, 96, 24, "Next findings");
        finding_page_label_ = new Fl_Box(left + split + 218, y + 538, std::max(70, split - 218), 24, "Page 1");
        finding_page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        add_callback(*previous_files_button_, Action::previous_files);
        add_callback(*next_files_button_, Action::next_files);
        add_callback(*previous_findings_button_, Action::previous_findings);
        add_callback(*next_findings_button_, Action::next_findings);

        reveal_paths_ = new Fl_Check_Button(left, y + 564, 230, 24, "Reveal patch paths");
        reveal_paths_->when(FL_WHEN_CHANGED);
        add_callback(*reveal_paths_, Action::reveal_paths_changed);
        show_preview_ = new Fl_Check_Button(left + 240, y + 564, 370, 24,
            "Show dry-run source text (may contain private data)");
        show_preview_->when(FL_WHEN_CHANGED);
        add_callback(*show_preview_, Action::preview_changed);
        preview_ = new Fl_Multiline_Output(left, y + 590, full, std::max(52, height - 598),
            "Selected file dry-run preview");
        preview_->textfont(FL_COURIER);

        page_->end();
        parent_->end();
        refresh_sources();
        refresh_files();
        refresh_findings();
        update_controls();
    }

    void perform(Action action) {
        switch (action) {
        case Action::patch_mode_changed: set_patch_mode(); break;
        case Action::choose_patch: choose_patch_file(); break;
        case Action::choose_source: choose_source_file(); break;
        case Action::add_source: add_source_file(); break;
        case Action::remove_source: remove_source_file(); break;
        case Action::input_changed: invalidate_results(); break;
        case Action::analyze: start_analysis(); break;
        case Action::cancel: cancel_analysis(); break;
        case Action::clear: clear_all(); break;
        case Action::previous_files:
            if (file_page_ > 0U) { --file_page_; selected_file_.reset(); refresh_files(); refresh_preview(); }
            break;
        case Action::next_files:
            if (report_ && (file_page_ + 1U) * kFilePageSize < report_->files.size()) {
                ++file_page_; selected_file_.reset(); refresh_files(); refresh_preview();
            }
            break;
        case Action::previous_findings:
            if (finding_page_ > 0U) { --finding_page_; selected_finding_.reset(); refresh_findings(); }
            break;
        case Action::next_findings:
            if (report_ && (finding_page_ + 1U) * kFindingPageSize < report_->findings.size()) {
                ++finding_page_; selected_finding_.reset(); refresh_findings();
            }
            break;
        case Action::select_file: select_file(); break;
        case Action::select_finding: select_finding(); break;
        case Action::reveal_paths_changed: refresh_files(); refresh_findings(); refresh_sources(); break;
        case Action::preview_changed: refresh_preview(); break;
        }
        update_controls();
    }

    void set_patch_mode() {
        const bool from_file = patch_mode_->value() == 1;
        set_active(patch_text_, (!from_file) != 0);
        set_active(choose_patch_button_, (from_file) != 0);
        invalidate_results();
    }

    void choose_patch_file() {
        if (dependencies_.choose_patch_file) {
            std::string error;
            const auto selected = dependencies_.choose_patch_file(error);
            if (!error.empty()) { set_status(safe_display(error, 1'000U)); return; }
            if (!selected) return;
            patch_file_ = *selected;
            patch_file_label_->copy_label("Patch file selected; local path hidden");
            invalidate_results();
            return;
        }
        Fl_Native_File_Chooser chooser;
        chooser.title("Select a local unified patch");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.filter("Patch and text files\t*.{patch,diff,txt}");
        const int result = chooser.show();
        if (result == 1) return;
        if (result < 0) { set_status("The patch file chooser could not open."); return; }
        const char* selected = chooser.filename();
        if (selected == nullptr || *selected == '\0') return;
        patch_file_ = std::filesystem::u8path(selected);
        patch_file_label_->copy_label("Patch file selected; local path hidden");
        invalidate_results();
    }

    void choose_source_file() {
        if (dependencies_.choose_source_file) {
            std::string error;
            const auto selected = dependencies_.choose_source_file(error);
            if (!error.empty()) { set_status(safe_display(error, 1'000U)); return; }
            if (!selected) return;
            pending_source_path_ = *selected;
            repository_path_->value("");
            source_file_label_->copy_label("Local source file selected; local path hidden");
            add_source_button_->activate();
            return;
        }
        Fl_Native_File_Chooser chooser;
        chooser.title("Select a local source file for patch context");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.filter("Text files\t*.{txt,c,h,cc,cpp,cxx,md,json,yml,yaml,toml,ini,cfg}");
        const int result = chooser.show();
        if (result == 1) return;
        if (result < 0) { set_status("The source file chooser could not open."); return; }
        const char* selected = chooser.filename();
        if (selected == nullptr || *selected == '\0') return;
        pending_source_path_ = std::filesystem::u8path(selected);
        repository_path_->value("");
        source_file_label_->copy_label("Local source file selected; local path hidden");
        add_source_button_->activate();
    }

    void add_source_file() {
        if (!pending_source_path_) {
            set_status("Choose a local source file first.");
            return;
        }
        const std::string repo_path(repository_path_->value());
        if (!valid_repository_path(repo_path)) {
            set_status("Use a safe repository-relative path with slash separators and no dot or parent segments.");
            return;
        }
        if (sources_to_read_.size() >= patch::kGitPatchInspectorMaximumFiles) {
            set_status("The selected source count exceeds the analysis limit.");
            return;
        }
        const auto duplicate_path = std::find_if(sources_to_read_.begin(), sources_to_read_.end(),
            [&repo_path](const SourceSelection& source) { return source.repository_path == repo_path; });
        if (duplicate_path != sources_to_read_.end()) {
            set_status("That patch path is already mapped. Remove its old mapping before adding another.");
            return;
        }
        sources_to_read_.push_back({std::move(*pending_source_path_), repo_path});
        pending_source_path_.reset();
        repository_path_->value("");
        source_file_label_->copy_label("No source file selected");
        add_source_button_->deactivate();
        invalidate_results();
        refresh_sources();
        set_status("Source mapping added. The selected file is read only when you start inspection.");
    }

    void remove_source_file() {
        const int row = sources_->value();
        if (row <= 0 || static_cast<std::size_t>(row) > sources_to_read_.size()) return;
        sources_to_read_.erase(sources_to_read_.begin() + static_cast<std::ptrdiff_t>(row - 1));
        invalidate_results();
        refresh_sources();
    }

    void start_analysis() {
        if (operation_active_) return;
        const bool from_file = patch_mode_->value() == 1;
        const std::string pasted_patch = patch_text_->value();
        if (from_file && !patch_file_) {
            set_status("Choose a local patch file first.");
            return;
        }
        if (!from_file && pasted_patch.empty()) {
            set_status("Paste a unified patch first.");
            return;
        }
        if (sources_to_read_.size() > patch::kGitPatchInspectorMaximumFiles) {
            set_status("The selected source count exceeds the analysis limit.");
            return;
        }
        patch::GitPatchInspectorOptions inspection_options;
        const std::string expected_binary_text = expected_binary_paths_->value();
        std::size_t binary_start = 0U;
        while (binary_start < expected_binary_text.size()) {
            const auto newline = expected_binary_text.find('\n', binary_start);
            const auto end = newline == std::string::npos ? expected_binary_text.size() : newline;
            auto path = std::string_view(expected_binary_text).substr(binary_start, end - binary_start);
            if (!path.empty() && path.back() == '\r') path.remove_suffix(1U);
            if (!path.empty()) {
                if (!valid_repository_path(path)) {
                    set_status("An expected binary path is not a safe repository-relative path.");
                    return;
                }
                inspection_options.expected_binary_paths.emplace(path);
            }
            if (newline == std::string::npos) break;
            binary_start = newline + 1U;
        }
        invalidate_results();
        file_page_ = 0U;
        finding_page_ = 0U;
        selected_file_.reset();
        selected_finding_.reset();
        completion_pending_ = false;
        completion_ = {};
        operation_active_ = true;
        analyze_button_->deactivate();
        cancel_button_->activate();
        set_inputs_active(false);
        set_status("Reading selected inputs and preparing the in-memory dry run...");
        const auto source_snapshot = sources_to_read_;
        const auto patch_file_snapshot = patch_file_;
        if (worker_.joinable()) worker_.join();
        worker_ = std::jthread([this, source_snapshot, patch_file_snapshot, from_file,
                                pasted_patch = std::move(pasted_patch),
                                inspection_options = std::move(inspection_options)]
                               (std::stop_token cancellation) mutable {
            Completion completion;
            try {
                std::string patch_text;
                if (from_file) {
                    auto read = read_bounded_local_file(*patch_file_snapshot,
                        patch::kGitPatchInspectorMaximumPatchBytes, cancellation);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&read)) completion.error = *error;
                    else patch_text = std::get<std::string>(std::move(read));
                } else {
                    patch_text = std::move(pasted_patch);
                }
                patch::GitPatchSourceFiles source_files;
                std::size_t total_source_bytes = 0U;
                for (const auto& source : source_snapshot) {
                    if (completion.error || cancellation.stop_requested()) break;
                    const auto remaining = patch::kGitPatchInspectorMaximumSourceBytes - total_source_bytes;
                    auto read = read_bounded_local_file(source.disk_path, remaining, cancellation);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&read)) {
                        completion.error = *error;
                        break;
                    }
                    auto text = std::get<std::string>(std::move(read));
                    total_source_bytes += text.size();
                    source_files.emplace(source.repository_path, std::move(text));
                }
                if (cancellation.stop_requested()) {
                    completion.error = make_error(nudglet::OperationErrorCode::cancelled, "Patch inspection was cancelled.");
                } else if (!completion.error) {
                    auto result = patch::inspect_git_patch(patch_text, source_files, inspection_options, cancellation);
                    if (const auto* error = std::get_if<nudglet::OperationError>(&result)) completion.error = *error;
                    else completion.report = std::get<patch::GitPatchInspectorReport>(std::move(result));
                }
            } catch (const std::exception&) {
                completion.error = make_error(nudglet::OperationErrorCode::internal_error,
                                               "Patch inspection failed unexpectedly.");
            }
            if (cancellation.stop_requested() && !completion.error)
                completion.error = make_error(nudglet::OperationErrorCode::cancelled, "Patch inspection was cancelled.");
            {
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(completion);
                completion_pending_ = true;
            }
            Fl::awake(poll_callback, this);
        });
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    void poll() {
        Completion completion;
        bool ready = false;
        {
            std::lock_guard lock(completion_mutex_);
            if (completion_pending_) {
                completion = std::move(completion_);
                completion_pending_ = false;
                ready = true;
            }
        }
        if (!ready) {
            if (operation_active_) Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, this);
            return;
        }
        if (worker_.joinable()) worker_.join();
        operation_active_ = false;
        cancel_button_->deactivate();
        set_inputs_active(true);
        if (completion.report) {
            report_ = std::move(completion.report);
            const auto& report = *report_;
            std::string summary = "Finished " + std::to_string(report.files.size()) + " patch file(s), " +
                std::to_string(report.error_count) + " error(s), " + std::to_string(report.warning_count) + " warning(s).";
            if (report.findings_truncated || report.previews_truncated)
                summary += " Findings or previews were truncated by configured limits.";
            set_status(summary);
        } else {
            report_.reset();
            set_status(completion.error ? completion.error->message : "Patch inspection returned no result.");
        }
        refresh_files();
        refresh_findings();
        refresh_preview();
        update_controls();
    }

    void cancel_analysis() {
        if (!operation_active_ || !worker_.joinable()) return;
        worker_.request_stop();
        cancel_button_->deactivate();
        set_status("Cancellation requested; waiting for the bounded operation to stop...");
    }

    void clear_all() {
        if (operation_active_) return;
        patch_text_->value("");
        patch_mode_->value(0);
        if (patch_file_) patch_file_.reset();
        patch_file_label_->copy_label("No patch file selected");
        pending_source_path_.reset();
        repository_path_->value("");
        source_file_label_->copy_label("No source file selected");
        add_source_button_->deactivate();
        sources_to_read_.clear();
        report_.reset();
        file_page_ = 0U;
        finding_page_ = 0U;
        selected_file_.reset();
        selected_finding_.reset();
        reveal_paths_->value(0);
        show_preview_->value(0);
        expected_binary_paths_->value("");
        set_patch_mode();
        refresh_sources();
        refresh_files();
        refresh_findings();
        refresh_preview();
        set_status("Inputs and results cleared. No files were changed.");
        update_controls();
    }

    void invalidate_results() {
        report_.reset();
        file_page_ = 0U;
        finding_page_ = 0U;
        selected_file_.reset();
        selected_finding_.reset();
        refresh_files();
        refresh_findings();
        refresh_preview();
        if (!operation_active_) set_status("Inputs changed. Run inspection to create a fresh dry run.");
    }

    void refresh_sources() {
        sources_->clear();
        for (std::size_t index = 0U; index < sources_to_read_.size(); ++index) {
            const auto& source = sources_to_read_[index];
            std::string label = "Source " + std::to_string(index + 1U);
            if (reveal_paths_->value() != 0)
                label += "  |  " + safe_display(source.repository_path, 240U);
            else
                label += "  |  repository path hidden";
            sources_->add(label.c_str());
        }
        if (!sources_to_read_.empty()) sources_->value(1);
    }

    void refresh_files() {
        files_->clear();
        if (!report_) {
            file_page_label_->copy_label("Page 1");
            return;
        }
        const auto begin = file_page_ * kFilePageSize;
        const auto end = std::min(report_->files.size(), begin + kFilePageSize);
        for (std::size_t index = begin; index < end; ++index) {
            const auto& item = report_->files[index];
            std::string label = item.binary ? "Binary" : item.added ? "Added" : item.deleted ? "Deleted" : item.renamed ? "Renamed" : item.copied ? "Copied" : "Text";
            label += item.preview_available ? "  |  dry run available" : "  |  preview unavailable";
            if (reveal_paths_->value() != 0) {
                const auto& path = item.new_path.empty() ? item.old_path : item.new_path;
                label += "  |  " + safe_display(path, 180U);
            } else label += "  |  path hidden";
            files_->add(label.c_str());
        }
        const auto pages = std::max<std::size_t>(1U, (report_->files.size() + kFilePageSize - 1U) / kFilePageSize);
        const auto label = "Page " + std::to_string(file_page_ + 1U) + " of " + std::to_string(pages);
        file_page_label_->copy_label(label.c_str());
        files_->value(0);
    }

    void refresh_findings() {
        findings_->clear();
        if (!report_) {
            finding_page_label_->copy_label("Page 1");
            return;
        }
        const auto begin = finding_page_ * kFindingPageSize;
        const auto end = std::min(report_->findings.size(), begin + kFindingPageSize);
        for (std::size_t index = begin; index < end; ++index) {
            const auto& finding = report_->findings[index];
            std::string label = std::string(patch::to_string(finding.severity)) + " | " +
                std::string(patch::to_string(finding.kind));
            if (finding.line != 0U) label += " | line " + std::to_string(finding.line);
            label += " | " + safe_display(finding.message, 180U);
            if (reveal_paths_->value() != 0 && !finding.path.empty())
                label += " | " + safe_display(finding.path, 140U);
            findings_->add(label.c_str());
        }
        const auto pages = std::max<std::size_t>(1U, (report_->findings.size() + kFindingPageSize - 1U) / kFindingPageSize);
        const auto label = "Page " + std::to_string(finding_page_ + 1U) + " of " + std::to_string(pages);
        finding_page_label_->copy_label(label.c_str());
        findings_->value(0);
    }

    void select_file() {
        const int row = files_->value();
        if (row <= 0 || !report_) selected_file_.reset();
        else {
            const auto index = file_page_ * kFilePageSize + static_cast<std::size_t>(row - 1);
            if (index < report_->files.size()) selected_file_ = index;
            else selected_file_.reset();
        }
        refresh_preview();
    }

    void select_finding() {
        const int row = findings_->value();
        if (row <= 0 || !report_) selected_finding_.reset();
        else {
            const auto index = finding_page_ * kFindingPageSize + static_cast<std::size_t>(row - 1);
            if (index < report_->findings.size()) selected_finding_ = index;
            else selected_finding_.reset();
        }
        refresh_preview();
    }

    void refresh_preview() {
        if (selected_finding_ && report_ && *selected_finding_ < report_->findings.size()) {
            const auto& finding = report_->findings[*selected_finding_];
            std::string detail = std::string(patch::to_string(finding.severity)) + " — " +
                std::string(patch::to_string(finding.kind)) + "\n" + safe_display(finding.message, 2'000U);
            if (finding.line != 0U) detail += "\nPatch line: " + std::to_string(finding.line);
            if (reveal_paths_->value() != 0 && !finding.path.empty())
                detail += "\nPatch path: " + safe_display(finding.path, 1'000U);
            preview_->value(detail.c_str());
            return;
        }
        if (!show_preview_->value()) {
            preview_->value("Select a finding for details, or opt in to show a selected file's dry-run text.");
            return;
        }
        if (!selected_file_ || !report_ || *selected_file_ >= report_->files.size()) {
            preview_->value("Select a patch file to view its dry-run preview.");
            return;
        }
        const auto& item = report_->files[*selected_file_];
        if (!item.preview_available) {
            preview_->value("No text preview is available for this file. Binary content is never previewed.");
            return;
        }
        const auto display = safe_preview(item.preview_text, kMaximumDisplayedPreviewBytes);
        preview_->value(display.c_str());
    }

    void set_inputs_active(bool active) {
        auto set = [active](Fl_Widget* widget) { if (active) widget->activate(); else widget->deactivate(); };
        set(patch_mode_);
        set(choose_patch_button_);
        set(patch_text_);
        set(choose_source_button_);
        set(repository_path_);
        set(add_source_button_);
        set(remove_source_button_);
        set(sources_);
        set(expected_binary_paths_);
        set(clear_button_);
    }

    void update_controls() {
        if (operation_active_) return;
        analyze_button_->activate();
        set_active(choose_patch_button_, (patch_mode_->value() == 1) != 0);
        set_active(patch_text_, (patch_mode_->value() == 0) != 0);
        set_active(add_source_button_, (pending_source_path_.has_value()) != 0);
        if (sources_to_read_.empty()) remove_source_button_->deactivate();
        else remove_source_button_->activate();
        const bool has_files = report_ && !report_->files.empty();
        if (has_files && file_page_ > 0U) previous_files_button_->activate();
        else previous_files_button_->deactivate();
        if (has_files && (file_page_ + 1U) * kFilePageSize < report_->files.size()) next_files_button_->activate();
        else next_files_button_->deactivate();
        const bool has_findings = report_ && !report_->findings.empty();
        if (has_findings && finding_page_ > 0U) previous_findings_button_->activate();
        else previous_findings_button_->deactivate();
        if (has_findings && (finding_page_ + 1U) * kFindingPageSize < report_->findings.size()) next_findings_button_->activate();
        else next_findings_button_->deactivate();
    }

    void set_status(std::string_view value) {
        const auto bounded = safe_display(value, 1'000U);
        status_->copy_label(bounded.c_str());
        status_->redraw();
    }

    Fl_Tabs* parent_{};
    GitPatchInspectorWorkspaceDependencies dependencies_;
    Fl_Group* page_{};
    Fl_Choice* patch_mode_{};
    Fl_Button* choose_patch_button_{};
    Fl_Box* patch_file_label_{};
    Fl_Multiline_Input* patch_text_{};
    Fl_Button* choose_source_button_{};
    Fl_Input* repository_path_{};
    Fl_Button* add_source_button_{};
    Fl_Button* remove_source_button_{};
    Fl_Box* source_file_label_{};
    Fl_Browser* sources_{};
    Fl_Button* analyze_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* clear_button_{};
    Fl_Box* status_{};
    Fl_Browser* files_{};
    Fl_Button* previous_files_button_{};
    Fl_Button* next_files_button_{};
    Fl_Box* file_page_label_{};
    Fl_Browser* findings_{};
    Fl_Button* previous_findings_button_{};
    Fl_Button* next_findings_button_{};
    Fl_Box* finding_page_label_{};
    Fl_Check_Button* reveal_paths_{};
    Fl_Check_Button* show_preview_{};
    Fl_Multiline_Input* expected_binary_paths_{};
    Fl_Multiline_Output* preview_{};
    std::vector<SourceSelection> sources_to_read_;
    std::optional<std::filesystem::path> pending_source_path_;
    std::optional<std::filesystem::path> patch_file_;
    std::optional<patch::GitPatchInspectorReport> report_;
    std::optional<std::size_t> selected_file_;
    std::optional<std::size_t> selected_finding_;
    std::size_t file_page_{};
    std::size_t finding_page_{};
    bool operation_active_{};
    std::jthread worker_;
    std::mutex completion_mutex_;
    Completion completion_;
    bool completion_pending_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
};

GitPatchInspectorWorkspace::GitPatchInspectorWorkspace(
    Fl_Tabs& parent_tabs, GitPatchInspectorWorkspaceDependencies dependencies)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(dependencies))) {}

GitPatchInspectorWorkspace::~GitPatchInspectorWorkspace() = default;

} // namespace nudglet::desktop
