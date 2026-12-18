// SPDX-License-Identifier: GPL-3.0-only
#include "command_palette_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Preferences.H>
#include <FL/Fl_Window.H>

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace nudglet::desktop {
namespace {

constexpr std::size_t kMaximumContextBytes = 64U * 1024U;
constexpr std::size_t kMaximumContextItems = 32U;
constexpr std::size_t kMaximumPreferenceBytes = 8192U;

[[nodiscard]] std::string_view trim(std::string_view value) noexcept {
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front())) != 0)
        value.remove_prefix(1U);
    while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back())) != 0)
        value.remove_suffix(1U);
    return value;
}

[[nodiscard]] std::string lowercase(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return result;
}

[[nodiscard]] std::string normalize_words(std::string_view value) {
    std::string result;
    result.reserve(value.size());
    bool previous_space = true;
    for (const unsigned char c : value) {
        if (std::isalnum(c) != 0) {
            result.push_back(static_cast<char>(std::tolower(c)));
            previous_space = false;
        } else if (!previous_space) {
            result.push_back(' ');
            previous_space = true;
        }
    }
    if (!result.empty() && result.back() == ' ') result.pop_back();
    return result;
}

[[nodiscard]] std::vector<std::string> tokenize(std::string_view value) {
    std::vector<std::string> tokens;
    std::string current;
    for (const unsigned char c : value) {
        if (std::isalnum(c) != 0) {
            current.push_back(static_cast<char>(std::tolower(c)));
        } else if (!current.empty()) {
            tokens.push_back(std::move(current));
            current.clear();
        }
    }
    if (!current.empty()) tokens.push_back(std::move(current));
    return tokens;
}

[[nodiscard]] bool is_stop_word(std::string_view term) noexcept {
    static constexpr std::array<std::string_view, 53U> stop_words{
        "a", "about", "all", "an", "and", "are", "can", "could", "do", "does", "for",
        "from", "had", "has", "have", "how", "i", "in", "is", "it", "its",
        "me", "my", "of", "on", "or", "please", "should", "that", "the", "their",
        "them", "then", "there", "this", "to", "tools", "show", "was", "we", "were",
        "what", "when", "where", "which", "who", "why", "will", "with", "won", "would",
        "you", "your"};
    return term.size() == 1U ||
           std::find(stop_words.begin(), stop_words.end(), term) != stop_words.end();
}

[[nodiscard]] std::span<const std::string_view> synonyms_for(std::string_view term) noexcept {
    static constexpr std::array<std::string_view, 5U> scan{"code", "qr", "barcode", "decode", "reader"};
    static constexpr std::array<std::string_view, 4U> code{"qr", "barcode", "decode", "reader"};
    static constexpr std::array<std::string_view, 4U> qr{"barcode", "code", "scan", "reader"};
    static constexpr std::array<std::string_view, 4U> barcode{"qr", "code", "scan", "reader"};
    static constexpr std::array<std::string_view, 3U> readable{"sharp", "resolution", "print"};
    static constexpr std::array<std::string_view, 3U> keep{"preserve", "optimize", "sharp"};
    static constexpr std::array<std::string_view, 4U> extract{"table", "ocr", "spreadsheet", "structured"};
    static constexpr std::array<std::string_view, 4U> invisible{"unicode", "hidden", "zero", "width"};
    static constexpr std::array<std::string_view, 3U> characters{"unicode", "encoding", "text"};
    static constexpr std::array<std::string_view, 3U> zip{"archive", "safety", "preflight"};
    static constexpr std::array<std::string_view, 4U> api{"openapi", "contract", "schema", "diff"};
    static constexpr std::array<std::string_view, 3U> versions{"compare", "contract", "diff"};
    static constexpr std::array<std::string_view, 3U> usb{"drive", "portability", "filesystem"};
    static constexpr std::array<std::string_view, 3U> folder{"directory", "manifest", "snapshot"};
    static constexpr std::array<std::string_view, 3U> natural{"rewrite", "humanizer", "writing"};
    static constexpr std::array<std::string_view, 3U> writing{"text", "rewrite", "humanizer"};
    static constexpr std::array<std::string_view, 3U> watermark{"image", "visible", "cleanup"};
    static constexpr std::array<std::string_view, 3U> upload{"file", "submission", "diagnose"};
    static constexpr std::array<std::string_view, 2U> compare{"diff", "merge"};
    if (term == "scan") return scan;
    if (term == "code") return code;
    if (term == "qr") return qr;
    if (term == "barcode") return barcode;
    if (term == "readable") return readable;
    if (term == "keep") return keep;
    if (term == "extract") return extract;
    if (term == "invisible") return invisible;
    if (term == "characters" || term == "character") return characters;
    if (term == "zip") return zip;
    if (term == "api") return api;
    if (term == "versions" || term == "version") return versions;
    if (term == "usb") return usb;
    if (term == "folder") return folder;
    if (term == "natural") return natural;
    if (term == "writing") return writing;
    if (term == "watermark") return watermark;
    if (term == "upload") return upload;
    if (term == "compare") return compare;
    return {};
}

