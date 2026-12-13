// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/encoding_line_ending_doctor_workspace.h"

#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Menu_Item.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace {

void collect_widgets(const Fl_Group& group, std::vector<const Fl_Widget*>& widgets) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (child == nullptr) continue;
        widgets.push_back(child);
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child)) {
            collect_widgets(*nested, widgets);
        }
    }
}

[[nodiscard]] bool has_label(const std::vector<const Fl_Widget*>& widgets,
                             std::string_view expected) {
    return std::ranges::any_of(widgets, [expected](const Fl_Widget* widget) {
        const std::string_view label = widget->label() == nullptr ? "" : widget->label();
        return label.find(expected) != std::string_view::npos;
    });
}

[[nodiscard]] bool has_choice_item(const std::vector<const Fl_Widget*>& widgets,
                                   std::string_view expected) {
    for (const auto* widget : widgets) {
        const auto* choice = dynamic_cast<const Fl_Choice*>(widget);
        if (choice == nullptr || choice->menu() == nullptr) continue;
        for (int index = 0; index < choice->size(); ++index) {
            const auto* item = choice->menu() + index;
            if (item->label() != nullptr && std::string_view(item->label()).find(expected) != std::string_view::npos) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

TEST_CASE("Encoding Doctor exposes raw-byte loading, conversion choices, and review-only previews") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::EncodingLineEndingDoctorWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK(std::string_view(page->label() == nullptr ? "" : page->label()) ==
          "Encoding & Line Ending Doctor");

    std::vector<const Fl_Widget*> widgets;
    collect_widgets(*page, widgets);
    CHECK(has_label(widgets, "Open raw local file"));
    CHECK(has_label(widgets, "Diagnose text"));
    CHECK(has_label(widgets, "Switch to pasted text"));
    CHECK(has_label(widgets, "Source encoding"));
    CHECK(has_label(widgets, "Line endings"));
    CHECK(has_label(widgets, "Minimum auto-detection confidence"));
    CHECK(has_label(widgets, "Replace invalid sequences with U+FFFD"));
    CHECK(has_label(widgets, "Preserve recognized BOM"));
    CHECK(has_label(widgets, "Offer mojibake repair candidate"));
    CHECK(has_label(widgets, "Source bytes as UTF-8 text"));
    CHECK(has_label(widgets, "Diagnosis, line-ending counts"));
    CHECK(has_label(widgets, "UTF-8 / line-ending preview"));
    CHECK(has_label(widgets, "Mojibake repair candidate"));
    CHECK(has_label(widgets, "Copy UTF-8 preview"));
    CHECK(has_label(widgets, "Use preview as input"));
    CHECK(has_label(widgets, "Copy repair candidate"));
    CHECK(has_label(widgets, "Use candidate as input"));
    CHECK(has_label(widgets, "source file is never modified"));

    CHECK(has_choice_item(widgets, "UTF-16 little-endian"));
    CHECK(has_choice_item(widgets, "UTF-16 big-endian"));
    CHECK(has_choice_item(widgets, "UTF-32 little-endian"));
    CHECK(has_choice_item(widgets, "UTF-32 big-endian"));
    CHECK(has_choice_item(widgets, "Windows-1252"));
    CHECK(has_choice_item(widgets, "ISO-8859-1"));
    CHECK(has_choice_item(widgets, "Shift_JIS"));
    CHECK(has_choice_item(widgets, "GB18030"));
    CHECK(has_choice_item(widgets, "Big5"));
    CHECK(has_choice_item(widgets, "Windows-1250"));
    CHECK(has_choice_item(widgets, "Windows-1251"));
    CHECK(has_choice_item(widgets, "ISO-8859-2"));
    CHECK(has_choice_item(widgets, "CRLF"));
}

