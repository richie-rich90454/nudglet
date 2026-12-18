// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/workflow_composer_workspace.h"
#include "app/workflow_composer_adapters.h"

#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string_view>
#include <vector>

namespace {

void collect_widgets(const Fl_Group& group, std::vector<const Fl_Widget*>& widgets) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (child == nullptr) continue;
        widgets.push_back(child);
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child)) collect_widgets(*nested, widgets);
    }
}

[[nodiscard]] bool has_label(const std::vector<const Fl_Widget*>& widgets, std::string_view expected) {
    const auto matches = [expected](const char* label) {
        return label != nullptr && std::string_view(label).find(expected) != std::string_view::npos;
    };
    for (const auto* widget : widgets) {
        if (matches(widget->label())) return true;
        // Adapter labels live in the registered-operation choice's menu, which is
        // not part of the widget tree, so inspect its items explicitly.
        if (const auto* choice = dynamic_cast<const Fl_Choice*>(widget)) {
            for (int item = 0; item < choice->size(); ++item) {
                if (matches(choice->text(item))) return true;
            }
        }
    }
    return false;
}

} // namespace

TEST_CASE("Workflow Composer exposes local persistent catalog actions and replacement semantics") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::WorkflowComposerWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    std::vector<const Fl_Widget*> widgets;
    collect_widgets(*page, widgets);

    CHECK(has_label(widgets, "Catalog list"));
    CHECK(has_label(widgets, "Catalog save"));
    CHECK(has_label(widgets, "Catalog load"));
    CHECK(has_label(widgets, "Catalog remove"));
    CHECK(has_label(widgets, "private per-user catalog"));
    CHECK(has_label(widgets, "replacing a matching template asks first"));
    CHECK(has_label(widgets, "021 — Image Metadata & Privacy Auditor"));
    CHECK(has_label(widgets, "025 — ICC Color Profile Inspector"));
    CHECK(has_label(widgets, "027 — Image Format Compatibility Doctor"));
    CHECK(has_label(widgets, "028 — Animated Image Integrity"));
    CHECK(has_label(widgets, "061 — Link Rescue"));
    CHECK(has_label(widgets, "064 — Batch Link Extractor & Deduplicator"));
    CHECK(has_label(widgets, "067 — HAR Timeline Explorer"));
    CHECK(has_label(widgets, "070 — URL Query Inspector & Diff"));
    CHECK(has_label(widgets, "072 — File & Folder Content Diff"));
    CHECK(has_label(widgets, "077 — Exact Duplicate Finder"));
    CHECK(has_label(widgets, "076 — Filename Portability & Collision Preview"));
    CHECK(has_label(widgets, "080 — Folder Snapshot"));
    CHECK(has_label(widgets, "085 — Loudness & Clipping Auditor"));
    CHECK(has_label(widgets, "086 — Media Compatibility Doctor"));
    CHECK(has_label(widgets, "082 — Subtitle Synchronizer"));
    CHECK(has_label(widgets, "083 — Subtitle Encoding & Format Repair"));
    CHECK(has_label(widgets, "088 — Media Metadata Privacy Review"));
    CHECK(has_label(widgets, "089 — Corrupt Media Triage"));
    CHECK(has_label(widgets, "096 — Email Authentication Header Analyzer"));
}

