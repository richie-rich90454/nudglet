// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/loudness_clipping_auditor_workspace.h"

#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

TEST_CASE("Loudness Auditor desktop offers selected-file FFmpeg media decoding with bounded disclosure") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::LoudnessClippingAuditorWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    Fl_Choice* source_choice = nullptr;
    Fl_Choice* layout_choice = nullptr;
    bool bounded_decode_disclosure = false;
    for (int index = 0; index < page->children(); ++index) {
        Fl_Widget* child = page->child(index);
        if (auto* choice = dynamic_cast<Fl_Choice*>(child); choice != nullptr) {
            if (choice->text(0) != nullptr && std::string_view(choice->text(0)) == "WAVE file") {
                source_choice = choice;
            } else if (choice->text(0) != nullptr && std::string_view(choice->text(0)) == "Mono (C)") {
                layout_choice = choice;
            }
        }
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        bounded_decode_disclosure = bounded_decode_disclosure ||
            (label.find("selected-file-only") != std::string_view::npos &&
             label.find("192 MiB PCM output") != std::string_view::npos);
    }

    REQUIRE(source_choice != nullptr);
    REQUIRE(layout_choice != nullptr);
    // Fl_Menu_::size() returns the item array size, which includes the terminating NULL entry.
    REQUIRE(source_choice->size() == 4);
    CHECK(std::string_view(source_choice->text(2)) == "FFmpeg media");
    CHECK(layout_choice->active());
    CHECK(bounded_decode_disclosure);
    source_choice->value(2);
    source_choice->do_callback();
    CHECK_FALSE(layout_choice->active());
    source_choice->value(0);
    source_choice->do_callback();
    CHECK(layout_choice->active());
}
