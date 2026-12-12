// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/scroll_capture_stitcher_workspace.h"

#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>

namespace {

template <typename WidgetType>
WidgetType* find_widget(Fl_Group& group, std::string_view label_fragment = {}) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* match = dynamic_cast<WidgetType*>(child); match != nullptr) {
            const char* label = child->label();
            if (label_fragment.empty() ||
                (label != nullptr && std::string_view(label).find(label_fragment) != std::string_view::npos)) {
                return match;
            }
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child)) {
            if (auto* match = find_widget<WidgetType>(*nested, label_fragment); match != nullptr) return match;
        }
    }
    return nullptr;
}

Fl_Group& make_workspace_page(Fl_Tabs& tabs) {
    REQUIRE(tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(tabs.child(0));
    REQUIRE(page != nullptr);
    return *page;
}

} // namespace

TEST_CASE("Scroll Capture Stitcher exposes local import and reorder controls with safe empty-state gates") {
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::ScrollCaptureStitcherWorkspace workspace(tabs);
    auto& page = make_workspace_page(tabs);

    auto* captures = find_widget<Fl_Browser>(page);
    auto* add = find_widget<Fl_Button>(page, "Add screenshots");
    auto* capture_screen = find_widget<Fl_Button>(page, "Capture screen");
    auto* move_up = find_widget<Fl_Button>(page, "Move up");
    auto* move_down = find_widget<Fl_Button>(page, "Move down");
    auto* remove = find_widget<Fl_Button>(page, "Remove");
    auto* clear = find_widget<Fl_Button>(page, "Clear");
    auto* align = find_widget<Fl_Button>(page, "Align & preview");

    REQUIRE(captures != nullptr);
    REQUIRE(add != nullptr);
    REQUIRE(capture_screen != nullptr);
    REQUIRE(move_up != nullptr);
    REQUIRE(move_down != nullptr);
    REQUIRE(remove != nullptr);
    REQUIRE(clear != nullptr);
    REQUIRE(align != nullptr);

    CHECK(captures->size() == 0);
    CHECK(add->active());
    CHECK(capture_screen->active());
    CHECK_FALSE(move_up->active());
    CHECK_FALSE(move_down->active());
    CHECK_FALSE(remove->active());
    CHECK_FALSE(clear->active());
    CHECK_FALSE(align->active());

    const auto* capture_caption = find_widget<Fl_Widget>(page, "Imported and captured frames can be reordered");
    REQUIRE(capture_caption != nullptr);
    CHECK(std::string_view(capture_caption->label()).find("reviewed, and removed") != std::string_view::npos);
}

TEST_CASE("Scroll Capture Stitcher keeps seam review and export unavailable until alignment succeeds") {
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::ScrollCaptureStitcherWorkspace workspace(tabs);
    auto& page = make_workspace_page(tabs);

    auto* align = find_widget<Fl_Button>(page, "Align & preview");
    auto* rerender = find_widget<Fl_Button>(page, "Re-render preview");
    auto* apply_seam = find_widget<Fl_Button>(page, "Apply row");
    auto* automatic_seam = find_widget<Fl_Button>(page, "Use automatic");
    auto* seam_row = find_widget<Fl_Int_Input>(page);
    auto* cancel = find_widget<Fl_Button>(page, "Cancel");
    auto* output_chooser = find_widget<Fl_Button>(page, "Choose output");

    REQUIRE(align != nullptr);
    REQUIRE(rerender != nullptr);
    REQUIRE(apply_seam != nullptr);
    REQUIRE(automatic_seam != nullptr);
    REQUIRE(seam_row != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(output_chooser != nullptr);

    CHECK_FALSE(align->active());
    CHECK_FALSE(rerender->active());
    CHECK_FALSE(apply_seam->active());
    CHECK_FALSE(automatic_seam->active());
    CHECK_FALSE(seam_row->active());
    CHECK_FALSE(cancel->active());
    CHECK(output_chooser->active());

    auto* workflow_instructions = find_widget<Fl_Multiline_Output>(page, "Guided workflow:");
    REQUIRE(workflow_instructions != nullptr);
    const std::string_view instructions(workflow_instructions->label());
    CHECK(instructions.find("Align & preview") != std::string_view::npos);
    CHECK(instructions.find("review each join") != std::string_view::npos);
    CHECK(instructions.find("Low-confidence joins stay blocked") != std::string_view::npos);
    CHECK(instructions.find("Export reviewed always rerenders from the current seam rows") != std::string_view::npos);
}

TEST_CASE("Scroll Capture Stitcher documents finish and cancel choices and bounded guided capture behavior") {
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::ScrollCaptureStitcherWorkspace workspace(tabs);
    auto& page = make_workspace_page(tabs);

    auto* workflow_instructions = find_widget<Fl_Multiline_Output>(page, "Guided workflow:");
    REQUIRE(workflow_instructions != nullptr);
    const std::string_view workflow(workflow_instructions->label());
    CHECK(workflow.find("Capture next, Finish, or Cancel") != std::string_view::npos);
    CHECK(workflow.find("Nudglet windows are hidden during pixel capture") != std::string_view::npos);
    CHECK(workflow.find("Captures include the full display") != std::string_view::npos);
    CHECK(workflow.find("32 captures") != std::string_view::npos);
    CHECK(workflow.find("16 MP / 64 MiB RGBA") != std::string_view::npos);

    auto* intro = find_widget<Fl_Widget>(page, "Capture a chosen display on demand");
    REQUIRE(intro != nullptr);
    const std::string_view intro_text(intro->label());
    CHECK(intro_text.find("Nudglet never controls the source app") != std::string_view::npos);
    CHECK(intro_text.find("32 frames") != std::string_view::npos);
    CHECK(intro_text.find("64 MiB per-image") != std::string_view::npos);
}

