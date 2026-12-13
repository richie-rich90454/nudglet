// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/local_network_drop_workspace.h"

#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

namespace {

template <typename WidgetType>
[[nodiscard]] WidgetType* find_widget(Fl_Group& group, std::string_view label,
                                      std::string_view tooltip = {}) {
    for (int index = 0; index < group.children(); ++index) {
        Fl_Widget* child = group.child(index);
        const std::string_view child_label = child->label() == nullptr ? "" : child->label();
        const std::string_view child_tooltip = child->tooltip() == nullptr ? "" : child->tooltip();
        if ((label.empty() || child_label == label) &&
            (tooltip.empty() || child_tooltip == tooltip)) {
            if (auto* match = dynamic_cast<WidgetType*>(child); match != nullptr) return match;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* match = find_widget<WidgetType>(*nested, label, tooltip); match != nullptr) return match;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("Local Network Drop discovers host candidates and preserves a manual endpoint override") {
    Fl_Tabs parent_tabs(0, 0, 1280, 920);
    nudglet::desktop::LocalNetworkDropWorkspace workspace(parent_tabs);

    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    auto* address = find_widget<Fl_Input>(*page, {},
        "This field remains editable as an explicit override. Discovery lists only up, non-loopback private numeric addresses.");
    auto* candidates = find_widget<Fl_Choice>(*page, "Available local addresses");
    auto* refresh = find_widget<Fl_Button>(*page, "Refresh IPs");
    REQUIRE(address != nullptr);
    REQUIRE(candidates != nullptr);
    REQUIRE(refresh != nullptr);

    address->value("192.168.44.8");
    refresh->do_callback();
    CHECK(std::string_view(address->value() == nullptr ? "" : address->value()) == "192.168.44.8");
    CHECK(candidates->size() >= 1);
}
