// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/csv_locale_normalizer_workspace.h"

#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

TEST_CASE("CSV Locale Normalizer desktop page exposes bounded review and safe export controls") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::CsvLocaleNormalizerWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    bool open_csv = false;
    bool analyze = false;
    bool cancel = false;
    bool export_new_file = false;
    bool row_candidates = false;
    bool findings = false;
    bool candidate_preview = false;
    bool identifiers_require_explicit_opt_in = false;
    bool source_preserved = false;
    for (int index = 0; index < page->children(); ++index) {
        const Fl_Widget* child = page->child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        open_csv = open_csv || label == "Open local CSV…";
        analyze = analyze || label == "Build normalization preview";
        cancel = cancel || label == "Cancel";
        export_new_file = export_new_file || label == "Export preview as new file…";
        row_candidates = row_candidates || label == "Logical rows and candidate status";
        findings = findings || label == "Validation and anomaly findings";
        candidate_preview = candidate_preview ||
            label == "Combined normalization candidate — unchanged rows and source bytes are preserved";
        identifiers_require_explicit_opt_in = identifiers_require_explicit_opt_in ||
            label.find("allow conversion for that number column") != std::string_view::npos;
        source_preserved = source_preserved || label.find("source is never modified") != std::string_view::npos;
    }

    CHECK(open_csv);
    CHECK(analyze);
    CHECK(cancel);
    CHECK(export_new_file);
    CHECK(row_candidates);
    CHECK(findings);
    CHECK(candidate_preview);
    CHECK(identifiers_require_explicit_opt_in);
    CHECK(source_preserved);
}