[[nodiscard]] bool term_matches(std::string_view searchable, std::string_view term) noexcept {
    if (searchable.find(term) != std::string_view::npos) return true;
    for (const auto synonym : synonyms_for(term)) {
        if (searchable.find(synonym) != std::string_view::npos) return true;
    }
    return false;
}

[[nodiscard]] bool is_known_capability(std::string_view identifier) noexcept {
    return capabilities::find_capability(identifier) != nullptr;
}

[[nodiscard]] std::string serialize_ids(const std::vector<std::string>& identifiers) {
    std::string serialized;
    for (const auto& identifier : identifiers) {
        if (!serialized.empty()) serialized.push_back('\n');
        serialized.append(identifier);
    }
    return serialized;
}

[[nodiscard]] std::vector<std::string> deserialize_ids(std::string_view serialized,
                                                        std::size_t maximum) {
    std::vector<std::string> identifiers;
    while (!serialized.empty() && identifiers.size() < maximum) {
        const auto separator = serialized.find('\n');
        const auto candidate = trim(serialized.substr(0U, separator));
        if (!candidate.empty() && is_known_capability(candidate) &&
            std::find(identifiers.begin(), identifiers.end(), candidate) == identifiers.end()) {
            identifiers.emplace_back(candidate);
        }
        if (separator == std::string_view::npos) break;
        serialized.remove_prefix(separator + 1U);
    }
    return identifiers;
}

[[nodiscard]] std::optional<std::string> canonical_shortcut(std::string_view value) {
    bool control = false;
    bool shift = false;
    bool alt = false;
    std::string key;
    while (!value.empty()) {
        const auto separator = value.find('+');
        auto part = trim(value.substr(0U, separator));
        const auto folded = lowercase(part);
        if (folded == "ctrl" || folded == "control") {
            if (control) return std::nullopt;
            control = true;
        } else if (folded == "shift") {
            if (shift) return std::nullopt;
            shift = true;
        } else if (folded == "alt") {
            if (alt) return std::nullopt;
            alt = true;
        } else {
            if (!key.empty()) return std::nullopt;
            if (folded == "space") key = "Space";
            else if (folded.size() == 1U &&
                     ((folded.front() >= 'a' && folded.front() <= 'z') ||
                      (folded.front() >= '0' && folded.front() <= '9'))) {
                key.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(folded.front()))));
            } else {
                return std::nullopt;
            }
        }
        if (separator == std::string_view::npos) break;
        value.remove_prefix(separator + 1U);
        if (value.empty()) return std::nullopt;
    }
    if (!control || key.empty()) return std::nullopt;
    std::string result{"Ctrl"};
    if (alt) result.append("+Alt");
    if (shift) result.append("+Shift");
    result.push_back('+');
    result.append(key);
    return result;
}

[[nodiscard]] std::string path_or_text_first_item(std::string_view input) {
    input = trim(input);
    if (input.empty()) return {};
    const auto line_end = input.find_first_of("\r\n");
    input = trim(input.substr(0U, line_end));
    if (input.size() >= 2U && input.front() == '"' && input.back() == '"') {
        input.remove_prefix(1U);
        input.remove_suffix(1U);
    }
    return std::string(input);
}

[[nodiscard]] bool looks_like_file_reference(std::string_view item) noexcept {
    if (item.starts_with("file://") || item.starts_with("FILE://")) return true;
    if (item.size() >= 3U && std::isalpha(static_cast<unsigned char>(item[0])) != 0 &&
        item[1] == ':' && (item[2] == '\\' || item[2] == '/')) return true;
    return item.starts_with("\\\\") || item.starts_with("//") || item.starts_with('/');
}

[[nodiscard]] std::string extension_from_reference(std::string_view item) {
    const auto query = item.find_first_of("?#");
    if (query != std::string_view::npos) item = item.substr(0U, query);
    const auto path_separator = item.find_last_of("/\\");
    const auto dot = item.find_last_of('.');
    if (dot == std::string_view::npos || (path_separator != std::string_view::npos && dot < path_separator))
        return {};
    return lowercase(item.substr(dot));
}

