// SPDX-License-Identifier: GPL-3.0-only
#include "archive_inspector_workspace.h"

#include "nudglet/diagnostics/archive_inspector.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multi_Browser.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <charconv>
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
constexpr std::size_t kEntriesPerPage = 50U;
constexpr std::size_t kMaximumDisplayBytes = 1U << 20U;
constexpr std::uint64_t kBytesPerMiB = 1U << 20U;

enum class Action { choose_archive, inspect, choose_destination, extract, cancel,
                    previous_page, next_page, select_page, selection_changed };

struct ActionContext { void* owner{}; Action action{}; };

struct Completion {
    bool success{};
    std::string summary;
    std::optional<archive::ArchiveInspectorReport> inspection;
    std::optional<archive::ArchiveExtractionReport> extraction;
};

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t limit = 1'024U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 12U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA9", "\\u2069"},
    }};
    std::string result;
    result.reserve(std::min(input.size(), limit));
    std::size_t offset = 0U;
    for (; offset < input.size() && result.size() < limit;) {
        bool escaped = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                result.append(replacement);
                offset += sequence.size();
                escaped = true;
                break;
            }
        }
        if (escaped) continue;
        const auto byte = static_cast<unsigned char>(input[offset]);
        if (byte < 0x20U || byte == 0x7fU) {
            result.push_back(' ');
            ++offset;
        } else if (input[offset] == '@') {
            result.append("\\x40");
            ++offset;
        } else {
            result.push_back(input[offset++]);
        }
    }
    if (offset < input.size()) result.append("...");
    return result;
}

[[nodiscard]] bool parse_limit(const Fl_Input& input, std::uint64_t minimum,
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

[[nodiscard]] std::optional<std::vector<std::byte>> read_archive(
    const std::filesystem::path& path, std::size_t maximum_bytes, std::stop_token cancellation,
    std::string& error_text) {
    std::error_code error;
    const auto status = std::filesystem::symlink_status(path, error);
    if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        error_text = "Choose an existing ordinary archive file; symbolic links are rejected.";
        return std::nullopt;
    }
    const auto size = std::filesystem::file_size(path, error);
    if (error || size > maximum_bytes || size > static_cast<std::uintmax_t>(archive::kArchiveInspectorMaximumInputBytes)) {
        error_text = "The selected archive exceeds the configured input-byte limit.";
        return std::nullopt;
    }
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        error_text = "The archive could not be opened for local reading.";
        return std::nullopt;
    }
    std::vector<std::byte> bytes;
    bytes.reserve(static_cast<std::size_t>(size));
    std::array<char, kReadChunkBytes> block{};
    while (stream) {
        if (cancellation.stop_requested()) {
            error_text = "Archive reading was cancelled.";
            return std::nullopt;
        }
        stream.read(block.data(), static_cast<std::streamsize>(block.size()));
        const auto count = stream.gcount();
        if (count <= 0) break;
        if (static_cast<std::uint64_t>(count) > maximum_bytes - bytes.size()) {
            error_text = "The archive grew beyond the configured input-byte limit while being read.";
            return std::nullopt;
        }
        const auto* first = reinterpret_cast<const std::byte*>(block.data());
        bytes.insert(bytes.end(), first, first + count);
    }
    if (!stream.eof()) {
        error_text = "The archive could not be read completely.";
        return std::nullopt;
    }
    if (cancellation.stop_requested()) {
        error_text = "Archive reading was cancelled.";
        return std::nullopt;
    }
    return bytes;
}

[[nodiscard]] std::string entry_kind(archive::ArchiveEntryKind kind) {
    return std::string(archive::to_string(kind));
}

} // namespace

class ArchiveInspectorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent, ArchiveInspectorWorkspaceDependencies dependencies)
        : parent_(&parent), dependencies_(std::move(dependencies)) { build_ui(); }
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
    static void browser_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->perform(Action::selection_changed);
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
            if (completed->inspection) self->show_inspection(std::move(*completed->inspection));
            if (completed->extraction) self->show_extraction(*completed->extraction);
            self->set_status(completed->success ? "Operation completed." : "Operation ended; review the report.");
        }
        if (self->busy_) Fl::repeat_timeout(kPollSeconds, poll_callback, self);
    }

