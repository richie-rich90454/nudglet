// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/pdf_submission_preflight_workspace.h"

#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

namespace {

[[nodiscard]] std::string_view label_of(const Fl_Widget& widget) {
    return widget.label() == nullptr ? std::string_view{} : std::string_view(widget.label());
}

template <typename Predicate>
[[nodiscard]] const Fl_Widget* find_widget(const Fl_Group& group, Predicate predicate) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (predicate(*child)) return child;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr) {
            if (const auto* found = find_widget(*nested, predicate); found != nullptr) return found;
        }
    }
    return nullptr;
}

[[nodiscard]] const Fl_Widget* find_label(const Fl_Group& group, std::string_view expected) {
    return find_widget(group, [expected](const Fl_Widget& widget) { return label_of(widget) == expected; });
}

[[nodiscard]] const Fl_Widget* find_label_fragment(const Fl_Group& group, std::string_view expected) {
    return find_widget(group, [expected](const Fl_Widget& widget) {
        return label_of(widget).find(expected) != std::string_view::npos;
    });
}

[[nodiscard]] bool contains_label(const Fl_Group& group, std::string_view expected) {
    return find_label(group, expected) != nullptr;
}

[[nodiscard]] bool contains_label_fragment(const Fl_Group& group, std::string_view expected) {
    return find_label_fragment(group, expected) != nullptr;
}

[[nodiscard]] bool contains_choice_item(const Fl_Group& group, std::string_view expected) {
    const auto* widget = find_widget(group, [](const Fl_Widget& candidate) {
        return dynamic_cast<const Fl_Choice*>(&candidate) != nullptr;
    });
    if (widget == nullptr) return false;
    const auto* choice = dynamic_cast<const Fl_Choice*>(widget);
    for (int item = 0; item < choice->size(); ++item) {
        const char* text = choice->text(item);
        if (text != nullptr && expected == text) return true;
    }
    return false;
}

} // namespace

TEST_CASE("PDF Submission Preflight workspace exposes editable profile controls and a gated report view") {
    Fl_Tabs parent_tabs(0, 0, 1280, 900);
    nudglet::desktop::PdfSubmissionPreflightWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "PDF Submission Preflight"));
    CHECK(contains_label(*page, "Choose local PDF…"));
    CHECK(contains_label(*page, "Run submission preflight"));
    CHECK(contains_label(*page, "Cancel"));
    CHECK(contains_label(*page, "Profile"));
    CHECK(contains_label(*page, "Report"));
    CHECK(contains_label(*page, "No PDF selected"));
    CHECK(contains_label_fragment(*page, "Read-only local review"));
    CHECK(contains_label_fragment(*page, "PDF/A is never certified here"));
    CHECK(contains_label(*page, "Coverage summary (document metadata values are hidden)"));
    CHECK(contains_label(*page, "Findings"));
    CHECK(contains_label(*page, "Pages"));
    CHECK(contains_label(*page, "Images"));

    // Profile editing controls and their documented defaults.
    const auto* profile_id = dynamic_cast<const Fl_Input*>(find_label(*page, "Profile ID"));
    REQUIRE(profile_id != nullptr);
    CHECK(std::string_view(profile_id->value()) == "generic-submission");
    const auto* minimum_pages = dynamic_cast<const Fl_Input*>(find_label(*page, "Minimum pages"));
    REQUIRE(minimum_pages != nullptr);
    CHECK(std::string_view(minimum_pages->value()) == "1");
    const auto* maximum_pages = dynamic_cast<const Fl_Input*>(find_label(*page, "Maximum pages"));
    REQUIRE(maximum_pages != nullptr);
    CHECK(std::string_view(maximum_pages->value()) == "500");
    CHECK(find_label(*page, "Minimum file size (bytes)") != nullptr);
    CHECK(find_label(*page, "Maximum file size (bytes)") != nullptr);
    CHECK(find_label(*page, "Minimum effective image DPI") != nullptr);
    CHECK(find_label(*page, "Required Info properties (JSON array; values are never shown in the report)") != nullptr);
    CHECK(find_label(*page, "Optional image placement evidence (JSON array; supplied measurements are not verified)") != nullptr);

    const auto* portrait = dynamic_cast<const Fl_Check_Button*>(find_label(*page, "Portrait"));
    REQUIRE(portrait != nullptr);
    CHECK(portrait->value() == 1);
    const auto* landscape = dynamic_cast<const Fl_Check_Button*>(find_label(*page, "Landscape"));
    REQUIRE(landscape != nullptr);
    CHECK(landscape->value() == 1);
    const auto* square = dynamic_cast<const Fl_Check_Button*>(find_label(*page, "Square"));
    REQUIRE(square != nullptr);
    CHECK(square->value() == 0);
    const auto* require_fonts = dynamic_cast<const Fl_Check_Button*>(find_label(*page, "Require embedded fonts"));
    REQUIRE(require_fonts != nullptr);
    CHECK(require_fonts->value() == 0);

    CHECK(contains_choice_item(*page, "Unrestricted"));
    CHECK(contains_choice_item(*page, "Require a signature field"));
    CHECK(contains_choice_item(*page, "Require structurally valid signature"));
    CHECK(contains_choice_item(*page, "Forbid signatures"));

    // Gating: no analysis controls until a local PDF is selected, and an honest empty report.
    const auto* analyze = dynamic_cast<const Fl_Button*>(find_label(*page, "Run submission preflight"));
    REQUIRE(analyze != nullptr);
    CHECK(analyze->active());
    const auto* cancel = dynamic_cast<const Fl_Button*>(find_label(*page, "Cancel"));
    REQUIRE(cancel != nullptr);
    CHECK_FALSE(cancel->active());
    const auto* previous = dynamic_cast<const Fl_Button*>(find_label(*page, "Previous"));
    REQUIRE(previous != nullptr);
    CHECK_FALSE(previous->active());
    const auto* next = dynamic_cast<const Fl_Button*>(find_label(*page, "Next"));
    REQUIRE(next != nullptr);
    CHECK_FALSE(next->active());

    const auto* readiness = find_label_fragment(*page, "INCOMPLETE");
    REQUIRE(readiness != nullptr);
    CHECK(dynamic_cast<const Fl_Box*>(readiness) != nullptr);

    const auto* summary = dynamic_cast<const Fl_Multiline_Output*>(
        find_label(*page, "Coverage summary (document metadata values are hidden)"));
    REQUIRE(summary != nullptr);
    REQUIRE(summary->value() != nullptr);
    CHECK(std::string_view(summary->value()).find("No PDF has been analyzed") != std::string_view::npos);
}
