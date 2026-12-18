// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/stack_trace_organizer_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Multiline_Output.H>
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

[[nodiscard]] std::string value_of(const Fl_Multiline_Output& output) {
    return output.value() == nullptr ? std::string{} : std::string(output.value());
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

constexpr std::string_view kJavaTrace =
    "Exception in thread \"main\" java.lang.IllegalStateException: failed\n"
    "    at app.Engine.execute(Engine.java:10)\n"
    "    at app.Router.route(Router.java:20)\n";

} // namespace

TEST_CASE("Stack trace organizer workspace starts bounded and hides file names") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::StackTraceOrganizerWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK(label_of(*page) == "Stack Trace Organizer");

    auto* intro = find_labeled_widget<Fl_Widget>(*page, "Raw lines are not displayed");
    REQUIRE(intro != nullptr);

    auto* file_count = find_labeled_widget<Fl_Box>(*page, "File names stay hidden");
    REQUIRE(file_count != nullptr);
    CHECK(contains(label_of(*file_count), "No local reports selected"));

    auto* status = find_labeled_widget<Fl_Box>(*page, "Bounded input");
    auto* page_status = find_labeled_widget<Fl_Box>(*page, "No results to review");
    auto* organize = find_labeled_widget<Fl_Button>(*page, "Organize reports");
    auto* cancel = find_labeled_widget<Fl_Button>(*page, "Cancel");
    auto* previous = find_labeled_widget<Fl_Button>(*page, "Previous");
    auto* next = find_labeled_widget<Fl_Button>(*page, "Next");
    REQUIRE(status != nullptr);
    REQUIRE(page_status != nullptr);
    REQUIRE(organize != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(previous != nullptr);
    REQUIRE(next != nullptr);
    CHECK_FALSE(cancel->active());
    CHECK_FALSE(previous->active());
    CHECK_FALSE(next->active());
    CHECK(contains(label_of(*status), "128 reports, 4 MiB total, 512 KiB each"));

    organize->do_callback();
    CHECK(contains(label_of(*status), "Choose at least one local report file or paste one crash report."));
}

TEST_CASE("Stack trace organizer workspace organizes one pasted report without raw lines") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::StackTraceOrganizerWorkspace workspace(parent_tabs);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    auto* status = find_labeled_widget<Fl_Box>(*page, "Bounded input");
    auto* organize = find_labeled_widget<Fl_Button>(*page, "Organize reports");
    REQUIRE(status != nullptr);
    REQUIRE(organize != nullptr);

    std::vector<Fl_Multiline_Input*> inputs;
    collect_widgets<Fl_Multiline_Input>(*page, inputs);
    REQUIRE(inputs.size() == 1);
    auto* pasted = inputs.front();
    pasted->value(std::string(kJavaTrace).c_str());

    std::vector<Fl_Multiline_Output*> outputs;
    collect_widgets<Fl_Multiline_Output>(*page, outputs);
    REQUIRE(outputs.size() == 2);
    auto* summary = outputs[0];
    auto* detail = outputs[1];

    organize->do_callback();
    REQUIRE(pump_until([&] { return organize->active() && contains(label_of(*status), "Organization complete."); }));
    CHECK(contains(value_of(*summary), "Organized 1 report(s)"));
    CHECK(contains(value_of(*summary), "Similarity threshold used: 60%"));
    CHECK(contains(value_of(*detail), "java.lang.IllegalStateException"));
    CHECK_FALSE(contains(value_of(*detail), "Exception in thread"));
    CHECK(value_of(*pasted).find("Exception in thread") != std::string::npos);
}

TEST_CASE("Stack trace organizer workspace validates similarity and prefix settings") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::StackTraceOrganizerWorkspace workspace(parent_tabs);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    auto* status = find_labeled_widget<Fl_Box>(*page, "Bounded input");
    auto* organize = find_labeled_widget<Fl_Button>(*page, "Organize reports");
    REQUIRE(status != nullptr);
    REQUIRE(organize != nullptr);

    std::vector<Fl_Int_Input*> integers;
    collect_widgets<Fl_Int_Input>(*page, integers);
    REQUIRE(integers.size() == 2);
    auto* similarity = integers[0];
    auto* prefix = integers[1];
    CHECK(std::string_view(similarity->value()) == "60");
    CHECK(std::string_view(prefix->value()) == "2");

    std::vector<Fl_Multiline_Input*> inputs;
    collect_widgets<Fl_Multiline_Input>(*page, inputs);
    REQUIRE(inputs.size() == 1);
    inputs.front()->value(std::string(kJavaTrace).c_str());

    similarity->value("0");
    organize->do_callback();
    CHECK(contains(label_of(*status), "Minimum similarity must be from 1 to 100 percent."));

    similarity->value("60");
    prefix->value("0");
    organize->do_callback();
    CHECK(contains(label_of(*status), "Common frame prefix must be from 1 to 256 frames."));
}