[[nodiscard]] std::vector<std::string> split_context_items(std::string_view raw) {
    std::vector<std::string> items;
    const auto bounded = raw.substr(0U, std::min(raw.size(), kMaximumContextBytes));
    std::size_t cursor{};
    while (cursor < bounded.size() && items.size() < kMaximumContextItems) {
        const auto end = bounded.find_first_of("\r\n", cursor);
        const auto line = trim(bounded.substr(cursor, end == std::string_view::npos
                                                          ? bounded.size() - cursor
                                                          : end - cursor));
        if (!line.empty() && line.front() != '#') {
            auto item = std::string(line);
            if (item.size() >= 2U && item.front() == '"' && item.back() == '"') {
                item.erase(item.begin());
                item.pop_back();
            }
            if (!item.empty()) items.push_back(std::move(item));
        }
        if (end == std::string_view::npos) break;
        cursor = end + 1U;
        if (bounded[end] == '\r' && cursor < bounded.size() && bounded[cursor] == '\n') ++cursor;
    }
    if (!items.empty() && !std::ranges::all_of(items, looks_like_file_reference)) {
        // Preserve pasted prose as one context item rather than treating each line as
        // an independent path. A list is split only when every line is a file reference.
        const auto trimmed = trim(bounded);
        if (trimmed.size() <= kMaximumContextBytes) items.assign(1U, std::string(trimmed));
    }
    return items;
}

[[nodiscard]] bool capability_has_hint(const capabilities::Capability& capability,
                                       std::string_view hint) {
    const auto descriptor_name = normalize_words(capability.descriptor.name);
    const auto normalized_hint = normalize_words(hint);
    std::size_t cursor{};
    while (cursor < normalized_hint.size()) {
        const auto end = normalized_hint.find(' ', cursor);
        const auto word = std::string_view(normalized_hint).substr(
            cursor, end == std::string::npos ? normalized_hint.size() - cursor : end - cursor);
        if (descriptor_name.find(word) == std::string::npos) return false;
        if (end == std::string::npos) break;
        cursor = end + 1U;
    }
    return true;
}

[[nodiscard]] std::vector<const capabilities::Capability*> select_by_hints(
    std::span<const std::string_view> hints) {
    std::vector<const capabilities::Capability*> result;
    const auto catalog = capabilities::all_capabilities();
    for (const auto hint : hints) {
        for (const auto& capability : catalog) {
            if (capability_has_hint(capability, hint) &&
                std::find(result.begin(), result.end(), &capability) == result.end()) {
                result.push_back(&capability);
                break;
            }
        }
    }
    return result;
}

class PaletteSearchInput final : public Fl_Input {
public:
    using KeyHandler = std::function<bool(int)>;

    PaletteSearchInput(int x, int y, int width, int height, KeyHandler key_handler)
        : Fl_Input(x, y, width, height), key_handler_(std::move(key_handler)) {}

    int handle(int event) override {
        if (event == FL_KEYDOWN && key_handler_ && key_handler_(Fl::event_key())) return 1;
        return Fl_Input::handle(event);
    }

private:
    KeyHandler key_handler_;
};

class PaletteBrowser final : public Fl_Browser {
public:
    using KeyHandler = std::function<bool(int)>;

    PaletteBrowser(int x, int y, int width, int height, KeyHandler key_handler)
        : Fl_Browser(x, y, width, height), key_handler_(std::move(key_handler)) {}

    int handle(int event) override {
        if (event == FL_KEYDOWN && key_handler_ && key_handler_(Fl::event_key())) return 1;
        return Fl_Browser::handle(event);
    }

private:
    KeyHandler key_handler_;
};

class PaletteDropTarget final : public Fl_Box {
public:
    using InputHandler = std::function<void(std::string_view)>;

    PaletteDropTarget(int x, int y, int width, int height, InputHandler input_handler)
        : Fl_Box(x, y, width, height, "Drop local files here, or click and paste text or paths"),
          input_handler_(std::move(input_handler)) {
        box(FL_UP_BOX);
        align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        color(FL_BACKGROUND_COLOR);
    }

    int handle(int event) override {
        switch (event) {
        case FL_DND_ENTER:
        case FL_DND_DRAG:
            label("Release to suggest tools for the dropped input");
            redraw();
            return 1;
        case FL_DND_LEAVE:
            restore_label();
            redraw();
            return 1;
        case FL_DND_RELEASE:
            return 1;
        case FL_PUSH:
            take_focus();
            label("Paste text or local paths here; input stays in memory");
            redraw();
            return Fl_Box::handle(event);
        case FL_PASTE: {
            const char* text = Fl::event_text();
            const int length = Fl::event_length();
            if (text != nullptr && length > 0 &&
                static_cast<std::size_t>(length) <= kMaximumContextBytes && input_handler_) {
                input_handler_(std::string_view(text, static_cast<std::size_t>(length)));
            }
            restore_label();
            redraw();
            return 1;
        }
        default:
            return Fl_Box::handle(event);
        }
    }

private:
    void restore_label() {
        copy_label("Drop local files here, or click and paste text or paths");
    }

