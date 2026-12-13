// SPDX-License-Identifier: GPL-3.0-only
#include "binary_hex_inspector_workspace.h"

#include "binary_region_export.h"
#include "nudglet/diagnostics/binary_hex_inspector.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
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
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace nudglet::desktop {
namespace {

namespace binary = nudglet::diagnostics;

constexpr double kPollIntervalSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kMaximumInspectFileBytes = 64U << 20U;
constexpr std::size_t kMaximumComparisonFileBytes = binary::kBinaryHexInspectorMaximumComparisonBytes;
constexpr std::size_t kRowsPerPage = 48U;
constexpr std::size_t kMaximumSummaryBytes = 64U << 10U;

enum class Action {
    choose_left,
    choose_right,
    inspect,
    compare,
    preview_extract,
    save_extract,
    cancel,
    previous_page,
    next_page,
};

enum class ViewKind { none, inspection, comparison };

struct ActionContext {
    void* owner{};
    Action action{};
};

struct Completion {
    bool success{};
    ViewKind kind{ViewKind::none};
    std::string status;
    std::string summary;
    std::optional<binary::BinaryInspectorReport> inspection;
    std::optional<binary::BinaryComparisonReport> comparison;
    std::string reviewed_region_bytes;

    Completion() = default;
    Completion(bool succeeded, ViewKind result_kind, std::string status_text, std::string summary_text,
               std::optional<binary::BinaryInspectorReport> inspection_report,
               std::optional<binary::BinaryComparisonReport> comparison_report,
               std::string region_bytes = {})
        : success(succeeded), kind(result_kind), status(std::move(status_text)),
          summary(std::move(summary_text)), inspection(std::move(inspection_report)),
          comparison(std::move(comparison_report)), reviewed_region_bytes(std::move(region_bytes)) {}
};

[[nodiscard]] std::string safe_display(std::string_view input, std::size_t limit = 2'048U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 13U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA9", "\\u2069"},
        {"\xEF\xBB\xBF", "\\uFEFF"},
    }};
    std::string result;
    result.reserve(std::min(input.size(), limit));
    std::size_t offset = 0U;
    for (; offset < input.size() && result.size() < limit;) {
        bool replaced = false;
        bool stop = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                if (replacement.size() > limit - result.size()) {
                    stop = true;
                    break;
                }
                result.append(replacement);
                offset += sequence.size();
                replaced = true;
                break;
            }
        }
        if (stop) break;
        if (replaced) continue;
        const auto byte = static_cast<unsigned char>(input[offset]);
        if (input[offset] == '\n') {
            result.push_back('\n');
            ++offset;
        } else if (byte < 0x20U || byte == 0x7FU || input[offset] == '\t') {
            result.push_back(' ');
            ++offset;
        } else if (input[offset] == '@') {
            // FLTK browser labels interpret @ as formatting syntax.
            if (limit - result.size() < 4U) break;
            result.append("\\x40");
            ++offset;
        } else if (byte >= 0x80U) {
            std::size_t sequence_length{};
            if (byte >= 0xC2U && byte <= 0xDFU) sequence_length = 2U;
            else if (byte >= 0xE0U && byte <= 0xEFU) sequence_length = 3U;
            else if (byte >= 0xF0U && byte <= 0xF4U) sequence_length = 4U;
            bool valid = sequence_length != 0U && input.size() - offset >= sequence_length;
            for (std::size_t index = 1U; valid && index < sequence_length; ++index) {
                const auto continuation = static_cast<unsigned char>(input[offset + index]);
                valid = (continuation & 0xC0U) == 0x80U;
            }
            if (valid && sequence_length == 3U) {
                const auto second = static_cast<unsigned char>(input[offset + 1U]);
                valid = !(byte == 0xE0U && second < 0xA0U) && !(byte == 0xEDU && second >= 0xA0U);
            }
            if (valid && sequence_length == 4U) {
                const auto second = static_cast<unsigned char>(input[offset + 1U]);
                valid = !(byte == 0xF0U && second < 0x90U) && !(byte == 0xF4U && second >= 0x90U);
            }
            if (valid && result.size() + sequence_length <= limit) {
                result.append(input.substr(offset, sequence_length));
                offset += sequence_length;
            } else {
                if (limit - result.size() < 4U) break;
                constexpr char digits[] = "0123456789ABCDEF";
                result.append("\\x");
                result.push_back(digits[byte >> 4U]);
                result.push_back(digits[byte & 0x0FU]);
                ++offset;
            }
        } else {
            result.push_back(input[offset++]);
        }
    }
    if (offset < input.size() && limit - result.size() >= 3U) result.append("...");
    return result;
}

