// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/ics_calendar_repair_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

[[nodiscard]] std::string_view label_of(const Fl_Widget& widget) {
    return widget.label() == nullptr ? std::string_view{} : std::string_view(widget.label());
}

template <typename Widget>
Widget* find_labeled_widget(Fl_Group& group, std::string_view fragment) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (label_of(*child).find(fragment) != std::string_view::npos) {
            if (auto* match = dynamic_cast<Widget*>(child); match != nullptr) return match;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* match = find_labeled_widget<Widget>(*nested, fragment); match != nullptr) return match;
        }
    }
    return nullptr;
}

template <typename Widget>
void collect_widgets(Fl_Group& group, std::vector<Widget*>& widgets) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* match = dynamic_cast<Widget*>(child); match != nullptr) widgets.push_back(match);
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            collect_widgets<Widget>(*nested, widgets);
        }
    }
}

[[nodiscard]] std::string value_of(const Fl_Multiline_Input& input) {
    return input.value() == nullptr ? std::string{} : std::string(input.value());
}

[[nodiscard]] bool contains(std::string_view text, std::string_view fragment) {
    return text.find(fragment) != std::string_view::npos;
}

template <typename Predicate>
[[nodiscard]] bool pump_until(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline) {
        Fl::wait(0.01);
        if (predicate()) return true;
        // Keep the worker and the FLTK timeout loop cooperative on backends
        // where wait() returns immediately while no window is shown.
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

constexpr std::string_view kDuplicateCalendar =
    "BEGIN:VCALENDAR\r\nVERSION:2.0\r\n"
    "BEGIN:VEVENT\r\nUID:first@example.test\r\nDTSTAMP:20260101T000000Z\r\n"
    "DTSTART:20261224T180000Z\r\nDTEND:20261224T190000Z\r\nSUMMARY:Holiday\r\nEND:VEVENT\r\n"
    "BEGIN:VEVENT\r\nUID:second@example.test\r\nDTSTAMP:20260201T000000Z\r\n"
    "DTSTART:20261224T180000Z\r\nDTEND:20261224T190000Z\r\nSUMMARY:Holiday\r\nEND:VEVENT\r\n"
    "END:VCALENDAR\r\n";

} // namespace

TEST_CASE("ICS calendar workspace starts read-only with export gated") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::IcsCalendarRepairWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK(label_of(*page) == "ICS Calendar Repair & Deduplicator");

    auto* inspect = find_labeled_widget<Fl_Button>(*page, "Inspect and review");
    auto* cancel = find_labeled_widget<Fl_Button>(*page, "Cancel");
    auto* export_button = find_labeled_widget<Fl_Button>(*page, "Export normalized copy");
    REQUIRE(inspect != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(export_button != nullptr);
    CHECK_FALSE(cancel->active());
    CHECK_FALSE(export_button->active());

    auto* status = find_labeled_widget<Fl_Box>(*page, "Ready.");
    REQUIRE(status != nullptr);
    CHECK(contains(label_of(*status), "Calendar contents stay on this device; no network service is used."));
    CHECK(find_labeled_widget<Fl_Widget>(*page, "Events and recurrence rules are never removed or rewritten") != nullptr);

    inspect->do_callback();
    CHECK(contains(label_of(*status), "Choose a calendar file or paste ICS text before inspection."));
}

TEST_CASE("ICS calendar workspace reviews pasted calendars and clears results on edit") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::IcsCalendarRepairWorkspace workspace(parent_tabs);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    auto* status = find_labeled_widget<Fl_Box>(*page, "Ready.");
    auto* inspect = find_labeled_widget<Fl_Button>(*page, "Inspect and review");
    auto* export_button = find_labeled_widget<Fl_Button>(*page, "Export normalized copy");
    REQUIRE(status != nullptr);
    REQUIRE(inspect != nullptr);
    REQUIRE(export_button != nullptr);

    std::vector<Fl_Multiline_Input*> inputs;
    collect_widgets<Fl_Multiline_Input>(*page, inputs);
    REQUIRE(inputs.size() == 5);
    auto* source = inputs.front();
    auto* preview = inputs.back();
    REQUIRE(source->readonly() == 0);
    REQUIRE(preview->readonly() != 0);

    std::vector<Fl_Hold_Browser*> browsers;
    collect_widgets<Fl_Hold_Browser>(*page, browsers);
    REQUIRE(browsers.size() == 3);
    auto* events_browser = browsers[0];
    auto* findings_browser = browsers[1];
    auto* duplicates_browser = browsers[2];

    source->value(std::string(kDuplicateCalendar).c_str());
    inspect->do_callback();
    REQUIRE(pump_until([&] { return inspect->active() && contains(label_of(*status), "Inspected"); }));
    CHECK(export_button->active());
    // The summary reports counts and encoding only; calendar property values stay out of it.
    CHECK_FALSE(contains(label_of(*status), "Holiday"));

    CHECK(events_browser->size() == 2);
    CHECK(findings_browser->size() >= 1);
    CHECK(duplicates_browser->size() == 1);
    CHECK(contains(value_of(*preview), "BEGIN:VCALENDAR"));
    CHECK(contains(value_of(*preview), "UID:first@example.test"));
    CHECK(contains(value_of(*preview), "UID:second@example.test"));

    source->value("BEGIN:VCALENDAR\r\nVERSION:2.0\r\nEND:VCALENDAR\r\n");
    source->do_callback();
    CHECK_FALSE(export_button->active());
    CHECK(contains(label_of(*status), "Calendar text changed. Inspect again to refresh findings and preview."));
}

TEST_CASE("ICS calendar workspace rejects out-of-range resource limits") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::IcsCalendarRepairWorkspace workspace(parent_tabs);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    auto* status = find_labeled_widget<Fl_Box>(*page, "Ready.");
    auto* inspect = find_labeled_widget<Fl_Button>(*page, "Inspect and review");
    REQUIRE(status != nullptr);
    REQUIRE(inspect != nullptr);

    std::vector<Fl_Input*> all_inputs;
    collect_widgets<Fl_Input>(*page, all_inputs);
    std::vector<Fl_Input*> inputs;
    for (auto* input : all_inputs) {
        if (dynamic_cast<Fl_Multiline_Input*>(input) == nullptr) inputs.push_back(input);
    }
    REQUIRE(inputs.size() == 9); // eight resource limits plus the optional encoding
    inputs.front()->value("0");
    inspect->do_callback();
    CHECK(contains(label_of(*status),
                   "Each resource limit must be a positive whole number within the core hard maximum."));
}