    InputHandler input_handler_;
};

} // namespace

void CommandPaletteState::record_opened(std::string_view capability_id) {
    if (!is_known_capability(capability_id)) return;
    std::erase(recent_tool_ids, capability_id);
    recent_tool_ids.emplace(recent_tool_ids.begin(), capability_id);
    if (recent_tool_ids.size() > maximum_recent_tools) recent_tool_ids.resize(maximum_recent_tools);
}

bool CommandPaletteState::toggle_favorite(std::string_view capability_id) {
    if (!is_known_capability(capability_id)) return false;
    const auto existing = std::find(favorite_tool_ids.begin(), favorite_tool_ids.end(), capability_id);
    if (existing != favorite_tool_ids.end()) {
        favorite_tool_ids.erase(existing);
        return false;
    }
    favorite_tool_ids.emplace_back(capability_id);
    return true;
}

bool CommandPaletteState::is_favorite(std::string_view capability_id) const noexcept {
    return std::find(favorite_tool_ids.begin(), favorite_tool_ids.end(), capability_id) !=
           favorite_tool_ids.end();
}

bool CommandPaletteState::set_shortcut(std::string_view value) {
    const auto canonical = canonical_shortcut(value);
    if (!canonical) return false;
    shortcut = *canonical;
    return true;
}

class CommandPaletteWorkspace::Impl final {
public:
    Impl(Fl_Window& parent, OpenCapability open_capability,
         OpenCapabilityWithInput open_with_input, ShortcutChanged shortcut_changed)
        : parent_(parent), open_capability_(std::move(open_capability)),
          open_with_input_(std::move(open_with_input)), shortcut_changed_(std::move(shortcut_changed)),
          preferences_(Fl_Preferences::USER, "Nudglet", "CommandPalette"), window_(760, 626, "Command Palette") {
        load_state();
        build_ui();
        refresh();
    }

    void show() {
        refresh();
        const int x = parent_.x() + std::max(0, (parent_.w() - window_.w()) / 2);
        const int y = parent_.y() + std::max(0, (parent_.h() - window_.h()) / 3);
        window_.position(x, y);
        window_.show();
        search_->take_focus();
    }

    [[nodiscard]] int shortcut_key() const noexcept {
        return CommandPaletteWorkspace::parse_shortcut(state_.shortcut).value_or(FL_CTRL | 'k');
    }

private:
    enum class ListMode { all, recent, favorites, context };

    void build_ui() {
        window_.begin();
        auto* prompt = new Fl_Box(24, 14, 710, 26, "Search all tools by name, alias, synonym, or task");
        prompt->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        search_ = new PaletteSearchInput(24, 43, 710, 36,
            [this](int key) { return handle_search_key(key); });
        search_->maximum_size(512);
        search_->tooltip("Search all tools by name, alias, synonym, or task. Down moves into the results; Enter opens the selection; Escape closes.");
        search_->when(FL_WHEN_CHANGED);
        search_->callback(search_changed, this);

        auto* view_label = new Fl_Box(24, 84, 56, 28, "Show:");
        view_label->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        view_filter_ = new Fl_Choice(78, 84, 196, 28);
        view_filter_->tooltip("Choose which tool subset to show: all tools, recent tools, favorites, or suggestions for the pasted input.");
        view_filter_->add("All tools");
        view_filter_->add("Recent tools");
        view_filter_->add("Favorites");
        view_filter_->add("Context suggestions");
        view_filter_->value(0);
        view_filter_->callback(view_changed, this);

        auto* shortcut_label = new Fl_Box(396, 84, 84, 28, "Shortcut:");
        shortcut_label->align(FL_ALIGN_RIGHT | FL_ALIGN_INSIDE);
        shortcut_choice_ = new Fl_Choice(486, 84, 248, 28);
        shortcut_choice_->tooltip("Choose the shortcut that opens this palette from anywhere in Nudglet.");
        shortcut_choice_->add("Ctrl+K");
        shortcut_choice_->add("Ctrl+Shift+P");
        shortcut_choice_->add("Ctrl+Shift+K");
        shortcut_choice_->add("Ctrl+Alt+K");
        shortcut_choice_->add("Ctrl+Space");
        shortcut_choice_->callback(shortcut_changed, this);
        select_shortcut_choice();

        drop_target_ = new PaletteDropTarget(24, 120, 710, 48,
            [this](std::string_view input) { accept_context_input(input); });
        paste_button_ = new Fl_Button(24, 174, 114, 30, "Paste input");
        paste_button_->callback(paste_input, this);
        context_label_ = new Fl_Box(146, 174, 588, 30, "No input context. Search remains local; no AI model is called.");
        context_label_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);

