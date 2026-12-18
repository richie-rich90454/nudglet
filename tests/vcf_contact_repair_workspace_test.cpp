// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/vcf_contact_repair_workspace.h"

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

constexpr std::string_view kDuplicateCards =
    "BEGIN:VCARD\nVERSION:3.0\nFN:Primary\nEMAIL:person@EXAMPLE.COM\nTEL:+1 212 555 0100\nEND:VCARD\n"
    "BEGIN:VCARD\nVERSION:4.0\nFN:Other Name\nEMAIL:person@example.com\nNOTE:Imported note\nEND:VCARD\n";

} // namespace

TEST_CASE("VCF contact workspace starts with review-only defaults") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::VcfContactRepairWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK(label_of(*page) == "VCF Contact Repair & Deduplicator");

    CHECK(find_labeled_widget<Fl_Widget>(*page, "nothing is merged or changed unless you review and save a new file") != nullptr);
    CHECK(find_labeled_widget<Fl_Widget>(*page, "finding text never includes contact values") != nullptr);

    auto* analyze = find_labeled_widget<Fl_Button>(*page, "Inspect and preview");
    auto* cancel = find_labeled_widget<Fl_Button>(*page, "Cancel");
    auto* save_normalized = find_labeled_widget<Fl_Button>(*page, "Save normalized as new");
    auto* build_book = find_labeled_widget<Fl_Button>(*page, "Build deduplicated book");
    auto* save_merge = find_labeled_widget<Fl_Button>(*page, "Save merged contact as new");
    auto* save_book = find_labeled_widget<Fl_Button>(*page, "Save deduplicated book as new");
    REQUIRE(analyze != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(save_normalized != nullptr);
    REQUIRE(build_book != nullptr);
    REQUIRE(save_merge != nullptr);
    REQUIRE(save_book != nullptr);
    CHECK_FALSE(cancel->active());
    CHECK_FALSE(save_normalized->active());
    CHECK_FALSE(build_book->active());
    CHECK_FALSE(save_merge->active());
    CHECK_FALSE(save_book->active());

    std::vector<Fl_Multiline_Input*> inputs;
    collect_widgets<Fl_Multiline_Input>(*page, inputs);
    REQUIRE(inputs.size() == 8);
    CHECK(inputs[0]->active());       // editable source
    CHECK_FALSE(inputs[1]->active()); // normalized preview
    CHECK_FALSE(inputs[4]->active()); // single merged draft
    CHECK_FALSE(inputs[7]->active()); // deduplicated book draft

    auto* status = find_labeled_widget<Fl_Box>(*page, "Ready.");
    REQUIRE(status != nullptr);
    CHECK(contains(label_of(*status), "Input and contact data stay on this device; no external service is used."));

    analyze->do_callback();
    CHECK(contains(label_of(*status), "Open a local vCard or paste vCard data into the source area first."));
}

TEST_CASE("VCF contact workspace reviews pasted duplicates and requires an explicit merge selection") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::VcfContactRepairWorkspace workspace(parent_tabs);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    auto* status = find_labeled_widget<Fl_Box>(*page, "Ready.");
    auto* analyze = find_labeled_widget<Fl_Button>(*page, "Inspect and preview");
    auto* save_normalized = find_labeled_widget<Fl_Button>(*page, "Save normalized as new");
    auto* build_book = find_labeled_widget<Fl_Button>(*page, "Build deduplicated book");
    auto* save_merge = find_labeled_widget<Fl_Button>(*page, "Save merged contact as new");
    REQUIRE(status != nullptr);
    REQUIRE(analyze != nullptr);
    REQUIRE(save_normalized != nullptr);
    REQUIRE(build_book != nullptr);
    REQUIRE(save_merge != nullptr);

    std::vector<Fl_Multiline_Input*> inputs;
    collect_widgets<Fl_Multiline_Input>(*page, inputs);
    REQUIRE(inputs.size() == 8);
    auto* source = inputs[0];
    auto* normalized_preview = inputs[1];
    auto* merge_preview = inputs[4];

    std::vector<Fl_Hold_Browser*> browsers;
    collect_widgets<Fl_Hold_Browser>(*page, browsers);
    REQUIRE(browsers.size() == 3);
    auto* contacts_browser = browsers[0];
    auto* merges_browser = browsers[1];
    auto* findings_browser = browsers[2];

    source->value(std::string(kDuplicateCards).c_str());
    analyze->do_callback();
    REQUIRE(pump_until([&] { return analyze->active() && save_normalized->active(); }));

    // The summary reports encoding and counts, never the contact values.
    CHECK(contains(label_of(*status), "Encoding:"));
    CHECK_FALSE(contains(label_of(*status), "Primary"));
    CHECK_FALSE(contains(label_of(*status), "person@example.com"));
    CHECK(contacts_browser->size() == 2);
    CHECK(merges_browser->size() == 1);
    CHECK(findings_browser->size() >= 2);
    CHECK(contains(value_of(*normalized_preview), "BEGIN:VCARD"));
    CHECK(build_book->active());

    // A merged draft cannot be saved until the reviewer selects a suggestion.
    CHECK_FALSE(merge_preview->active());
    CHECK_FALSE(save_merge->active());
    merges_browser->value(1);
    merges_browser->do_callback();
    CHECK(merge_preview->active());
    CHECK(save_merge->active());
    CHECK(contains(value_of(*merge_preview), "NOTE:Imported note"));

    source->value("BEGIN:VCARD\nVERSION:4.0\nFN:Edited\nEND:VCARD\n");
    source->do_callback();
    CHECK_FALSE(save_normalized->active());
    CHECK_FALSE(save_merge->active());
    CHECK(contains(label_of(*status), "Source text changed. Run a new inspection before using any preview."));
}

TEST_CASE("VCF contact workspace rejects out-of-range resource limits") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::VcfContactRepairWorkspace workspace(parent_tabs);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    auto* status = find_labeled_widget<Fl_Box>(*page, "Ready.");
    auto* analyze = find_labeled_widget<Fl_Button>(*page, "Inspect and preview");
    REQUIRE(status != nullptr);
    REQUIRE(analyze != nullptr);

    std::vector<Fl_Input*> all_inputs;
    collect_widgets<Fl_Input>(*page, all_inputs);
    std::vector<Fl_Input*> limits;
    for (auto* input : all_inputs) {
        if (dynamic_cast<Fl_Multiline_Input*>(input) == nullptr) limits.push_back(input);
    }
    REQUIRE(limits.size() == 8); // the eight resource limits
    limits.front()->value("0");
    analyze->do_callback();
    CHECK(contains(label_of(*status),
                   "Every resource limit must be a whole number within the hard maximum shown by the core."));
}
