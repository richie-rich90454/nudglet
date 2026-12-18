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

#include "email_attachment_extractor_workspace.h"

#include "nudglet/diagnostics/email_attachment_extractor.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Int_Input.H>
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

namespace email = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumSelectedArchives = 1'000U;
constexpr std::size_t kMaximumSelectedPathBytes = 16U << 10U;
constexpr std::size_t kManifestReadChunkBytes = 64U << 10U;
constexpr std::size_t kMaximumManifestDisplayBytes = email::kEmailAttachmentMaximumManifestBytes;
constexpr std::size_t kRecordsPerPage = 100U;
constexpr std::size_t kMaximumRecordDetailBytes = 24U << 10U;
constexpr std::uint64_t kBytesPerKiB = 1U << 10U;
constexpr std::uint64_t kBytesPerMiB = 1U << 20U;

enum class Action {
    add_archives,
    remove_archive,
    clear_archives,
    choose_output_directory,
    extract,
    cancel,
    previous_page,
    next_page,
    choose_manifest,
    choose_verify_directory,
    verify
};

enum class CompletionKind { extraction, verification };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct SelectedArchive {
    std::filesystem::path path;
    std::string display_name;
};

struct Completion {
    CompletionKind kind{CompletionKind::extraction};
    std::optional<email::EmailAttachmentExtractionReport> extraction;
    std::optional<email::EmailAttachmentManifest> manifest;
    std::optional<nudglet::OperationError> error;
    std::optional<bool> integrity_ok;
    bool manifest_was_parsed{};
};

struct LimitField {
    const char* label;
    const char* default_value;
    std::uint64_t maximum;
};

constexpr std::array<LimitField, 12U> kLimitFields{{
    {"Batch input (MiB)", "512", 2048U},
    {"Archive input (MiB)", "64", 128U},
    {"Messages", "10000", email::kEmailAttachmentMaximumMessages},
    {"MIME parts", "20000", email::kEmailAttachmentMaximumParts},
    {"Headers / message", "2000", email::kEmailAttachmentMaximumHeaders},
    {"Header bytes (KiB)", "256", email::kEmailAttachmentMaximumHeaderBytes / kBytesPerKiB},
    {"Header line (KiB)", "16", email::kEmailAttachmentMaximumHeaderLineBytes / kBytesPerKiB},
    {"MIME depth", "8", email::kEmailAttachmentMaximumDepth},
    {"Attachment (MiB)", "64", email::kEmailAttachmentMaximumBytes / kBytesPerMiB},
    {"Batch output (MiB)", "512", email::kEmailAttachmentMaximumBatchBytes / kBytesPerMiB},
    {"Manifest (MiB)", "16", email::kEmailAttachmentMaximumManifestBytes / kBytesPerMiB},
    {"Manifest records", "20000", email::kEmailAttachmentMaximumRecords},
}};

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

[[nodiscard]] std::string safe_display(std::string_view value, std::size_t maximum_bytes = 4'096U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 18U> hidden_sequences{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xEF\xBB\xBF", "\\uFEFF"}, {"\xE2\x80\xA8", "\\u2028"},
        {"\xE2\x80\xA9", "\\u2029"}, {"\xC2\xAD", "\\u00AD"},
    }};
    std::string output;
    output.reserve(std::min(value.size(), maximum_bytes));
    const auto append_hex_byte = [&output, maximum_bytes](unsigned char byte) {
        static constexpr char digits[] = "0123456789ABCDEF";
        if (output.size() + 4U > maximum_bytes) return false;
        output.append("\\x");
        output.push_back(digits[byte >> 4U]);
        output.push_back(digits[byte & 0x0fU]);
        return true;
    };
    for (std::size_t offset = 0U; offset < value.size();) {
        bool escaped = false;
        for (const auto& [sequence, replacement] : hidden_sequences) {
            if (offset + sequence.size() <= value.size() && value.substr(offset, sequence.size()) == sequence) {
                if (output.size() + replacement.size() > maximum_bytes) return output;
                output.append(replacement);
                offset += sequence.size();
                escaped = true;
                break;
            }
        }
        if (escaped) continue;
        const auto byte = static_cast<unsigned char>(value[offset]);
        if (byte < 0x20U || byte == 0x7fU) {
            if (!append_hex_byte(byte)) return output;
            ++offset;
        } else if (byte < 0x80U) {
            if (output.size() + 1U > maximum_bytes) return output;
            output.push_back(static_cast<char>(byte));
            ++offset;
        } else {
            std::size_t sequence_bytes = 0U;
            if (byte >= 0xC2U && byte <= 0xDFU) sequence_bytes = 2U;
            else if (byte >= 0xE0U && byte <= 0xEFU) sequence_bytes = 3U;
            else if (byte >= 0xF0U && byte <= 0xF4U) sequence_bytes = 4U;
            bool valid = sequence_bytes != 0U && offset + sequence_bytes <= value.size();
            for (std::size_t index = 1U; valid && index < sequence_bytes; ++index) {
                const auto continuation = static_cast<unsigned char>(value[offset + index]);
                valid = continuation >= 0x80U && continuation <= 0xBFU;
            }
            if (!valid) {
                if (!append_hex_byte(byte)) return output;
                ++offset;
            } else {
                if (output.size() + sequence_bytes > maximum_bytes) return output;
                output.append(value.substr(offset, sequence_bytes));
                offset += sequence_bytes;
            }
        }
    }
    return output;
}

[[nodiscard]] bool parse_bounded_integer(const Fl_Input& input, std::uint64_t minimum,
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

[[nodiscard]] bool is_remote_path(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path().native();
    return !root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE;
#else
    (void)path;
    return false;
#endif
}

[[nodiscard]] std::filesystem::path input_path(const Fl_Input& input) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return {};
    return std::filesystem::u8path(raw);
}

