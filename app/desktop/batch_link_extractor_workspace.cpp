// SPDX-License-Identifier: GPL-3.0-only
#include "batch_link_extractor_workspace.h"

#include "nudglet/diagnostics/batch_link_extractor.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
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

namespace links = nudglet::diagnostics;
constexpr double kPollSeconds = 0.10;
constexpr std::size_t kRowsPerPage = 50U;
constexpr std::size_t kMaximumPastedTextBytes = links::kBatchLinkMaximumSourceBytes;

enum class Action { choose_files, extract, cancel, previous, next, copy, mode_changed };
struct ActionContext { void* owner{}; Action action{}; };

struct Completion {
    std::optional<links::BatchLinkReport> report;
    std::optional<nudglet::OperationError> error;
};

[[nodiscard]] nudglet::OperationError safe_error(const nudglet::OperationError& error) {
    using nudglet::OperationErrorCode;
    switch (error.code) {
    case OperationErrorCode::invalid_input:
        return {error.code, "The selected input is invalid or exceeds a supported limit."};
    case OperationErrorCode::unsupported:
        return {error.code, "The selected input format or content is not supported."};
    case OperationErrorCode::not_found:
        return {error.code, "A selected local file is no longer available."};
    case OperationErrorCode::permission_denied:
        return {error.code, "A selected input cannot be read due to permissions."};
    case OperationErrorCode::cancelled:
        return {error.code, "Batch link extraction was cancelled."};
    case OperationErrorCode::io_error:
        return {error.code, "A selected local file could not be read."};
    default:
        return {error.code, "Batch link extraction could not be completed."};
    }
}

[[nodiscard]] nudglet::OperationResult<std::vector<std::filesystem::path>>
native_file_picker() {
    Fl_Native_File_Chooser chooser;
    chooser.title("Select local text files to scan");
    chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
    chooser.options(0);
    chooser.filter("Supported text\t*.{txt,md,markdown,rst,adoc,log,json,jsonc,yaml,yml,toml,ini,cfg,conf,properties,xml,html,htm,csv,tsv,js,jsx,ts,tsx,css,py,c,cc,cpp,h,hpp,rs,go,java,sql,sh,ps1,bat}\nAll files\t*");
    const int result = chooser.show();
    if (result > 0) {
        return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                       "Local file selection was cancelled."};
    }
    if (result < 0) {
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                       "The local file picker could not open."};
    }

    const auto count = static_cast<std::size_t>(std::max(0, chooser.count()));
    if (count > links::kBatchLinkMaximumSources) {
        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                       "Select no more than 256 text files."};
    }
    std::vector<std::filesystem::path> selected;
    selected.reserve(count);
    for (std::size_t index = 0U; index < count; ++index) {
        const char* raw = chooser.filename(static_cast<int>(index));
        if (raw == nullptr) {
            return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                           "A selected file path is unavailable."};
        }
        const std::string name(raw);
        if (name.size() > links::kBatchLinkMaximumPathBytes) {
            return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                           "A selected path exceeds the 4 KiB path limit."};
        }
        try {
            selected.push_back(std::filesystem::u8path(name));
        } catch (const std::exception&) {
            return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                           "A selected path is not valid UTF-8."};
        }
    }
    return selected;
}

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t limit = 1'024U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 12U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA9", "\\u2069"},
    }};
    std::string output;
    output.reserve(std::min(input.size(), limit));
    std::size_t offset = 0U;
    for (; offset < input.size() && output.size() < limit;) {
        bool escaped = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                output.append(replacement); offset += sequence.size(); escaped = true; break;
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

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.generic_u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] std::optional<links::BatchLinkExportFormat> selected_format(const Fl_Choice& choice) {
    switch (choice.value()) {
    case 0: return links::BatchLinkExportFormat::plain_text;
    case 1: return links::BatchLinkExportFormat::csv;
    case 2: return links::BatchLinkExportFormat::json;
    case 3: return links::BatchLinkExportFormat::markdown;
    default: return std::nullopt;
    }
}

} // namespace

