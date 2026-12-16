// SPDX-License-Identifier: GPL-3.0-only
#include "quick_capture_shelf_workspace.h"

#include "nudglet/workflows/quick_capture_shelf.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <ctime>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::desktop {
namespace {

using nudglet::workflows::QuickCaptureShelf;
using nudglet::workflows::QuickShelfAddRequest;
using nudglet::workflows::QuickShelfItem;
using nudglet::workflows::QuickShelfItemKind;
using nudglet::workflows::add_quick_shelf_item;
using nudglet::workflows::prune_quick_shelf;
using nudglet::workflows::remove_quick_shelf_item;
using nudglet::workflows::retain_quick_shelf_item;

constexpr double kExpiryPollSeconds = 5.0;
constexpr std::size_t kMaximumDropBytes = 64U << 10U;
constexpr std::size_t kMaximumDropPaths = 64U;
constexpr std::size_t kMaximumBrowserLabelBytes = 180U;
constexpr std::size_t kMaximumDetailBytes = 1U << 20U;

enum class ShelfAction { add, browse_files, browse_images, retain, remove, copy, clear_expired, capture_latest_result };

struct ActionContext {
    void* owner{};
    ShelfAction action{};
};

[[nodiscard]] std::string path_utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] std::string item_label(const QuickShelfItem& item) {
    if (!item.label.empty()) return item.label;
    if (const auto* path = std::get_if<std::filesystem::path>(&item.payload))
        return path_utf8(path->filename());
    return std::string(nudglet::workflows::to_string(item.kind));
}

[[nodiscard]] std::string visible_single_line(std::string_view value, std::size_t limit) {
    std::string result;
    result.reserve(std::min(value.size(), limit));
    for (const unsigned char ch : value) {
        if (result.size() >= limit) break;
        if (ch == '\r' || ch == '\n' || ch == '\t' || ch < 0x20U || ch == 0x7FU) {
            result.push_back(' ');
        } else if (ch == '@') {
            result.append("＠");
        } else {
            result.push_back(static_cast<char>(ch));
        }
    }
    return result;
}

[[nodiscard]] std::string local_time_text(std::chrono::system_clock::time_point value) {
    const auto time = std::chrono::system_clock::to_time_t(value);
    std::tm local{};
#if defined(_WIN32)
    if (localtime_s(&local, &time) != 0) return "unavailable";
#else
    if (localtime_r(&time, &local) == nullptr) return "unavailable";
#endif
    std::ostringstream output;
    output << std::put_time(&local, "%Y-%m-%d %H:%M:%S %Z");
    return output.str();
}

[[nodiscard]] std::chrono::seconds selected_retention(const Fl_Choice& choice) noexcept {
    switch (choice.value()) {
    case 0: return std::chrono::hours{1};
    case 2: return std::chrono::hours{24 * 7};
    case 3: return std::chrono::hours{24 * 30};
    case 1:
    default: return std::chrono::hours{24};
    }
}

[[nodiscard]] std::string_view selected_kind(const Fl_Choice& choice) noexcept {
    switch (choice.value()) {
    case 1: return "url";
    case 2: return "text";
    case 3: return "operation_result";
    default: return "text";
    }
}

[[nodiscard]] bool decode_hex_pair(char high, char low, unsigned char& value) noexcept {
    const auto digit = [](char ch) noexcept -> int {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        return -1;
    };
    const int high_value = digit(high);
    const int low_value = digit(low);
    if (high_value < 0 || low_value < 0) return false;
    value = static_cast<unsigned char>((high_value << 4) | low_value);
    return true;
}

