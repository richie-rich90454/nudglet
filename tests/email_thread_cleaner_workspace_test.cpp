// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/email_thread_cleaner_workspace.h"

#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

TEST_CASE("Email Thread Cleaner workspace provides source-preserving review and export controls") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::EmailThreadCleanerWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    bool open_source = false;
    bool create_preview = false;
    bool cancel = false;
    bool copy_preview = false;
    bool save_new_file = false;
    bool unchanged_source = false;
    bool reveal_excerpt = false;
    bool hide_excerpt = false;
    bool excerpt_hidden_by_default = false;
    bool excerpt_is_read_only = false;
    for (int index = 0; index < page->children(); ++index) {
        const Fl_Widget* child = page->child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        open_source = open_source || label == "Open text";
        create_preview = create_preview || label == "Clean preview";
        cancel = cancel || label == "Cancel";
        copy_preview = copy_preview || label == "Copy preview";
        save_new_file = save_new_file || label == "Save new file";
        unchanged_source = unchanged_source || label.find("source is never changed") != std::string_view::npos;
        reveal_excerpt = reveal_excerpt || label == "Reveal excerpt";
        hide_excerpt = hide_excerpt || label == "Hide excerpt";
        if (const auto* input = dynamic_cast<const Fl_Multiline_Input*>(child);
            input != nullptr && input->readonly() != 0) {
            excerpt_is_read_only = true;
            const std::string_view value = input->value() == nullptr ? "" : input->value();
            excerpt_hidden_by_default = excerpt_hidden_by_default ||
                                       value.find("stays hidden") != std::string_view::npos;
        }
    }

    CHECK(open_source);
    CHECK(create_preview);
    CHECK(cancel);
    CHECK(copy_preview);
    CHECK(save_new_file);
    CHECK(unchanged_source);
    CHECK(reveal_excerpt);
    CHECK(hide_excerpt);
    CHECK(excerpt_is_read_only);
    CHECK(excerpt_hidden_by_default);
}
