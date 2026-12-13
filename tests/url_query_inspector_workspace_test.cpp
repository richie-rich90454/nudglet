// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/url_query_inspector_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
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

Fl_Box* find_box_at_y(Fl_Group& group, int expected_y) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* box = dynamic_cast<Fl_Box*>(child); box != nullptr && box->y() == expected_y) return box;
        if (auto* nested = dynamic_cast<Fl_Group*>(child)) {
            if (auto* box = find_box_at_y(*nested, expected_y); box != nullptr) return box;
        }
    }
    return nullptr;
}

[[nodiscard]] std::string browser_text(const Fl_Browser& browser, int row) {
    const char* text = browser.text(row);
    return text == nullptr ? std::string{} : std::string(text);
}

} // namespace

TEST_CASE("URL Query workspace redacts sensitive values and invalidates changed privacy settings") {
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::UrlQueryInspectorWorkspace workspace(tabs);
    auto& page = make_workspace_page(tabs);
    auto* url = find_widget<Fl_Input>(page, "URL");
    auto* compare_url = find_widget<Fl_Input>(page, "Compare URL");
    auto* edits = find_widget<Fl_Multiline_Input>(page);
    auto* reveal = find_widget<Fl_Check_Button>(page, "Reveal sensitive values");
    auto* inspect = find_widget<Fl_Button>(page, "Inspect locally");
    auto* view = find_widget<Fl_Choice>(page);
    auto* summary = find_widget<Fl_Multiline_Input>(page, "Summary");
    auto* rows = find_widget<Fl_Browser>(page);
    auto* status = find_box_at_y(page, page.y() + 266);
    REQUIRE(url != nullptr);
    REQUIRE(compare_url != nullptr);
    REQUIRE(edits != nullptr);
    REQUIRE(reveal != nullptr);
    REQUIRE(inspect != nullptr);
    REQUIRE(view != nullptr);
    REQUIRE(summary != nullptr);
    REQUIRE(rows != nullptr);
    REQUIRE(status != nullptr);

    url->value("https://example.test/search?token=private-one&tag=one&tag=two&empty");
    compare_url->value("https://example.test/search?token=private-two&tag=one&added=yes");
    edits->value("set tag=changed\nappend extra=value\nremove empty");
    inspect->do_callback();

    REQUIRE(rows->size() == 4);
    CHECK(browser_text(*rows, 1).find("token = [REDACTED]") != std::string::npos);
    CHECK(browser_text(*rows, 1).find("private-one") == std::string::npos);
    CHECK(std::string_view(summary->value()).find("private-one") == std::string_view::npos);
    CHECK(std::string_view(summary->value()).find("private-two") == std::string_view::npos);
    CHECK(std::string_view(summary->value()).find("Duplicates: 1") != std::string_view::npos);
    CHECK(std::string_view(summary->value()).find("Missing values: 1") != std::string_view::npos);
    CHECK(std::string_view(summary->value()).find("Edited URL preview:") != std::string_view::npos);
    CHECK(std::string_view(status->label()).find("No network access") != std::string_view::npos);

    view->value(1);
    view->do_callback();
    CHECK(rows->size() > 0);
    for (int row = 1; row <= rows->size(); ++row) {
        const auto text = browser_text(*rows, row);
        CHECK(text.find("private-one") == std::string::npos);
        CHECK(text.find("private-two") == std::string::npos);
    }

    reveal->value(1);
    reveal->do_callback();
    CHECK(rows->size() == 0);
    CHECK(std::string_view(summary->value()).empty());
    CHECK(std::string_view(status->label()).find("Settings changed") != std::string_view::npos);
    inspect->do_callback();
    CHECK(rows->size() == 4);
    CHECK(browser_text(*rows, 1).find("private-one") != std::string::npos);
    CHECK(std::string_view(summary->value()).find("private-one") != std::string_view::npos);
}

TEST_CASE("URL Query workspace validates offline inputs and pages bounded parameter results") {
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::UrlQueryInspectorWorkspace workspace(tabs);
    auto& page = make_workspace_page(tabs);
    auto* url = find_widget<Fl_Input>(page, "URL");
    auto* edits = find_widget<Fl_Multiline_Input>(page);
    auto* inspect = find_widget<Fl_Button>(page, "Inspect locally");
    auto* previous = find_widget<Fl_Button>(page, "Previous");
    auto* next = find_widget<Fl_Button>(page, "Next");
    auto* rows = find_widget<Fl_Browser>(page);
    auto* status = find_box_at_y(page, page.y() + 266);
    auto* page_label = find_widget<Fl_Box>(page, "No report loaded");
    REQUIRE(url != nullptr);
    REQUIRE(edits != nullptr);
    REQUIRE(inspect != nullptr);
    REQUIRE(previous != nullptr);
    REQUIRE(next != nullptr);
    REQUIRE(rows != nullptr);
    REQUIRE(status != nullptr);
    REQUIRE(page_label != nullptr);

    url->value("file:///tmp/local.txt?x=1");
    inspect->do_callback();
    CHECK(rows->size() == 0);
    CHECK(std::string_view(status->label()).find("absolute HTTP(S) URL") != std::string_view::npos);

    url->value("https://example.test/?x=1");
    edits->value("replace x=2");
    inspect->do_callback();
    CHECK(rows->size() == 0);
    CHECK(std::string_view(status->label()).find("Edit actions must be set, append, or remove") != std::string_view::npos);

    std::string query = "https://example.test/search?";
    for (int index = 0; index < 51; ++index) {
        if (index != 0) query.push_back('&');
        query += "key" + std::to_string(index) + "=value" + std::to_string(index);
    }
    edits->value("");
    url->value(query.c_str());
    inspect->do_callback();
    REQUIRE(rows->size() == 50);
    CHECK(previous->active() == false);
    CHECK(next->active());
    CHECK(std::string_view(page_label->label()).find("Page 1 of 2") != std::string_view::npos);
    next->do_callback();
    CHECK(rows->size() == 1);
    CHECK(previous->active());
    CHECK(next->active() == false);
    CHECK(std::string_view(page_label->label()).find("Page 2 of 2") != std::string_view::npos);
    previous->do_callback();
    CHECK(rows->size() == 50);
}