[[nodiscard]] bool decode_dropped_path(std::string_view input, std::filesystem::path& output) {
    if (input.empty() || input.size() > kMaximumDropBytes) return false;
    std::string decoded;
    decoded.reserve(input.size());
    for (std::size_t index = 0U; index < input.size(); ++index) {
        if (input[index] == '%') {
            if (index + 2U >= input.size()) return false;
            unsigned char byte{};
            if (!decode_hex_pair(input[index + 1U], input[index + 2U], byte) || byte == 0U) return false;
            decoded.push_back(static_cast<char>(byte));
            index += 2U;
        } else {
            decoded.push_back(input[index]);
        }
    }
    if (decoded.starts_with("file://")) {
        decoded.erase(0U, 7U);
        if (decoded.starts_with("localhost/")) decoded.erase(0U, 9U);
#if defined(_WIN32)
        if (decoded.size() >= 3U && decoded[0] == '/' &&
            ((decoded[1] >= 'A' && decoded[1] <= 'Z') || (decoded[1] >= 'a' && decoded[1] <= 'z')) &&
            decoded[2] == ':')
            decoded.erase(0U, 1U);
#endif
        if (!decoded.empty() && decoded.front() != '/' &&
            (decoded.find(':') == std::string::npos || decoded.find(':') > 1U))
            return false;
    }
    if (decoded.size() > kMaximumDropBytes || decoded.find('\0') != std::string::npos) return false;
#if defined(_WIN32)
    if (decoded.starts_with("\\\\") || decoded.starts_with("//")) return false;
#endif
    try {
        output = std::filesystem::u8path(decoded);
    } catch (const std::exception&) {
        return false;
    }
    return !output.empty();
}

class ShelfDropTarget final : public Fl_Box {
public:
    using DropHandler = void (*)(void*, std::string_view);

    ShelfDropTarget(int x, int y, int width, int height, void* data, DropHandler handler)
        : Fl_Box(x, y, width, height, "Drop local files here to add path references\nNo file contents are read") ,
          data_(data), handler_(handler) {
        box(FL_UP_BOX);
        align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    }

    int handle(int event) override {
        switch (event) {
        case FL_DND_ENTER:
        case FL_DND_DRAG:
        case FL_DND_RELEASE:
            return 1;
        case FL_PASTE: {
            const char* text = Fl::event_text();
            const int length = Fl::event_length();
            if (text == nullptr || length <= 0 || static_cast<std::size_t>(length) > kMaximumDropBytes)
                return 1;
            if (handler_ != nullptr) handler_(data_, std::string_view(text, static_cast<std::size_t>(length)));
            return 1;
        }
        default:
            return Fl_Box::handle(event);
        }
    }

private:
    void* data_{};
    DropHandler handler_{};
};

} // namespace

class QuickCaptureShelfWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent_tabs, OperationResultProvider latest_result)
        : parent_tabs_(&parent_tabs), latest_result_(std::move(latest_result)) {
        build_ui();
        refresh_list();
    }

    ~Impl() {
        Fl::remove_timeout(expiry_callback, this);
        if (page_ != nullptr && parent_tabs_ != nullptr) {
            parent_tabs_->remove(page_);
            delete page_;
        }
    }

    static void widget_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->perform(context->action);
    }

    static void drop_handler(void* data, std::string_view text) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->add_dropped_paths(text);
    }

    static void expiry_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        const auto pruned = prune_quick_shelf(self->shelf_);
        if (pruned.removed_count != 0U) {
            self->refresh_list();
            self->set_status(std::to_string(pruned.removed_count) + " expired shelf item(s) removed.");
        }
        self->schedule_expiry_poll();
    }

    [[nodiscard]] bool accept_palette_input(const std::vector<std::string>& items,
                                            bool contains_file_references) {
        if (items.empty() || items.size() > kMaximumDropPaths) {
            set_status("Palette input is empty or exceeds the 64-item Quick Capture Shelf limit.");
            return false;
        }
        if (contains_file_references) {
            std::string paths;
            for (const auto& item : items) {
                const auto separator = paths.empty() ? 0U : 1U;
                if (item.empty() || item.size() > kMaximumDropBytes || paths.size() > kMaximumDropBytes ||
                    separator > kMaximumDropBytes - paths.size() ||
                    item.size() > kMaximumDropBytes - paths.size() - separator) {
                    set_status("Palette file references exceed the bounded path-list limit.");
                    return false;
                }
                if (!paths.empty()) paths.push_back('\n');
                paths.append(item);
            }
            const auto previous_size = shelf_.items.size();
            add_dropped_paths(paths);
            return shelf_.items.size() > previous_size;
        }
        if (items.size() != 1U || items.front().empty() || items.front().size() > kMaximumDropBytes) {
            set_status("Paste one bounded text item into the Quick Capture Shelf.");
            return false;
        }
        const auto& input = items.front();
        const bool url = input.starts_with("https://") || input.starts_with("http://");
        const auto kind = url ? QuickShelfItemKind::url : QuickShelfItemKind::text;
        return add_item(kind, url ? "Palette URL" : "Palette text",
                        url ? "text/uri-list" : "text/plain; charset=utf-8", input);
    }