void make_caption(int x, int y, int width, const char* text) {
    auto* caption = new Fl_Box(x, y, width, 20, text);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(11);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, int height, const char* text,
                                     bool primary = false) {
    auto* button = new Fl_Button(x, y, width, height, text);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] std::string archive_label(const SelectedArchive& archive, std::size_t input_number) {
    return "Input #" + std::to_string(input_number) + "  " + safe_display(archive.display_name, 180U);
}

[[nodiscard]] std::variant<std::string, nudglet::OperationError> read_manifest_bounded(
    const std::filesystem::path& path, std::size_t maximum_bytes, std::stop_token cancellation) {
    using nudglet::OperationError;
    using nudglet::OperationErrorCode;
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Manifest reading was canceled."};
    }
    if (path.empty() || path_to_utf8(path).size() > kMaximumSelectedPathBytes || is_remote_path(path)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Choose a bounded local manifest path."};
    }
    std::error_code filesystem_error;
    const auto file_status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(file_status) ||
        !std::filesystem::is_regular_file(file_status)) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The selected manifest must be an ordinary local file."};
    }
    const auto file_size = std::filesystem::file_size(path, filesystem_error);
    if (filesystem_error) {
        return OperationError{OperationErrorCode::io_error,
                              "The selected manifest size could not be read."};
    }
    if (file_size > maximum_bytes || file_size > kMaximumManifestDisplayBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The selected manifest exceeds the configured byte limit."};
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return OperationError{OperationErrorCode::io_error,
                              "The selected manifest could not be opened for local reading."};
    }
    std::string contents;
    contents.reserve(static_cast<std::size_t>(file_size));
    std::array<char, kManifestReadChunkBytes> block{};
    std::uintmax_t remaining = file_size;
    while (remaining > 0U) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "Manifest reading was canceled."};
        }
        const auto amount = static_cast<std::streamsize>(
            std::min<std::uintmax_t>(remaining, static_cast<std::uintmax_t>(block.size())));
        input.read(block.data(), amount);
        if (input.gcount() != amount) {
            return OperationError{OperationErrorCode::io_error,
                                  "The manifest changed or could not be read completely."};
        }
        contents.append(block.data(), static_cast<std::size_t>(amount));
        remaining -= static_cast<std::uintmax_t>(amount);
    }
    char extra{};
    if (input.get(extra)) {
        return OperationError{OperationErrorCode::io_error,
                              "The manifest changed while it was being read."};
    }
    if (!input.eof() && input.fail()) {
        return OperationError{OperationErrorCode::io_error,
                              "The manifest could not be read completely."};
    }
    return contents;
}

} // namespace

class EmailAttachmentExtractorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs) : parent_tabs_(&parent_tabs) { build_ui(); }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (page_ != nullptr && parent_tabs_ != nullptr) {
            parent_tabs_->remove(page_);
            delete page_;
        }
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->perform(context->action);
    }

    static void input_selection_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->selected_archive_index_ = self->archive_browser_->value() - 1;
    }

    static void record_selection_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->show_selected_record();
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        std::optional<Completion> completed;
        {
            std::lock_guard lock(self->completion_mutex_);
            if (self->completion_.has_value()) {
                completed = std::move(self->completion_);
                self->completion_.reset();
            }
        }
        if (completed.has_value()) {
            if (self->worker_.joinable()) self->worker_.join();
            self->busy_ = false;
            self->set_controls_active(true);
            self->finish(std::move(*completed));
        }
        if (self->busy_) Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
    }

