// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/cross_device_handoff_workspace.h"

#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

template <typename WidgetType>
[[nodiscard]] WidgetType* find_widget(Fl_Group& group, std::string_view expected_label) {
    for (int index = 0; index < group.children(); ++index) {
        Fl_Widget* child = group.child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        if (label == expected_label) {
            if (auto* match = dynamic_cast<WidgetType*>(child); match != nullptr) return match;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* match = find_widget<WidgetType>(*nested, expected_label); match != nullptr) return match;
        }
    }
    return nullptr;
}

template <typename WidgetType>
void collect_widgets(Fl_Group& group, std::vector<WidgetType*>& found) {
    for (int index = 0; index < group.children(); ++index) {
        Fl_Widget* child = group.child(index);
        if (auto* match = dynamic_cast<WidgetType*>(child); match != nullptr) found.push_back(match);
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) collect_widgets(*nested, found);
    }
}

constexpr std::string_view kSendConsent =
    "I reviewed the exact selected content, names, privacy labels, and sizes; send this selection once.";

} // namespace

TEST_CASE("Cross-Device Handoff captures clipboard text only on explicit request") {
    Fl_Tabs parent_tabs(0, 0, 1280, 920);
    std::optional<std::string> clipboard = "Copied note\ntwo lines";
    std::size_t capture_calls{};
    nudglet::desktop::CrossDeviceHandoffWorkspace workspace(
        parent_tabs, nullptr, nullptr, {}, [&]() -> std::optional<std::string> {
            ++capture_calls;
            return clipboard;
        });

    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    auto* capture = find_widget<Fl_Button>(*page, "Add clipboard text to review");
    auto* drafts = find_widget<Fl_Hold_Browser>(*page, "Selected items");
    auto* preview = find_widget<Fl_Multiline_Input>(*page, "Review selected item");
    auto* send_consent = find_widget<Fl_Check_Button>(*page, kSendConsent);
    auto* send = find_widget<Fl_Button>(*page, "Pair and send");
    REQUIRE(capture != nullptr);
    REQUIRE(drafts != nullptr);
    REQUIRE(preview != nullptr);
    REQUIRE(send_consent != nullptr);
    REQUIRE(send != nullptr);

    // The clipboard is never read until the user presses the explicit source action.
    CHECK(capture_calls == 0U);
    CHECK(drafts->size() == 0);

    capture->do_callback();
    CHECK(capture_calls == 1U);
    REQUIRE(drafts->size() == 1);
    drafts->value(1);
    drafts->do_callback();
    const std::string_view reviewed = preview->value() == nullptr ? "" : preview->value();
    CHECK(reviewed.find("Type: text") != std::string_view::npos);
    CHECK(reviewed.find("Copied note") != std::string_view::npos);
    CHECK(send_consent->value() == 0);
    CHECK_FALSE(send->active());

    // An empty clipboard adds nothing.
    clipboard.reset();
    capture->do_callback();
    CHECK(capture_calls == 2U);
    CHECK(drafts->size() == 1);

    // Oversized and malformed captures are rejected before they can become an item.
    clipboard = std::string((64U << 10U) + 1U, 'x');
    capture->do_callback();
    CHECK(drafts->size() == 1);
    clipboard = std::string("\xFF\xFE", 2U);
    capture->do_callback();
    CHECK(drafts->size() == 1);

    // The queue stays bounded at the existing 32-item limit.
    clipboard = "bounded";
    for (std::size_t index = 1U; index < 32U; ++index) capture->do_callback();
    CHECK(drafts->size() == 32);
    capture->do_callback();
    CHECK(drafts->size() == 32);
    CHECK(send_consent->value() == 0);
    CHECK_FALSE(send->active());
}

TEST_CASE("Cross-Device Handoff provisions a fresh inbound provider per receive attempt") {
    Fl_Tabs parent_tabs(0, 0, 1280, 920);
    std::size_t provisions{};
    nudglet::desktop::CrossDeviceHandoffWorkspace workspace(
        parent_tabs, nullptr, nullptr, {}, {},
        [&]() -> std::unique_ptr<nudglet::desktop::CrossDeviceHandoffInboundProvider> {
            ++provisions;
            return {};
        });

    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    std::vector<Fl_Input*> inputs;
    collect_widgets(*page, inputs);
    const auto find_input = [&](const auto& predicate) -> Fl_Input* {
        const auto found = std::find_if(inputs.begin(), inputs.end(), predicate);
        return found == inputs.end() ? nullptr : *found;
    };
    auto* address = find_input([](const Fl_Input* input) {
        return input->tooltip() != nullptr &&
               std::string_view(input->tooltip()).starts_with("Enter a numeric private IPv4");
    });
    auto* destination = find_input([](const Fl_Input* input) { return input->maximum_size() == 16'384; });
    REQUIRE(address != nullptr);
    REQUIRE(destination != nullptr);
    auto* receive = find_widget<Fl_Button>(*page, "Start receive invite");
    REQUIRE(receive != nullptr);
    CHECK(receive->active());

    // Invalid input is rejected before any provider is provisioned.
    receive->do_callback();
    CHECK(provisions == 0U);

    address->value("192.168.1.30");
    receive->do_callback();
    CHECK(provisions == 0U);

    destination->value(std::filesystem::temp_directory_path().string().c_str());
    receive->do_callback();
    CHECK(provisions == 1U);

    // A failed provisioning attempt leaves the workspace idle and ready to try again with a
    // new provider rather than reusing a stale one.
    receive->do_callback();
    CHECK(provisions == 2U);
}