class BatchLinkExtractorWorkspace::Impl final {
public:
    Impl(Fl_Tabs& parent, BatchLinkExtractorWorkspaceOptions options)
        : parent_(&parent), options_(std::move(options)) {
        options_.maximum_pasted_text_bytes =
            std::min(options_.maximum_pasted_text_bytes, kMaximumPastedTextBytes);
        if (!options_.choose_files) options_.choose_files = native_file_picker;
        if (!options_.extract_files) {
            options_.extract_files = [](std::span<const std::filesystem::path> paths,
                                       std::stop_token token) {
                return links::extract_batch_links_from_files(paths, {}, token);
            };
        }
        if (!options_.extract_text) {
            options_.extract_text = [](std::span<const links::BatchLinkTextSource> sources,
                                       std::stop_token token) {
                return links::extract_batch_links(sources, {}, token);
            };
        }
        if (!options_.write_clipboard) {
            options_.write_clipboard = [](std::string_view text) {
                Fl::copy(text.data(), static_cast<int>(text.size()), 1);
            };
        }
        build_ui();
    }
    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) { worker_.request_stop(); worker_.join(); }
        if (page_ != nullptr) {
            if (page_->parent() != nullptr) page_->parent()->remove(page_);
            delete page_;
        }
    }

private:
    static void action_callback(Fl_Widget*, void* raw) {
        auto* context = static_cast<ActionContext*>(raw);
        static_cast<Impl*>(context->owner)->perform(context->action);
    }
    static void poll_callback(void* raw) { static_cast<Impl*>(raw)->poll(); }

    void build_ui() {
        const int x = parent_->x(), y = parent_->y(), width = parent_->w(), height = parent_->h();
        const int left = x + 14, full = std::max(140, width - 28);
        parent_->begin(); page_ = new Fl_Group(x, y, width, height, "Batch Link Extractor"); page_->begin();
        auto* title = new Fl_Box(left, y + 8, full, 28, "Batch Link Extractor & Deduplicator");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE); title->labelfont(FL_BOLD); title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 36, full, 40,
            "Extract and normalize HTTP(S) links from selected text or explicitly selected local text files. Nothing is uploaded or modified.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP); intro->labelsize(12);
        mode_ = new Fl_Choice(left + 74, y + 82, 230, 26, "Source");
        mode_->align(FL_ALIGN_LEFT); mode_->add("Selected local files"); mode_->add("Pasted text"); mode_->value(0);
        auto mode_context = std::make_unique<ActionContext>(ActionContext{this, Action::mode_changed});
        mode_->callback(action_callback, mode_context.get()); contexts_.push_back(std::move(mode_context));
        choose_ = add_button(left + 318, y + 82, 152, "Choose text files…", Action::choose_files);
        extract_ = add_button(left + 482, y + 82, 134, "Extract links", Action::extract, true);
        cancel_ = add_button(left + 628, y + 82, 90, "Cancel", Action::cancel); cancel_->deactivate();
        source_list_ = new Fl_Browser(left, y + 116, full, 52, "Selected local files"); source_list_->textsize(11);
        text_ = new Fl_Multiline_Input(left, y + 116, full, 110, "Text to scan");
        text_->maximum_size(static_cast<int>(options_.maximum_pasted_text_bytes + 1U)); text_->hide();
        status_ = new Fl_Box(left, y + 232, full, 32, "Choose source files or switch to pasted text.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        summary_ = new Fl_Multiline_Input(left, y + 270, full, 74, "Extraction summary");
        summary_->align(FL_ALIGN_TOP_LEFT); summary_->readonly(1);
        results_ = new Fl_Browser(left, y + 368, full, std::max(80, height - 486), "Extracted links"); results_->textsize(11);
        previous_ = add_button(left, y + height - 96, 100, "Previous", Action::previous);
        page_label_ = new Fl_Box(left + 108, y + height - 96, 190, 26, "No report loaded");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_ = add_button(left + 306, y + height - 96, 100, "Next", Action::next);
        format_ = new Fl_Choice(left + 424, y + height - 96, 126, 26, "Export format");
        format_->align(FL_ALIGN_LEFT); format_->add("Plain text"); format_->add("CSV"); format_->add("JSON"); format_->add("Markdown"); format_->value(0);
        copy_ = add_button(left + 564, y + height - 96, 154, "Copy export…", Action::copy);
        page_->end(); parent_->end();
        previous_->deactivate(); next_->deactivate(); copy_->deactivate(); update_source_controls();
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action, bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 28, label); button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        auto context = std::make_unique<ActionContext>(ActionContext{this, action});
        button->callback(action_callback, context.get()); contexts_.push_back(std::move(context));
        return button;
    }

    void set_status(std::string_view message) {
        const auto label = "Status: " + safe_display(message, 300U); status_->copy_label(label.c_str());
    }

    void update_source_controls() {
        const bool text_mode = mode_->value() == 1;
        if (text_mode) { source_list_->hide(); text_->show(); choose_->deactivate(); }
        else { text_->hide(); source_list_->show(); choose_->activate(); }
        page_->redraw();
    }

    void choose_files() {
        nudglet::OperationResult<std::vector<std::filesystem::path>> result =
            nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                                    "Local file selection could not be completed."};
        try {
            result = options_.choose_files();
        } catch (...) {
            set_status("Local file selection could not be completed.");
            return;
        }
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            if (error->code != nudglet::OperationErrorCode::cancelled) {
                set_status(safe_error(*error).message);
            }
            return;
        }
        auto selected = std::get<std::vector<std::filesystem::path>>(std::move(result));
        if (selected.size() > links::kBatchLinkMaximumSources) {
            set_status("Select no more than 256 text files.");
            return;
        }
        for (const auto& path : selected) {
            if (path.empty() || path_to_utf8(path).size() > links::kBatchLinkMaximumPathBytes) {
                set_status("A selected path is empty or exceeds the 4 KiB path limit.");
                return;
            }
        }
        if (selected.empty()) return;
        files_ = std::move(selected);
        source_list_->clear();
        for (std::size_t index = 0U; index < files_.size(); ++index) {
            auto name = path_to_utf8(files_[index].filename());
            const auto line = "Selected " + std::to_string(index + 1U) + ": " + safe_display(name, 200U);
            source_list_->add(line.c_str());
        }
        clear_report();
        set_status("Selected files are read locally and will not be changed.");
    }

    void extract() {
        if (busy_) return;
        const bool text_mode = mode_->value() == 1;
        std::string input_text;
        std::vector<std::filesystem::path> paths;
        if (text_mode) {
            const char* value = text_->value();
            input_text = value == nullptr ? "" : value;
            if (input_text.empty()) { set_status("Paste text to scan."); return; }
            if (input_text.size() > options_.maximum_pasted_text_bytes) {
                set_status("Pasted text exceeds the configured size limit.");
                return;
            }
        } else {
            if (files_.empty()) { set_status("Select at least one local text file."); return; }
            paths = files_;
        }
        clear_report();
        busy_ = true; set_controls(false); set_status("Extracting and deduplicating links locally…");
        if (worker_.joinable()) worker_.join();
        { std::lock_guard lock(mutex_); completion_.reset(); }
        worker_ = std::jthread([this, text_mode, input_text = std::move(input_text), paths = std::move(paths)](std::stop_token token) mutable {
            Completion completion;
            try {
                nudglet::OperationResult<links::BatchLinkReport> result = [&]() {
                    if (!text_mode) return options_.extract_files(paths, token);
                    const std::array<links::BatchLinkTextSource, 1U> source{{{"pasted-text", input_text}}};
                    return options_.extract_text(source, token);
                }();
                if (token.stop_requested()) {
                    completion.error = nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                        "Batch link extraction was cancelled."};
                } else if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                    completion.error = *error;
                }
                else {
                    completion.report = std::get<links::BatchLinkReport>(std::move(result));
                    if (!text_mode) {
                        for (auto& entry : completion.report->links) {
                            const auto original_source = entry.first_source;
                            entry.first_source = "selected-file";
                            for (std::size_t index = 0U; index < paths.size(); ++index) {
                                if (original_source == path_to_utf8(paths[index])) {
                                    entry.first_source = "selected-file-" + std::to_string(index + 1U);
                                    break;
                                }
                            }
                        }
                    }
                }
            } catch (const std::exception&) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "Link extraction failed."};
            } catch (...) {
                completion.error = nudglet::OperationError{nudglet::OperationErrorCode::internal_error,
                    "Link extraction failed with an unknown error."};
            }
            { std::lock_guard lock(mutex_); completion_ = std::move(completion); }
        });
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void set_controls(bool enabled) {
        if (enabled) { mode_->activate(); extract_->activate(); }
        else { mode_->deactivate(); extract_->deactivate(); }
        if (enabled && mode_->value() == 0) choose_->activate(); else choose_->deactivate();
        if (enabled) cancel_->deactivate(); else cancel_->activate();
    }

    void poll() {
        std::optional<Completion> completion;
        { std::lock_guard lock(mutex_); if (completion_) { completion = std::move(completion_); completion_.reset(); } }
        if (!completion) { Fl::repeat_timeout(kPollSeconds, poll_callback, this); return; }
        if (worker_.joinable()) worker_.join();
        busy_ = false; set_controls(true);
        if (completion->error) {
            set_status(safe_error(*completion->error).message);
            return;
        }
        if (completion->report) {
            report_ = std::move(completion->report);
            page_index_ = 0U;
            render_summary(); render_rows();
            set_status("Extraction finished. Export is a separate explicit clipboard action; local path names are hidden from exported source labels.");
        }
    }

    void render_summary() {
        if (!report_) { summary_->value(""); return; }
        std::string value = "Sources processed: " + std::to_string(report_->sources_processed);
        value.append("  |  Unique links: ").append(std::to_string(report_->links.size()));
        value.append("  |  Duplicates removed: ").append(std::to_string(report_->duplicates_removed));
        value.append("  |  Invalid candidates: ").append(std::to_string(report_->invalid_candidates));
        value.append("  |  Candidates: ").append(std::to_string(report_->candidates_seen));
        summary_->value(value.c_str());
        copy_->activate();
    }

    void render_rows() {
        results_->clear();
        const auto count = report_ ? report_->links.size() : 0U;
        const auto pages = count == 0U ? 0U : (count + kRowsPerPage - 1U) / kRowsPerPage;
        const auto start = page_index_ * kRowsPerPage;
        const auto end = std::min(count, start + kRowsPerPage);
        if (report_) {
            for (std::size_t index = start; index < end; ++index) {
                const auto& link = report_->links[index];
                std::string line = "[" + std::to_string(index + 1U) + "] ";
                line.append(safe_display(link.url, 1'800U));
                line.append("  —  ").append(std::to_string(link.occurrences)).append(" occurrence(s)");
                results_->add(line.c_str());
            }
        }
        const auto page_text = pages == 0U ? "No links found" :
            "Page " + std::to_string(page_index_ + 1U) + " of " + std::to_string(pages) +
            "  —  " + std::to_string(count) + " links";
        page_label_->copy_label(page_text.c_str());
        if (pages == 0U || page_index_ == 0U) previous_->deactivate(); else previous_->activate();
        if (pages == 0U || page_index_ + 1U >= pages) next_->deactivate(); else next_->activate();
    }

    void clear_report() {
        report_.reset(); summary_->value(""); results_->clear(); copy_->deactivate(); page_index_ = 0U;
        previous_->deactivate(); next_->deactivate(); page_label_->copy_label("No report loaded");
    }

    void copy_export() {
        if (!report_) { set_status("Extract links before exporting."); return; }
        const auto format = selected_format(*format_);
        if (!format) { set_status("Choose one of the four supported export formats."); return; }
        auto exported = links::export_batch_links(*report_, *format);
        if (const auto* error = std::get_if<nudglet::OperationError>(&exported)) {
            set_status(error->message); return;
        }
        const auto& data = std::get<std::string>(exported);
        try {
            options_.write_clipboard(data);
        } catch (...) {
            set_status("The export was prepared, but it could not be copied to the clipboard.");
            return;
        }
        set_status("Copied " + std::to_string(data.size()) + " export bytes to the system clipboard.");
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_files: choose_files(); break;
        case Action::extract: extract(); break;
        case Action::cancel:
            if (worker_.joinable()) { worker_.request_stop(); set_status("Cancellation requested."); }
            break;
        case Action::previous: if (page_index_ > 0U) --page_index_; render_rows(); break;
        case Action::next:
            if (report_ && (page_index_ + 1U) * kRowsPerPage < report_->links.size()) ++page_index_;
            render_rows(); break;
        case Action::copy: copy_export(); break;
        case Action::mode_changed: clear_report(); update_source_controls(); break;
        }
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Choice* mode_{};
    Fl_Choice* format_{};
    Fl_Button* choose_{};
    Fl_Button* extract_{};
    Fl_Button* cancel_{};
    Fl_Button* previous_{};
    Fl_Button* next_{};
    Fl_Button* copy_{};
    Fl_Browser* source_list_{};
    Fl_Multiline_Input* text_{};
    Fl_Browser* results_{};
    Fl_Multiline_Input* summary_{};
    Fl_Box* status_{};
    Fl_Box* page_label_{};
    std::vector<std::unique_ptr<ActionContext>> contexts_;
    BatchLinkExtractorWorkspaceOptions options_;
    std::vector<std::filesystem::path> files_;
    std::optional<links::BatchLinkReport> report_;
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    std::size_t page_index_{};
    bool busy_{};
};

BatchLinkExtractorWorkspace::BatchLinkExtractorWorkspace(Fl_Tabs& parent,
                                                         BatchLinkExtractorWorkspaceOptions options)
    : impl_(std::make_unique<Impl>(parent, std::move(options))) {}
BatchLinkExtractorWorkspace::~BatchLinkExtractorWorkspace() = default;

} // namespace nudglet::desktop
