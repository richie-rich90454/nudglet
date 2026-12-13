// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/cross_device_handoff_workspace.h"

#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <optional>
#include <string>
#include <string_view>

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

} // namespace

TEST_CASE("Cross-Device Handoff explicitly imports dashboard results and clipboard text into review") {
    Fl_Tabs parent_tabs(0, 0, 1280, 920);
    std::string latest_result(64U * 1024U + 1U, 'x');
    std::size_t capture_calls{};
    nudglet::desktop::CrossDeviceHandoffWorkspace workspace(
        parent_tabs, nullptr, nullptr, [&]() -> std::optional<std::string> {
            ++capture_calls;
            return latest_result;
        });

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    auto* paste = find_widget<Fl_Button>(*page, "Paste into typed content");
    auto* add_dashboard = find_widget<Fl_Button>(*page, "Add latest dashboard result to review");
    auto* typed_content = find_widget<Fl_Multiline_Input>(*page, "Text, URL, or JSON content");
    auto* drafts = find_widget<Fl_Hold_Browser>(*page, "Selected items");
    auto* preview = find_widget<Fl_Multiline_Input>(*page, "Review selected item");
    auto* send_consent = find_widget<Fl_Check_Button>(
        *page, "I reviewed the exact selected content, names, privacy labels, and sizes; send this selection once.");
    auto* send = find_widget<Fl_Button>(*page, "Pair and send");
    REQUIRE(paste != nullptr);
    REQUIRE(add_dashboard != nullptr);
    REQUIRE(typed_content != nullptr);
    REQUIRE(drafts != nullptr);
    REQUIRE(preview != nullptr);
    REQUIRE(send_consent != nullptr);
    REQUIRE(send != nullptr);

    CHECK(find_widget<Fl_Widget>(*page, "Privacy class") != nullptr);
    CHECK(find_widget<Fl_Widget>(*page,
        "Privacy: direct numeric-address transfer only (private IPv4, IPv6 ULA, or scoped link-local); no DNS, proxy, relay, or cloud. Clipboard text is pasted only into the typed-content editor on request. The injected latest dashboard result is captured only when explicitly added as a reviewable JSON draft. Both sources stay local until reviewed and separately approved for sending. Firewall policy can block LAN connections, and selected files may reside on mounted network storage. Received content is saved without overwriting, verified, and never opened or executed.") != nullptr);

    // Oversize captures are rejected before they can become an item.
    add_dashboard->do_callback();
    CHECK(capture_calls == 1U);
    CHECK(drafts->size() == 0);

    latest_result = "Dashboard \"summary\"\nready — local only";
    add_dashboard->do_callback();
    CHECK(capture_calls == 2U);
    REQUIRE(drafts->size() == 1);
    drafts->value(1);
    drafts->do_callback();
    const std::string_view reviewed = preview->value() == nullptr ? "" : preview->value();
    CHECK(reviewed.find("Type: operation result") != std::string_view::npos);
    CHECK(reviewed.find("Latest dashboard result") != std::string_view::npos);
    CHECK(reviewed.find(R"("source":"latest_dashboard_result")") != std::string_view::npos);
    CHECK(reviewed.find(R"(Dashboard \"summary\"\nready)") != std::string_view::npos);
    CHECK(send_consent->value() == 0);
    CHECK_FALSE(send->active());

    // Queue admission remains explicit and bounded at the existing 32-item limit.
    for (std::size_t index = 1U; index < 32U; ++index) add_dashboard->do_callback();
    CHECK(drafts->size() == 32);
    add_dashboard->do_callback();
    CHECK(drafts->size() == 32);
    CHECK(send_consent->value() == 0);
    CHECK_FALSE(send->active());
    CHECK(typed_content->value() != nullptr);
}
