// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/command_palette_workspace.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string_view>

namespace {

[[nodiscard]] bool contains_name(
    const std::vector<const nudglet::capabilities::Capability*>& capabilities,
    std::string_view name) {
    return std::ranges::any_of(capabilities, [name](const auto* capability) {
        return capability->descriptor.name == name;
    });
}

[[nodiscard]] std::string_view id_at(std::size_t index) {
    return nudglet::capabilities::all_capabilities()[index].descriptor.identifier;
}

} // namespace

TEST_CASE("command palette searches the complete local catalog using aliases and synonyms") {
    using nudglet::desktop::CommandPaletteWorkspace;

    SECTION("task phrases resolve to their intended tools") {
        REQUIRE(contains_name(CommandPaletteWorkspace::find_matches("Scan this code"),
                              "Universal Code Reader"));
        REQUIRE(contains_name(CommandPaletteWorkspace::find_matches("Why won't this upload?"),
                              "Upload Doctor"));
        REQUIRE(contains_name(CommandPaletteWorkspace::find_matches("Keep this PDF readable"),
                              "Keep This Page Sharp"));
        REQUIRE(contains_name(CommandPaletteWorkspace::find_matches("Extract this table"),
                              "Table Rescue"));
        REQUIRE(contains_name(CommandPaletteWorkspace::find_matches("Fix invisible characters"),
                              "Unicode Detective"));
        REQUIRE(contains_name(CommandPaletteWorkspace::find_matches("Check this ZIP"),
                              "Archive Safety Preflight"));
        REQUIRE(contains_name(CommandPaletteWorkspace::find_matches("Compare these API versions"),
                              "OpenAPI Contract Diff"));
        REQUIRE(contains_name(CommandPaletteWorkspace::find_matches("Check this USB folder"),
                              "Cross-Platform Drive Preflight"));
        REQUIRE(contains_name(CommandPaletteWorkspace::find_matches("Remove this visible watermark"),
                              "Authorized Visible Watermark Cleanup"));
        REQUIRE(contains_name(CommandPaletteWorkspace::find_matches("Make this writing more natural"),
                              "Natural Rewrite / AI Humanizer"));
    }

    SECTION("name, category, and registry aliases are searchable") {
        REQUIRE(contains_name(CommandPaletteWorkspace::find_matches("qr"),
                              "Universal Code Reader"));
        const auto media_matches = CommandPaletteWorkspace::find_matches("media");
        REQUIRE(std::ranges::any_of(media_matches, [](const auto* capability) {
            return capability->descriptor.category ==
                   nudglet::capabilities::CapabilityCategory::media;
        }));
    }
}

TEST_CASE("command palette displays the complete catalog when the query is empty or generic") {
    using nudglet::desktop::CommandPaletteWorkspace;
    const auto expected_count = nudglet::capabilities::all_capabilities().size();

    REQUIRE(CommandPaletteWorkspace::find_matches({}).size() == expected_count);
    REQUIRE(CommandPaletteWorkspace::find_matches("please show me all tools").size() == expected_count);
    REQUIRE(expected_count == 100U);
}

TEST_CASE("command palette recognizes dropped file and pasted text context locally") {
    using nudglet::desktop::CommandPaletteWorkspace;
    using nudglet::desktop::PaletteContextKind;

    REQUIRE(CommandPaletteWorkspace::classify_context_input("C:\\docs\\brief.pdf") ==
            PaletteContextKind::pdf);
    REQUIRE(CommandPaletteWorkspace::classify_context_input("file:///tmp/brief.PDF") ==
            PaletteContextKind::pdf);
    REQUIRE(CommandPaletteWorkspace::classify_context_input("C:\\images\\cover.PNG") ==
            PaletteContextKind::image);
    REQUIRE(CommandPaletteWorkspace::classify_context_input("/tmp/images/cover.webp") ==
            PaletteContextKind::image);
    REQUIRE(CommandPaletteWorkspace::classify_context_input("C:\\project\\") ==
            PaletteContextKind::folder);
    REQUIRE(CommandPaletteWorkspace::classify_context_input("Text with hidden characters") ==
            PaletteContextKind::text);
    REQUIRE(CommandPaletteWorkspace::classify_context_input("%PDF-1.7 document bytes") ==
            PaletteContextKind::pdf);
    REQUIRE(CommandPaletteWorkspace::classify_context_input({}) == PaletteContextKind::none);
}