private:
    void build_ui() {
        const int page_x = parent_tabs_->x();
        const int page_y = parent_tabs_->y();
        const int page_width = parent_tabs_->w();
        const int page_height = parent_tabs_->h();
        parent_tabs_->begin();
        page_ = new Fl_Group(page_x, page_y, page_width, page_height, "Email Attachment Extractor");
        page_->begin();

        const int tabs_x = page_x + 4;
        const int tabs_y = page_y + 4;
        const int tabs_width = std::max(200, page_width - 8);
        const int tabs_height = std::max(200, page_height - 8);
        inner_tabs_ = new Fl_Tabs(tabs_x, tabs_y, tabs_width, tabs_height);
        inner_tabs_->begin();

        extract_tab_ = new Fl_Group(tabs_x, tabs_y, tabs_width, tabs_height, "Extract Attachments");
        extract_tab_->begin();
        build_extraction_tab(tabs_x, tabs_y, tabs_width, tabs_height);
        extract_tab_->end();

        verify_tab_ = new Fl_Group(tabs_x, tabs_y, tabs_width, tabs_height, "Verify Manifest");
        verify_tab_->begin();
        build_verification_tab(tabs_x, tabs_y, tabs_width, tabs_height);
        verify_tab_->end();

        inner_tabs_->end();
        page_->end();
        parent_tabs_->end();
        refresh_archive_browser();
        update_record_pager();
    }

    void build_extraction_tab(int x, int y, int width, int height) {
        const int left = x + 12;
        const int content_y = y + 28;
        const int content_width = std::max(200, width - 24);
        auto* title = new Fl_Box(left, content_y, content_width, 24, "Extract from EML and MBOX archives");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_HELVETICA_BOLD);
        title->labelsize(16);
        extraction_status_ = new Fl_Box(left, content_y + 25, content_width, 22,
            "Select one or more local archives and an existing output directory.");
        extraction_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);

        make_caption(left, content_y + 49, content_width, "Selected archives (names only; source paths stay in this session)");
        const int archive_row_y = content_y + 70;
        const int action_width = 134;
        archive_browser_ = new Fl_Hold_Browser(left, archive_row_y,
            std::max(120, content_width - action_width - 12), 78);
        archive_browser_->callback(input_selection_callback, this);
        const int button_x = left + content_width - action_width;
        add_archives_button_ = make_button(button_x, archive_row_y, action_width, 24, "Add Archives…");
        bind(add_archives_button_, Action::add_archives);
        remove_archive_button_ = make_button(button_x, archive_row_y + 27, action_width, 24, "Remove Selected");
        bind(remove_archive_button_, Action::remove_archive);
        clear_archives_button_ = make_button(button_x, archive_row_y + 54, action_width, 24, "Clear Selection");
        bind(clear_archives_button_, Action::clear_archives);

        make_caption(left, content_y + 151, content_width, "Existing output directory");
        output_directory_input_ = new Fl_Input(left, content_y + 170, content_width - 146, 25);
        output_directory_input_->align(FL_ALIGN_LEFT);
        choose_output_directory_button_ = make_button(left + content_width - 136,
            content_y + 170, 136, 25, "Choose Folder…");
        bind(choose_output_directory_button_, Action::choose_output_directory);

        make_caption(left, content_y + 199, content_width, "Manifest filename (new file; existing files are never replaced)");
        manifest_filename_input_ = new Fl_Input(left, content_y + 218, std::min(260, content_width), 25);
        manifest_filename_input_->value("attachments-manifest.json");
        manifest_filename_input_->align(FL_ALIGN_LEFT);
        auto* privacy_note = new Fl_Box(left + std::min(274, content_width - 1), content_y + 214,
            std::max(1, content_width - std::min(274, content_width - 1)), 33,
            "The manifest includes source message IDs when available. Store it with care.");
        privacy_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        privacy_note->labelsize(11);

        make_caption(left, content_y + 246, content_width, "Processing limits (all values are explicit and bounded)");
        const int grid_y = content_y + 266;
        const int column_width = std::max(180, content_width / 3);
        for (std::size_t index = 0U; index < kLimitFields.size(); ++index) {
            const std::size_t row = index / 3U;
            const std::size_t column = index % 3U;
            const int cell_x = left + static_cast<int>(column) * column_width;
            const int cell_y = grid_y + static_cast<int>(row) * 23;
            auto* label = new Fl_Box(cell_x, cell_y, 164, 22, kLimitFields[index].label);
            label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
            label->labelsize(11);
            auto* input = new Fl_Int_Input(cell_x + 166, cell_y, 76, 22);
            input->value(kLimitFields[index].default_value);
            input->align(FL_ALIGN_LEFT);
            limit_inputs_[index] = input;
        }

        const int button_y = content_y + 360;
        extract_button_ = make_button(left, button_y, 174, 31, "Extract Attachments", true);
        bind(extract_button_, Action::extract);
        extract_cancel_button_ = make_button(left + 184, button_y, 100, 31, "Cancel");
        bind(extract_cancel_button_, Action::cancel);
        extract_cancel_button_->deactivate();
        extract_page_status_ = new Fl_Box(left + 296, button_y, std::max(100, content_width - 296), 31,
            "Traverses attached multipart and forwarded email parts within 32 MiB per container / 256 MiB total, plus the configured depth and part limits. Unique files and the self-checking manifest use exclusive creation.");
        extract_page_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        extract_page_status_->labelsize(11);

        make_caption(left, content_y + 393, content_width, "Batch outcome");
        extraction_summary_ = new Fl_Multiline_Output(left, content_y + 413, content_width, 72);
        extraction_summary_->align(FL_ALIGN_TOP_LEFT);
        extraction_summary_->value("No archive has been processed. Duplicate records reuse the first identical output file; the UI reports those links explicitly.");

        make_caption(left, content_y + 486, content_width, "Attachment records");
        record_browser_ = new Fl_Browser(left, content_y + 506, content_width, 130);
        record_browser_->type(FL_HOLD_BROWSER);
        record_browser_->callback(record_selection_callback, this);
        previous_page_button_ = make_button(left, content_y + 639, 92, 24, "Previous");
        bind(previous_page_button_, Action::previous_page);
        page_label_ = new Fl_Box(left + 98, content_y + 639, std::max(150, content_width - 196), 24,
                                 "No attachment records.");
        page_label_->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
        next_page_button_ = make_button(left + content_width - 92, content_y + 639, 92, 24, "Next");
        bind(next_page_button_, Action::next_page);
        make_caption(left, content_y + 664, content_width, "Selected attachment details (Message-ID values are not displayed)");
        const int detail_y = content_y + 684;
        const int detail_bottom = y + height - 10;
        record_detail_ = new Fl_Multiline_Output(left, detail_y, content_width,
            std::max(72, detail_bottom - detail_y));
        record_detail_->align(FL_ALIGN_TOP_LEFT);
        record_detail_->value("Record details appear here after an extraction completes.");
    }

    void build_verification_tab(int x, int y, int width, int height) {
        const int left = x + 12;
        const int content_y = y + 28;
        const int content_width = std::max(200, width - 24);
        auto* title = new Fl_Box(left, content_y, content_width, 24, "Verify attachment files against a manifest");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_HELVETICA_BOLD);
        title->labelsize(16);
        verification_status_ = new Fl_Box(left, content_y + 25, content_width, 24,
            "The manifest checksum and file sizes/SHA-256 values are checked locally.");
        verification_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);

        make_caption(left, content_y + 56, content_width, "Attachment manifest file");
        verify_manifest_input_ = new Fl_Input(left, content_y + 76, content_width - 146, 27);
        choose_manifest_button_ = make_button(left + content_width - 136, content_y + 76, 136, 27,
                                               "Choose Manifest…");
        bind(choose_manifest_button_, Action::choose_manifest);

        make_caption(left, content_y + 110, content_width, "Directory containing extracted files");
        verify_directory_input_ = new Fl_Input(left, content_y + 130, content_width - 146, 27);
        choose_verify_directory_button_ = make_button(left + content_width - 136, content_y + 130,
            136, 27, "Choose Folder…");
        bind(choose_verify_directory_button_, Action::choose_verify_directory);

        make_caption(left, content_y + 166, content_width, "Verification limits");
        auto* manifest_limit_label = new Fl_Box(left, content_y + 189, 190, 24,
                                                "Maximum manifest size (MiB)");
        manifest_limit_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        verify_manifest_limit_ = new Fl_Int_Input(left + 192, content_y + 189, 76, 24);
        verify_manifest_limit_->value("16");
        auto* file_limit_label = new Fl_Box(left + 300, content_y + 189, 220, 24,
                                            "Maximum payload size (MiB)");
        file_limit_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        verify_file_limit_ = new Fl_Int_Input(left + 522, content_y + 189, 76, 24);
        verify_file_limit_->value("64");
        auto* record_limit_label = new Fl_Box(left + 630, content_y + 189, 160, 24,
                                              "Maximum records");
        record_limit_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        verify_record_limit_ = new Fl_Int_Input(left + 792, content_y + 189, 76, 24);
        verify_record_limit_->value("20000");

        verify_button_ = make_button(left, content_y + 228, 168, 32, "Verify Integrity", true);
        bind(verify_button_, Action::verify);
        verify_cancel_button_ = make_button(left + 178, content_y + 228, 100, 32, "Cancel");
        bind(verify_cancel_button_, Action::cancel);
        verify_cancel_button_->deactivate();
        verification_result_ = new Fl_Multiline_Output(left, content_y + 273, content_width,
            std::max(180, y + height - 10 - (content_y + 273)));
        verification_result_->align(FL_ALIGN_TOP_LEFT);
        verification_result_->value("Select a manifest and the folder that contains its extracted payloads.\n\nVerification reads only unique payloads referenced by the validated manifest. It does not change files.");
    }

    void bind(Fl_Button* button, Action action) {
        if (button == nullptr || next_context_ >= contexts_.size()) return;
        auto& context = contexts_[next_context_++];
        context = {this, action};
        button->callback(action_callback, &context);
    }

    void set_status(Fl_Box* target, std::string_view message) {
        if (target == nullptr) return;
        const auto label = "Status: " + safe_display(message, 800U);
        target->copy_label(label.c_str());
    }

    void refresh_archive_browser() {
        if (archive_browser_ == nullptr) return;
        archive_browser_->clear();
        for (std::size_t index = 0U; index < archives_.size(); ++index) {
            const auto label = archive_label(archives_[index], index + 1U);
            archive_browser_->add(label.c_str());
        }
        if (selected_archive_index_ >= 0 &&
            static_cast<std::size_t>(selected_archive_index_) < archives_.size()) {
            archive_browser_->value(selected_archive_index_ + 1);
        } else {
            selected_archive_index_ = -1;
        }
        set_active(remove_archive_button_, (archives_.empty() ? 0 : 1) != 0);
        set_active(clear_archives_button_, (archives_.empty() ? 0 : 1) != 0);
    }

    void add_archives() {
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose local EML or MBOX archives");
        chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
        chooser.options(0);
        chooser.filter("Email archives\t*.{eml,mbox,mbx}\nAll files\t*");
        if (chooser.show() != 0) {
            if (chooser.errmsg() != nullptr) set_status(extraction_status_, "The local archive picker could not be opened.");
            return;
        }
        const int count = chooser.count();
        if (count <= 0) return;
        std::size_t added = 0U;
        std::size_t duplicates = 0U;
        std::size_t remote = 0U;
        std::size_t invalid = 0U;
        for (int index = 0; index < count; ++index) {
            const char* selected = chooser.filename(index);
            if (selected == nullptr || selected[0] == '\0') continue;
            const std::string selected_text(selected);
            if (selected_text.size() > kMaximumSelectedPathBytes) {
                ++invalid;
                continue;
            }
            try {
                auto path = std::filesystem::u8path(selected_text).lexically_normal();
                if (is_remote_path(path)) {
                    ++remote;
                    continue;
                }
                if (std::any_of(archives_.begin(), archives_.end(), [&path](const SelectedArchive& item) {
                        return item.path.native() == path.native();
                    })) {
                    ++duplicates;
                    continue;
                }
                if (archives_.size() >= kMaximumSelectedArchives) {
                    set_status(extraction_status_, "The 1,000-archive selection limit has been reached.");
                    break;
                }
                archives_.push_back({path, path_to_utf8(path.filename())});
                ++added;
            } catch (const std::exception&) {
                ++invalid;
            }
        }
        selected_archive_index_ = archives_.empty() ? -1 : static_cast<int>(archives_.size() - 1U);
        refresh_archive_browser();
            std::string status = std::to_string(added) + " archive(s) added.";
        if (duplicates != 0U) status += " " + std::to_string(duplicates) + " duplicate selection(s) ignored.";
        if (remote != 0U) status += " " + std::to_string(remote) + " network path(s) rejected.";
        if (invalid != 0U) status += " " + std::to_string(invalid) + " path(s) exceeded the path limit or were invalid.";
        set_status(extraction_status_, status);
    }

    [[nodiscard]] bool parse_extraction_options(email::EmailAttachmentExtractorOptions& options,
                                                std::string& error) const {
        if (archives_.empty()) {
            error = "Choose at least one EML or MBOX archive.";
            return false;
        }
        if (archives_.size() > kMaximumSelectedArchives) {
            error = "The archive selection exceeds the 1,000-file desktop limit.";
            return false;
        }
        try {
            options.output_directory = input_path(*output_directory_input_);
        } catch (const std::exception&) {
            error = "The output directory path is not valid UTF-8.";
            return false;
        }
        if (options.output_directory.empty() || path_to_utf8(options.output_directory).size() > kMaximumSelectedPathBytes ||
            is_remote_path(options.output_directory)) {
            error = "Choose an existing local output directory with a path no longer than 16 KiB.";
            return false;
        }
        const char* manifest_name = manifest_filename_input_->value();
        options.manifest_filename = manifest_name == nullptr ? std::string{} : std::string(manifest_name);
        if (options.manifest_filename.empty() || options.manifest_filename.size() > 128U ||
            options.manifest_filename == "." || options.manifest_filename == ".." ||
            !std::all_of(options.manifest_filename.begin(), options.manifest_filename.end(), [](unsigned char byte) {
                return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                       (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' || byte == '-';
            })) {
            error = "Use a manifest filename of 1–128 ASCII letters, digits, dot, underscore, or hyphen.";
            return false;
        }
        options.input_files.clear();
        options.input_files.reserve(archives_.size());
        for (const auto& archive : archives_) options.input_files.push_back(archive.path);

        std::array<std::uint64_t, kLimitFields.size()> values{};
        for (std::size_t index = 0U; index < values.size(); ++index) {
            if (!parse_bounded_integer(*limit_inputs_[index], 1U, kLimitFields[index].maximum, values[index])) {
                error = std::string("Set ") + kLimitFields[index].label + " to a whole number from 1 through " +
                        std::to_string(kLimitFields[index].maximum) + ".";
                return false;
            }
        }
        options.maximum_total_input_bytes = values[0] * kBytesPerMiB;
        options.maximum_input_file_bytes = static_cast<std::size_t>(values[1] * kBytesPerMiB);
        options.maximum_messages = static_cast<std::size_t>(values[2]);
        options.maximum_mime_parts = static_cast<std::size_t>(values[3]);
        options.maximum_headers = static_cast<std::size_t>(values[4]);
        options.maximum_header_bytes = static_cast<std::size_t>(values[5] * kBytesPerKiB);
        options.maximum_header_line_bytes = static_cast<std::size_t>(values[6] * kBytesPerKiB);
        options.maximum_nesting_depth = static_cast<std::size_t>(values[7]);
        options.maximum_attachment_bytes = values[8] * kBytesPerMiB;
        options.maximum_total_attachment_bytes = values[9] * kBytesPerMiB;
        options.maximum_manifest_bytes = static_cast<std::size_t>(values[10] * kBytesPerMiB);
        options.maximum_records = static_cast<std::size_t>(values[11]);
        return true;
    }

    void launch_extraction() {
        email::EmailAttachmentExtractorOptions options;
        std::string error;
        if (!parse_extraction_options(options, error)) {
            set_status(extraction_status_, error);
            return;
        }
        clear_extraction_result();
        launch([options = std::move(options)](std::stop_token cancellation) mutable {
            Completion completed;
            completed.kind = CompletionKind::extraction;
            auto result = email::extract_email_attachments(options, cancellation);
            if (const auto* failure = std::get_if<nudglet::OperationError>(&result)) {
                completed.error = *failure;
                return completed;
            }
            completed.extraction = std::get<email::EmailAttachmentExtractionReport>(std::move(result));
            return completed;
        }, extraction_status_, "Extracting selected archives locally with the configured limits…");
    }

    void launch_verification() {
        std::filesystem::path manifest_path;
        std::filesystem::path output_directory;
        try {
            manifest_path = input_path(*verify_manifest_input_);
            output_directory = input_path(*verify_directory_input_);
        } catch (const std::exception&) {
            set_status(verification_status_, "A verification path is not valid UTF-8.");
            return;
        }
        if (manifest_path.empty() || output_directory.empty() ||
            path_to_utf8(manifest_path).size() > kMaximumSelectedPathBytes ||
            path_to_utf8(output_directory).size() > kMaximumSelectedPathBytes ||
            is_remote_path(manifest_path) || is_remote_path(output_directory)) {
            set_status(verification_status_, "Choose bounded local paths for the manifest and extracted files.");
            return;
        }
        std::uint64_t manifest_mib{};
        std::uint64_t payload_mib{};
        std::uint64_t record_limit{};
        if (!parse_bounded_integer(*verify_manifest_limit_, 1U,
                email::kEmailAttachmentMaximumManifestBytes / kBytesPerMiB, manifest_mib) ||
            !parse_bounded_integer(*verify_file_limit_, 1U,
                email::kEmailAttachmentMaximumBytes / kBytesPerMiB, payload_mib) ||
            !parse_bounded_integer(*verify_record_limit_, 1U, email::kEmailAttachmentMaximumRecords,
                                   record_limit)) {
            set_status(verification_status_, "Manifest, payload, and record limits must be valid positive values within their supported bounds.");
            return;
        }
        const auto maximum_manifest_bytes = static_cast<std::size_t>(manifest_mib * kBytesPerMiB);
        const auto maximum_payload_bytes = payload_mib * kBytesPerMiB;
        const auto maximum_records = static_cast<std::size_t>(record_limit);
        verification_result_->value("Verification is running locally. No partial integrity result is reported.\n\nThe manifest checksum is validated before unique payload files are rehashed.");
        launch([manifest_path = std::move(manifest_path), output_directory = std::move(output_directory),
                maximum_manifest_bytes, maximum_payload_bytes, maximum_records](std::stop_token cancellation) {
            Completion completed;
            completed.kind = CompletionKind::verification;
            auto text = read_manifest_bounded(manifest_path, maximum_manifest_bytes, cancellation);
            if (const auto* failure = std::get_if<nudglet::OperationError>(&text)) {
                completed.error = *failure;
                return completed;
            }
            auto parsed = email::parse_email_attachment_manifest(
                std::get<std::string>(text), maximum_records, maximum_manifest_bytes);
            if (const auto* failure = std::get_if<nudglet::OperationError>(&parsed)) {
                completed.error = *failure;
                return completed;
            }
            completed.manifest = std::get<email::EmailAttachmentManifest>(std::move(parsed));
            completed.manifest_was_parsed = true;
            if (cancellation.stop_requested()) {
                completed.error = nudglet::OperationError{
                    nudglet::OperationErrorCode::cancelled,
                    "Manifest validation was canceled before payload verification began."};
                return completed;
            }
            auto verification = email::verify_email_attachment_manifest_files(
                *completed.manifest, output_directory, maximum_payload_bytes, cancellation);
            if (const auto* failure = std::get_if<nudglet::OperationError>(&verification)) {
                completed.error = *failure;
                return completed;
            }
            completed.integrity_ok = std::get<bool>(verification);
            return completed;
        }, verification_status_, "Validating the bounded manifest and rehashing its unique local payload files…");
    }

    template <typename Work>
    void launch(Work work, Fl_Box* target_status, std::string_view pending_status) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        busy_ = true;
        set_controls_active(false);
        set_status(target_status, pending_status);
        try {
            worker_ = std::jthread([this, work = std::move(work)](std::stop_token cancellation) mutable {
                Completion completed;
                try {
                    completed = work(cancellation);
                } catch (const std::exception&) {
                    completed.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "The local email attachment operation stopped after an internal error."};
                } catch (...) {
                    completed.error = nudglet::OperationError{
                        nudglet::OperationErrorCode::internal_error,
                        "The local email attachment operation stopped after an internal error."};
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(completed);
            });
        } catch (const std::exception&) {
            busy_ = false;
            set_controls_active(true);
            set_status(target_status, "The local operation worker could not be started.");
            return;
        }
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    void set_controls_active(bool active) {
        const std::array<Fl_Widget*, 12U> controls{
            archive_browser_, add_archives_button_, remove_archive_button_, clear_archives_button_,
            output_directory_input_, choose_output_directory_button_, manifest_filename_input_,
            extract_button_, verify_manifest_input_, choose_manifest_button_,
            verify_directory_input_, choose_verify_directory_button_};
        for (auto* widget : controls) {
            if (widget == nullptr) continue;
            if (active) widget->activate(); else widget->deactivate();
        }
        for (auto* input : limit_inputs_) {
            if (input == nullptr) continue;
            if (active) input->activate(); else input->deactivate();
        }
        for (Fl_Widget* widget : {static_cast<Fl_Widget*>(verify_manifest_limit_),
                                  static_cast<Fl_Widget*>(verify_file_limit_),
                                  static_cast<Fl_Widget*>(verify_record_limit_),
                                  static_cast<Fl_Widget*>(verify_button_)}) {
            if (widget == nullptr) continue;
            if (active) widget->activate(); else widget->deactivate();
        }
        if (active) {
            extract_cancel_button_->deactivate();
            verify_cancel_button_->deactivate();
            update_record_pager();
        } else {
            extract_cancel_button_->activate();
            verify_cancel_button_->activate();
            previous_page_button_->deactivate();
            next_page_button_->deactivate();
        }
    }

    void cancel_operation() {
        if (!busy_ || !worker_.joinable()) return;
        worker_.request_stop();
        extract_cancel_button_->deactivate();
        verify_cancel_button_->deactivate();
        auto* status = active_kind_ == CompletionKind::extraction ? extraction_status_ : verification_status_;
        set_status(status, "Cancellation requested. The operation is stopping safely.");
    }

    void finish(Completion completed) {
        active_kind_ = completed.kind;
        if (completed.kind == CompletionKind::extraction) {
            if (completed.error.has_value()) {
                clear_extraction_result();
                set_status(extraction_status_, completed.error->message);
                extraction_summary_->value(("No completed manifest was produced. " +
                    safe_display(completed.error->message, 2'000U)).c_str());
                return;
            }
            extraction_report_ = std::move(completed.extraction);
            extraction_page_ = 0U;
            render_extraction_result();
            set_status(extraction_status_, "Extraction completed; unique outputs and duplicate reuse are listed below.");
            return;
        }
        render_verification_result(completed);
    }

    void clear_extraction_result() {
        extraction_report_.reset();
        extraction_page_ = 0U;
        record_browser_->clear();
        record_detail_->value("No completed extraction is available.");
        extraction_summary_->value("No completed manifest was produced.");
        update_record_pager();
    }

    void render_extraction_result() {
        if (!extraction_report_.has_value()) {
            clear_extraction_result();
            return;
        }
        const auto& report = *extraction_report_;
        std::string summary = "Extraction completed.\nMessages scanned: ";
        summary.append(std::to_string(report.messages_scanned));
        summary.append("\nAttachment records: ").append(std::to_string(report.manifest.attachments.size()));
        summary.append("\nUnique files written: ").append(std::to_string(report.unique_attachments_written));
        summary.append("  |  Duplicate payloads reused: ").append(std::to_string(report.duplicate_attachments));
        summary.append("\nUnique bytes written: ").append(std::to_string(report.manifest.unique_bytes_written));
        summary.append("\nManifest: ").append(safe_display(path_to_utf8(report.manifest_path), 1'500U));
        summary.append("\nManifest SHA-256: ").append(report.manifest.sha256);
        summary.append("\nExisting paths are never replaced. The manifest can contain Message-ID values when present.");
        extraction_summary_->value(summary.c_str());
        render_records();
    }

    [[nodiscard]] std::size_t record_page_count() const noexcept {
        if (!extraction_report_ || extraction_report_->manifest.attachments.empty()) return 0U;
        return (extraction_report_->manifest.attachments.size() + kRecordsPerPage - 1U) / kRecordsPerPage;
    }

    void update_record_pager() {
        if (previous_page_button_ == nullptr || next_page_button_ == nullptr || page_label_ == nullptr) return;
        const std::size_t pages = record_page_count();
        if (busy_ || pages == 0U) {
            previous_page_button_->deactivate();
            next_page_button_->deactivate();
            page_label_->copy_label(pages == 0U ? "No attachment records." : "Record pages are paused while processing.");
            return;
        }
        if (extraction_page_ == 0U) previous_page_button_->deactivate(); else previous_page_button_->activate();
        if (extraction_page_ + 1U >= pages) next_page_button_->deactivate(); else next_page_button_->activate();
        const std::size_t first = extraction_page_ * kRecordsPerPage + 1U;
        const std::size_t last = std::min(extraction_report_->manifest.attachments.size(), first + kRecordsPerPage - 1U);
        const auto label = "Showing records " + std::to_string(first) + "–" + std::to_string(last) +
                           " of " + std::to_string(extraction_report_->manifest.attachments.size());
        page_label_->copy_label(label.c_str());
    }

    [[nodiscard]] std::string record_row(const email::EmailAttachmentRecord& item) const {
        std::string row = "#" + std::to_string(item.attachment_number) + " | ";
        row.append(safe_display(item.source.source_filename, 80U));
        row.append(" m").append(std::to_string(item.source.message_number));
        row.append(" part ").append(std::to_string(item.part_number));
        row.append(" | ").append(safe_display(item.original_filename, 72U));
        row.append(" → ").append(safe_display(item.output_filename, 96U));
        row.append(" | ").append(std::to_string(item.size)).append(" bytes");
        if (item.duplicate_of_attachment.has_value()) {
            row.append(" | reused output from #").append(std::to_string(*item.duplicate_of_attachment));
        } else {
            row.append(" | unique file");
        }
        return safe_display(row, 360U);
    }

    void render_records() {
        record_browser_->clear();
        if (!extraction_report_ || extraction_report_->manifest.attachments.empty()) {
            record_detail_->value("The batch completed with no attachment records.");
            update_record_pager();
            return;
        }
        const auto& records = extraction_report_->manifest.attachments;
        const std::size_t first = extraction_page_ * kRecordsPerPage;
        const std::size_t last = std::min(records.size(), first + kRecordsPerPage);
        for (std::size_t index = first; index < last; ++index) {
            const auto row = record_row(records[index]);
            record_browser_->add(row.c_str());
        }
        record_browser_->value(0);
        record_detail_->value("Select a record to review its source message reference, safe output name, MIME metadata, digest, and duplicate relationship. Message-ID values are never shown.");
        update_record_pager();
    }

    void show_selected_record() {
        if (busy_ || !extraction_report_.has_value()) return;
        const int selected = record_browser_->value();
        if (selected <= 0) return;
        const std::size_t index = extraction_page_ * kRecordsPerPage + static_cast<std::size_t>(selected - 1);
        if (index >= extraction_report_->manifest.attachments.size()) return;
        const auto& item = extraction_report_->manifest.attachments[index];
        std::string detail = "Attachment #" + std::to_string(item.attachment_number) + "\n";
        detail.append("Source archive: ").append(safe_display(item.source.source_filename));
        detail.append(" (input ").append(std::to_string(item.source.input_number)).append(")\n");
        detail.append("Message number: ").append(std::to_string(item.source.message_number));
        detail.append("  |  MIME part number: ").append(std::to_string(item.part_number)).append("\n");
        detail.append("Original filename: ").append(safe_display(item.original_filename)).append("\n");
        detail.append("Safe output filename: ").append(safe_display(item.output_filename)).append("\n");
        detail.append("Content type: ").append(safe_display(item.content_type));
        detail.append("  |  Transfer encoding: ").append(safe_display(item.transfer_encoding)).append("\n");
        detail.append("Size: ").append(std::to_string(item.size)).append(" bytes\nSHA-256: ").append(item.sha256);
        if (item.duplicate_of_attachment.has_value()) {
            detail.append("\nDuplicate payload; it reuses the output file from attachment #")
                .append(std::to_string(*item.duplicate_of_attachment)).append(".");
        } else {
            detail.append("\nUnique payload; this attachment owns the new output file.");
        }
        constexpr std::string_view truncation = "\n[Details truncated at the workspace display limit.]";
        if (detail.size() > kMaximumRecordDetailBytes) {
            detail.resize(kMaximumRecordDetailBytes - truncation.size());
            detail.append(truncation);
        }
        record_detail_->value(detail.c_str());
    }

    void render_verification_result(const Completion& completed) {
        std::string text;
        if (completed.manifest_was_parsed && completed.manifest.has_value()) {
            const auto& manifest = *completed.manifest;
            text.append("Manifest structure and self-checksum: valid\n");
            text.append("Manifest SHA-256: ").append(manifest.sha256).append("\n");
            text.append("Attachment records: ").append(std::to_string(manifest.attachments.size())).append("\n");
        text.append("Unique payload files in manifest: ").append(std::to_string(manifest.unique_attachment_count)).append("\n");
            text.append("Duplicate records reusing payloads: ").append(std::to_string(
                manifest.attachments.size() - manifest.unique_attachment_count)).append("\n");
            text.append("Unique payload bytes: ").append(std::to_string(manifest.unique_bytes_written)).append("\n\n");
        if (completed.error.has_value()) {
                if (completed.error->code == nudglet::OperationErrorCode::cancelled) {
                    text.append("Integrity verification was canceled before it could finish. Some payloads may remain unchecked.\n")
                        .append(safe_display(completed.error->message, 2'000U));
                    set_status(verification_status_, "Manifest parsed; payload integrity verification was canceled.");
                } else {
                    text.append("Integrity verification failed: ")
                        .append(safe_display(completed.error->message, 2'000U));
                    set_status(verification_status_, "Manifest parsed, but payload integrity verification failed.");
                }
            } else if (completed.integrity_ok.value_or(false)) {
                text.append("Integrity result: every unique payload matched its recorded size and SHA-256.");
                set_status(verification_status_, "Manifest is valid and all unique payload files passed integrity verification.");
            } else {
                text.append("Integrity result: one or more payload files did not match the manifest.");
                set_status(verification_status_, "Manifest is valid, but payload integrity did not pass.");
            }
        } else if (completed.error.has_value()) {
            if (completed.error->code == nudglet::OperationErrorCode::cancelled) {
                text.append("Manifest reading or validation was canceled; no integrity conclusion is available.\n")
                    .append(safe_display(completed.error->message, 2'000U));
                set_status(verification_status_, "Manifest verification was canceled before payload checks.");
            } else {
                text.append("Manifest reading or validation failed: ")
                    .append(safe_display(completed.error->message, 2'000U));
                set_status(verification_status_, completed.error->message);
            }
        } else {
            text = "Verification finished without a result.";
            set_status(verification_status_, text);
        }
        verification_result_->value(text.c_str());
    }

    void choose_directory(Fl_Input& target, Fl_Box* status, std::string_view title) {
        Fl_Native_File_Chooser chooser;
        const std::string title_copy(title);
        chooser.title(title_copy.c_str());
        chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
        chooser.options(0);
        const int result = chooser.show();
        if (result != 0) {
            if (chooser.errmsg() != nullptr) set_status(status, "The local folder picker could not be opened.");
            return;
        }
        const char* selected = chooser.filename();
        if (selected == nullptr || selected[0] == '\0') return;
        if (std::string_view(selected).size() > kMaximumSelectedPathBytes) {
            set_status(status, "The selected folder path exceeds the 16 KiB limit.");
            return;
        }
        try {
            const auto path = std::filesystem::u8path(selected);
            if (is_remote_path(path)) {
                set_status(status, "Network folders are not accepted by this local workspace.");
                return;
            }
            const auto text = path_to_utf8(path);
            target.value(text.c_str());
        } catch (const std::exception&) {
            set_status(status, "The selected folder path could not be represented as UTF-8.");
        }
    }

    void choose_single_file(Fl_Input& target, Fl_Box* status, const char* title,
                            const char* filter = "All files\t*") {
        Fl_Native_File_Chooser chooser;
        chooser.title(title);
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.options(0);
        chooser.filter(filter);
        const int result = chooser.show();
        if (result != 0) {
            if (chooser.errmsg() != nullptr) set_status(status, "The local file picker could not be opened.");
            return;
        }
        const char* selected = chooser.filename();
        if (selected == nullptr || selected[0] == '\0') return;
        if (std::string_view(selected).size() > kMaximumSelectedPathBytes) {
            set_status(status, "The selected file path exceeds the 16 KiB limit.");
            return;
        }
        try {
            const auto path = std::filesystem::u8path(selected);
            if (is_remote_path(path)) {
                set_status(status, "Network paths are not accepted by this local workspace.");
                return;
            }
            const auto text = path_to_utf8(path);
            target.value(text.c_str());
        } catch (const std::exception&) {
            set_status(status, "The selected file path could not be represented as UTF-8.");
        }
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::add_archives:
            add_archives();
            break;
        case Action::remove_archive:
            if (selected_archive_index_ >= 0 &&
                static_cast<std::size_t>(selected_archive_index_) < archives_.size()) {
                archives_.erase(archives_.begin() + selected_archive_index_);
                selected_archive_index_ = -1;
                refresh_archive_browser();
            }
            break;
        case Action::clear_archives:
            archives_.clear();
            selected_archive_index_ = -1;
            refresh_archive_browser();
            set_status(extraction_status_, "The archive selection was cleared.");
            break;
        case Action::choose_output_directory:
            choose_directory(*output_directory_input_, extraction_status_, "Choose an existing output directory");
            break;
        case Action::extract:
            active_kind_ = CompletionKind::extraction;
            launch_extraction();
            break;
        case Action::cancel:
            cancel_operation();
            break;
        case Action::previous_page:
            if (!busy_ && extraction_page_ > 0U) {
                --extraction_page_;
                render_records();
            }
            break;
        case Action::next_page:
            if (!busy_ && extraction_page_ + 1U < record_page_count()) {
                ++extraction_page_;
                render_records();
            }
            break;
        case Action::choose_manifest:
            choose_single_file(*verify_manifest_input_, verification_status_,
                "Choose an attachment manifest", "JSON manifest\t*.json\nAll files\t*");
            break;
        case Action::choose_verify_directory:
            choose_directory(*verify_directory_input_, verification_status_,
                             "Choose the directory containing extracted payload files");
            break;
        case Action::verify:
            active_kind_ = CompletionKind::verification;
            launch_verification();
            break;
        }
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Tabs* inner_tabs_{};
    Fl_Group* extract_tab_{};
    Fl_Group* verify_tab_{};
    Fl_Box* extraction_status_{};
    Fl_Box* extract_page_status_{};
    Fl_Box* verification_status_{};
    Fl_Hold_Browser* archive_browser_{};
    Fl_Browser* record_browser_{};
    Fl_Input* output_directory_input_{};
    Fl_Input* manifest_filename_input_{};
    Fl_Input* verify_manifest_input_{};
    Fl_Input* verify_directory_input_{};
    Fl_Int_Input* verify_manifest_limit_{};
    Fl_Int_Input* verify_file_limit_{};
    Fl_Int_Input* verify_record_limit_{};
    Fl_Button* add_archives_button_{};
    Fl_Button* remove_archive_button_{};
    Fl_Button* clear_archives_button_{};
    Fl_Button* choose_output_directory_button_{};
    Fl_Button* extract_button_{};
    Fl_Button* extract_cancel_button_{};
    Fl_Button* previous_page_button_{};
    Fl_Button* next_page_button_{};
    Fl_Button* choose_manifest_button_{};
    Fl_Button* choose_verify_directory_button_{};
    Fl_Button* verify_button_{};
    Fl_Button* verify_cancel_button_{};
    Fl_Box* page_label_{};
    Fl_Multiline_Output* extraction_summary_{};
    Fl_Multiline_Output* record_detail_{};
    Fl_Multiline_Output* verification_result_{};
    std::array<Fl_Int_Input*, kLimitFields.size()> limit_inputs_{};
    std::array<ActionContext, 16U> contexts_{};
    std::size_t next_context_{};
    std::vector<SelectedArchive> archives_;
    int selected_archive_index_{-1};
    std::optional<email::EmailAttachmentExtractionReport> extraction_report_;
    std::size_t extraction_page_{};
    CompletionKind active_kind_{CompletionKind::extraction};
    std::jthread worker_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
};

EmailAttachmentExtractorWorkspace::EmailAttachmentExtractorWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

EmailAttachmentExtractorWorkspace::~EmailAttachmentExtractorWorkspace() = default;

} // namespace nudglet::desktop
