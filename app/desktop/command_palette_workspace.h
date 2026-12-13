// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/capabilities/capability_registry.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

class Fl_Window;

namespace nudglet::desktop {

enum class PaletteContextKind { none, pdf, image, folder, text };

// Context is deliberately ephemeral. Dropped or pasted input is never persisted by
// the palette; the selected workspace decides whether and how it consumes it.
struct PaletteContextInput {
    PaletteContextKind kind{PaletteContextKind::none};
    std::vector<std::string> items;
    bool contains_file_references{};
};

// Small, bounded user state kept separately from operation history or file content.
struct CommandPaletteState {
    static constexpr std::size_t maximum_recent_tools = 12U;

    std::vector<std::string> recent_tool_ids;
    std::vector<std::string> favorite_tool_ids;
    std::string shortcut{"Ctrl+K"};

    void record_opened(std::string_view capability_id);
    [[nodiscard]] bool toggle_favorite(std::string_view capability_id);
    [[nodiscard]] bool is_favorite(std::string_view capability_id) const noexcept;
    [[nodiscard]] bool set_shortcut(std::string_view value);
};

// A local, keyboard-friendly launcher over the complete capability catalog.
class CommandPaletteWorkspace final {
public:
    using OpenCapability = std::function<void(std::string_view capability_id)>;
    using OpenCapabilityWithInput =
        std::function<void(std::string_view capability_id, const PaletteContextInput& input)>;
    using ShortcutChanged = std::function<void(int fltk_shortcut)>;

    CommandPaletteWorkspace(Fl_Window& parent, OpenCapability open_capability,
                            OpenCapabilityWithInput open_with_input = {},
                            ShortcutChanged shortcut_changed = {});
    ~CommandPaletteWorkspace();

    CommandPaletteWorkspace(const CommandPaletteWorkspace&) = delete;
    CommandPaletteWorkspace& operator=(const CommandPaletteWorkspace&) = delete;
    CommandPaletteWorkspace(CommandPaletteWorkspace&&) = delete;
    CommandPaletteWorkspace& operator=(CommandPaletteWorkspace&&) = delete;

    void show();
    [[nodiscard]] int shortcut_key() const noexcept;

    [[nodiscard]] static std::vector<const capabilities::Capability*>
    find_matches(std::string_view query);
    [[nodiscard]] static PaletteContextKind classify_context_input(std::string_view input);
    [[nodiscard]] static std::vector<const capabilities::Capability*>
    suggestions_for(PaletteContextKind kind);
    [[nodiscard]] static std::optional<int> parse_shortcut(std::string_view value);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::desktop