        matches_browser_ = new PaletteBrowser(24, 210, 710, 250,
            [this](int key) { return handle_browser_key(key); });
        matches_browser_->tooltip("Matching tools. Use Up and Down to review, Enter to open, Escape to close.");
        matches_browser_->type(FL_HOLD_BROWSER);
        matches_browser_->when(FL_WHEN_CHANGED);
        matches_browser_->callback(selection_changed, this);
        details_ = new Fl_Box(24, 468, 710, 58, "Select a tool to see its description.");
        details_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);

        favorite_button_ = new Fl_Button(24, 568, 150, 34, "Add to favorites");
        favorite_button_->callback(toggle_favorite, this);
        open_button_ = new Fl_Button(518, 568, 104, 34, "Open tool");
        close_button_ = new Fl_Button(630, 568, 104, 34, "Close");
        open_button_->callback(open_selected, this);
        close_button_->callback(close_palette, this);
        favorite_button_->deactivate();
        open_button_->deactivate();

        window_.end();
        window_.set_modal();
        window_.resizable(matches_browser_);
        window_.init_sizes();
        window_.size_range(760, 480);
        window_.callback(close_window, this);
    }

    void load_state() {
        std::array<char, kMaximumPreferenceBytes> recent{};
        std::array<char, kMaximumPreferenceBytes> favorites{};
        std::array<char, 64U> shortcut{};
        preferences_.get("recent_tools", recent.data(), "", static_cast<int>(recent.size()));
        preferences_.get("favorite_tools", favorites.data(), "", static_cast<int>(favorites.size()));
        preferences_.get("shortcut", shortcut.data(), "Ctrl+K", static_cast<int>(shortcut.size()));
        state_.recent_tool_ids = deserialize_ids(recent.data(), CommandPaletteState::maximum_recent_tools);
        state_.favorite_tool_ids = deserialize_ids(favorites.data(), capabilities::all_capabilities().size());
        if (!state_.set_shortcut(shortcut.data())) state_.shortcut = "Ctrl+K";
    }

    void persist_state() {
        const auto recent = serialize_ids(state_.recent_tool_ids);
        const auto favorites = serialize_ids(state_.favorite_tool_ids);
        preferences_.set("recent_tools", recent.c_str());
        preferences_.set("favorite_tools", favorites.c_str());
        preferences_.set("shortcut", state_.shortcut.c_str());
        preferences_.flush();
    }

    void select_shortcut_choice() {
        for (int index = 0; index < shortcut_choice_->size(); ++index) {
            const auto* item_text = shortcut_choice_->text(index);
            if (item_text != nullptr && canonical_shortcut(item_text) == state_.shortcut) {
                shortcut_choice_->value(index);
                return;
            }
        }
        shortcut_choice_->value(0);
        state_.set_shortcut("Ctrl+K");
    }

    [[nodiscard]] ListMode selected_mode() const noexcept {
        switch (view_filter_->value()) {
        case 1: return ListMode::recent;
        case 2: return ListMode::favorites;
        case 3: return ListMode::context;
        default: return ListMode::all;
        }
    }

    [[nodiscard]] std::vector<const capabilities::Capability*> ordered_subset(
        const std::vector<std::string>& identifiers,
        const std::vector<const capabilities::Capability*>& matches) const {
        std::vector<const capabilities::Capability*> subset;
        subset.reserve(identifiers.size());
        for (const auto& identifier : identifiers) {
            const auto* capability = capabilities::find_capability(identifier);
            if (capability != nullptr && std::find(matches.begin(), matches.end(), capability) != matches.end())
                subset.push_back(capability);
        }
        return subset;
    }

    void refresh() {
        const auto query = search_->value() == nullptr ? std::string_view{} : std::string_view(search_->value());
        auto query_matches = CommandPaletteWorkspace::find_matches(query);
        switch (selected_mode()) {
        case ListMode::all:
            matches_ = std::move(query_matches);
            break;
        case ListMode::recent:
            matches_ = ordered_subset(state_.recent_tool_ids, query_matches);
            break;
        case ListMode::favorites:
            matches_ = ordered_subset(state_.favorite_tool_ids, query_matches);
            break;
        case ListMode::context: {
            const auto suggested = CommandPaletteWorkspace::suggestions_for(context_.kind);
            matches_ = ordered_subset([&] {
                std::vector<std::string> ids;
                ids.reserve(suggested.size());
                for (const auto* capability : suggested) ids.emplace_back(capability->descriptor.identifier);
                return ids;
            }(), query_matches);
            break;
        }
        }

        matches_browser_->clear();
        for (const auto* capability : matches_) {
            const auto& descriptor = capability->descriptor;
            std::string label;
            if (state_.is_favorite(descriptor.identifier)) label.append("★  ");
            label.append(descriptor.name).append("    ·    ");
            label.append(capabilities::to_string(descriptor.category));
            matches_browser_->add(label.c_str());
        }
        if (matches_.empty()) {
            const auto empty_message = selected_mode() == ListMode::recent && state_.recent_tool_ids.empty()
                ? "Opened tools will appear here after you launch one."
                : selected_mode() == ListMode::favorites && state_.favorite_tool_ids.empty()
                    ? "Select a tool and add it to favorites for quick access."
                    : selected_mode() == ListMode::context && context_.kind == PaletteContextKind::none
                        ? "Drop a local file or paste input above to see context-sensitive suggestions."
                        : "No tools match this view. Try another task, tool name, or view.";
            details_->copy_label(empty_message);
            open_button_->deactivate();
            favorite_button_->deactivate();
            return;
        }
        matches_browser_->value(1);
        update_details();
    }

    void update_details() {
        const auto row = matches_browser_->value();
        if (row <= 0 || static_cast<std::size_t>(row) > matches_.size()) {
            details_->copy_label("Select a tool to see its description.");
            open_button_->deactivate();
            favorite_button_->deactivate();
            return;
        }
        const auto& descriptor = matches_[static_cast<std::size_t>(row - 1)]->descriptor;
        const auto implementation_state = descriptor.implementation_state == capabilities::ImplementationState::complete
            ? "Available"
            : descriptor.implementation_state == capabilities::ImplementationState::in_progress
                ? "In progress"
                : "Planned";
        std::string detail(descriptor.description);
        detail.append("\nStatus: ").append(implementation_state);
        details_->copy_label(detail.c_str());
        favorite_button_->copy_label(state_.is_favorite(descriptor.identifier)
                                          ? "Remove from favorites" : "Add to favorites");
        favorite_button_->activate();
        open_button_->activate();
    }

    void accept_context_input(std::string_view raw_input) {
        if (raw_input.empty() || raw_input.size() > kMaximumContextBytes) return;
        auto items = split_context_items(raw_input);
        if (items.empty()) return;
        context_.kind = CommandPaletteWorkspace::classify_context_input(raw_input);
        context_.contains_file_references = std::ranges::any_of(items, looks_like_file_reference);
        context_.items = std::move(items);
        view_filter_->value(static_cast<int>(ListMode::context));
        const auto kind_label = context_.kind == PaletteContextKind::pdf ? "PDF"
            : context_.kind == PaletteContextKind::image ? "image"
            : context_.kind == PaletteContextKind::folder ? "folder"
            : context_.kind == PaletteContextKind::text ? "text" : "input";
        std::string label = "Context: ";
        label.append(kind_label).append(" · ").append(std::to_string(context_.items.size()));
        label.append(context_.items.size() == 1U ? " item" : " items");
        label.append(" · input stays local and is not saved");
        context_label_->copy_label(label.c_str());
        refresh();
    }

    [[nodiscard]] bool handle_search_key(int key) {
        if (key == FL_Escape) {
            window_.hide();
            return true;
        }
        if (key == FL_Down) {
            if (!matches_.empty()) {
                const int row = matches_browser_->value() <= 0 ? 1 : matches_browser_->value();
                matches_browser_->value(std::min(row, static_cast<int>(matches_.size())));
                matches_browser_->take_focus();
                update_details();
            }
            return true;
        }
        if (key == FL_Enter || key == FL_KP_Enter) {
            if (matches_browser_->value() <= 0 && !matches_.empty()) matches_browser_->value(1);
            open_current_selection();
            return true;
        }
        return false;
    }

    [[nodiscard]] bool handle_browser_key(int key) {
        if (key == FL_Escape) {
            window_.hide();
            return true;
        }
        if (key == FL_Up && matches_browser_->value() <= 1) {
            search_->take_focus();
            return true;
        }
        if (key == FL_Enter || key == FL_KP_Enter) {
            open_current_selection();
            return true;
        }
        return false;
    }

    void open_current_selection() {
        const auto row = matches_browser_->value();
        if (row <= 0 || static_cast<std::size_t>(row) > matches_.size()) return;
        const auto& descriptor = matches_[static_cast<std::size_t>(row - 1)]->descriptor;
        state_.record_opened(descriptor.identifier);
        persist_state();
        if (!context_.items.empty() && open_with_input_)
            open_with_input_(descriptor.identifier, context_);
        else if (open_capability_)
            open_capability_(descriptor.identifier);
        window_.hide();
    }

    static void search_changed(Fl_Widget*, void* context) {
        static_cast<Impl*>(context)->refresh();
    }

    static void view_changed(Fl_Widget*, void* context) {
        static_cast<Impl*>(context)->refresh();
    }

    static void selection_changed(Fl_Widget*, void* context) {
        static_cast<Impl*>(context)->update_details();
    }

    static void open_selected(Fl_Widget*, void* context) {
        static_cast<Impl*>(context)->open_current_selection();
    }

    static void toggle_favorite(Fl_Widget*, void* context) {
        auto& self = *static_cast<Impl*>(context);
        const auto row = self.matches_browser_->value();
        if (row <= 0 || static_cast<std::size_t>(row) > self.matches_.size()) return;
        self.state_.toggle_favorite(self.matches_[static_cast<std::size_t>(row - 1)]->descriptor.identifier);
        self.persist_state();
        self.refresh();
    }

    static void shortcut_changed(Fl_Widget*, void* context) {
        auto& self = *static_cast<Impl*>(context);
        const auto* selected = self.shortcut_choice_->text();
        if (selected == nullptr || !self.state_.set_shortcut(selected)) return;
        self.persist_state();
        if (self.shortcut_changed_) self.shortcut_changed_(self.shortcut_key());
    }

    static void paste_input(Fl_Widget*, void* context) {
        auto& self = *static_cast<Impl*>(context);
        self.drop_target_->take_focus();
        Fl::paste(*self.drop_target_);
    }

    static void close_palette(Fl_Widget*, void* context) {
        static_cast<Impl*>(context)->window_.hide();
    }

    static void close_window(Fl_Widget*, void* context) {
        static_cast<Impl*>(context)->window_.hide();
    }

    Fl_Window& parent_;
    OpenCapability open_capability_;
    OpenCapabilityWithInput open_with_input_;
    ShortcutChanged shortcut_changed_;
    Fl_Preferences preferences_;
    Fl_Window window_;
    CommandPaletteState state_;
    PaletteContextInput context_;
    PaletteSearchInput* search_{};
    Fl_Choice* view_filter_{};
    Fl_Choice* shortcut_choice_{};
    PaletteDropTarget* drop_target_{};
    Fl_Button* paste_button_{};
    Fl_Box* context_label_{};
    PaletteBrowser* matches_browser_{};
    Fl_Box* details_{};
    Fl_Button* favorite_button_{};
    Fl_Button* open_button_{};
    Fl_Button* close_button_{};
    std::vector<const capabilities::Capability*> matches_;
};

