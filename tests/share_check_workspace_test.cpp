// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/share_check_workspace.h"

#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Scroll.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>
#include <vector>

namespace {

[[nodiscard]] bool contains_label(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const Fl_Widget* child = group.child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        if (label == expected || label.find(expected) != std::string_view::npos) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr &&
            contains_label(*nested, expected)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool has_text(const char* text) { return text != nullptr && text[0] != '\0'; }

[[nodiscard]] bool intersects(const Fl_Widget& left, const Fl_Widget& right) {
    return left.x() < right.x() + right.w() && right.x() < left.x() + left.w() &&
           left.y() < right.y() + right.h() && right.y() < left.y() + left.h();
}

// Interactive leaves: buttons (including check buttons), inputs/outputs, choices, browsers.
[[nodiscard]] bool is_control(const Fl_Widget& widget) {
    return dynamic_cast<const Fl_Button*>(&widget) != nullptr ||
           dynamic_cast<const Fl_Input_*>(&widget) != nullptr ||
           dynamic_cast<const Fl_Choice*>(&widget) != nullptr ||
           dynamic_cast<const Fl_Browser*>(&widget) != nullptr;
}

void collect_controls(const Fl_Group& group, std::vector<const Fl_Widget*>& controls) {
    for (int index = 0; index < group.children(); ++index) {
        const Fl_Widget* child = group.child(index);
        if (is_control(*child)) controls.push_back(child);
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr) {
            collect_controls(*nested, controls);
        }
    }
}

[[nodiscard]] const Fl_Group* find_group(const Fl_Group& group, std::string_view label) {
    for (int index = 0; index < group.children(); ++index) {
        const Fl_Widget* child = group.child(index);
        const auto* nested = dynamic_cast<const Fl_Group*>(child);
        if (nested == nullptr) continue;
        const std::string_view child_label =
            nested->label() == nullptr ? std::string_view{} : std::string_view(nested->label());
        if (child_label == label) return nested;
        if (const Fl_Group* found = find_group(*nested, label); found != nullptr) return found;
    }
    return nullptr;
}

void check_siblings_do_not_overlap(const Fl_Group& group) {
    for (int first = 0; first < group.children(); ++first) {
        for (int second = first + 1; second < group.children(); ++second) {
            const Fl_Widget& left = *group.child(first);
            const Fl_Widget& right = *group.child(second);
            INFO("overlap between '" << (left.label() ? left.label() : "<unlabeled>") << "' and '"
                                     << (right.label() ? right.label() : "<unlabeled>") << "'");
            CHECK_FALSE(intersects(left, right));
        }
    }
}

void verify_workspace(int width, int height, bool content_fits) {
    Fl_Tabs parent_tabs(0, 0, width, height);
    nudglet::desktop::ShareCheckWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Scroll*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK((page->type() & Fl_Scroll::VERTICAL) != 0);
    CHECK((page->type() & Fl_Scroll::HORIZONTAL) != 0);

    std::vector<const Fl_Widget*> controls;
    collect_controls(*page, controls);
    REQUIRE(!controls.empty());

    bool exceeds_page_width = false;
    bool exceeds_page_height = false;
    for (const Fl_Widget* control : controls) {
        INFO("control: " << (control->label() ? control->label() : "<unlabeled>"));
        CHECK(control->w() > 0);
        CHECK(control->h() > 0);
        CHECK((has_text(control->label()) || has_text(control->tooltip())));
        if (control->x() + control->w() > page->x() + page->w()) exceeds_page_width = true;
        if (control->y() + control->h() > page->y() + page->h()) exceeds_page_height = true;
        if (content_fits) {
            CHECK(control->x() >= page->x());
            CHECK(control->y() >= page->y());
            CHECK(control->x() + control->w() <= page->x() + page->w());
            CHECK(control->y() + control->h() <= page->y() + page->h());
        }
    }
    if (!content_fits) {
        // A page smaller than the content keeps its minimum content size; the
        // BOTH scrollbars are what make the overflowing controls reachable.
        CHECK(exceeds_page_width);
        CHECK(exceeds_page_height);
    }

    check_siblings_do_not_overlap(*page);
    const Fl_Group* review_page = find_group(*page, "Review findings");
    REQUIRE(review_page != nullptr);
    check_siblings_do_not_overlap(*review_page);
    const Fl_Group* coverage_page = find_group(*page, "Coverage");
    REQUIRE(coverage_page != nullptr);
    check_siblings_do_not_overlap(*coverage_page);

    const Fl_Multiline_Output* summary = nullptr;
    const Fl_Box* status = nullptr;
    for (const Fl_Widget* control : controls) {
        if (summary == nullptr) summary = dynamic_cast<const Fl_Multiline_Output*>(control);
    }
    for (int index = 0; index < page->children(); ++index) {
        const auto* box = dynamic_cast<const Fl_Box*>(page->child(index));
        if (box != nullptr && box->label() != nullptr &&
            std::string_view(box->label()).rfind("Status:", 0) == 0) {
            status = box;
        }
    }
    REQUIRE(summary != nullptr);
    CHECK(summary->wrap() != 0);
    REQUIRE(status != nullptr);
    CHECK((status->align() & FL_ALIGN_WRAP) != 0);
}

} // namespace

TEST_CASE("Share Check desktop workspace presents local analysis, review, coverage, and category-only export") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::ShareCheckWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "Choose PDFs and images"));
    CHECK(contains_label(*page, "Include optional local OCR"));
    CHECK(contains_label(*page, "Include local face counts"));
    CHECK(contains_label(*page, "Cascade model"));
    CHECK(contains_label(*page, "Model…"));
    CHECK(contains_label(*page, "Analyze selected files"));
    CHECK(contains_label(*page, "Cancel"));
    CHECK(contains_label(*page, "Apply disposition"));
    CHECK(contains_label(*page, "Export category-only report"));
    CHECK(contains_label(*page, "Review findings"));
    CHECK(contains_label(*page, "Coverage"));
    CHECK(contains_label(*page, "Sensitive values stay local"));
    CHECK(contains_label(*page, "A missing report is not a clear result"));
}

TEST_CASE("Share Check desktop workspace layout is non-overlapping at design and minimum sizes") {
    SECTION("design size 1200x800") { verify_workspace(1200, 800, true); }
    SECTION("minimum dashboard size 1024x768") { verify_workspace(1024, 768, true); }
    SECTION("below the content minimum the page scrolls") { verify_workspace(400, 300, false); }
}
