// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/terminology_auditor_workspace.h"

#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

TEST_CASE("Terminology Auditor desktop workspace exposes local text and glossary review") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::TerminologyAuditorWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    bool title = false;
    bool open_text = false;
    bool open_glossary = false;
    bool audit_locally = false;
    bool cancel = false;
    bool source = false;
    bool glossary = false;
    bool findings = false;
    bool local_privacy_disclosure = false;
    for (int index = 0; index < page->children(); ++index) {
        const Fl_Widget* child = page->child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        title = title || label == "Terminology Consistency Auditor";
        open_text = open_text || label == "Open text";
        open_glossary = open_glossary || label == "Open glossary";
        audit_locally = audit_locally || label == "Audit locally";
        cancel = cancel || label == "Cancel";
        source = source || label == "Document text — edited locally";
        glossary = glossary || label == "User glossary — JSON";
        findings = findings || label == "Findings — select one to inspect its source context";
        local_privacy_disclosure = local_privacy_disclosure ||
            label.find("does not edit or upload the document") != std::string_view::npos;
    }

    CHECK(title);
    CHECK(open_text);
    CHECK(open_glossary);
    CHECK(audit_locally);
    CHECK(cancel);
    CHECK(source);
    CHECK(glossary);
    CHECK(findings);
    CHECK(local_privacy_disclosure);
}