CommandPaletteWorkspace::CommandPaletteWorkspace(Fl_Window& parent, OpenCapability open_capability,
                                                 OpenCapabilityWithInput open_with_input,
                                                 ShortcutChanged shortcut_changed)
    : impl_(std::make_unique<Impl>(parent, std::move(open_capability),
                                   std::move(open_with_input), std::move(shortcut_changed))) {}

CommandPaletteWorkspace::~CommandPaletteWorkspace() = default;

void CommandPaletteWorkspace::show() { impl_->show(); }

int CommandPaletteWorkspace::shortcut_key() const noexcept { return impl_->shortcut_key(); }

std::optional<int> CommandPaletteWorkspace::parse_shortcut(std::string_view value) {
    const auto canonical = canonical_shortcut(value);
    if (!canonical) return std::nullopt;
    const auto folded = lowercase(*canonical);
    int key{};
    const auto plus = folded.find_last_of('+');
    const auto key_name = std::string_view(folded).substr(plus + 1U);
    if (key_name == "space") key = ' ';
    else if (key_name.size() == 1U) key = static_cast<unsigned char>(key_name.front());
    else return std::nullopt;
    int modifiers = FL_CTRL;
    if (folded.find("+shift+") != std::string::npos) modifiers |= FL_SHIFT;
    if (folded.find("+alt+") != std::string::npos) modifiers |= FL_ALT;
    return modifiers | key;
}

