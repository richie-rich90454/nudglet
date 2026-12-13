// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/text_secret_scrubber_workspace.h"

#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

TEST_CASE("Text Secret Scrubber desktop page separates source, findings, preview, and export") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::TextSecretScrubberWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    bool open_local_text = false;
    bool scan = false;
    bool cancel = false;
    bool export_new_file = false;
    bool findings_hide_matched_text = false;
    bool explicit_redacted_preview = false;
    bool source_not_modified = false;
    for (int index = 0; index < page->children(); ++index) {
        const Fl_Widget* child = page->child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        open_local_text = open_local_text || label == "Open local text…";
        scan = scan || label == "Find and redact preview";
        cancel = cancel || label == "Cancel";
        export_new_file = export_new_file || label == "Export redacted preview…";
        findings_hide_matched_text = findings_hide_matched_text ||
            label == "Findings — matched text is never shown";
        explicit_redacted_preview = explicit_redacted_preview ||
            label == "Redacted preview — all detected ranges appear as [REDACTED]";
        source_not_modified = source_not_modified ||
            label.find("source file is never modified") != std::string_view::npos;
    }

    CHECK(open_local_text);
    CHECK(scan);
    CHECK(cancel);
    CHECK(export_new_file);
    CHECK(findings_hide_matched_text);
    CHECK(explicit_redacted_preview);
    CHECK(source_not_modified);
}
