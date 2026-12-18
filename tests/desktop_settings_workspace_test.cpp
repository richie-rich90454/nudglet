// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/desktop_settings_workspace.h"

#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>
#include <FL/Fl_Window.H>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>

namespace {

[[nodiscard]] std::string_view label_of(const Fl_Widget& widget) {
    return widget.label() == nullptr ? std::string_view{} : std::string_view(widget.label());
}

template <typename Widget>
Widget* find_widget(Fl_Group& group) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* match = dynamic_cast<Widget*>(child); match != nullptr) return match;
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* match = find_widget<Widget>(*nested); match != nullptr) return match;
        }
    }
    return nullptr;
}

[[nodiscard]] bool contains(std::string_view text, std::string_view fragment) {
    return text.find(fragment) != std::string_view::npos;
}

} // namespace

TEST_CASE("Desktop settings workspace reflects injected preferences without storing documents") {
    Fl_Window window(0, 0, 1200, 800);
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    auto preferences = nudglet::desktop::DesktopPreferences::load();
    nudglet::desktop::DesktopSettingsWorkspace workspace(parent_tabs, preferences, window);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK(label_of(*page) == "Settings");

    // Privacy default: only the appearance preference is persisted, never documents or paths.
    bool privacy_copy_found = false;
    for (int index = 0; index < page->children(); ++index) {
        auto* child = page->child(index);
        if (child != nullptr && contains(label_of(*child), "recent file paths and document contents are not stored here")) {
            privacy_copy_found = true;
        }
    }
    CHECK(privacy_copy_found);

    auto* appearance = find_widget<Fl_Choice>(*page);
    REQUIRE(appearance != nullptr);
    // Fl_Menu_::size() includes the terminating null item in FLTK 1.4.5.
    REQUIRE(appearance->size() == 3);
    CHECK(std::string_view(appearance->text(0)) == "Standard");
    CHECK(std::string_view(appearance->text(1)) == "High contrast");
    const int expected = preferences.appearance() == nudglet::desktop::DesktopAppearance::high_contrast ? 1 : 0;
    CHECK(appearance->value() == expected);

    // The status label is not invoked through the callback: changing appearance would
    // persist to the real user preference store, which a unit test must not do.
    bool status_found = false;
    for (int index = 0; index < page->children(); ++index) {
        auto* child = page->child(index);
        if (child != nullptr && contains(label_of(*child), "Appearance preference loaded.")) {
            status_found = true;
        }
    }
    CHECK(status_found);
}