std::vector<const capabilities::Capability*> CommandPaletteWorkspace::find_matches(std::string_view query) {
    const auto catalog = capabilities::all_capabilities();
    std::vector<std::string> terms;
    for (auto& term : tokenize(query)) {
        if (!is_stop_word(term) && std::find(terms.begin(), terms.end(), term) == terms.end())
            terms.push_back(std::move(term));
    }
    if (terms.empty()) {
        std::vector<const capabilities::Capability*> result;
        result.reserve(catalog.size());
        for (const auto& capability : catalog) result.push_back(&capability);
        return result;
    }

    struct RankedMatch {
        const capabilities::Capability* capability{};
        std::size_t matched_terms{};
        std::size_t direct_matches{};
        std::size_t name_matches{};
    };
    std::vector<RankedMatch> ranked;
    ranked.reserve(catalog.size());
    for (const auto& capability : catalog) {
        const auto& descriptor = capability.descriptor;
        std::string searchable = std::string(descriptor.name) + " " +
            std::string(descriptor.description) + " " + std::string(descriptor.search_keywords) + " " +
            std::string(descriptor.identifier) + " " +
            std::string(capabilities::to_string(descriptor.category));
        std::transform(searchable.begin(), searchable.end(), searchable.begin(), [](unsigned char value) {
            return static_cast<char>(std::tolower(value));
        });
        const auto name = lowercase(descriptor.name);
        RankedMatch score{&capability, 0U, 0U, 0U};
        for (const auto& term : terms) {
            const auto name_match = name.find(term) != std::string::npos;
            if (term_matches(searchable, term)) {
                ++score.matched_terms;
                if (searchable.find(term) != std::string::npos) ++score.direct_matches;
                if (name_match) ++score.name_matches;
            }
        }
        if (score.matched_terms > 0U) ranked.push_back(score);
    }
    std::stable_sort(ranked.begin(), ranked.end(), [](const auto& left, const auto& right) {
        if (left.matched_terms != right.matched_terms) return left.matched_terms > right.matched_terms;
        if (left.name_matches != right.name_matches) return left.name_matches > right.name_matches;
        return left.direct_matches > right.direct_matches;
    });
    std::vector<const capabilities::Capability*> result;
    result.reserve(ranked.size());
    for (const auto& match : ranked) result.push_back(match.capability);
    return result;
}

