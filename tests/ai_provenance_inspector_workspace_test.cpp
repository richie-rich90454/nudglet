// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/ai_provenance_inspector_workspace.h"

#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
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

[[nodiscard]] const Fl_Check_Button* find_value_reveal_control(
    const std::vector<const Fl_Widget*>& widgets) {
    for (const auto* widget : widgets) {
        const auto* control = dynamic_cast<const Fl_Check_Button*>(widget);
        if (control != nullptr && control->label() != nullptr &&
            std::string_view(control->label()).find("Show metadata values") != std::string_view::npos) {
            return control;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("AI Provenance Inspector discloses status meanings and keeps values redacted by default") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::AiProvenanceInspectorWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK(std::string_view(page->label() == nullptr ? "" : page->label()) ==
          "AI Provenance Inspector");

    std::vector<const Fl_Widget*> widgets;
    collect_widgets(*page, widgets);
    CHECK(has_label(widgets, "Inspect metadata"));
    CHECK(has_label(widgets, "verified is possible only with an external verifier"));
    CHECK(has_label(widgets, "unverified means a claim was detected but not authenticated"));
    CHECK(has_label(widgets, "missing means none was found within a complete supported scan"));
    CHECK(has_label(widgets, "unsupported means the format, property, or verification could not be evaluated"));
    CHECK(has_label(widgets, "It does not configure a C2PA verifier"));
    CHECK(has_label(widgets, "manifest presence is not signature, trust, or image-binding verification"));
    CHECK(has_label(widgets, "Missing metadata does not establish image origin"));
    CHECK(has_label(widgets, "Metadata findings — values are redacted unless explicitly shown above"));

    const auto* reveal = find_value_reveal_control(widgets);
    REQUIRE(reveal != nullptr);
    CHECK(reveal->value() == 0);
    CHECK(std::string_view(reveal->label()).find("may identify you") != std::string_view::npos);
}
