// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/quick_capture_shelf_workspace.h"

#include <FL/Fl_Browser.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace {

const Fl_Browser* find_browser(const Fl_Group& group, std::string_view label) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (child == nullptr) continue;
        if (const auto* browser = dynamic_cast<const Fl_Browser*>(child);
            browser != nullptr && child->label() != nullptr &&
            std::string_view(child->label()) == label) {
            return browser;
        }
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child)) {
            if (const auto* found = find_browser(*nested, label)) return found;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("Quick Capture Shelf accepts bounded palette text and local path references") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::QuickCaptureShelfWorkspace workspace(parent_tabs);
    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(workspace.accept_palette_input({"A transient note from the command palette."}, false));
    CHECK(workspace.accept_palette_input({"file:///tmp/report.pdf", "file:///tmp/cover.png"}, true));
    CHECK_FALSE(workspace.accept_palette_input({}, false));

    const auto* browser = find_browser(*page, "Shelf items");
    REQUIRE(browser != nullptr);
    CHECK(browser->size() == 3);
}