PaletteContextKind CommandPaletteWorkspace::classify_context_input(std::string_view input) {
    input = trim(input);
    if (input.empty()) return PaletteContextKind::none;
    if (input.starts_with("%PDF-")) return PaletteContextKind::pdf;
    if (input.size() >= 8U && input.substr(0U, 8U) == "\x89PNG\r\n\x1a\n") return PaletteContextKind::image;
    if (input.size() >= 3U && input.substr(0U, 3U) == "GIF") return PaletteContextKind::image;
    if (input.size() >= 2U && input.substr(0U, 2U) == "\xff\xd8") return PaletteContextKind::image;

    const auto item = path_or_text_first_item(input);
    if (looks_like_file_reference(item)) {
        const auto extension = extension_from_reference(item);
        if (extension == ".pdf") return PaletteContextKind::pdf;
        if (extension == ".png" || extension == ".jpg" || extension == ".jpeg" ||
            extension == ".gif" || extension == ".bmp" || extension == ".webp" ||
            extension == ".tif" || extension == ".tiff" || extension == ".avif" ||
            extension == ".heic" || extension == ".heif") return PaletteContextKind::image;
        if (!item.empty() && (item.back() == '/' || item.back() == '\\')) return PaletteContextKind::folder;
        auto filesystem_path = std::filesystem::path(item);
        if (item.starts_with("file://")) filesystem_path = std::filesystem::path(item.substr(7U));
        std::error_code error;
        if (std::filesystem::is_directory(filesystem_path, error) && !error) return PaletteContextKind::folder;
        return PaletteContextKind::text;
    }
    if (item.size() >= 8U && item.substr(0U, 8U) == "\x89PNG\r\n\x1a\n") return PaletteContextKind::image;
    return PaletteContextKind::text;
}

std::vector<const capabilities::Capability*> CommandPaletteWorkspace::suggestions_for(PaletteContextKind kind) {
    static constexpr std::array<std::string_view, 7U> pdf_hints{
        "Upload Doctor", "Keep This Page Sharp", "Table Rescue", "Searchable PDF Maker",
        "True PDF Redaction", "PDF Structure Doctor", "PDF Submission Preflight"};
    static constexpr std::array<std::string_view, 6U> image_hints{
        "Universal Code Reader", "Image Metadata & Privacy Auditor", "Share Check",
        "Visual Difference & Alignment", "Visual Duplicate Clusterer", "Watermark Studio"};
    static constexpr std::array<std::string_view, 6U> folder_hints{
        "File & Folder Content Diff", "Archive Safety Preflight", "Cross-Platform Drive Preflight",
        "Exact Duplicate Finder", "Folder Snapshot & Manifest", "Submission Package Validator"};
    static constexpr std::array<std::string_view, 6U> text_hints{
        "Unicode Detective", "Text Cleanup", "Natural Rewrite", "Encoding Doctor",
        "Text Compare", "Secret Scrubber"};
    switch (kind) {
    case PaletteContextKind::pdf: return select_by_hints(pdf_hints);
    case PaletteContextKind::image: return select_by_hints(image_hints);
    case PaletteContextKind::folder: return select_by_hints(folder_hints);
    case PaletteContextKind::text: return select_by_hints(text_hints);
    case PaletteContextKind::none: return {};
    }
    return {};
}

} // namespace nudglet::desktop
