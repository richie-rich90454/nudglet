// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/workflows/workflow_composer.h"

#include <string_view>
#include <vector>

namespace nudglet::workflow_adapters {

struct Definition {
    std::string_view id;
    std::string_view label;
    std::vector<workflows::WorkflowPortDefinition> inputs;
    std::vector<workflows::WorkflowPortDefinition> outputs;
};

// The desktop editor and CLI both use this single catalog so a workflow cannot be
// advertised by one interface but rejected by the other.
[[nodiscard]] inline const std::vector<Definition>& registered_adapters() {
    using workflows::WorkflowValueType;
    static const std::vector<Definition> adapters{
        {"nudglet.capability.021", "nudglet.capability.021 — Image Metadata & Privacy Auditor",
         {{"file", WorkflowValueType::file_path, true}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.025", "nudglet.capability.025 — ICC Color Profile Inspector",
         {{"file", WorkflowValueType::file_path, true}, {"expected_space", WorkflowValueType::text, false}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.027", "nudglet.capability.027 — Image Format Compatibility Doctor",
         {{"file", WorkflowValueType::file_path, true}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.028", "nudglet.capability.028 — Animated Image Integrity",
         {{"file", WorkflowValueType::file_path, true}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.014", "nudglet.capability.014 — PDF structure inspection",
         {{"file", WorkflowValueType::file_path, true}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.018", "nudglet.capability.018 — PDF font audit",
         {{"file", WorkflowValueType::file_path, true}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.019", "nudglet.capability.019 — PDF form audit",
         {{"file", WorkflowValueType::file_path, true}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.020", "nudglet.capability.020 — PDF submission preflight",
         {{"file", WorkflowValueType::file_path, true}, {"profile", WorkflowValueType::file_path, true}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.071", "nudglet.capability.071 — File type identification",
         {{"file", WorkflowValueType::file_path, true}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.061", "nudglet.capability.061 — Link Rescue",
         {{"url", WorkflowValueType::text, true}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.064", "nudglet.capability.064 — Batch Link Extractor & Deduplicator",
         {{"file", WorkflowValueType::file_path, true}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.067", "nudglet.capability.067 — HAR Timeline Explorer",
         {{"file", WorkflowValueType::file_path, true}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.070", "nudglet.capability.070 — URL Query Inspector & Diff",
         {{"url", WorkflowValueType::text, true}, {"compare_url", WorkflowValueType::text, false}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.072", "nudglet.capability.072 — File & Folder Content Diff",
         {{"left_directory", WorkflowValueType::file_path, true},
          {"right_directory", WorkflowValueType::file_path, true}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.077", "nudglet.capability.077 — Exact Duplicate Finder",
         {{"directory", WorkflowValueType::file_path, true}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.076", "nudglet.capability.076 — Filename Portability & Collision Preview",
         {{"directory", WorkflowValueType::file_path, true}, {"target", WorkflowValueType::text, false}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.080", "nudglet.capability.080 — Folder Snapshot",
         {{"directory", WorkflowValueType::file_path, true}, {"sha256", WorkflowValueType::boolean, false}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.085", "nudglet.capability.085 — Loudness & Clipping Auditor",
         {{"file", WorkflowValueType::file_path, true}, {"source", WorkflowValueType::text, false},
          {"layout", WorkflowValueType::text, false}, {"sample_format", WorkflowValueType::text, false},
          {"sample_rate", WorkflowValueType::number, false}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.086", "nudglet.capability.086 — Media Compatibility Doctor",
         {{"file", WorkflowValueType::file_path, true}, {"target", WorkflowValueType::text, false}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.082", "nudglet.capability.082 — Subtitle Synchronizer",
         {{"file", WorkflowValueType::file_path, true}, {"format", WorkflowValueType::text, false},
          {"offset_ms", WorkflowValueType::number, false}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.083", "nudglet.capability.083 — Subtitle Encoding & Format Repair",
         {{"file", WorkflowValueType::file_path, true}, {"format", WorkflowValueType::text, false},
          {"encoding", WorkflowValueType::text, false}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.088", "nudglet.capability.088 — Media Metadata Privacy Review",
         {{"file", WorkflowValueType::file_path, true}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.089", "nudglet.capability.089 — Corrupt Media Triage",
         {{"file", WorkflowValueType::file_path, true}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}},
        {"nudglet.capability.096", "nudglet.capability.096 — Email Authentication Header Analyzer",
         {{"file", WorkflowValueType::file_path, true}},
         {{"report_json", WorkflowValueType::text, true}, {"exit_code", WorkflowValueType::number, true}}}};
    return adapters;
}

} // namespace nudglet::workflow_adapters