TEST_CASE("native Workflow Composer advertises the shared typed read-only adapter catalog") {
    using nudglet::workflows::WorkflowValueType;
    const auto& adapters = nudglet::workflow_adapters::registered_adapters();
    REQUIRE(adapters.size() == 35U);

    const auto find_adapter = [&](std::string_view id) -> const nudglet::workflow_adapters::Definition* {
        const auto found = std::find_if(adapters.begin(), adapters.end(), [id](const auto& adapter) {
            return adapter.id == id;
        });
        return found == adapters.end() ? nullptr : &*found;
    };
    const auto has_port = [](const auto& ports, std::string_view name, WorkflowValueType type, bool required) {
        return std::any_of(ports.begin(), ports.end(), [&](const auto& port) {
            return port.name == name && port.type == type && port.required == required;
        });
    };

    for (const auto id : {"nudglet.capability.021", "nudglet.capability.025",
                          "nudglet.capability.027", "nudglet.capability.028"}) {
        const auto* adapter = find_adapter(id);
        REQUIRE(adapter != nullptr);
        CHECK(has_port(adapter->inputs, "file", WorkflowValueType::file_path, true));
        CHECK(has_port(adapter->outputs, "report_json", WorkflowValueType::text, true));
        CHECK(has_port(adapter->outputs, "exit_code", WorkflowValueType::number, true));
    }
    const auto* icc_inspector = find_adapter("nudglet.capability.025");
    REQUIRE(icc_inspector != nullptr);
    CHECK(has_port(icc_inspector->inputs, "expected_space", WorkflowValueType::text, false));

    for (const auto id : {"nudglet.capability.085", "nudglet.capability.086", "nudglet.capability.089",
                          "nudglet.capability.096"}) {
        const auto* adapter = find_adapter(id);
        REQUIRE(adapter != nullptr);
        CHECK(has_port(adapter->inputs, "file", WorkflowValueType::file_path, true));
        CHECK(has_port(adapter->outputs, "report_json", WorkflowValueType::text, true));
        CHECK(has_port(adapter->outputs, "exit_code", WorkflowValueType::number, true));
    }

    const auto* loudness = find_adapter("nudglet.capability.085");
    REQUIRE(loudness != nullptr);
    CHECK(has_port(loudness->inputs, "source", WorkflowValueType::text, false));
    CHECK(has_port(loudness->inputs, "layout", WorkflowValueType::text, false));
    CHECK(has_port(loudness->inputs, "sample_format", WorkflowValueType::text, false));
    CHECK(has_port(loudness->inputs, "sample_rate", WorkflowValueType::number, false));

    const auto* compatibility = find_adapter("nudglet.capability.086");
    REQUIRE(compatibility != nullptr);
    CHECK(has_port(compatibility->inputs, "target", WorkflowValueType::text, false));

    const auto* link_rescue = find_adapter("nudglet.capability.061");
    REQUIRE(link_rescue != nullptr);
    CHECK(has_port(link_rescue->inputs, "url", WorkflowValueType::text, true));
    const auto* link_extractor = find_adapter("nudglet.capability.064");
    REQUIRE(link_extractor != nullptr);
    CHECK(has_port(link_extractor->inputs, "file", WorkflowValueType::file_path, true));
    const auto* har_timeline = find_adapter("nudglet.capability.067");
    REQUIRE(har_timeline != nullptr);
    CHECK(has_port(har_timeline->inputs, "file", WorkflowValueType::file_path, true));
    const auto* query_inspector = find_adapter("nudglet.capability.070");
    REQUIRE(query_inspector != nullptr);
    CHECK(has_port(query_inspector->inputs, "url", WorkflowValueType::text, true));
    CHECK(has_port(query_inspector->inputs, "compare_url", WorkflowValueType::text, false));
    const auto* file_diff = find_adapter("nudglet.capability.072");
    REQUIRE(file_diff != nullptr);
    CHECK(has_port(file_diff->inputs, "left_directory", WorkflowValueType::file_path, true));
    CHECK(has_port(file_diff->inputs, "right_directory", WorkflowValueType::file_path, true));
    const auto* exact_duplicates = find_adapter("nudglet.capability.077");
    REQUIRE(exact_duplicates != nullptr);
    CHECK(has_port(exact_duplicates->inputs, "directory", WorkflowValueType::file_path, true));
    for (const auto* adapter : {link_rescue, link_extractor, har_timeline, file_diff, exact_duplicates}) {
        CHECK(has_port(adapter->outputs, "report_json", WorkflowValueType::text, true));
        CHECK(has_port(adapter->outputs, "exit_code", WorkflowValueType::number, true));
    }

    const auto* filename_portability = find_adapter("nudglet.capability.076");
    REQUIRE(filename_portability != nullptr);
    CHECK(has_port(filename_portability->inputs, "directory", WorkflowValueType::file_path, true));
    CHECK(has_port(filename_portability->inputs, "target", WorkflowValueType::text, false));
    const auto* folder_snapshot = find_adapter("nudglet.capability.080");
    REQUIRE(folder_snapshot != nullptr);
    CHECK(has_port(folder_snapshot->inputs, "directory", WorkflowValueType::file_path, true));
    CHECK(has_port(folder_snapshot->inputs, "sha256", WorkflowValueType::boolean, false));
    const auto* subtitle_sync = find_adapter("nudglet.capability.082");
    REQUIRE(subtitle_sync != nullptr);
    CHECK(has_port(subtitle_sync->inputs, "file", WorkflowValueType::file_path, true));
    CHECK(has_port(subtitle_sync->inputs, "format", WorkflowValueType::text, false));
    CHECK(has_port(subtitle_sync->inputs, "offset_ms", WorkflowValueType::number, false));
    const auto* subtitle_repair = find_adapter("nudglet.capability.083");
    REQUIRE(subtitle_repair != nullptr);
    CHECK(has_port(subtitle_repair->inputs, "file", WorkflowValueType::file_path, true));
    CHECK(has_port(subtitle_repair->inputs, "format", WorkflowValueType::text, false));
    CHECK(has_port(subtitle_repair->inputs, "encoding", WorkflowValueType::text, false));
    const auto* metadata_privacy = find_adapter("nudglet.capability.088");
    REQUIRE(metadata_privacy != nullptr);
    CHECK(has_port(metadata_privacy->inputs, "file", WorkflowValueType::file_path, true));
    for (const auto* adapter : {filename_portability, folder_snapshot, subtitle_sync,
                                subtitle_repair, metadata_privacy}) {
        CHECK(has_port(adapter->outputs, "report_json", WorkflowValueType::text, true));
        CHECK(has_port(adapter->outputs, "exit_code", WorkflowValueType::number, true));
    }
}
