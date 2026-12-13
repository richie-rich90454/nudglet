// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/batch_action_queue.h"

#include <algorithm>
#include <array>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::batch_action_queue {

struct RegisteredAction {
    std::string_view label;
    std::string_view operation_id;
};

// This list is the application-level allowlist shown by the desktop workspace and
// used by both queue executors. Every entry runs a bounded local diagnostic on one file.
inline constexpr std::array<RegisteredAction, 18U> kRegisteredActions{{
    {"PDF Structure Doctor", "nudglet.capability.014"},
    {"PDF Font & Glyph Auditor", "nudglet.capability.018"},
    {"PDF Form & Annotation Doctor", "nudglet.capability.019"},
    {"PDF Submission Preflight", "nudglet.capability.020"},
    {"Image Metadata & Privacy Auditor", "nudglet.capability.021"},
    {"File Identity", "nudglet.capability.071"},
    {"Loudness & Clipping Auditor", "nudglet.capability.085"},
    {"Media Compatibility Doctor", "nudglet.capability.086"},
    {"AI Provenance Inspector", "nudglet.capability.024"},
    {"Image Color Profile Doctor", "nudglet.capability.025"},
    {"Image Format Compatibility Doctor", "nudglet.capability.027"},
    {"Animated Image Integrity Doctor", "nudglet.capability.028"},
    {"Unicode Detective", "nudglet.capability.031"},
    {"HAR Timeline Explorer", "nudglet.capability.067"},
    {"Archive Safety Preflight", "nudglet.capability.074"},
    {"Audio Silence & Gap Inspector", "nudglet.capability.084"},
    {"Corrupt Media Triage", "nudglet.capability.089"},
    {"Email Authentication Header Analyzer", "nudglet.capability.096"},
}};

[[nodiscard]] inline std::string batch_action_path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return {reinterpret_cast<const char*>(encoded.data()), encoded.size()};
}

// Return fixed argv vectors only. Queue data can supply file paths and the explicitly
// supported values below; it can never select a command, flag, script, or shell fragment.
[[nodiscard]] inline std::optional<std::vector<std::string>> registered_action_arguments(
    const diagnostics::BatchActionInvocation& invocation) {
    if (invocation.input_paths.size() != 1U) return std::nullopt;

    const auto input = batch_action_path_to_utf8(invocation.input_paths.front());
    const auto& options = invocation.options;
    const auto has_only = [&](std::initializer_list<std::string_view> allowed) {
        return std::all_of(options.begin(), options.end(), [&](const auto& entry) {
            return std::find(allowed.begin(), allowed.end(), entry.first) != allowed.end();
        });
    };
    std::vector<std::string> arguments;

    if (invocation.operation_id == "nudglet.capability.014") {
        if (!options.empty()) return std::nullopt;
        arguments = {"pdf", "inspect-structure", input};
    } else if (invocation.operation_id == "nudglet.capability.018") {
        if (!options.empty()) return std::nullopt;
        arguments = {"pdf", "audit-fonts", input};
    } else if (invocation.operation_id == "nudglet.capability.019") {
        if (!options.empty()) return std::nullopt;
        arguments = {"pdf", "audit-forms", input};
    } else if (invocation.operation_id == "nudglet.capability.020") {
        const auto profile = options.find("profile");
        if (options.size() != 1U || profile == options.end()) return std::nullopt;
        arguments = {"pdf", "submission-preflight", input, "--profile", profile->second};
    } else if (invocation.operation_id == "nudglet.capability.021") {
        if (!options.empty()) return std::nullopt;
        // metadata-audit always emits a JSON report; omitting every preview/write option
        // keeps the queue action strictly read-only.
        arguments = {"image", "metadata-audit", input};
    } else if (invocation.operation_id == "nudglet.capability.071") {
        if (!has_only({"declared_mime"})) return std::nullopt;
        arguments = {"file", "identify", input, "--json"};
        const auto mime = options.find("declared_mime");
        if (mime != options.end()) arguments.insert(arguments.end(), {"--mime", mime->second});
    } else if (invocation.operation_id == "nudglet.capability.085") {
        const auto layout = options.find("layout");
        const auto source = options.find("source");
        const auto format = options.find("sample_format");
        const auto rate = options.find("sample_rate");
        if (layout == options.end() || !has_only({"layout", "source", "sample_format", "sample_rate"}))
            return std::nullopt;
        const auto source_name = source == options.end() ? std::string_view("wave")
                                                         : std::string_view(source->second);
        if (source_name != "wave" && source_name != "raw") return std::nullopt;
        arguments = {"media", "loudness", input, "--layout", layout->second};
        if (source != options.end()) arguments.insert(arguments.end(), {"--source", source->second});
        if (source_name == "raw") {
            const auto expected_options = source == options.end() ? 3U : 4U;
            if (format == options.end() || rate == options.end() || options.size() != expected_options)
                return std::nullopt;
            arguments.insert(arguments.end(), {"--sample-format", format->second,
                                                "--sample-rate", rate->second});
        } else {
            const auto expected_options = source == options.end() ? 1U : 2U;
            if (format != options.end() || rate != options.end() || options.size() != expected_options)
                return std::nullopt;
        }
        arguments.emplace_back("--json");
    } else if (invocation.operation_id == "nudglet.capability.086") {
        const auto target = options.find("target");
        if (options.size() != 1U || target == options.end() ||
            (target->second != "mp4" && target->second != "webm")) return std::nullopt;
        arguments = {"media", "compatibility", input, "--target", target->second, "--json"};
    } else if (invocation.operation_id == "nudglet.capability.024") {
        if (!options.empty()) return std::nullopt;
        arguments = {"image", "provenance", input, "--json"};
    } else if (invocation.operation_id == "nudglet.capability.025") {
        if (!options.empty()) return std::nullopt;
        arguments = {"image", "color-profile", "inspect", input, "--json"};
    } else if (invocation.operation_id == "nudglet.capability.027") {
        if (!options.empty()) return std::nullopt;
        arguments = {"image", "compatibility", input, "--json"};
    } else if (invocation.operation_id == "nudglet.capability.028") {
        if (!options.empty()) return std::nullopt;
        arguments = {"image", "animation-integrity", input, "--json"};
    } else if (invocation.operation_id == "nudglet.capability.031") {
        if (!options.empty()) return std::nullopt;
        arguments = {"text", "unicode-detect", "--file", input, "--json"};
    } else if (invocation.operation_id == "nudglet.capability.067") {
        if (!options.empty()) return std::nullopt;
        arguments = {"project", "har-timeline", "--file", input, "--max-entries", "10000",
                     "--max-result-bytes", "4194304", "--json"};
    } else if (invocation.operation_id == "nudglet.capability.074") {
        if (!options.empty()) return std::nullopt;
        arguments = {"archive", "preflight", "--file", input, "--max-report-bytes", "4194304", "--json"};
    } else if (invocation.operation_id == "nudglet.capability.084") {
        if (!options.empty()) return std::nullopt;
        arguments = {"media", "audio-gaps", input, "--json"};
    } else if (invocation.operation_id == "nudglet.capability.089") {
        if (!options.empty()) return std::nullopt;
        arguments = {"media", "triage", input, "--json"};
    } else if (invocation.operation_id == "nudglet.capability.096") {
        if (!options.empty()) return std::nullopt;
        arguments = {"project", "email-auth", "--file", input, "--json"};
    } else {
        return std::nullopt;
    }
    return arguments;
}

} // namespace nudglet::batch_action_queue