private:
    void build_ui() {
        const int x = parent_->x(), y = parent_->y(), width = parent_->w(), height = parent_->h();
        const int left = x + 14, full = std::max(120, width - 28);
        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Archive Inspector");
        page_->begin();
        auto* title = new Fl_Box(left, y + 10, full, 26, "Archive Inspector");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); title->labelfont(FL_BOLD); title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 38, full, 44,
            "List archive entries, read bounded contents for integrity checks, and selectively extract safe files. Inspection never writes files; extraction rejects links, unsafe paths, collisions, and existing destinations.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); intro->labelsize(12);
        archive_path_ = new Fl_Input(left, y + 92, std::max(120, full - 132), 28, "Archive file");
        archive_path_->align(FL_ALIGN_LEFT); archive_path_->maximum_size(static_cast<int>(kMaximumPathBytes));
        archive_picker_ = add_button(left + full - 124, y + 92, 124, "Choose archive…", Action::choose_archive);
        auto* entries_label = new Fl_Box(left, y + 124, 124, 24, "Maximum entries");
        entries_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        entries_limit_ = new Fl_Int_Input(left + 126, y + 124, 84, 24); entries_limit_->value("50000");
        auto* expanded_label = new Fl_Box(left + 220, y + 124, 188, 24, "Maximum expanded MiB");
        expanded_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        expanded_limit_ = new Fl_Int_Input(left + 405, y + 124, 84, 24); expanded_limit_->value("512");
        auto* input_note = new Fl_Box(left + 500, y + 124, std::max(80, full - 500), 24, "Input capped at 256 MiB");
        input_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        inspect_button_ = add_button(left, y + 154, 142, "Inspect archive", Action::inspect, true);
        cancel_ = add_button(left + 150, y + 154, 92, "Cancel", Action::cancel);
        cancel_->deactivate();
        status_ = new Fl_Box(left + 250, y + 154, std::max(100, full - 250), 30, "Choose an archive to begin.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        auto* entry_heading = new Fl_Box(left, y + 190, full, 22, "Entries — select one or more extractable files");
        entry_heading->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); entry_heading->labelfont(FL_BOLD);
        entries_ = new Fl_Multi_Browser(left, y + 214, full, std::max(100, height - 454));
        entries_->textsize(11); entries_->callback(browser_callback, this);
        previous_ = add_button(left, y + height - 232, 100, "Previous", Action::previous_page);
        page_label_ = new Fl_Box(left + 108, y + height - 232, 160, 30, "No entries loaded");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_ = add_button(left + 276, y + height - 232, 100, "Next", Action::next_page);
        select_page_ = add_button(left + 384, y + height - 232, 178, "Select extractable page", Action::select_page);
        destination_ = new Fl_Input(left, y + height - 192, std::max(120, full - 132), 28, "Existing output folder");
        destination_->align(FL_ALIGN_LEFT); destination_->maximum_size(static_cast<int>(kMaximumPathBytes));
        destination_picker_ = add_button(left + full - 124, y + height - 192, 124, "Choose folder…", Action::choose_destination);
        extract_ = add_button(left, y + height - 158, 176, "Extract selected", Action::extract, true);
        summary_ = new Fl_Multiline_Output(left + 186, y + height - 158, std::max(120, full - 186), 102,
                                           "Operation report");
        summary_->align(FL_ALIGN_TOP_LEFT); summary_->value("No archive has been inspected.");
        page_->end(); parent_->end();
        set_controls(true);
        extract_->deactivate(); previous_->deactivate(); next_->deactivate(); select_page_->deactivate();
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 30, label);
        button->labelsize(11); if (primary) button->labelfont(FL_BOLD);
        auto* context = new ActionContext{this, action}; contexts_.push_back(context);
        button->callback(action_callback, context);
        return button;
    }
    void set_status(std::string_view value) {
        const auto text = "Status: " + safe_display(value, 280U);
        status_->copy_label(text.c_str());
    }
    void set_controls(bool active) {
        for (auto* widget : {static_cast<Fl_Widget*>(archive_path_), static_cast<Fl_Widget*>(entries_limit_),
                             static_cast<Fl_Widget*>(expanded_limit_), static_cast<Fl_Widget*>(destination_),
                             static_cast<Fl_Widget*>(entries_), static_cast<Fl_Widget*>(extract_),
                             static_cast<Fl_Widget*>(archive_picker_), static_cast<Fl_Widget*>(inspect_button_),
                             static_cast<Fl_Widget*>(destination_picker_),
                             static_cast<Fl_Widget*>(previous_), static_cast<Fl_Widget*>(next_),
                             static_cast<Fl_Widget*>(select_page_)}) {
            if (widget == nullptr) continue;
            if (active) widget->activate(); else widget->deactivate();
        }
        if (!active) {
            cancel_->activate();
            return;
        }
        cancel_->deactivate();
        const auto total = inspection_.entries.size();
        if (total == 0U) {
            extract_->deactivate(); previous_->deactivate(); next_->deactivate(); select_page_->deactivate();
            return;
        }
        extract_->activate();
        select_page_->activate();
        if (page_index_ == 0U) previous_->deactivate(); else previous_->activate();
        const auto pages = (total + kEntriesPerPage - 1U) / kEntriesPerPage;
        if (page_index_ + 1U >= pages) next_->deactivate(); else next_->activate();
    }
    void choose_path(Fl_Input& target, int type, const char* title, const char* filter = nullptr) {
        Fl_Native_File_Chooser chooser; chooser.title(title); chooser.type(type); chooser.options(0);
        if (filter != nullptr) chooser.filter(filter);
        if (chooser.show() == 0 && chooser.filename() != nullptr) {
            const std::string value(chooser.filename());
            if (value.size() > kMaximumPathBytes) { set_status("The chosen path exceeds 16 KiB."); return; }
            target.value(value.c_str());
        }
    }
    void choose_injected_path(Fl_Input& target,
                              const std::function<std::optional<std::filesystem::path>(std::string&)>& chooser) {
        if (!chooser) return;
        std::string error;
        const auto path = chooser(error);
        if (!error.empty()) { set_status(error); return; }
        if (!path) return;
        try {
            if (path->empty()) {
                set_status("Choose a non-empty local path.");
                return;
            }
            const auto encoded = path->u8string();
            if (encoded.size() > kMaximumPathBytes) {
                set_status("The chosen path exceeds 16 KiB.");
                return;
            }
            target.value(std::string(reinterpret_cast<const char*>(encoded.data()), encoded.size()).c_str());
        } catch (const std::exception&) {
            set_status("The chosen path could not be represented as UTF-8.");
        }
    }
    void inspect() {
        std::filesystem::path path;
        try { path = std::filesystem::u8path(archive_path_->value()); }
        catch (const std::exception&) { set_status("The selected archive path is not valid UTF-8."); return; }
        std::uint64_t entries{}, expanded_mib{};
        if (path.empty() || !parse_limit(*entries_limit_, 1U, archive::kArchiveInspectorMaximumEntries, entries) ||
            !parse_limit(*expanded_limit_, 1U,
                         archive::kArchiveInspectorMaximumExpandedBytes / kBytesPerMiB, expanded_mib)) {
            set_status("Select an archive, 1–100000 entries, and 1–2048 MiB expanded limit."); return;
        }
        archive::ArchiveInspectorOptions options;
        options.maximum_input_bytes = archive::kArchiveInspectorMaximumInputBytes;
        options.maximum_entries = static_cast<std::size_t>(entries);
        options.maximum_entry_bytes = std::min<std::uint64_t>(archive::kArchiveInspectorMaximumEntryBytes,
                                                               expanded_mib * kBytesPerMiB);
        options.maximum_expanded_bytes = expanded_mib * kBytesPerMiB;
        auto read_service = dependencies_.read_archive;
        if (!read_service) {
            read_service = [](const std::filesystem::path& input_path, std::size_t maximum_bytes,
                              std::stop_token token) -> nudglet::OperationResult<std::vector<std::byte>> {
                std::string error;
                auto bytes = read_archive(input_path, maximum_bytes, token, error);
                if (!bytes) {
                    return nudglet::OperationError{
                        token.stop_requested() ? nudglet::OperationErrorCode::cancelled
                                               : nudglet::OperationErrorCode::io_error,
                        std::move(error)};
                }
                return std::move(*bytes);
            };
        }
        auto inspect_service = dependencies_.inspect_archive;
        if (!inspect_service) {
            inspect_service = [](std::span<const std::byte> bytes,
                                 const archive::ArchiveInspectorOptions& inspect_options,
                                 std::stop_token token) {
                return archive::inspect_archive(bytes, inspect_options, token);
            };
        }
        inspection_ = {};
        selected_.clear(); page_index_ = 0U; refresh_entries();
        launch([path = std::move(path), options, read_service = std::move(read_service),
                inspect_service = std::move(inspect_service)](std::stop_token token) mutable {
            auto bytes_result = read_service(path, options.maximum_input_bytes, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&bytes_result))
                return Completion{false, error->message, {}, {}};
            auto bytes = std::get<std::vector<std::byte>>(std::move(bytes_result));
            auto result = inspect_service(std::span<const std::byte>(bytes.data(), bytes.size()), options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result))
                return Completion{false, error->message, {}, {}};
            auto report = std::get<archive::ArchiveInspectorReport>(std::move(result));
            std::string summary = "Archive: "; summary.append(safe_display(report.format_name));
            summary.append("\nEntries: ").append(std::to_string(report.entries.size()));
            summary.append("\nVerified bytes read: ").append(std::to_string(report.total_verified_bytes));
            summary.append("\nIntegrity coverage: ").append(report.integrity_verified ? "complete" : "incomplete");
            summary.append("\nChoose safe regular files in the list, an existing destination directory, then Extract selected.");
            return Completion{true, std::move(summary), std::move(report), {}};
        }, "Reading and checking archive contents within the selected limits…");
    }
    void extract() {
        std::vector<std::size_t> indexes;
        for (std::size_t index = 0U; index < selected_.size(); ++index)
            if (selected_[index] && index < inspection_.entries.size() && inspection_.entries[index].extractable)
                indexes.push_back(index);
        if (indexes.empty()) { set_status("Select at least one safe regular file from the listed entries."); return; }
        std::filesystem::path archive_path, destination;
        try { archive_path = std::filesystem::u8path(archive_path_->value()); destination = std::filesystem::u8path(destination_->value()); }
        catch (const std::exception&) { set_status("An archive or destination path is not valid UTF-8."); return; }
        std::error_code error;
        const auto dest_status = std::filesystem::symlink_status(destination, error);
        if (destination.empty() || error || std::filesystem::is_symlink(dest_status) || !std::filesystem::is_directory(dest_status)) {
            set_status("Choose an existing ordinary destination directory; symbolic links are rejected."); return;
        }
        const auto options = extraction_options_;
        auto read_service = dependencies_.read_archive;
        if (!read_service) {
            read_service = [](const std::filesystem::path& input_path, std::size_t maximum_bytes,
                              std::stop_token token) -> nudglet::OperationResult<std::vector<std::byte>> {
                std::string error;
                auto bytes = read_archive(input_path, maximum_bytes, token, error);
                if (!bytes) {
                    return nudglet::OperationError{
                        token.stop_requested() ? nudglet::OperationErrorCode::cancelled
                                               : nudglet::OperationErrorCode::io_error,
                        std::move(error)};
                }
                return std::move(*bytes);
            };
        }
        auto extract_service = dependencies_.extract_archive_entries;
        if (!extract_service) {
            extract_service = [](std::span<const std::byte> bytes,
                                 std::span<const std::size_t> indexes,
                                 const std::filesystem::path& output_path,
                                 const archive::ArchiveExtractionOptions& extract_options,
                                 std::stop_token token) {
                return archive::extract_archive_entries(bytes, indexes, output_path, extract_options, token);
            };
        }
        launch([archive_path = std::move(archive_path), destination = std::move(destination),
                indexes = std::move(indexes), options, read_service = std::move(read_service),
                extract_service = std::move(extract_service)](std::stop_token token) mutable {
            auto bytes_result = read_service(archive_path, options.maximum_input_bytes, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&bytes_result))
                return Completion{false, error->message, {}, {}};
            auto bytes = std::get<std::vector<std::byte>>(std::move(bytes_result));
            auto result = extract_service(std::span<const std::byte>(bytes.data(), bytes.size()), indexes,
                                          destination, options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result))
                return Completion{false, error->message, {}, {}};
            auto report = std::get<archive::ArchiveExtractionReport>(std::move(result));
            std::string summary = "Selected files extracted without replacing existing paths.\nFiles written: ";
            summary.append(std::to_string(report.extracted_paths.size()));
            summary.append("\nBytes written: ").append(std::to_string(report.bytes_written)).append("\n\n");
            for (const auto& path : report.extracted_paths) {
                if (summary.size() > kMaximumDisplayBytes - 512U) { summary.append("\n[Path list truncated.]\n"); break; }
                summary.append(safe_display(path)).push_back('\n');
            }
            return Completion{true, std::move(summary), {}, std::move(report)};
        }, "Validating the complete archive and extracting selected safe files…");
    }
    template <typename Work>
    void launch(Work work, std::string_view status) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        { std::lock_guard lock(mutex_); completion_.reset(); }
        busy_ = true; set_controls(false); set_status(status);
        worker_ = std::jthread([this, work = std::move(work)](std::stop_token token) mutable {
            Completion result;
            try { result = work(token); }
            catch (const std::exception& error) { result = {false, std::string("Operation failed: ") + error.what(), {}, {}}; }
            catch (...) { result = {false, "Operation failed with an unknown error.", {}, {}}; }
            if (result.summary.size() > kMaximumDisplayBytes) {
                constexpr std::string_view truncation = "\n[Report display truncated at 1 MiB.]";
                std::size_t end = kMaximumDisplayBytes - truncation.size();
                while (end > 0U && end < result.summary.size() &&
                       (static_cast<unsigned char>(result.summary[end]) & 0xc0U) == 0x80U) --end;
                result.summary.resize(end);
                result.summary.append(truncation);
            }
            { std::lock_guard lock(mutex_); completion_ = std::move(result); }
        });
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }
    void show_inspection(archive::ArchiveInspectorReport report) {
        inspection_ = std::move(report);
        selected_.assign(inspection_.entries.size(), false);
        extraction_options_.maximum_input_bytes = archive::kArchiveInspectorMaximumInputBytes;
        extraction_options_.maximum_entries = static_cast<std::size_t>(std::stoull(entries_limit_->value()));
        const auto expanded = static_cast<std::uint64_t>(std::stoull(expanded_limit_->value())) * kBytesPerMiB;
        extraction_options_.maximum_expanded_bytes = expanded;
        extraction_options_.maximum_entry_bytes = std::min<std::uint64_t>(archive::kArchiveInspectorMaximumEntryBytes, expanded);
        refresh_entries();
    }
    void show_extraction(const archive::ArchiveExtractionReport&) {
        set_status("Extraction completed. Existing paths were not replaced.");
    }
    void persist_page_selection() {
        if (selected_.size() != inspection_.entries.size()) return;
        const std::size_t start = page_index_ * kEntriesPerPage;
        for (std::size_t row = 1U; row <= kEntriesPerPage && start + row - 1U < selected_.size(); ++row)
            selected_[start + row - 1U] = entries_->selected(static_cast<int>(row)) != 0;
    }
    void refresh_entries() {
        entries_->clear();
        const auto total = inspection_.entries.size();
        const auto start = page_index_ * kEntriesPerPage;
        const auto end = std::min(total, start + kEntriesPerPage);
        for (std::size_t index = start; index < end; ++index) {
            const auto& item = inspection_.entries[index];
            std::string line = (item.extractable ? "[ ] " : "[!] ");
            line.append(std::to_string(index)).append("  ").append(entry_kind(item.kind)).append("  ");
            line.append("declared=").append(std::to_string(item.declared_size));
            if (item.integrity == archive::ArchiveIntegrity::verified)
                line.append(" verified=").append(std::to_string(item.verified_size));
            line.append("  ").append(safe_display(item.path, 700U));
            if (!item.safe_relative_path) line.append("  [unsafe path]");
            if (item.encrypted) line.append("  [encrypted]");
            entries_->add(line.c_str());
            if (index < selected_.size() && selected_[index]) entries_->select(static_cast<int>(index - start + 1U), 1);
        }
        const auto pages = total == 0U ? 0U : (total + kEntriesPerPage - 1U) / kEntriesPerPage;
        const auto page_text = total == 0U ? "No entries loaded" :
            "Page " + std::to_string(page_index_ + 1U) + " of " + std::to_string(pages) +
            "  —  " + std::to_string(total) + " entries";
        page_label_->copy_label(page_text.c_str());
        previous_->activate(); next_->activate(); select_page_->activate(); extract_->activate();
        if (page_index_ == 0U) previous_->deactivate();
        if (page_index_ + 1U >= pages) next_->deactivate();
        if (total == 0U) { previous_->deactivate(); next_->deactivate(); select_page_->deactivate(); extract_->deactivate(); }
    }
    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_archive:
            if (dependencies_.choose_archive) choose_injected_path(*archive_path_, dependencies_.choose_archive);
            else choose_path(*archive_path_, Fl_Native_File_Chooser::BROWSE_FILE, "Choose an archive",
                             "Archives\t*.{zip,tar,tgz,gz,xz,bz2,7z,rar}\nAll files\t*");
            inspection_ = {}; selected_.clear(); page_index_ = 0U; refresh_entries();
            set_status("Archive selected; Inspect reads its bounded contents locally.");
            break;
        case Action::inspect: inspect(); break;
        case Action::choose_destination:
            if (dependencies_.choose_destination) choose_injected_path(*destination_, dependencies_.choose_destination);
            else choose_path(*destination_, Fl_Native_File_Chooser::BROWSE_DIRECTORY, "Choose an existing output folder");
            break;
        case Action::extract: extract(); break;
        case Action::cancel:
            if (worker_.joinable()) { worker_.request_stop(); set_status("Cancellation requested; partial output is reported by the extractor."); }
            break;
        case Action::previous_page:
            persist_page_selection(); if (page_index_ > 0U) --page_index_; refresh_entries(); break;
        case Action::next_page:
            persist_page_selection();
            if ((page_index_ + 1U) * kEntriesPerPage < inspection_.entries.size()) ++page_index_;
            refresh_entries(); break;
        case Action::select_page: {
            persist_page_selection();
            const auto start = page_index_ * kEntriesPerPage;
            const auto end = std::min(inspection_.entries.size(), start + kEntriesPerPage);
            for (std::size_t index = start; index < end; ++index)
                if (inspection_.entries[index].extractable) selected_[index] = true;
            refresh_entries();
            break;
        }
        case Action::selection_changed:
            persist_page_selection();
            break;
        }
    }

    Fl_Tabs* parent_{};
    ArchiveInspectorWorkspaceDependencies dependencies_;
    Fl_Group* page_{};
    Fl_Input* archive_path_{};
    Fl_Int_Input* entries_limit_{};
    Fl_Int_Input* expanded_limit_{};
    Fl_Input* destination_{};
    Fl_Multi_Browser* entries_{};
    Fl_Multiline_Output* summary_{};
    Fl_Box* status_{};
    Fl_Box* page_label_{};
    Fl_Button* cancel_{};
    Fl_Button* archive_picker_{};
    Fl_Button* inspect_button_{};
    Fl_Button* destination_picker_{};
    Fl_Button* previous_{};
    Fl_Button* next_{};
    Fl_Button* select_page_{};
    Fl_Button* extract_{};
    std::vector<ActionContext*> contexts_;
    archive::ArchiveInspectorReport inspection_;
    archive::ArchiveExtractionOptions extraction_options_;
    std::vector<bool> selected_;
    std::size_t page_index_{};
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    bool busy_{};

};

ArchiveInspectorWorkspace::ArchiveInspectorWorkspace(
    Fl_Tabs& parent_tabs, ArchiveInspectorWorkspaceDependencies dependencies)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(dependencies))) {}
ArchiveInspectorWorkspace::~ArchiveInspectorWorkspace() = default;

} // namespace nudglet::desktop
