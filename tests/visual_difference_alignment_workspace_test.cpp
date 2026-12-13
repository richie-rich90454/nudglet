// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/visual_difference_alignment_workspace.h"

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
        if (label_of(*child) == expected) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_label(*nested, expected)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool contains_label_fragment(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (label_of(*child).find(expected) != std::string_view::npos) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_label_fragment(*nested, expected)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool contains_tooltip_fragment(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        const char* tooltip = child->tooltip();
        if (tooltip != nullptr && std::string_view(tooltip).find(expected) != std::string_view::npos) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_tooltip_fragment(*nested, expected)) {
            return true;
        }
    }
    return false;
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

} // namespace

TEST_CASE("Visual Difference workspace offers bounded local review and guarded report export") {
    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::VisualDifferenceAlignmentWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "Choose reference image..."));
    CHECK(contains_label(*page, "Choose comparison image..."));
    CHECK(contains_label(*page, "Choose reference PDF..."));
    CHECK(contains_label(*page, "Choose comparison PDF..."));
    CHECK(contains_label(*page, "Reference PDF page"));
    CHECK(contains_label(*page, "Comparison PDF page"));
    CHECK(contains_label(*page, "PDF render DPI"));
    CHECK(contains_label(*page, "Alignment"));
    CHECK(contains_label(*page, "Preview"));
    CHECK(contains_label(*page, "Max shift px"));
    CHECK(contains_label(*page, "Pixel threshold"));
    CHECK(contains_label(*page, "Min confidence"));
    CHECK(contains_label(*page, "Grid columns"));
    CHECK(contains_label(*page, "Grid rows"));
    CHECK(contains_label(*page, "Overlay opacity"));
    CHECK(contains_label(*page, "Compare sources"));
    CHECK(contains_label(*page, "Reference text..."));
    CHECK(contains_label(*page, "Comparison text..."));
    CHECK(contains_label(*page, "Export preview..."));
    CHECK(contains_label(*page, "Cancel"));
    CHECK(contains_label(*page, "Clear"));
    CHECK(contains_label_fragment(*page, "Compare local images or selected local PDF pages using bounded RGB values"));
    CHECK(contains_label_fragment(*page, "When both sources are PDFs, selected-page embedded text is compared when available"));
    CHECK(contains_label_fragment(*page, "PDFs render through the separately installed isolated PDFium worker"));
    CHECK(contains_label_fragment(*page, "Unsupported or incomplete pages are refused"));
    CHECK(contains_tooltip_fragment(*page, "One-based page number"));
    CHECK(contains_tooltip_fragment(*page, "36–600 DPI"));

    CHECK(contains_choice_item(*page, "Identity"));
    CHECK(contains_choice_item(*page, "Estimate translation"));
    CHECK(contains_choice_item(*page, "Supplied affine"));
    CHECK(contains_choice_item(*page, "Difference heatmap"));
    CHECK(contains_choice_item(*page, "Aligned comparison"));
    CHECK(contains_choice_item(*page, "Findings"));
    CHECK(contains_choice_item(*page, "Region metrics"));

    const auto* export_button = find_label(*page, "Export report...");
    REQUIRE(export_button != nullptr);
    CHECK(dynamic_cast<const Fl_Button*>(export_button) != nullptr);
    CHECK_FALSE(export_button->active());

    const auto* preview_export_button = find_label(*page, "Export preview...");
    REQUIRE(preview_export_button != nullptr);
    CHECK(dynamic_cast<const Fl_Button*>(preview_export_button) != nullptr);
    CHECK_FALSE(preview_export_button->active());
}