private:
    void build_ui() {
        const int x = parent_tabs_->x();
        const int y = parent_tabs_->y();
        const int width = parent_tabs_->w();
        const int height = parent_tabs_->h();
        parent_tabs_->begin();
        page_ = new Fl_Group(x, y, width, height, "Quick Capture Shelf");
        page_->begin();

        title_ = new Fl_Box(x + 12, y + 10, width - 24, 28, "Quick Capture Shelf");
        title_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        title_->labelfont(FL_BOLD);
        status_ = new Fl_Box(x + 12, y + 40, width - 24, 24,
                             "Session-only shelf: path references and captured text stay in memory until removed, expired, or app exit.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);

        drop_target_ = new ShelfDropTarget(x + 12, y + 68, width - 24, 54, this, drop_handler);

        auto* browse_files = new Fl_Button(x + 12, y + 132, 132, 30, "Add Files…");
        auto* browse_images = new Fl_Button(x + 152, y + 132, 132, 30, "Add Images…");
        auto* clear_expired = new Fl_Button(x + 292, y + 132, 132, 30, "Remove Expired");
        contexts_[0] = {this, ShelfAction::browse_files};
        contexts_[1] = {this, ShelfAction::browse_images};
        contexts_[2] = {this, ShelfAction::clear_expired};
        browse_files->callback(widget_callback, &contexts_[0]);
        browse_images->callback(widget_callback, &contexts_[1]);
        clear_expired->callback(widget_callback, &contexts_[2]);

        const int split = x + std::max(280, width * 42 / 100);
        auto* items_label = new Fl_Box(x + 12, y + 168, split - x - 24, 24, "Shelf items");
        items_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        browser_ = new Fl_Browser(x + 12, y + 194, split - x - 24, std::max(120, height - 298), "Shelf items");
        browser_->callback([](Fl_Widget*, void* data) {
            auto* self = static_cast<Impl*>(data);
            self->refresh_details();
        }, this);
        browser_->type(FL_HOLD_BROWSER);
        browser_->when(FL_WHEN_RELEASE);

        const int right_x = split + 10;
        const int right_width = std::max(240, x + width - right_x - 12);
        auto* draft_label = new Fl_Box(right_x, y + 168, right_width, 24, "Add a URL, text, or operation result");
        draft_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        kind_choice_ = new Fl_Choice(right_x, y + 194, std::min(220, right_width), 28, "Item type");
        kind_choice_->add("Text");
        kind_choice_->add("URL");
        kind_choice_->add("Operation result");
        kind_choice_->value(0);
        retention_choice_ = new Fl_Choice(right_x + std::min(230, right_width - 120), y + 194,
                                          std::min(180, std::max(100, right_width - 230)), 28, "Retain");
        retention_choice_->add("1 hour");
        retention_choice_->add("1 day");
        retention_choice_->add("7 days");
        retention_choice_->add("30 days");
        retention_choice_->value(1);

        label_input_ = new Fl_Input(right_x, y + 232, right_width, 28, "Label");
        label_input_->value("Captured item");
        payload_input_ = new Fl_Multiline_Input(right_x, y + 270, right_width, std::max(90, height / 4), "Content");
        payload_input_->align(FL_ALIGN_TOP_LEFT);
        auto* add_button = new Fl_Button(right_x, y + 274 + std::max(90, height / 4), 144, 30, "Add to Shelf");
        contexts_[3] = {this, ShelfAction::add};
        add_button->callback(widget_callback, &contexts_[3]);
        auto* capture_result_button = new Fl_Button(right_x + 152, y + 274 + std::max(90, height / 4),
                                                    std::min(220, std::max(120, right_width - 152)), 30,
                                                    "Capture Latest Result");
        contexts_[7] = {this, ShelfAction::capture_latest_result};
        capture_result_button->callback(widget_callback, &contexts_[7]);

        auto* details_label = new Fl_Box(right_x, y + 318 + std::max(90, height / 4), right_width, 22, "Selected item");
        details_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        details_ = new Fl_Multiline_Output(right_x, y + 342 + std::max(90, height / 4), right_width,
                                           std::max(66, height - (342 + std::max(90, height / 4)) - 100));
        details_->align(FL_ALIGN_TOP_LEFT);

        auto* retain_button = new Fl_Button(x + 12, y + height - 88, 112, 30, "Retain for…");
        auto* copy_button = new Fl_Button(x + 132, y + height - 88, 112, 30, "Copy item");
        auto* remove_button = new Fl_Button(x + 252, y + height - 88, 112, 30, "Remove");
        contexts_[4] = {this, ShelfAction::retain};
        contexts_[5] = {this, ShelfAction::copy};
        contexts_[6] = {this, ShelfAction::remove};
        retain_button->callback(widget_callback, &contexts_[4]);
        copy_button->callback(widget_callback, &contexts_[5]);
        remove_button->callback(widget_callback, &contexts_[6]);
        count_ = new Fl_Box(x + 12, y + height - 54, width - 24, 22, "0 items");
        count_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);

        page_->end();
        parent_tabs_->end();
    }

    void set_status(std::string message) {
        status_text_ = "Status: " + visible_single_line(message, 350U);
        status_->copy_label(status_text_.c_str());
    }

    [[nodiscard]] const QuickShelfItem* selected_item() const noexcept {
        const int line = browser_ == nullptr ? 0 : browser_->value();
        if (line <= 0 || static_cast<std::size_t>(line) > shelf_.items.size()) return nullptr;
        return &shelf_.items[static_cast<std::size_t>(line - 1)];
    }

    void refresh_list() {
        if (browser_ == nullptr) return;
        const auto selected_id = selected_item() == nullptr ? std::string{} : selected_item()->id;
        browser_->clear();
        for (const auto& item : shelf_.items) {
            std::string line;
            line.reserve(kMaximumBrowserLabelBytes);
            line.append(nudglet::workflows::to_string(item.kind));
            line.append("  ");
            line.append(visible_single_line(item_label(item), kMaximumBrowserLabelBytes - line.size()));
            browser_->add(line.c_str());
            if (!selected_id.empty() && item.id == selected_id)
                browser_->select(static_cast<int>(&item - shelf_.items.data()) + 1);
        }
        if (count_ != nullptr) {
            const auto label = std::to_string(shelf_.items.size()) + " of " +
                std::to_string(nudglet::workflows::kQuickShelfMaximumItems) + " items; " +
                std::to_string(text_bytes()) + " bytes of text stored in memory";
            count_->copy_label(label.c_str());
        }
        refresh_details();
        schedule_expiry_poll();
    }

    [[nodiscard]] std::size_t text_bytes() const noexcept {
        std::size_t bytes = 0U;
        for (const auto& item : shelf_.items) {
            if (const auto* text = std::get_if<std::string>(&item.payload)) bytes += text->size();
        }
        return bytes;
    }

    void refresh_details() {
        if (details_ == nullptr) return;
        const auto* item = selected_item();
        if (item == nullptr) {
            details_->value("Select an item to view its metadata or content.");
            return;
        }
        std::ostringstream output;
        output << "ID: " << item->id << "\nType: " << nudglet::workflows::to_string(item->kind)
               << "\nLabel: " << item_label(*item) << "\nMedia type: "
               << (item->media_type.empty() ? "not provided" : item->media_type)
               << "\nCaptured: " << local_time_text(item->captured_at)
               << "\nExpires: " << local_time_text(item->expires_at)
               << "\nExplicitly retained: " << (item->explicitly_retained ? "yes" : "no") << "\n\n";
        if (const auto* path = std::get_if<std::filesystem::path>(&item->payload)) {
            output << "Local path reference:\n" << path_utf8(*path)
                   << "\n\nThe shelf stores this reference only. It does not read, copy, or modify the file.";
        } else {
            const auto& text = std::get<std::string>(item->payload);
            output << text.substr(0U, kMaximumDetailBytes);
            if (text.size() > kMaximumDetailBytes) output << "\n\n[Display limited to 1 MiB.]";
        }
        const auto details = output.str();
        details_->value(details.c_str());
    }

    void schedule_expiry_poll() {
        Fl::remove_timeout(expiry_callback, this);
        if (!shelf_.items.empty()) Fl::add_timeout(kExpiryPollSeconds, expiry_callback, this);
    }

    [[nodiscard]] bool add_item(QuickShelfItemKind kind, std::string label,
                               std::string media_type, nudglet::workflows::QuickShelfPayload payload,
                               bool explicitly_retained = false) {
        QuickShelfAddRequest request;
        request.kind = kind;
        request.label = std::move(label);
        request.media_type = std::move(media_type);
        request.payload = std::move(payload);
        request.retention = selected_retention(*retention_choice_);
        request.explicitly_retained = explicitly_retained;
        const auto result = add_quick_shelf_item(shelf_, std::move(request));
        if (const auto* error = std::get_if<nudglet::OperationError>(&result)) {
            set_status(error->message);
            return false;
        }
        refresh_list();
        set_status("Item added. It will expire after the selected retention period unless removed first.");
        return true;
    }

    void browse_paths(bool images) {
        Fl_Native_File_Chooser chooser;
        chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
        chooser.title(images ? "Add image references to Quick Capture Shelf" :
                               "Add file references to Quick Capture Shelf");
        if (images) chooser.filter("Images\t*.{png,jpg,jpeg,bmp,tif,tiff,webp,gif}");
        const int result = chooser.show();
        if (result != 0) {
            if (result < 0) set_status("The file picker could not be opened.");
            return;
        }
        const int count = chooser.count();
        if (count <= 0) return;
        if (static_cast<std::size_t>(count) > kMaximumDropPaths) {
            set_status("Choose no more than 64 files at one time.");
            return;
        }
        std::size_t added = 0U;
        for (int index = 0; index < count; ++index) {
            const char* selected = chooser.filename(index);
            if (selected == nullptr || selected[0] == '\0') continue;
            std::string path_text(selected);
            std::filesystem::path path;
            try {
                path = std::filesystem::u8path(path_text);
            } catch (const std::exception&) {
                set_status("A selected path is not valid UTF-8.");
                continue;
            }
            const auto label = path_utf8(path.filename());
            if (add_item(images ? QuickShelfItemKind::image : QuickShelfItemKind::file,
                         label, images ? "image/*" : "application/octet-stream", std::move(path)))
                ++added;
        }
        if (added != 0U) set_status(std::to_string(added) + " path reference(s) added; file contents were not read.");
    }

    void add_dropped_paths(std::string_view text) {
        if (text.empty() || text.size() > kMaximumDropBytes) {
            set_status("The dropped path list is empty or exceeds the input limit.");
            return;
        }
        std::size_t accepted = 0U;
        std::size_t rejected = 0U;
        std::size_t start = 0U;
        std::size_t examined = 0U;
        while (start <= text.size()) {
            const auto end = text.find_first_of("\r\n", start);
            const auto line_end = end == std::string_view::npos ? text.size() : end;
            auto line = text.substr(start, line_end - start);
            while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1U);
            while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.remove_suffix(1U);
            if (!line.empty() && line.front() != '#') {
                if (++examined > kMaximumDropPaths) {
                    rejected += 1U;
                    break;
                }
                std::filesystem::path path;
                if (!decode_dropped_path(line, path)) {
                    ++rejected;
                } else {
                    const bool image = [&] {
                        auto extension = path_utf8(path.extension());
                        std::transform(extension.begin(), extension.end(), extension.begin(),
                                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                        return extension == ".png" || extension == ".jpg" || extension == ".jpeg" ||
                               extension == ".bmp" || extension == ".tif" || extension == ".tiff" ||
                               extension == ".webp" || extension == ".gif";
                    }();
                    if (add_item(image ? QuickShelfItemKind::image : QuickShelfItemKind::file,
                                 path_utf8(path.filename()), image ? "image/*" : "application/octet-stream",
                                 std::move(path)))
                        ++accepted;
                    else
                        ++rejected;
                }
            }
            if (end == std::string_view::npos) break;
            start = end + 1U;
            if (text[end] == '\r' && start < text.size() && text[start] == '\n') ++start;
        }
        if (accepted == 0U && rejected == 0U) set_status("No local file paths were found in the drop.");
        else set_status(std::to_string(accepted) + " path reference(s) added; " + std::to_string(rejected) +
                        " rejected. File contents were not read.");
    }

    void add_draft() {
        const std::string content = payload_input_->value() == nullptr ? "" : payload_input_->value();
        if (content.empty()) {
            set_status("Enter content before adding this shelf item.");
            return;
        }
        QuickShelfItemKind kind = QuickShelfItemKind::text;
        const auto selected = selected_kind(*kind_choice_);
        if (selected == "url") kind = QuickShelfItemKind::url;
        else if (selected == "operation_result") kind = QuickShelfItemKind::operation_result;
        const std::string label = label_input_->value() == nullptr ? "" : label_input_->value();
        if (add_item(kind, label, "text/plain; charset=utf-8", content)) {
            payload_input_->value("");
            label_input_->value("Captured item");
        }
    }

    void capture_latest_result() {
        if (!latest_result_) {
            set_status("Dashboard result capture is unavailable in this context.");
            return;
        }
        auto content = latest_result_();
        if (content.empty()) {
            set_status("No completed dashboard operation result is available to capture.");
            return;
        }
        if (add_item(QuickShelfItemKind::operation_result, "Dashboard operation result",
                     "text/plain; charset=utf-8", std::move(content)))
            set_status("Latest completed dashboard result captured. It remains in memory for this session.");
    }

    void perform(ShelfAction action) {
        switch (action) {
        case ShelfAction::add:
            add_draft();
            break;
        case ShelfAction::browse_files:
            browse_paths(false);
            break;
        case ShelfAction::browse_images:
            browse_paths(true);
            break;
        case ShelfAction::retain: {
            const auto* item = selected_item();
            if (item == nullptr) {
                set_status("Select an item before retaining it.");
                return;
            }
            const auto result = retain_quick_shelf_item(shelf_, item->id, selected_retention(*retention_choice_));
            if (const auto* error = std::get_if<nudglet::OperationError>(&result))
                set_status(error->message);
            else if (!std::get<bool>(result))
                set_status("The selected item has expired or is no longer available.");
            else {
                refresh_list();
                set_status("Selected item retention updated to " +
                           visible_single_line(retention_choice_->text() == nullptr ? "" : retention_choice_->text(), 40) +
                           ". The item remains in this session only.");
            }
            break;
        }
        case ShelfAction::remove: {
            const auto* item = selected_item();
            if (item == nullptr) {
                set_status("Select an item before removing it.");
                return;
            }
            const auto id = item->id;
            const auto result = remove_quick_shelf_item(shelf_, id);
            if (const auto* error = std::get_if<nudglet::OperationError>(&result)) set_status(error->message);
            else {
                refresh_list();
                set_status(std::get<bool>(result) ? "Selected item removed from the session shelf." :
                                                   "Selected item was already removed.");
            }
            break;
        }
        case ShelfAction::copy: {
            const auto* item = selected_item();
            if (item == nullptr) {
                set_status("Select an item before copying it.");
                return;
            }
            std::string text;
            if (const auto* path = std::get_if<std::filesystem::path>(&item->payload)) text = path_utf8(*path);
            else text = std::get<std::string>(item->payload);
            if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
                set_status("The selected item is too large to copy.");
                return;
            }
            Fl::copy(text.data(), static_cast<int>(text.size()), 1);
            set_status("Selected item content copied to the system clipboard.");
            break;
        }
        case ShelfAction::clear_expired: {
            const auto report = prune_quick_shelf(shelf_);
            refresh_list();
            set_status(std::to_string(report.removed_count) + " expired item(s) removed.");
            break;
        }
        case ShelfAction::capture_latest_result:
            capture_latest_result();
            break;
        }
    }

    Fl_Tabs* parent_tabs_{};
    Fl_Group* page_{};
    Fl_Box* title_{};
    Fl_Box* status_{};
    ShelfDropTarget* drop_target_{};
    Fl_Browser* browser_{};
    Fl_Choice* kind_choice_{};
    Fl_Choice* retention_choice_{};
    Fl_Input* label_input_{};
    Fl_Multiline_Input* payload_input_{};
    Fl_Multiline_Output* details_{};
    Fl_Box* count_{};
    std::array<ActionContext, 8> contexts_{};
    QuickCaptureShelf shelf_;
    std::string status_text_;
    OperationResultProvider latest_result_;
};

QuickCaptureShelfWorkspace::QuickCaptureShelfWorkspace(Fl_Tabs& parent_tabs,
                                                       OperationResultProvider latest_result)
    : impl_(std::make_unique<Impl>(parent_tabs, std::move(latest_result))) {}

QuickCaptureShelfWorkspace::~QuickCaptureShelfWorkspace() = default;

bool QuickCaptureShelfWorkspace::accept_palette_input(const std::vector<std::string>& items,
                                                       bool contains_file_references) {
    return impl_->accept_palette_input(items, contains_file_references);
}

} // namespace nudglet::desktop
