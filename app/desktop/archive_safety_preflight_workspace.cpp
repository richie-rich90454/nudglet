// SPDX-License-Identifier: GPL-3.0-only
#include "archive_safety_preflight_workspace.h"

#include "nudglet/diagnostics/archive_safety_preflight.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace nudglet::desktop {
namespace {

namespace archive = nudglet::diagnostics;
constexpr double kPollSeconds = 0.1;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kFindingsPerPage = 40U;
constexpr std::size_t kMaximumReportBytes = 1U << 20U;
constexpr std::uint64_t kBytesPerMiB = 1U << 20U;

enum class Action { choose_archive, analyze, cancel, previous_page, next_page, settings_changed };
struct ActionContext { void* owner{}; Action action{}; };
struct Completion {
    bool success{};
    std::string summary;
    std::optional<archive::ArchiveSafetyPreflightReport> report;
    bool cancelled{};
};

[[nodiscard]] std::string visible(std::string_view text, std::size_t maximum = 800U) {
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
    for (; offset < text.size() && result.size() < maximum;) {
        bool escaped = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (text.size() - offset >= sequence.size() && text.substr(offset, sequence.size()) == sequence) {
                result.append(replacement); offset += sequence.size(); escaped = true; break;
            }
        }
        if (escaped) continue;
        const auto byte = static_cast<unsigned char>(text[offset]);
        if (byte < 0x20U || byte == 0x7fU) result.push_back(' ');
        else if (byte == '@') result.append("\\x40");
        else result.push_back(static_cast<char>(byte));
        ++offset;
    }
    if (offset < text.size()) result.append("...");
    return result;
}

[[nodiscard]] bool parse_integer(const Fl_Input& input, std::uint64_t minimum,
                                 std::uint64_t maximum, std::uint64_t& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::uint64_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || parsed < minimum || parsed > maximum)
        return false;
    value = parsed;
    return true;
}

[[nodiscard]] bool parse_ratio(const Fl_Input& input, double& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    double parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(parsed) ||
        parsed < 1.0 || parsed > 1'000'000.0)
        return false;
    value = parsed;
    return true;
}

[[nodiscard]] std::optional<std::vector<std::byte>> read_archive(
    const std::filesystem::path& path, std::stop_token token, std::string& error_text) {
    std::error_code error;
    const auto file_status = std::filesystem::symlink_status(path, error);
    if (error || std::filesystem::is_symlink(file_status) || !std::filesystem::is_regular_file(file_status)) {
        error_text = "Select an existing ordinary archive file; symbolic links are rejected.";
        return std::nullopt;
    }
    const auto size = std::filesystem::file_size(path, error);
    if (error || size > archive::kArchiveInspectorMaximumInputBytes) {
        error_text = "The selected archive exceeds the fixed 256 MiB input limit.";
        return std::nullopt;
    }
    std::ifstream stream(path, std::ios::binary);
    if (!stream) { error_text = "The archive could not be opened for local reading."; return std::nullopt; }
    std::vector<std::byte> result;
    result.reserve(static_cast<std::size_t>(size));
    std::array<char, kReadChunkBytes> chunk{};
    while (stream) {
        if (token.stop_requested()) { error_text = "Archive safety analysis was cancelled."; return std::nullopt; }
        stream.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        const auto count = stream.gcount();
        if (count <= 0) break;
        if (static_cast<std::uint64_t>(count) > archive::kArchiveInspectorMaximumInputBytes - result.size()) {
            error_text = "The archive grew beyond the 256 MiB input limit while being read.";
            return std::nullopt;
        }
        const auto* first = reinterpret_cast<const std::byte*>(chunk.data());
        result.insert(result.end(), first, first + count);
    }
    if (!stream.eof()) { error_text = "The archive could not be read completely."; return std::nullopt; }
    return result;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_archive_file(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a local archive");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("Archives\t*.{zip,tar,tgz,gz,xz,bz2,7z,rar}\nAll files\t*");
    const int result = chooser.show();
    if (result != 0) {
        if (result < 0) error = "The native archive picker could not open.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string path_text(filename);
    if (path_text.size() > kMaximumPathBytes) {
        error = "The selected path exceeds the path limit.";
        return std::nullopt;
    }
    try {
        auto path = std::filesystem::u8path(path_text);
        if (path.empty() || path.filename().empty()) {
            error = "Choose an archive path with a filename.";
            return std::nullopt;
        }
        return path;
    } catch (const std::exception&) {
        error = "The selected archive path is not valid UTF-8.";
        return std::nullopt;
    }
}

} // namespace

class ArchiveSafetyPreflightWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent, ArchiveSafetyPreflightWorkspaceDependencies dependencies)
        : parent_(&parent), dependencies_(std::move(dependencies)) {
        if (!dependencies_.choose_archive) {
            dependencies_.choose_archive = [](std::string& error) { return choose_archive_file(error); };
        }
        if (!dependencies_.read_archive) {
            dependencies_.read_archive = [](const std::filesystem::path& path, std::size_t,
                                            std::stop_token token)
                -> OperationResult<std::vector<std::byte>> {
                std::string error;
                auto bytes = read_archive(path, token, error);
                if (bytes) return std::move(*bytes);
                const auto code = token.stop_requested() ? OperationErrorCode::cancelled
                    : error.find("limit") != std::string::npos || error.find("ordinary") != std::string::npos
                        ? OperationErrorCode::invalid_input : OperationErrorCode::io_error;
                return OperationError{code, std::move(error)};
            };
        }
        if (!dependencies_.preflight) {
            dependencies_.preflight = [](std::span<const std::byte> bytes,
                                         const archive::ArchiveSafetyPreflightOptions& options,
                                         std::stop_token cancellation)
                -> OperationResult<archive::ArchiveSafetyPreflightReport> {
                return archive::preflight_archive_safety(bytes, options, cancellation);
            };
        }
        build_ui();
    }
    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) { worker_.request_stop(); worker_.join(); }
        for (auto* item : contexts_) delete item;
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
            self->summary_->value(completed->summary.c_str());
            if (completed->report) self->show_report(std::move(*completed->report));
            self->set_status(completed->cancelled ? "Review cancelled; no partial findings were retained."
                : completed->success ? "Safety review completed." : "Review ended; inspect the report.");
        }
        if (self->busy_) Fl::repeat_timeout(kPollSeconds, poll_callback, self);
    }