TEST_CASE("context-sensitive suggestions cover each supported input class") {
    using nudglet::desktop::CommandPaletteWorkspace;
    using nudglet::desktop::PaletteContextKind;

    const auto pdf = CommandPaletteWorkspace::suggestions_for(PaletteContextKind::pdf);
    REQUIRE(pdf.size() == 7U);
    REQUIRE(contains_name(pdf, "Upload Doctor"));
    REQUIRE(contains_name(pdf, "True PDF Redaction"));

    const auto image = CommandPaletteWorkspace::suggestions_for(PaletteContextKind::image);
    REQUIRE(image.size() == 6U);
    REQUIRE(contains_name(image, "Universal Code Reader"));
    REQUIRE(contains_name(image, "Image Metadata & Privacy Auditor"));

    const auto folder = CommandPaletteWorkspace::suggestions_for(PaletteContextKind::folder);
    REQUIRE(folder.size() == 6U);
    REQUIRE(contains_name(folder, "Cross-Platform Drive Preflight"));
    REQUIRE(contains_name(folder, "Submission Package Validator"));

    const auto text = CommandPaletteWorkspace::suggestions_for(PaletteContextKind::text);
    REQUIRE(text.size() == 6U);
    REQUIRE(contains_name(text, "Unicode Detective"));
    REQUIRE(contains_name(text, "Text & Document Secret Scrubber"));
    REQUIRE(CommandPaletteWorkspace::suggestions_for(PaletteContextKind::none).empty());
}

TEST_CASE("command palette recents and favorites are bounded and reject unknown tools") {
    using nudglet::desktop::CommandPaletteState;
    const auto catalog = nudglet::capabilities::all_capabilities();
    REQUIRE(catalog.size() > CommandPaletteState::maximum_recent_tools);

    CommandPaletteState state;
    const auto first_id = id_at(0U);
    const auto second_id = id_at(1U);
    state.record_opened(first_id);
    state.record_opened(second_id);
    state.record_opened(first_id);
    REQUIRE(state.recent_tool_ids.size() == 2U);
    REQUIRE(state.recent_tool_ids[0] == first_id);
    REQUIRE(state.recent_tool_ids[1] == second_id);

    for (std::size_t index = 0U; index < catalog.size(); ++index)
        state.record_opened(catalog[index].descriptor.identifier);
    REQUIRE(state.recent_tool_ids.size() == CommandPaletteState::maximum_recent_tools);
    REQUIRE(state.recent_tool_ids.front() == catalog.back().descriptor.identifier);

    REQUIRE(state.toggle_favorite(first_id));
    REQUIRE(state.is_favorite(first_id));
    REQUIRE_FALSE(state.toggle_favorite(first_id));
    REQUIRE_FALSE(state.is_favorite(first_id));
    state.record_opened("not-a-capability");
    REQUIRE_FALSE(state.toggle_favorite("not-a-capability"));
}

TEST_CASE("command palette shortcut settings accept canonical control shortcuts") {
    using nudglet::desktop::CommandPaletteState;
    using nudglet::desktop::CommandPaletteWorkspace;

    CommandPaletteState state;
    REQUIRE(state.shortcut == "Ctrl+K");
    REQUIRE(state.set_shortcut("ctrl + shift + p"));
    REQUIRE(state.shortcut == "Ctrl+Shift+P");
    REQUIRE(CommandPaletteWorkspace::parse_shortcut(state.shortcut).has_value());
    REQUIRE(state.set_shortcut("Ctrl+Alt+K"));
    REQUIRE(state.shortcut == "Ctrl+Alt+K");
    REQUIRE(state.set_shortcut("Ctrl+Space"));

    const auto previous = state.shortcut;
    REQUIRE_FALSE(state.set_shortcut("Shift+K"));
    REQUIRE_FALSE(state.set_shortcut("Ctrl+K+P"));
    REQUIRE_FALSE(state.set_shortcut("Ctrl+F13"));
    REQUIRE(state.shortcut == previous);
    REQUIRE_FALSE(CommandPaletteWorkspace::parse_shortcut("K").has_value());
}
