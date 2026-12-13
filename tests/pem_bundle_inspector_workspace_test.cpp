// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/pem_bundle_inspector_workspace.h"

#include <FL/Fl_Button.H>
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
        if (label_of(*child).find(expected) != std::string_view::npos) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_label(*nested, expected)) {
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

TEST_CASE("PEM bundle desktop workspace exposes bounded local review and safe key handling") {
    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::PemBundleInspectorWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "PEM & Certificate Bundle Inspector"));
    CHECK(contains_label(*page, "Selected PEM files"));
    CHECK(contains_label(*page, "Choose PEM files…"));
    CHECK(contains_label(*page, "Inspect selected"));
    CHECK(contains_label(*page, "Cancel"));
    CHECK(contains_label(*page, "Clear"));
    CHECK(contains_label(*page, "Paged results"));
    CHECK(contains_label(*page, "Selected item details"));
    CHECK(contains_label(*page, "Only key type, size, or curve OID is reported"));
    CHECK(contains_label(*page, "temporary decoded bytes are wiped"));
    CHECK(contains_label(*page, "Encrypted and OpenSSH keys remain unsupported"));
    CHECK(contains_label(*page, "not signature, trust, hostname, or revocation validation"));

    const auto* inspect = find_label(*page, "Inspect selected");
    REQUIRE(inspect != nullptr);
    CHECK(dynamic_cast<const Fl_Button*>(inspect) != nullptr);
    CHECK_FALSE(inspect->active());
}