private:
    void build_ui() {
        const int x = parent_->x(), y = parent_->y(), width = parent_->w(), height = parent_->h();
        const int left = x + 14, full = std::max(120, width - 28);
        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Archive Safety Preflight"); page_->begin();
        auto* title = new Fl_Box(left, y + 10, full, 28, "Archive Safety Preflight");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); title->labelfont(FL_BOLD); title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 40, full, 44,
            "Review paths, links, collisions, nested archives, and expansion risk before extraction. This analysis is read-only; a truncated check means the archive is not fully cleared.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); intro->labelsize(12);
        archive_path_ = new Fl_Input(left, y + 94, std::max(120, full - 132), 28, "Archive file");
        archive_path_->align(FL_ALIGN_LEFT); archive_path_->maximum_size(static_cast<int>(kMaximumPathBytes));
        picker_ = add_button(left + full - 124, y + 94, 124, "Choose archive…", Action::choose_archive);
        auto* entries_caption = new Fl_Box(left, y + 128, 124, 24, "Maximum entries");
        entries_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        entries_limit_ = new Fl_Int_Input(left + 124, y + 128, 82, 24); entries_limit_->value("50000");
        auto* expanded_caption = new Fl_Box(left + 220, y + 128, 174, 24, "Maximum expanded MiB");
        expanded_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        expanded_limit_ = new Fl_Int_Input(left + 396, y + 128, 82, 24); expanded_limit_->value("512");
        auto* ratio_caption = new Fl_Box(left + 492, y + 128, 146, 24, "Expansion ratio limit");
        ratio_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        ratio_limit_ = new Fl_Input(left + 638, y + 128, 80, 24); ratio_limit_->value("1000"); ratio_limit_->maximum_size(16);
        analyze_ = add_button(left, y + 160, 160, "Run safety review", Action::analyze, true);
        cancel_ = add_button(left + 168, y + 160, 92, "Cancel", Action::cancel); cancel_->deactivate();
        status_ = new Fl_Box(left + 270, y + 160, std::max(100, full - 270), 32, "Choose a local archive.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        auto* findings_caption = new Fl_Box(left, y + 198, full, 22, "Safety findings — paths are escaped; member content and link targets are omitted");
        findings_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); findings_caption->labelfont(FL_BOLD);
        findings_ = new Fl_Browser(left, y + 222, full, std::max(100, height - 402)); findings_->textsize(11);
        previous_ = add_button(left, y + height - 172, 100, "Previous", Action::previous_page);
        page_label_ = new Fl_Box(left + 108, y + height - 172, 180, 28, "No findings loaded");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_ = add_button(left + 296, y + height - 172, 100, "Next", Action::next_page);
        summary_ = new Fl_Multiline_Output(left, y + height - 136, full, 100, "Review summary and coverage");
        summary_->align(FL_ALIGN_TOP_LEFT); summary_->value("No archive has been analyzed.");
        page_->end(); parent_->end();
        bind(archive_path_, Action::settings_changed);
        bind(entries_limit_, Action::settings_changed);
        bind(expanded_limit_, Action::settings_changed);
        bind(ratio_limit_, Action::settings_changed);
        set_controls(true);
        previous_->deactivate(); next_->deactivate();
    }
    void bind(Fl_Widget* widget, Action action) {
        auto* context = new ActionContext{this, action};
        contexts_.push_back(context);
        widget->callback(action_callback, context);
    }
    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 30, label); button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        auto* context = new ActionContext{this, action}; contexts_.push_back(context);
        button->callback(action_callback, context); return button;
    }
    void set_status(std::string_view text) {
        const auto value = "Status: " + visible(text, 280U); status_->copy_label(value.c_str());
    }
    void set_controls(bool active) {
        for (auto* widget : {static_cast<Fl_Widget*>(archive_path_), static_cast<Fl_Widget*>(entries_limit_),
                             static_cast<Fl_Widget*>(expanded_limit_), static_cast<Fl_Widget*>(ratio_limit_),
                             static_cast<Fl_Widget*>(picker_), static_cast<Fl_Widget*>(analyze_),
                             static_cast<Fl_Widget*>(findings_), static_cast<Fl_Widget*>(previous_),
                             static_cast<Fl_Widget*>(next_)}) {
            if (active) widget->activate(); else widget->deactivate();
        }
        if (active) cancel_->deactivate(); else cancel_->activate();
        if (!active || report_.findings.empty()) { previous_->deactivate(); next_->deactivate(); }
    }
    void choose_archive() {
        std::string error;
        auto path = dependencies_.choose_archive(error);
        if (!error.empty()) { set_status(error); return; }
        if (!path) return;
        const auto encoded = path->u8string();
        if (encoded.size() > kMaximumPathBytes || path->empty() || path->filename().empty()) {
            set_status("The selected archive path is empty or exceeds the supported path limit.");
            return;
        }
        const std::string path_text(reinterpret_cast<const char*>(encoded.data()), encoded.size());
        archive_path_->value(path_text.c_str()); report_ = {}; findings_->clear(); page_index_ = 0U;
        summary_->value("Archive selected. The review is local and read-only.");
        refresh_page();
        previous_->deactivate(); next_->deactivate();
        set_status("Archive selected. Run the bounded safety review before extraction.");
    }
    void analyze() {
        std::filesystem::path path;
        try { path = std::filesystem::u8path(archive_path_->value()); }
        catch (const std::exception&) { set_status("The selected archive path is not valid UTF-8."); return; }
        std::uint64_t entries{}, expanded_mib{}; double ratio{};
        if (path.empty() || !parse_integer(*entries_limit_, 1U, archive::kArchiveInspectorMaximumEntries, entries) ||
            !parse_integer(*expanded_limit_, 1U,
                           archive::kArchiveInspectorMaximumExpandedBytes / kBytesPerMiB, expanded_mib) ||
            !parse_ratio(*ratio_limit_, ratio)) {
            set_status("Choose an archive, entries from 1–100000, expanded bytes from 1–2048 MiB, and ratio from 1–1000000.");
            return;
        }
        archive::ArchiveSafetyPreflightOptions options;
        options.archive.maximum_input_bytes = archive::kArchiveInspectorMaximumInputBytes;
        options.archive.maximum_entries = static_cast<std::size_t>(entries);
        options.archive.maximum_expanded_bytes = expanded_mib * kBytesPerMiB;
        options.archive.maximum_entry_bytes = std::min<std::uint64_t>(archive::kArchiveInspectorMaximumEntryBytes,
                                                                      options.archive.maximum_expanded_bytes);
        options.maximum_expansion_ratio = ratio;
        report_ = {}; page_index_ = 0U; findings_->clear();
        const auto dependencies = dependencies_;
        launch([path = std::move(path), options, dependencies](std::stop_token token) mutable {
            auto input = dependencies.read_archive(path, archive::kArchiveInspectorMaximumInputBytes, token);
            if (const auto* error = std::get_if<OperationError>(&input))
                return Completion{false, error->message, {}};
            const auto& bytes = std::get<std::vector<std::byte>>(input);
            auto result = dependencies.preflight(
                std::span<const std::byte>(bytes.data(), bytes.size()), options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result))
                return Completion{false, error->message, {}};
            auto report = std::get<archive::ArchiveSafetyPreflightReport>(std::move(result));
            std::string summary = "Archive format: "; summary.append(visible(report.format_name));
            summary.append("\nEntries scanned: ").append(std::to_string(report.entries_scanned));
            summary.append("\nDeclared expanded bytes: ").append(std::to_string(report.total_declared_bytes));
            summary.append("\nVerified bytes read: ").append(std::to_string(report.total_verified_bytes));
            summary.append("\nExpansion ratio: ").append(std::to_string(report.archive_expansion_ratio));
            summary.append("\nDisposition: ").append(report.safe_to_extract ? "no blocking findings in completed checks" : "unsafe to extract");
            if (report.findings_truncated || report.collision_checks_truncated || report.symbolic_link_checks_truncated)
                summary.append("\nCoverage: incomplete; one or more configured review limits were reached.");
            else summary.append("\nCoverage: configured path, link, collision, nested-content, and expansion checks completed.");
            return Completion{true, std::move(summary), std::move(report)};
        }, "Reading the archive and checking safety within configured bounds…");
    }
    template <typename Work>
    void launch(Work work, std::string_view status) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        { std::lock_guard lock(mutex_); completion_.reset(); }
        busy_ = true; set_controls(false); set_status(status);
        worker_ = std::jthread([this, work = std::move(work)](std::stop_token token) mutable {
            Completion value;
            try { value = work(token); }
            catch (const std::exception&) { value = {false, "Archive analysis failed; safety could not be fully checked.", {}}; }
            catch (...) { value = {false, "Analysis failed with an unknown error.", {}}; }
            if (token.stop_requested()) {
                value.success = false;
                value.report.reset();
                value.cancelled = true;
                value.summary = "Archive safety analysis was cancelled. No partial findings are retained.";
            }
            if (value.summary.size() > kMaximumReportBytes) {
                constexpr std::string_view marker = "\n[Report truncated.]";
                value.summary.resize(kMaximumReportBytes - marker.size()); value.summary.append(marker);
            }
            { std::lock_guard lock(mutex_); completion_ = std::move(value); }
        });
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }
    void show_report(archive::ArchiveSafetyPreflightReport report) {
        report_ = std::move(report); page_index_ = 0U; refresh_page();
    }
    void refresh_page() {
        findings_->clear();
        const auto start = page_index_ * kFindingsPerPage;
        const auto end = std::min(report_.findings.size(), start + kFindingsPerPage);
        for (std::size_t index = start; index < end; ++index) {
            const auto& item = report_.findings[index];
            std::string line = "["; line.append(archive::to_string(item.severity)).append("/").append(visible(item.code, 100U)).append("] ");
            if (item.entry_index) line.append("entry ").append(std::to_string(*item.entry_index)).append("  ");
            line.append(visible(item.message, 500U));
            if (!item.path.empty()) line.append("  —  ").append(visible(item.path, 600U));
            findings_->add(line.c_str());
        }
        const auto pages = report_.findings.empty() ? 0U : (report_.findings.size() + kFindingsPerPage - 1U) / kFindingsPerPage;
        const auto text = report_.findings.empty() ? "No findings reported" :
            "Page " + std::to_string(page_index_ + 1U) + " of " + std::to_string(pages) +
            "  —  " + std::to_string(report_.findings.size()) + " findings";
        page_label_->copy_label(text.c_str());
        if (pages == 0U || page_index_ == 0U) previous_->deactivate(); else previous_->activate();
        if (pages == 0U || page_index_ + 1U >= pages) next_->deactivate(); else next_->activate();
    }
    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_archive: choose_archive(); break;
        case Action::analyze: analyze(); break;
        case Action::cancel:
            if (worker_.joinable()) { worker_.request_stop(); set_status("Cancellation requested; partial findings will be discarded."); }
            break;
        case Action::previous_page:
            if (page_index_ > 0U) --page_index_; refresh_page(); break;
        case Action::next_page:
            if ((page_index_ + 1U) * kFindingsPerPage < report_.findings.size()) ++page_index_;
            refresh_page(); break;
        case Action::settings_changed:
            report_ = {}; page_index_ = 0U; findings_->clear();
            summary_->value("Settings changed. Run a new safety review to refresh the findings.");
            refresh_page();
            set_status("Settings changed. Run a new safety review to refresh the findings.");
            break;
        }
    }

    Fl_Tabs* parent_{}; Fl_Group* page_{}; Fl_Input* archive_path_{};
    Fl_Int_Input* entries_limit_{}; Fl_Int_Input* expanded_limit_{}; Fl_Input* ratio_limit_{};
    Fl_Browser* findings_{}; Fl_Multiline_Output* summary_{}; Fl_Box* status_{}; Fl_Box* page_label_{};
    ArchiveSafetyPreflightWorkspaceDependencies dependencies_;
    Fl_Button* picker_{}; Fl_Button* analyze_{}; Fl_Button* cancel_{}; Fl_Button* previous_{}; Fl_Button* next_{};
    std::vector<ActionContext*> contexts_; archive::ArchiveSafetyPreflightReport report_; std::size_t page_index_{};
    std::jthread worker_; std::mutex mutex_; std::optional<Completion> completion_; bool busy_{};
};

ArchiveSafetyPreflightWorkspace::ArchiveSafetyPreflightWorkspace(
    Fl_Tabs& parent_tabs, ArchiveSafetyPreflightWorkspaceDependencies dependencies)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(dependencies))) {}
ArchiveSafetyPreflightWorkspace::~ArchiveSafetyPreflightWorkspace() = default;

} // namespace nudglet::desktop