[[nodiscard]] bool parse_bounded_size(const Fl_Input& input, std::size_t maximum, std::size_t& value) {
    const char* raw = input.value();
    if (raw == nullptr || raw[0] == '\0') return false;
    const std::string_view text(raw);
    std::uint64_t parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc{} || end != text.data() + text.size() ||
        parsed > static_cast<std::uint64_t>(maximum)) {
        return false;
    }
    value = static_cast<std::size_t>(parsed);
    return true;
}

[[nodiscard]] std::string offset_text(std::size_t value) {
    std::array<char, 2U * sizeof(std::size_t) + 1U> buffer{};
    const auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value, 16);
    if (error != std::errc{}) return "0x?";
    std::string digits(buffer.data(), end);
    for (auto& digit : digits) {
        if (digit >= 'a' && digit <= 'f') digit = static_cast<char>(digit - 'a' + 'A');
    }
    if (digits.size() < 8U) digits.insert(0U, 8U - digits.size(), '0');
    return "0x" + digits;
}

[[nodiscard]] std::string byte_text(const std::optional<std::uint8_t>& value) {
    if (!value.has_value()) return "<missing>";
    constexpr char digits[] = "0123456789ABCDEF";
    const auto byte = static_cast<unsigned int>(*value);
    std::string result{"0x00"};
    result[2] = digits[(byte >> 4U) & 0x0FU];
    result[3] = digits[byte & 0x0FU];
    return result;
}

[[nodiscard]] std::optional<std::string> read_binary_file(const std::filesystem::path& path,
                                                           std::size_t maximum_bytes,
                                                           std::stop_token cancellation,
                                                           std::string& error_text) {
    std::error_code error;
#if defined(_WIN32)
    const auto& native_path = path.native();
    if (native_path.rfind(L"\\\\", 0U) == 0U ||
        (!path.root_path().empty() && GetDriveTypeW(path.root_path().c_str()) == DRIVE_REMOTE)) {
        error_text = "UNC paths and mapped network drives are not accepted; choose a local file.";
        return std::nullopt;
    }
#endif
    const auto status = std::filesystem::symlink_status(path, error);
    if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        error_text = "Choose an existing ordinary file; symbolic links and non-file paths are not read.";
        return std::nullopt;
    }
    const auto size = std::filesystem::file_size(path, error);
    if (error) {
        error_text = "The selected file size could not be read.";
        return std::nullopt;
    }
    if (size > static_cast<std::uintmax_t>(maximum_bytes)) {
        error_text = "The selected file exceeds the operation's input-byte limit.";
        return std::nullopt;
    }

    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        error_text = "The selected file could not be opened for local reading.";
        return std::nullopt;
    }
    std::string bytes;
    bytes.reserve(static_cast<std::size_t>(size));
    std::array<char, kReadChunkBytes> block{};
    while (stream) {
        if (cancellation.stop_requested()) {
            error_text = "File reading was cancelled.";
            return std::nullopt;
        }
        stream.read(block.data(), static_cast<std::streamsize>(block.size()));
        const auto count = stream.gcount();
        if (count <= 0) break;
        const auto amount = static_cast<std::size_t>(count);
        if (amount > maximum_bytes - bytes.size()) {
            error_text = "The selected file grew beyond the operation's input-byte limit while it was read.";
            return std::nullopt;
        }
        bytes.append(block.data(), amount);
    }
    if (!stream.eof()) {
        error_text = "The selected file could not be read completely.";
        return std::nullopt;
    }
    if (cancellation.stop_requested()) {
        error_text = "File reading was cancelled.";
        return std::nullopt;
    }
    return bytes;
}

[[nodiscard]] std::optional<std::string> read_workspace_file(
    const std::filesystem::path& path, std::size_t maximum_bytes, std::stop_token cancellation,
    std::string& error_text, const BinaryHexInspectorWorkspaceServices::ReadFile& reader) {
    if (cancellation.stop_requested()) {
        error_text = "File reading was cancelled.";
        return std::nullopt;
    }
    auto bytes = reader ? reader(path, maximum_bytes, cancellation, error_text)
                        : read_binary_file(path, maximum_bytes, cancellation, error_text);
    if (cancellation.stop_requested()) {
        error_text = "File reading was cancelled.";
        return std::nullopt;
    }
    if (bytes.has_value() && bytes->size() > maximum_bytes) {
        error_text = "The selected file exceeds the operation's input-byte limit.";
        return std::nullopt;
    }
    if (!bytes.has_value() && error_text.empty()) {
        error_text = "The selected file could not be read.";
    }
    return bytes;
}

[[nodiscard]] std::string basename_display(const std::filesystem::path& path) {
    try {
        auto name = path.filename().u8string();
        return safe_display(std::string_view(reinterpret_cast<const char*>(name.data()), name.size()), 512U);
    } catch (const std::exception&) {
        return "[selected file]";
    }
}

} // namespace

class BinaryHexInspectorWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent, BinaryHexInspectorWorkspaceServices services)
        : parent_(&parent), services_(std::move(services)) {
        build_ui();
    }

    ~Impl() {
        Fl::remove_timeout(poll_callback, this);
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        for (auto* context : contexts_) delete context;
        if (page_ != nullptr && parent_ != nullptr) {
            parent_->remove(page_);
            delete page_;
        }
    }

    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context != nullptr && context->owner != nullptr) {
            static_cast<Impl*>(context->owner)->perform(context->action);
        }
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        std::optional<Completion> completed;
        {
            std::lock_guard lock(self->mutex_);
            if (self->completion_.has_value()) {
                completed = std::move(self->completion_);
                self->completion_.reset();
            }
        }
        if (completed.has_value()) {
            if (self->worker_.joinable()) self->worker_.join();
            self->busy_ = false;
            self->set_controls(true);
            self->apply_completion(std::move(*completed));
        }
        if (self->busy_) Fl::repeat_timeout(kPollIntervalSeconds, poll_callback, self);
    }

private:
    static void input_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr || self->busy_) return;
        self->clear_results("Inputs changed. Run Inspect, Compare, or Preview extraction to refresh this report.");
        self->set_status("Inputs changed; the previous report was cleared.");
    }

    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 14;
        const int full = std::max(120, width - 28);

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Binary & Hex Inspector");
        page_->begin();
        auto* title = new Fl_Box(left, y + 9, full, 26, "Binary & Hex Inspector");
        title->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title->labelfont(FL_BOLD);
        title->labelsize(16);
        auto* intro = new Fl_Box(left, y + 36, full, 48,
            "Inspect signatures and headers, compare bytes, preview a region, then explicitly save that selected range to a new file. Limits: 64 MiB per inspect/preview input, 16 MiB per comparison file, 1 MiB displayed view, 16 MiB compare/extract range. Existing destinations are never replaced; saved bytes are read back and verified.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        left_path_ = new Fl_Input(left + 78, y + 88, std::max(100, full - 206), 27, "File");
        left_path_->align(FL_ALIGN_LEFT);
        left_path_->maximum_size(static_cast<int>(kMaximumPathBytes));
        choose_left_ = add_button(left + full - 120, y + 88, 120, "Choose file…", Action::choose_left);
        right_path_ = new Fl_Input(left + 78, y + 118, std::max(100, full - 206), 27, "Compare to");
        right_path_->align(FL_ALIGN_LEFT);
        right_path_->maximum_size(static_cast<int>(kMaximumPathBytes));
        choose_right_ = add_button(left + full - 120, y + 118, 120, "Choose file…", Action::choose_right);

        auto* offset_label = new Fl_Box(left, y + 151, 58, 25, "Offset");
        offset_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        offset_ = new Fl_Int_Input(left + 58, y + 151, 122, 25);
        offset_->value("0");
        auto* length_label = new Fl_Box(left + 184, y + 151, 64, 25, "Length");
        length_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        length_ = new Fl_Int_Input(left + 248, y + 151, 118, 25);
        length_->value("256");
        auto* row_width_label = new Fl_Box(left + 376, y + 151, 72, 25, "Bytes/row");
        row_width_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        row_width_ = new Fl_Choice(left + 448, y + 151, 82, 25);
        row_width_->add("8");
        row_width_->add("16");
        row_width_->add("32");
        row_width_->add("64");
        row_width_->value(1);
        auto* maximum_differences_label = new Fl_Box(left + 544, y + 151, 106, 25, "Max differences");
        maximum_differences_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        maximum_differences_ = new Fl_Int_Input(left + 650, y + 151, 78, 25);
        maximum_differences_->value("1000");
        for (auto* input : {static_cast<Fl_Widget*>(left_path_), static_cast<Fl_Widget*>(right_path_),
                            static_cast<Fl_Widget*>(offset_), static_cast<Fl_Widget*>(length_),
                            static_cast<Fl_Widget*>(row_width_), static_cast<Fl_Widget*>(maximum_differences_)}) {
            input->callback(input_changed_callback, this);
        }

        inspect_button_ = add_button(left, y + 183, 128, "Inspect", Action::inspect, true);
        compare_button_ = add_button(left + 136, y + 183, 128, "Compare", Action::compare);
        extract_button_ = add_button(left + 272, y + 183, 138, "Preview extraction", Action::preview_extract);
        save_extract_button_ = add_button(left + 416, y + 183, 120, "Save region…", Action::save_extract);
        cancel_button_ = add_button(left + 544, y + 183, 78, "Cancel", Action::cancel);
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 630, y + 181, std::max(80, full - 630), 34,
                             "Choose a file to inspect.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);

        auto* result_heading = new Fl_Box(left, y + 220, full, 22,
                                           "Results — hexadecimal/ASCII rows or byte differences");
        result_heading->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        result_heading->labelfont(FL_BOLD);
        results_ = new Fl_Hold_Browser(left, y + 244, full, std::max(80, height - 388));
        results_->textsize(11);

        previous_ = add_button(left, y + height - 136, 100, "Previous", Action::previous_page);
        page_label_ = new Fl_Box(left + 108, y + height - 136, 236, 30, "No results loaded");
        page_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        next_ = add_button(left + 352, y + height - 136, 100, "Next", Action::next_page);
        summary_ = new Fl_Multiline_Output(left, y + height - 100, full, 88, "Operation report");
        summary_->align(FL_ALIGN_TOP_LEFT);
        summary_->value("No binary file has been inspected.");

        page_->end();
        parent_->end();
        set_controls(true);
        clear_results("No binary file has been inspected.");
    }

    Fl_Button* add_button(int x, int y, int width, const char* label, Action action,
                          bool primary = false) {
        auto* button = new Fl_Button(x, y, width, 29, label);
        button->labelsize(11);
        if (primary) button->labelfont(FL_BOLD);
        auto* context = new ActionContext{this, action};
        contexts_.push_back(context);
        button->callback(action_callback, context);
        return button;
    }

    void set_status(std::string_view text) {
        const auto display = safe_display(text, 300U);
        status_->copy_label(display.c_str());
    }

    void set_controls(bool active) {
        for (auto* widget : {static_cast<Fl_Widget*>(left_path_), static_cast<Fl_Widget*>(right_path_),
                             static_cast<Fl_Widget*>(offset_), static_cast<Fl_Widget*>(length_),
                             static_cast<Fl_Widget*>(row_width_),
                             static_cast<Fl_Widget*>(maximum_differences_),
                             static_cast<Fl_Widget*>(choose_left_), static_cast<Fl_Widget*>(choose_right_),
                             static_cast<Fl_Widget*>(inspect_button_), static_cast<Fl_Widget*>(compare_button_),
                             static_cast<Fl_Widget*>(extract_button_), static_cast<Fl_Widget*>(save_extract_button_),
                             static_cast<Fl_Widget*>(previous_),
                             static_cast<Fl_Widget*>(next_)}) {
            if (widget == nullptr) continue;
            if (active) widget->activate(); else widget->deactivate();
        }
        if (!active) {
            cancel_button_->activate();
            return;
        }
        cancel_button_->deactivate();
        const bool has_left = left_path_->value() != nullptr && left_path_->value()[0] != '\0';
        const bool has_right = right_path_->value() != nullptr && right_path_->value()[0] != '\0';
        inspect_button_->activate();
        extract_button_->activate();
        compare_button_->activate();
        if (!has_left) {
            inspect_button_->deactivate();
            extract_button_->deactivate();
            save_extract_button_->deactivate();
        }
        if (!region_preview_ready_) save_extract_button_->deactivate();
        if (!has_left || !has_right) compare_button_->deactivate();
        update_navigation();
    }

    void update_navigation() {
        const auto count = item_count();
        if (count == 0U || view_kind_ == ViewKind::none) {
            previous_->deactivate();
            next_->deactivate();
            page_label_->copy_label(view_kind_ == ViewKind::none ? "No results loaded" : "No rows to display");
            return;
        }
        const auto pages = (count + kRowsPerPage - 1U) / kRowsPerPage;
        const auto label = "Page " + std::to_string(page_index_ + 1U) + " of " + std::to_string(pages) +
                           "  —  " + std::to_string(count) + " item(s)";
        page_label_->copy_label(label.c_str());
        if (page_index_ == 0U) previous_->deactivate(); else previous_->activate();
        if (page_index_ + 1U >= pages) next_->deactivate(); else next_->activate();
    }

    [[nodiscard]] std::size_t item_count() const {
        if (view_kind_ == ViewKind::inspection) return inspection_.rows.size();
        if (view_kind_ == ViewKind::comparison) return comparison_.differences.size();
        return 0U;
    }

    void clear_results(std::string_view message) {
        view_kind_ = ViewKind::none;
        page_index_ = 0U;
        region_preview_ready_ = false;
        reviewed_region_bytes_.clear();
        inspection_ = {};
        comparison_ = {};
        results_->clear();
        summary_->value(safe_display(message, kMaximumSummaryBytes).c_str());
        if (save_extract_button_ != nullptr) save_extract_button_->deactivate();
        update_navigation();
    }

    void choose_file(bool left) {
        std::string selected;
        if (services_.choose_input) {
            std::optional<std::filesystem::path> chosen;
            try {
                chosen = services_.choose_input(left);
            } catch (...) {
                set_status("The file selection action failed.");
                return;
            }
            if (!chosen.has_value()) return;
            try {
                const auto encoded = chosen->u8string();
                selected.assign(reinterpret_cast<const char*>(encoded.data()), encoded.size());
            } catch (const std::exception&) {
                set_status("The chosen path could not be represented as UTF-8.");
                return;
            }
        } else {
            Fl_Native_File_Chooser chooser;
            chooser.title(left ? "Choose a binary file to inspect" : "Choose a second binary file to compare");
            chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
            chooser.options(0);
            chooser.filter("All files\t*");
            if (chooser.show() != 0 || chooser.filename() == nullptr) return;
            selected = chooser.filename();
        }
        if (selected.empty() || selected.size() > kMaximumPathBytes) {
            set_status("The chosen path is empty or exceeds 16 KiB.");
            return;
        }
        (left ? left_path_ : right_path_)->value(selected.c_str());
        clear_results(left ? "The selected input changed. Run Inspect, Compare, or Preview extraction." :
                             "The comparison input changed. Run Compare to refresh results.");
        set_status(left ? "Primary file selected; inspect, compare, or preview a region." :
                          "Comparison file selected; choose Compare to inspect the selected range.");
        set_controls(true);
    }

    [[nodiscard]] std::optional<std::filesystem::path> selected_path(const Fl_Input& input) {
        try {
            const auto* value = input.value();
            if (value == nullptr || value[0] == '\0') return std::nullopt;
            return std::filesystem::u8path(value);
        } catch (const std::exception&) {
            set_status("The selected path is not valid UTF-8.");
            return std::nullopt;
        }
    }

    [[nodiscard]] bool read_view_controls(std::size_t maximum_length, std::size_t& offset,
                                          std::size_t& length) {
        if (!parse_bounded_size(*offset_, std::numeric_limits<std::size_t>::max(), offset) ||
            !parse_bounded_size(*length_, maximum_length, length)) {
            set_status("Enter a non-negative decimal offset and a length within the selected operation's limit.");
            return false;
        }
        return true;
    }

    [[nodiscard]] std::size_t selected_row_width() const {
        const int selected = row_width_->value();
        if (selected == 0) return 8U;
        if (selected == 2) return 32U;
        if (selected == 3) return 64U;
        return 16U;
    }

    void inspect() {
        const auto path = selected_path(*left_path_);
        if (!path.has_value()) {
            set_status("Choose the file to inspect.");
            return;
        }
        std::size_t offset{}, length{};
        if (!read_view_controls(binary::kBinaryHexInspectorMaximumViewBytes, offset, length)) return;
        const binary::BinaryInspectorOptions options{offset, length, selected_row_width()};
        const auto name = basename_display(*path);
        const auto reader = services_.read_file;
        clear_results("Inspection is running…");
        launch([path = *path, options, name, reader](std::stop_token token) {
            std::string error_text;
            auto bytes = read_workspace_file(path, kMaximumInspectFileBytes, token, error_text, reader);
            if (!bytes.has_value()) return Completion{false, ViewKind::none, std::move(error_text), {}, {}, {}};
            auto result = binary::inspect_binary_bytes(*bytes, options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                return Completion{false, ViewKind::none, error->message, {}, {}, {}};
            }
            auto report = std::get<binary::BinaryInspectorReport>(std::move(result));
            return Completion{true, ViewKind::inspection, "Inspection completed.",
                              inspection_summary(name, report, false), std::move(report), {}};
        }, "Reading and identifying the selected file within the 64 MiB input limit…");
    }

    void compare() {
        const auto left = selected_path(*left_path_);
        const auto right = selected_path(*right_path_);
        if (!left.has_value() || !right.has_value()) {
            set_status("Choose both files before comparing.");
            return;
        }
        std::size_t offset{}, length{}, maximum_differences{};
        if (!read_view_controls(binary::kBinaryHexInspectorMaximumComparisonBytes, offset, length) ||
            !parse_bounded_size(*maximum_differences_, binary::kBinaryHexInspectorMaximumDifferences,
                                maximum_differences)) {
            set_status("Use a range length up to 16 MiB and a difference limit up to 10000.");
            return;
        }
        const binary::BinaryComparisonOptions options{offset, length, maximum_differences};
        const auto left_name = basename_display(*left);
        const auto right_name = basename_display(*right);
        const auto reader = services_.read_file;
        clear_results("Comparison is running…");
        launch([left = *left, right = *right, options, left_name, right_name, reader](std::stop_token token) {
            std::string error_text;
            auto left_bytes = read_workspace_file(left, kMaximumComparisonFileBytes, token, error_text, reader);
            if (!left_bytes.has_value()) return Completion{false, ViewKind::none,
                "First file: " + error_text, {}, {}, {}};
            auto right_bytes = read_workspace_file(right, kMaximumComparisonFileBytes, token, error_text, reader);
            if (!right_bytes.has_value()) return Completion{false, ViewKind::none,
                "Second file: " + error_text, {}, {}, {}};
            auto result = binary::compare_binary_bytes(*left_bytes, *right_bytes, options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
                return Completion{false, ViewKind::none, error->message, {}, {}, {}};
            }
            auto report = std::get<binary::BinaryComparisonReport>(std::move(result));
            return Completion{true, ViewKind::comparison, "Comparison completed.",
                              comparison_summary(left_name, right_name, report), {}, std::move(report)};
        }, "Reading both selected files locally and comparing the bounded range…");
    }

    void preview_extract() {
        const auto path = selected_path(*left_path_);
        if (!path.has_value()) {
            set_status("Choose a file before previewing an extracted region.");
            return;
        }
        std::size_t offset{}, length{};
        if (!read_view_controls(binary::kBinaryHexInspectorMaximumRegionBytes, offset, length)) return;
        const auto row_width = selected_row_width();
        const auto name = basename_display(*path);
        const auto reader = services_.read_file;
        clear_results("Extract preview is running…");
        region_preview_pending_ = true;
        launch([path = *path, offset, length, row_width, name, reader](std::stop_token token) {
            std::string error_text;
            auto bytes = read_workspace_file(path, kMaximumInspectFileBytes, token, error_text, reader);
            if (!bytes.has_value()) return Completion{false, ViewKind::none, std::move(error_text), {}, {}, {}};
            auto region_result = binary::extract_binary_region(*bytes, offset, length, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&region_result)) {
                return Completion{false, ViewKind::none, error->message, {}, {}, {}};
            }
            const auto& region = std::get<binary::BinaryRegion>(region_result);
            const auto display_length = std::min(region.bytes.size(), binary::kBinaryHexInspectorMaximumViewBytes);
            const binary::BinaryInspectorOptions preview_options{0U, display_length, row_width};
            auto preview_result = binary::inspect_binary_bytes(region.bytes, preview_options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&preview_result)) {
                return Completion{false, ViewKind::none, error->message, {}, {}, {}};
            }
            auto report = std::get<binary::BinaryInspectorReport>(std::move(preview_result));
            for (auto& row : report.rows) row.offset += offset;
            auto summary = inspection_summary(name, report, true);
            summary.insert(0U, "Preview only — no bytes were written.\nRequested region: " +
                std::to_string(length) + " byte(s) at " + offset_text(offset) + ".\n");
            if (region.bytes.size() > display_length) {
                summary.append("\nOnly the first 1 MiB of this extracted region is displayed.");
            }
            return Completion{true, ViewKind::inspection, "Extract preview completed; no file was written.",
                              std::move(summary), std::move(report), {}, region.bytes};
        }, "Reading the selected file and preparing an in-memory region preview…");
    }

    void save_extract() {
        if (!region_preview_ready_) {
            set_status("Preview the current source, offset, and length before saving the selected region.");
            return;
        }
        const auto source = selected_path(*left_path_);
        if (!source.has_value()) {
            set_status("Choose a source file before saving a region.");
            return;
        }
        std::size_t offset{}, length{};
        if (!read_view_controls(binary::kBinaryHexInspectorMaximumRegionBytes, offset, length)) return;

        std::string destination_text;
        if (services_.choose_destination) {
            std::optional<std::filesystem::path> selected_destination;
            try {
                selected_destination = services_.choose_destination();
            } catch (...) {
                set_status("The destination selection action failed.");
                return;
            }
            if (!selected_destination.has_value()) return;
            try {
                const auto encoded = selected_destination->u8string();
                destination_text.assign(reinterpret_cast<const char*>(encoded.data()), encoded.size());
            } catch (const std::exception&) {
                set_status("The chosen destination could not be represented as UTF-8.");
                return;
            }
        } else {
            Fl_Native_File_Chooser chooser;
            chooser.title("Save selected binary region as a new file");
            chooser.type(Fl_Native_File_Chooser::BROWSE_SAVE_FILE);
            chooser.options(0);
            chooser.filter("Binary files\t*");
            if (chooser.show() != 0 || chooser.filename() == nullptr) return;
            destination_text = chooser.filename();
        }
        if (destination_text.empty() || destination_text.size() > kMaximumPathBytes) {
            set_status("The chosen destination is empty or exceeds 16 KiB.");
            return;
        }

        std::filesystem::path destination;
        try {
            destination = std::filesystem::u8path(destination_text);
        } catch (const std::exception&) {
            set_status("The chosen destination path is not valid UTF-8.");
            return;
        }
        const auto source_name = basename_display(*source);
        const auto destination_name = basename_display(destination);
        auto reviewed_region_bytes = std::move(reviewed_region_bytes_);
        const auto reader = services_.read_file;
        clear_results("Saving the selected region…");
        launch([source = *source, destination = std::move(destination), offset, length,
                source_name, destination_name,
                reviewed_region_bytes = std::move(reviewed_region_bytes), reader](std::stop_token token) {
            std::string error_text;
            auto bytes = read_workspace_file(source, kMaximumInspectFileBytes, token, error_text, reader);
            if (!bytes.has_value()) {
                return Completion{false, ViewKind::none, std::move(error_text), {}, {}, {}};
            }
            auto region_result = binary::extract_binary_region(*bytes, offset, length, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&region_result)) {
                return Completion{false, ViewKind::none, error->message, {}, {}, {}};
            }
            const auto& region = std::get<binary::BinaryRegion>(region_result);
            if (region.bytes != reviewed_region_bytes) {
                return Completion{false, ViewKind::none,
                                  "The source region changed after preview; preview it again before saving.",
                                  {}, {}, {}};
            }
            auto save_result = save_binary_region_new_file(source, destination, region.bytes, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&save_result)) {
                return Completion{false, ViewKind::none, error->message, {}, {}, {}};
            }
            const auto& saved = std::get<BinaryRegionSaveReport>(save_result);
            std::string summary = "Source: ";
            summary.append(safe_display(source_name, 512U));
            summary.append("\nSaved as a new file: ").append(safe_display(destination_name, 512U));
            summary.append("\nRegion: ").append(std::to_string(offset)).append(" byte offset, ")
                   .append(std::to_string(saved.bytes_written)).append(" byte(s).");
            summary.append("\nExact byte-for-byte readback verification: ")
                   .append(saved.exact_readback_verified ? "passed." : "not completed.");
            summary.append("\nThe source file was not modified.");
            return Completion{true, ViewKind::none, "New region file saved and verified.",
                              std::move(summary), {}, {}};
        }, "Reading the bounded source region, saving a new file, and verifying its exact bytes…");
    }

    template <typename Work>
    void launch(Work work, std::string_view status_text) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(mutex_);
            completion_.reset();
        }
        busy_ = true;
        set_controls(false);
        set_status(status_text);
        worker_ = std::jthread([this, work = std::move(work)](std::stop_token token) mutable {
            Completion result;
            try {
                result = work(token);
            } catch (const std::exception& error) {
                result = {false, ViewKind::none,
                          std::string("Operation failed: ") + safe_display(error.what(), 1'000U), {}, {}, {}};
            } catch (...) {
                result = {false, ViewKind::none, "Operation failed with an unknown error.", {}, {}, {}};
            }
            if (result.summary.size() > kMaximumSummaryBytes) {
                constexpr std::string_view suffix = "\n[Summary display truncated at 64 KiB.]";
                result.summary.resize(kMaximumSummaryBytes - suffix.size());
                result.summary.append(suffix);
            }
            {
                std::lock_guard lock(mutex_);
                completion_ = std::move(result);
            }
        });
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    [[nodiscard]] static std::string inspection_summary(std::string_view name,
                                                        const binary::BinaryInspectorReport& report,
                                                        bool extracted_preview) {
        std::string summary = extracted_preview ? "Extracted region from: " : "File: ";
        summary.append(safe_display(name, 512U));
        if (extracted_preview) {
            summary.append("\nRegion bytes: ").append(std::to_string(report.total_bytes));
            summary.append("\nDisplayed bytes: ").append(std::to_string(report.bytes_shown));
            if (report.view_truncated) summary.append(" (display is capped at 1 MiB)");
            return summary;
        }
        summary.append("\nDetected format: ").append(binary::to_string(report.format));
        summary.append("\nSignature match: ").append(binary::to_string(report.signature_match));
        summary.append("\nInput bytes: ").append(std::to_string(report.total_bytes));
        summary.append("\nView: ").append(std::to_string(report.bytes_shown)).append(" byte(s) from ")
               .append(offset_text(report.view_offset));
        if (report.view_truncated) summary.append(" (remaining view is truncated by the requested length)");
        if (!report.possible_formats.empty()) {
            summary.append("\nPossible formats: ");
            for (std::size_t index = 0U; index < report.possible_formats.size(); ++index) {
                if (index != 0U) summary.append(", ");
                summary.append(safe_display(report.possible_formats[index], 160U));
            }
        }
        if (!report.header_fields.empty()) {
            summary.append("\n\nHeader interpretation:");
            for (const auto& field : report.header_fields) {
                summary.append("\n• ").append(safe_display(field.name, 128U)).append(" = ")
                       .append(safe_display(field.value, 256U)).append(" (offset ")
                       .append(offset_text(field.offset)).append(", ")
                       .append(std::to_string(field.byte_length)).append(" byte(s))");
            }
        }
        return summary;
    }

    [[nodiscard]] static std::string comparison_summary(std::string_view left_name,
                                                        std::string_view right_name,
                                                        const binary::BinaryComparisonReport& report) {
        std::string summary = "First file: ";
        summary.append(safe_display(left_name, 512U));
        summary.append(" (").append(std::to_string(report.left_size)).append(" byte(s))");
        summary.append("\nSecond file: ").append(safe_display(right_name, 512U));
        summary.append(" (").append(std::to_string(report.right_size)).append(" byte(s))");
        summary.append("\nCompared ").append(std::to_string(report.bytes_compared)).append(" byte(s) from ")
               .append(offset_text(report.offset)).append("; differences: ")
               .append(std::to_string(report.difference_count));
        summary.append("\nCompared range: ").append(report.compared_range_equal ? "equal" : "different");
        if (report.inputs_identical.has_value()) {
            summary.append("\nWhole inputs: ").append(*report.inputs_identical ? "identical" : "different");
        } else {
            summary.append("\nWhole-input identity was not determined by this range.");
        }
        if (report.comparison_truncated) summary.append("\nComparison length limit reached; later bytes were not compared.");
        if (report.difference_list_truncated) summary.append("\nDifference-list limit reached; later differences are omitted.");
        summary.append("\nMissing bytes past either file's end are shown as <missing>.");
        return summary;
    }

    void apply_completion(Completion completion) {
        const bool preview_was_pending = region_preview_pending_;
        region_preview_pending_ = false;
        if (preview_was_pending) {
            region_preview_ready_ = completion.success && completion.kind == ViewKind::inspection;
            if (region_preview_ready_) {
                reviewed_region_bytes_ = std::move(completion.reviewed_region_bytes);
            } else {
                reviewed_region_bytes_.clear();
            }
        }
        set_status(completion.status);
        if (!completion.success) {
            clear_results(completion.status);
            set_status(completion.status);
            return;
        }
        view_kind_ = completion.kind;
        page_index_ = 0U;
        if (completion.inspection.has_value()) inspection_ = std::move(*completion.inspection);
        if (completion.comparison.has_value()) comparison_ = std::move(*completion.comparison);
        const auto summary = safe_display(completion.summary, kMaximumSummaryBytes);
        summary_->value(summary.c_str());
        refresh_page();
        set_controls(true);
    }

    void refresh_page() {
        results_->clear();
        const auto start = page_index_ * kRowsPerPage;
        const auto end = std::min(item_count(), start + kRowsPerPage);
        for (std::size_t index = start; index < end; ++index) {
            std::string line;
            if (view_kind_ == ViewKind::inspection) {
                const auto& row = inspection_.rows[index];
                line = offset_text(row.offset) + "  " + row.hexadecimal + "  |" + row.ascii + "|";
            } else if (view_kind_ == ViewKind::comparison) {
                const auto& difference = comparison_.differences[index];
                line = offset_text(difference.offset) + "  first=" + byte_text(difference.left_byte) +
                       "  second=" + byte_text(difference.right_byte);
            }
            results_->add(safe_display(line, 512U).c_str());
        }
        update_navigation();
    }

    void perform(Action action) {
        if (busy_ && action != Action::cancel) return;
        switch (action) {
        case Action::choose_left: choose_file(true); break;
        case Action::choose_right: choose_file(false); break;
        case Action::inspect: inspect(); break;
        case Action::compare: compare(); break;
        case Action::preview_extract: preview_extract(); break;
        case Action::save_extract: save_extract(); break;
        case Action::cancel:
            if (worker_.joinable()) {
                worker_.request_stop();
                set_status("Cancellation requested; the current read or core operation will stop shortly.");
            }
            break;
        case Action::previous_page:
            if (page_index_ > 0U) --page_index_;
            refresh_page();
            break;
        case Action::next_page:
            if ((page_index_ + 1U) * kRowsPerPage < item_count()) ++page_index_;
            refresh_page();
            break;
        }
    }

    Fl_Tabs* parent_{};
    BinaryHexInspectorWorkspaceServices services_;
    Fl_Group* page_{};
    Fl_Input* left_path_{};
    Fl_Input* right_path_{};
    Fl_Int_Input* offset_{};
    Fl_Int_Input* length_{};
    Fl_Choice* row_width_{};
    Fl_Int_Input* maximum_differences_{};
    Fl_Hold_Browser* results_{};
    Fl_Multiline_Output* summary_{};
    Fl_Box* status_{};
    Fl_Box* page_label_{};
    Fl_Button* choose_left_{};
    Fl_Button* choose_right_{};
    Fl_Button* inspect_button_{};
    Fl_Button* compare_button_{};
    Fl_Button* extract_button_{};
    Fl_Button* save_extract_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* previous_{};
    Fl_Button* next_{};
    std::vector<ActionContext*> contexts_;
    binary::BinaryInspectorReport inspection_;
    binary::BinaryComparisonReport comparison_;
    ViewKind view_kind_{ViewKind::none};
    std::size_t page_index_{};
    std::jthread worker_;
    std::mutex mutex_;
    std::optional<Completion> completion_;
    bool busy_{};
    bool region_preview_pending_{};
    bool region_preview_ready_{};
    std::string reviewed_region_bytes_;
};

BinaryHexInspectorWorkspace::BinaryHexInspectorWorkspace(
    Fl_Tabs& parent_tabs, BinaryHexInspectorWorkspaceServices services)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(services))) {}

BinaryHexInspectorWorkspace::~BinaryHexInspectorWorkspace() = default;

} // namespace nudglet::desktop
