// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/openapi_contract_diff_workspace.h"

#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

namespace {

[[nodiscard]] std::string_view label_of(const Fl_Widget& widget) {
    return widget.label() == nullptr ? std::string_view{} : std::string_view(widget.label());
}

[[nodiscard]] bool contains_label(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (label_of(*child).find(expected) != std::string_view::npos) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_label(*nested, expected)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] const Fl_Widget* find_label(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (label_of(*child) == expected) return child;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr) {
            if (const auto* found = find_label(*nested, expected); found != nullptr) return found;
        }
    }
    return nullptr;
}

[[nodiscard]] bool contains_choice_item(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (const auto* choice = dynamic_cast<const Fl_Choice*>(child); choice != nullptr) {
            for (int item = 0; item < choice->size(); ++item) {
                const char* text = choice->text(item);
                if (text != nullptr && expected == text) return true;
            }
        }
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_choice_item(*nested, expected)) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("OpenAPI Contract Diff workspace exposes bounded local review and change classifications") {
    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::OpenApiContractDiffWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "OpenAPI Contract Diff"));
    CHECK(contains_label(*page, "Choose previous…"));
    CHECK(contains_label(*page, "Choose current…"));
    CHECK(contains_label(*page, "Compare contracts"));
    CHECK(contains_label(*page, "Cancel"));
    CHECK(contains_label(*page, "Clear report"));
    CHECK(contains_label(*page, "Changes — select a row"));
    CHECK(contains_label(*page, "Selected change"));
    CHECK(contains_label(*page, "1 MiB each"));
    CHECK(contains_label(*page, "does not contact"));

    CHECK(contains_choice_item(*page, "All changes"));
    CHECK(contains_choice_item(*page, "Breaking"));
    CHECK(contains_choice_item(*page, "Non-breaking"));
    CHECK(contains_choice_item(*page, "Informational"));

    const auto* compare = find_label(*page, "Compare contracts");
    REQUIRE(compare != nullptr);
    CHECK(dynamic_cast<const Fl_Button*>(compare) != nullptr);
    CHECK_FALSE(compare->active());
}
