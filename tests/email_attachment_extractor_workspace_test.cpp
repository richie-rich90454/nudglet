// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/email_attachment_extractor_workspace.h"

#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

namespace {

[[nodiscard]] bool contains_label(const Fl_Group& group, std::string_view fragment) {
    for (int index = 0; index < group.children(); ++index) {
        const Fl_Widget* child = group.child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        if (label.find(fragment) != std::string_view::npos) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_label(*nested, fragment)) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("Email Attachment Extractor workspace discloses recursive traversal and byte caps") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::EmailAttachmentExtractorWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK(contains_label(*page, "Traverses attached multipart and forwarded email parts"));
    CHECK(contains_label(*page, "32 MiB per container / 256 MiB total"));
}
