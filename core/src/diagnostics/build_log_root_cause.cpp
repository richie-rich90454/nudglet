// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/build_log_root_cause.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

struct Cancelled final {};

struct Classification {
    BuildLogDiagnosticKind kind{BuildLogDiagnosticKind::unclassified_error};
    BuildLogTool tool{BuildLogTool::unknown};
    BuildLogCandidateConfidence confidence{BuildLogCandidateConfidence::heuristic};
    bool warning{};
    bool cascade_summary{};
};

struct ParsedLocation {
    std::string_view path;
    std::size_t line{};
    std::optional<std::size_t> column;
};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] bool is_ascii_digit(char value) noexcept { return value >= '0' && value <= '9'; }

[[nodiscard]] bool is_ascii_alpha(char value) noexcept {
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
}

[[nodiscard]] char ascii_lower(char value) noexcept {
    return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
}

[[nodiscard]] std::string_view trim(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t' || value.front() == '\r' ||
                              value.front() == '\n')) {
        value.remove_prefix(1U);
    }
    while (!value.empty() &&
           (value.back() == ' ' || value.back() == '\t' || value.back() == '\r' || value.back() == '\n')) {
        value.remove_suffix(1U);
    }
    return value;
}

[[nodiscard]] bool contains(std::string_view text, std::string_view needle) noexcept {
    return text.find(needle) != std::string_view::npos;
}

[[nodiscard]] bool contains_any(std::string_view text, std::span<const std::string_view> needles) noexcept {
    return std::any_of(needles.begin(), needles.end(),
                       [text](std::string_view needle) { return contains(text, needle); });
}

[[nodiscard]] std::string lowercase_ascii(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (const char value : text) {
        result.push_back(ascii_lower(value));
    }
    return result;
}

[[nodiscard]] std::string strip_terminal_escapes(std::string_view line) {
    std::string result;
    result.reserve(line.size());
    for (std::size_t index = 0U; index < line.size();) {
        if (static_cast<unsigned char>(line[index]) != 0x1BU) {
            result.push_back(line[index]);
            ++index;
            continue;
        }

        ++index;
        if (index == line.size()) {
            break;
        }
        const char introducer = line[index++];
        if (introducer == '[') {
            while (index < line.size()) {
                const auto byte = static_cast<unsigned char>(line[index++]);
                if (byte >= 0x40U && byte <= 0x7EU) {
                    break;
                }
            }
        } else if (introducer == ']') {
            while (index < line.size()) {
                if (static_cast<unsigned char>(line[index]) == 0x07U) {
                    ++index;
                    break;
                }
                if (static_cast<unsigned char>(line[index]) == 0x1BU && index + 1U < line.size() &&
                    line[index + 1U] == '\\') {
                    index += 2U;
                    break;
                }
                ++index;
            }
        }
    }
    return result;
}

[[nodiscard]] std::optional<std::string> extract_code(std::string_view line) {
    const auto matches_code = [line](std::size_t start, std::string_view prefix, std::size_t minimum_digits,
                                     std::size_t maximum_digits) -> std::optional<std::string> {
        if (start > line.size() || prefix.size() > line.size() - start ||
            line.substr(start, prefix.size()) != prefix) {
            return std::nullopt;
        }
        const std::size_t digits_start = start + prefix.size();
        std::size_t end = digits_start;
        while (end < line.size() && is_ascii_digit(line[end]) && end - digits_start <= maximum_digits) {
            ++end;
        }
        const std::size_t count = end - digits_start;
        if (count < minimum_digits || count > maximum_digits ||
            (start > 0U && (is_ascii_alpha(line[start - 1U]) || is_ascii_digit(line[start - 1U]) ||
                            line[start - 1U] == '_')) ||
            (end < line.size() &&
             (is_ascii_alpha(line[end]) || is_ascii_digit(line[end]) || line[end] == '_'))) {
            return std::nullopt;
        }
        std::string code;
        code.reserve(prefix.size() + count);
        for (const char value : prefix) {
            code.push_back(static_cast<char>(value >= 'a' && value <= 'z' ? value - ('a' - 'A') : value));
        }
        for (std::size_t index = digits_start; index < end; ++index) {
            code.push_back(line[index]);
        }
        return code;
    };

    for (std::size_t index = 0U; index < line.size(); ++index) {
        if (line[index] == 'C' && index + 1U < line.size() && line.substr(index, 2U) == "CS") {
            if (auto code = matches_code(index, "CS", 4U, 4U)) {
                return code;
            }
        } else if (line[index] == 'C') {
            if (auto code = matches_code(index, "C", 4U, 4U)) {
                return code;
            }
        } else if (line[index] == 'L' && index + 2U < line.size() && line.substr(index, 3U) == "LNK") {
            if (auto code = matches_code(index, "LNK", 4U, 4U)) {
                return code;
            }
        } else if (line[index] == 'E') {
            if (auto code = matches_code(index, "E", 4U, 4U)) {
                return code;
            }
        }
    }
    return std::nullopt;
}

[[nodiscard]] bool is_error_line(std::string_view line) noexcept {
    constexpr std::array<std::string_view, 24> markers{"error:",
                                                       "error ",
                                                       "fatal error",
                                                       "fatal:",
                                                       "undefined reference",
                                                       "undefined symbol",
                                                       "unresolved external symbol",
                                                       "cannot find -l",
                                                       "cannot find library",
                                                       "library not found",
                                                       "ld: cannot find",
                                                       "collect2: error",
                                                       "undefined:",
                                                       "no rule to make target",
                                                       "cmake error",
                                                       "configure error",
                                                       "configuration failed",
                                                       "cannot find package",
                                                       "no required module provides package",
                                                       "could not resolve dependencies",
                                                       "failed to resolve dependency",
                                                       "module not found",
                                                       "cannot find module",
                                                       "package not found"};
    return contains_any(line, markers) || line.starts_with("error[") || line.starts_with("error:") ||
           line.starts_with("fatal error") ||
           (contains(line, "package ") && contains(line, " does not exist"));
}

[[nodiscard]] bool is_warning_line(std::string_view line) noexcept {
    return contains(line, "warning:") || contains(line, "warning ") || line.starts_with("warning[");
}

[[nodiscard]] BuildLogTool identify_tool(std::string_view line) noexcept {
    if (contains(line, "clang")) {
        return BuildLogTool::clang;
    }
    if (contains(line, "gcc") || contains(line, "g++") || contains(line, "cc1plus")) {
        return BuildLogTool::gcc;
    }
    if (contains(line, "rustc") || line.starts_with("error[e")) {
        return BuildLogTool::rustc;
    }
    if (contains(line, "cl.exe") || contains(line, "msvc") || contains(line, ": error c") ||
        contains(line, ": warning c") || contains(line, ": fatal error c")) {
        return BuildLogTool::msvc;
    }
    if (contains(line, "linker") || contains(line, "ld:") || contains(line, "lld:") ||
        contains(line, "collect2:") || contains(line, "link.exe") || contains(line, "undefined reference") ||
        contains(line, "unresolved external")) {
        return BuildLogTool::linker;
    }
    if (contains(line, "cmake")) {
        return BuildLogTool::cmake;
    }
    if (contains(line, "ninja")) {
        return BuildLogTool::ninja;
    }
    if (contains(line, "make:") || line.starts_with("make ") || contains(line, "gmake")) {
        return BuildLogTool::make;
    }
    return BuildLogTool::unknown;
}

[[nodiscard]] Classification classify(std::string_view line) noexcept {
    Classification result;
    result.tool = identify_tool(line);

    constexpr std::array<std::string_view, 25> missing_markers{"no such file or directory",
                                                               "file not found",
                                                               "cannot open include file",
                                                               "cannot open source file",
                                                               "can't find crate",
                                                               "cannot find crate",
                                                               "could not find crate",
                                                               "no module named",
                                                               "module not found",
                                                               "cannot find module",
                                                               "cannot find module providing package",
                                                               "no matching package named",
                                                               "no rule to make target",
                                                               "could not find a package configuration file",
                                                               "unable to find package",
                                                               "package not found",
                                                               "cannot find package",
                                                               "no required module provides package",
                                                               "could not resolve dependencies",
                                                               "failed to resolve dependency",
                                                               "cannot find -l",
                                                               "cannot find library",
                                                               "library not found",
                                                               "ld: cannot find",
                                                               "lnk1104"};
    constexpr std::array<std::string_view, 14> mismatch_markers{"compiler is too old",
                                                                "compiler version is too old",
                                                                "requires a newer compiler",
                                                                "requires compiler version",
                                                                "unsupported option",
                                                                "unrecognized command-line option",
                                                                "unknown argument",
                                                                "not supported by this compiler",
                                                                "unsupported compiler version",
                                                                "compiler does not support",
                                                                "invalid value for -std",
                                                                "unsupported language standard",
                                                                "requires gcc",
                                                                "requires clang"};
    constexpr std::array<std::string_view, 12> linker_markers{"undefined reference",
                                                              "undefined symbol",
                                                              "unresolved external symbol",
                                                              "cannot find -l",
                                                              "cannot find library",
                                                              "library not found",
                                                              "ld: cannot find",
                                                              "collect2: error",
                                                              "linker command failed",
                                                              "link.exe",
                                                              "lld: error",
                                                              "fatal error lnk"};
    constexpr std::array<std::string_view, 10> configuration_markers{
        "cmake error",
        "configure error",
        "configuration failed",
        "failed to configure",
        "could not find a package configuration file",
        "could not find cmake",
        "c compiler identification is unknown",
        "cxx compiler identification is unknown",
        "project() command is not scriptable",
        "no cmake_cxx_compiler"};
    constexpr std::array<std::string_view, 12> build_failure_markers{"ninja: build stopped",
                                                                     "ninja: error",
                                                                     "make: ***",
                                                                     "gmake: ***",
                                                                     "build failed",
                                                                     "build stopped",
                                                                     "subcommand failed",
                                                                     "error msb",
                                                                     "msbuild failed",
                                                                     "build has failed",
                                                                     "compilation terminated",
                                                                     "fatal error: compilation terminated"};

    const bool error_line = is_error_line(line);
    const bool build_failure_line = contains_any(line, build_failure_markers);
    if (!error_line && !is_warning_line(line) && !build_failure_line) {
        return result;
    }
    result.warning = !error_line && is_warning_line(line);
    if (result.warning) {
        result.kind = BuildLogDiagnosticKind::warning;
        return result;
    }

    if (contains_any(line, mismatch_markers)) {
        result.kind = BuildLogDiagnosticKind::compiler_mismatch;
        result.confidence = BuildLogCandidateConfidence::strong_signal;
        return result;
    }
    if (contains_any(line, missing_markers) ||
        (contains(line, "package ") && contains(line, " does not exist"))) {
        result.kind = BuildLogDiagnosticKind::missing_dependency;
        result.confidence = BuildLogCandidateConfidence::strong_signal;
        constexpr std::array<std::string_view, 5> missing_library_markers{
            "cannot find -l", "cannot find library", "library not found", "ld: cannot find", "lnk1104"};
        if (contains_any(line, missing_library_markers)) {
            result.tool = BuildLogTool::linker;
        }
        return result;
    }
    if (contains_any(line, linker_markers)) {
        result.kind = BuildLogDiagnosticKind::linker_failure;
        result.tool = BuildLogTool::linker;
        return result;
    }
    if (contains_any(line, configuration_markers)) {
        result.kind = BuildLogDiagnosticKind::configuration_error;
        if (contains(line, "cmake")) {
            result.tool = BuildLogTool::cmake;
        }
        return result;
    }
    if (contains_any(line, build_failure_markers)) {
        result.kind = BuildLogDiagnosticKind::build_system_error;
        result.cascade_summary = true;
        return result;
    }
    if (error_line) {
        result.kind = line.starts_with("error:") && result.tool == BuildLogTool::unknown
                          ? BuildLogDiagnosticKind::unclassified_error
                          : BuildLogDiagnosticKind::compiler_error;
    }
    return result;
}

[[nodiscard]] std::string_view summary_for(BuildLogDiagnosticKind kind) noexcept {
    switch (kind) {
    case BuildLogDiagnosticKind::missing_dependency:
        return "A required header, module, crate, package, library, or build target is unavailable.";
    case BuildLogDiagnosticKind::compiler_mismatch:
        return "The selected compiler or compiler option appears incompatible with this build.";
    case BuildLogDiagnosticKind::linker_failure:
        return "The linker could not resolve a symbol or library.";
    case BuildLogDiagnosticKind::configuration_error:
        return "The build configuration or compiler setup failed.";
    case BuildLogDiagnosticKind::compiler_error:
        return "The compiler reported an error.";
    case BuildLogDiagnosticKind::build_system_error:
        return "The build system reported a failed target or stopped build.";
    case BuildLogDiagnosticKind::unclassified_error:
        return "The log contains an error that this analyzer could not classify.";
    case BuildLogDiagnosticKind::warning:
        return "The compiler or build tool reported a warning.";
    }
    return "The log contains a diagnostic.";
}

[[nodiscard]] std::string_view explanation_for(BuildLogDiagnosticKind kind) noexcept {
    switch (kind) {
    case BuildLogDiagnosticKind::missing_dependency:
        return "An explicit missing-file, module, package, crate, or target signal appeared before this "
               "candidate.";
    case BuildLogDiagnosticKind::compiler_mismatch:
        return "An explicit unsupported-option or compiler-version signal appeared before this candidate.";
    case BuildLogDiagnosticKind::linker_failure:
        return "A linker diagnostic is a candidate; symbol-resolution context may be needed to confirm its "
               "cause.";
    case BuildLogDiagnosticKind::configuration_error:
        return "A configuration diagnostic is a candidate; the log may omit required setup context.";
    case BuildLogDiagnosticKind::compiler_error:
        return "This is an actionable compiler error candidate; ordering alone does not prove causality.";
    case BuildLogDiagnosticKind::build_system_error:
        return "A build-system failure appeared without an earlier recognized diagnostic.";
    case BuildLogDiagnosticKind::unclassified_error:
        return "The error marker was recognized, but its format or meaning was not supported.";
    case BuildLogDiagnosticKind::warning:
        return "Warnings are retained for context and are not treated as root-cause candidates.";
    }
    return "This diagnostic is a possible root cause.";
}

[[nodiscard]] bool parse_decimal(std::string_view text, std::size_t& value) noexcept {
    if (text.empty()) {
        return false;
    }
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() && value > 0U;
}

[[nodiscard]] std::optional<std::pair<std::string_view, std::size_t>>
parse_last_number(std::string_view value) noexcept {
    value = trim(value);
    while (!value.empty() && (value.back() == ':' || value.back() == ',')) {
        value.remove_suffix(1U);
        value = trim(value);
    }
    std::size_t number_start = value.size();
    while (number_start > 0U && is_ascii_digit(value[number_start - 1U])) {
        --number_start;
    }
    if (number_start == value.size() || number_start == 0U ||
        (value[number_start - 1U] != ':' && value[number_start - 1U] != ',')) {
        return std::nullopt;
    }
    std::size_t parsed = 0U;
    if (!parse_decimal(value.substr(number_start), parsed)) {
        return std::nullopt;
    }
    return std::pair{trim(value.substr(0U, number_start - 1U)), parsed};
}

[[nodiscard]] std::optional<ParsedLocation> parse_gnu_location(std::string_view prefix) noexcept {
    prefix = trim(prefix);
    if (prefix.empty()) {
        return std::nullopt;
    }
    if (prefix.back() == ':') {
        prefix.remove_suffix(1U);
    }
    const auto last = parse_last_number(prefix);
    if (!last.has_value()) {
        return std::nullopt;
    }
    const auto previous = parse_last_number(last->first);
    if (previous.has_value()) {
        return ParsedLocation{previous->first, previous->second, last->second};
    }
    return ParsedLocation{last->first, last->second, std::nullopt};
}

[[nodiscard]] std::optional<ParsedLocation> parse_msvc_location(std::string_view prefix) noexcept {
    prefix = trim(prefix);
    if (prefix.empty() || prefix.back() != ')') {
        return std::nullopt;
    }
    const auto opening = prefix.rfind('(');
    if (opening == std::string_view::npos) {
        return std::nullopt;
    }
    auto numbers = prefix.substr(opening + 1U, prefix.size() - opening - 2U);
    auto comma = numbers.find(',');
    std::optional<std::size_t> column;
    if (comma != std::string_view::npos) {
        std::size_t parsed_column = 0U;
        if (!parse_decimal(numbers.substr(comma + 1U), parsed_column)) {
            return std::nullopt;
        }
        column = parsed_column;
        numbers = numbers.substr(0U, comma);
    }
    std::size_t line = 0U;
    if (!parse_decimal(numbers, line)) {
        return std::nullopt;
    }
    return ParsedLocation{trim(prefix.substr(0U, opening)), line, column};
}

[[nodiscard]] std::optional<ParsedLocation> parse_location(std::string_view original,
                                                           std::string_view lowercase) noexcept {
    if (lowercase.starts_with("-->")) {
        return parse_gnu_location(trim(original.substr(3U)));
    }

    const auto cmake_at = lowercase.find(" error at ");
    if (cmake_at != std::string_view::npos) {
        const auto path_start = cmake_at + std::string_view(" error at ").size();
        auto tail = original.substr(path_start);
        const auto paren = tail.find(" (");
        if (paren != std::string_view::npos) {
            tail = tail.substr(0U, paren);
        }
        return parse_gnu_location(tail);
    }

    std::size_t marker = std::string_view::npos;
    constexpr std::array<std::string_view, 7> markers{": fatal error", ": error",    ": warning", ": error ",
                                                      ": fatal:",      ": warning ", ": note:"};
    for (const auto candidate : markers) {
        const auto found = lowercase.find(candidate);
        if (found != std::string_view::npos && (marker == std::string_view::npos || found < marker)) {
            marker = found;
        }
    }
    if (marker != std::string_view::npos) {
        const auto prefix = original.substr(0U, marker);
        if (auto msvc = parse_msvc_location(prefix)) {
            return msvc;
        }
        if (auto gnu = parse_gnu_location(prefix)) {
            return gnu;
        }
    }

    const auto go_error = lowercase.find("undefined:");
    if (go_error != std::string_view::npos) {
        const auto colon = original.rfind(':', go_error);
        if (colon != std::string_view::npos) {
            if (auto gnu = parse_gnu_location(original.substr(0U, colon + 1U))) {
                return gnu;
            }
        }
    }
    return std::nullopt;
}

[[nodiscard]] bool valid_utf8(std::string_view text) noexcept {
    for (std::size_t index = 0U; index < text.size();) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7FU) {
            ++index;
            continue;
        }
        std::size_t length = 0U;
        unsigned char second_min = 0x80U;
        unsigned char second_max = 0xBFU;
        if (first >= 0xC2U && first <= 0xDFU) {
            length = 2U;
        } else if (first == 0xE0U) {
            length = 3U;
            second_min = 0xA0U;
        } else if ((first >= 0xE1U && first <= 0xECU) || (first >= 0xEEU && first <= 0xEFU)) {
            length = 3U;
        } else if (first == 0xEDU) {
            length = 3U;
            second_max = 0x9FU;
        } else if (first == 0xF0U) {
            length = 4U;
            second_min = 0x90U;
        } else if (first >= 0xF1U && first <= 0xF3U) {
            length = 4U;
        } else if (first == 0xF4U) {
            length = 4U;
            second_max = 0x8FU;
        } else {
            return false;
        }
        if (length > text.size() - index) {
            return false;
        }
        const auto second = static_cast<unsigned char>(text[index + 1U]);
        if (second < second_min || second > second_max) {
            return false;
        }
        for (std::size_t offset = 2U; offset < length; ++offset) {
            const auto next = static_cast<unsigned char>(text[index + offset]);
            if (next < 0x80U || next > 0xBFU) {
                return false;
            }
        }
        index += length;
    }
    return true;
}

[[nodiscard]] std::optional<std::string> safe_relative_path(std::string_view input) {
    input = trim(input);
    if (input.size() >= 2U &&
        ((input.front() == '\'' && input.back() == '\'') || (input.front() == '"' && input.back() == '"'))) {
        input = input.substr(1U, input.size() - 2U);
    }
    if (input.empty() || input.size() > kBuildLogMaximumLocationBytes || !valid_utf8(input) ||
        input.front() == '/' || input.front() == '\\' ||
        (input.size() >= 2U && is_ascii_alpha(input[0]) && input[1] == ':')) {
        return std::nullopt;
    }

    std::string normalized;
    normalized.reserve(input.size());
    std::size_t segment_start = 0U;
    for (std::size_t index = 0U; index <= input.size(); ++index) {
        if (index == input.size() || input[index] == '/' || input[index] == '\\') {
            const auto segment = input.substr(segment_start, index - segment_start);
            if (segment == "..") {
                return std::nullopt;
            }
            if (!segment.empty() && segment != ".") {
                if (!normalized.empty()) {
                    normalized.push_back('/');
                }
                for (const char value : segment) {
                    const auto byte = static_cast<unsigned char>(value);
                    if (byte < 0x20U || byte == 0x7FU || value == ':') {
                        return std::nullopt;
                    }
                    normalized.push_back(value);
                }
            }
            segment_start = index + 1U;
        }
    }
    if (normalized.empty()) {
        return std::nullopt;
    }
    return normalized;
}

[[nodiscard]] std::optional<BuildLogSourceLocation> safe_location(const ParsedLocation& location) {
    if (location.line == 0U) {
        return std::nullopt;
    }
    const auto path = safe_relative_path(location.path);
    if (!path.has_value()) {
        return std::nullopt;
    }
    return BuildLogSourceLocation{*path, location.line, location.column};
}

[[nodiscard]] bool is_cascade_error(std::string_view lower_line, BuildLogDiagnosticKind kind,
                                    const BuildLogSourceLocation& location,
                                    const std::vector<BuildLogRootCauseCandidate>& candidates,
                                    const std::vector<BuildLogDiagnostic>& diagnostics,
                                    std::size_t source_index) noexcept {
    if (kind != BuildLogDiagnosticKind::compiler_error) {
        return false;
    }
    constexpr std::array<std::string_view, 9> follow_on_markers{"use of undeclared identifier",
                                                                "undeclared identifier",
                                                                "does not name a type",
                                                                "unknown type name",
                                                                "cannot find symbol",
                                                                "cannot resolve symbol",
                                                                "not declared in this scope",
                                                                "no member named",
                                                                "was not declared"};
    if (!contains_any(lower_line, follow_on_markers)) {
        return false;
    }
    for (auto candidate = candidates.rbegin(); candidate != candidates.rend(); ++candidate) {
        if (candidate->source_index != source_index ||
            candidate->kind != BuildLogDiagnosticKind::missing_dependency ||
            !candidate->source_location.has_value() ||
            candidate->source_location->relative_path != location.relative_path) {
            continue;
        }
        if (candidate->diagnostic_indices.empty()) {
            continue;
        }
        const auto primary_index = candidate->diagnostic_indices.front();
        if (primary_index < diagnostics.size() && diagnostics[primary_index].source_location.has_value() &&
            diagnostics[primary_index].log_line < std::numeric_limits<std::size_t>::max()) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::size_t estimate_diagnostic_bytes(const BuildLogDiagnostic& diagnostic) noexcept {
    std::size_t bytes = sizeof(BuildLogDiagnostic) + diagnostic.summary.size();
    if (diagnostic.diagnostic_code.has_value()) {
        bytes += diagnostic.diagnostic_code->size();
    }
    if (diagnostic.source_location.has_value()) {
        bytes += sizeof(BuildLogSourceLocation) + diagnostic.source_location->relative_path.size();
    }
    return bytes;
}

[[nodiscard]] std::size_t estimate_candidate_bytes(const BuildLogRootCauseCandidate& candidate) noexcept {
    std::size_t bytes =
        sizeof(BuildLogRootCauseCandidate) + candidate.explanation.size() + sizeof(std::size_t);
    if (candidate.source_location.has_value()) {
        bytes += sizeof(BuildLogSourceLocation) + candidate.source_location->relative_path.size();
    }
    return bytes;
}

void attach_to_candidate(BuildLogReport& report, std::size_t candidate_id, std::size_t diagnostic_index) {
    if (candidate_id >= report.root_cause_candidates.size()) {
        return;
    }
    auto& candidate = report.root_cause_candidates[candidate_id];
    candidate.diagnostic_indices.push_back(diagnostic_index);
    report.result_bytes += sizeof(std::size_t);
}

} // namespace

OperationResult<BuildLogReport> extract_build_log_root_causes(std::span<const BuildLogInput> inputs,
                                                              const BuildLogOptions& options,
                                                              std::stop_token cancellation) {
    if (options.maximum_sources == 0U || options.maximum_sources > kBuildLogMaximumSources ||
        options.maximum_input_bytes == 0U || options.maximum_input_bytes > kBuildLogMaximumInputBytes ||
        options.maximum_line_bytes == 0U || options.maximum_line_bytes > kBuildLogMaximumLineBytes ||
        options.maximum_diagnostics == 0U || options.maximum_diagnostics > kBuildLogMaximumDiagnostics ||
        options.maximum_candidates == 0U || options.maximum_candidates > kBuildLogMaximumCandidates ||
        options.maximum_result_bytes < sizeof(BuildLogReport) ||
        options.maximum_result_bytes > kBuildLogMaximumResultBytes) {
        return invalid_input("Build log options must use limits within the documented hard limits and enough "
                             "result space for a report.");
    }
    if (inputs.size() > options.maximum_sources) {
        return invalid_input("The number of build log inputs exceeds the configured source limit.");
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "Build log analysis was cancelled."};
    }

    std::size_t total_input_bytes = 0U;
    for (const auto& input : inputs) {
        if (input.text.size() > options.maximum_input_bytes - total_input_bytes) {
            return invalid_input("Build log inputs exceed the configured byte limit.");
        }
        total_input_bytes += input.text.size();
    }

    try {
        BuildLogReport report;
        report.sources_inspected = inputs.size();
        report.input_bytes = total_input_bytes;
        report.result_bytes = sizeof(BuildLogReport);
        std::optional<std::size_t> pending_rust_location;
        bool stop_emitting = false;

        for (std::size_t source_index = 0U; source_index < inputs.size(); ++source_index) {
            const auto text = inputs[source_index].text;
            std::size_t cursor = 0U;
            std::size_t line_number = 0U;
            while (cursor < text.size()) {
                if (cancellation.stop_requested()) {
                    throw Cancelled{};
                }
                std::size_t end = cursor;
                while (end < text.size() && text[end] != '\n') {
                    if (((end - cursor) & 0xFFFU) == 0U && cancellation.stop_requested()) {
                        throw Cancelled{};
                    }
                    ++end;
                }
                std::string_view raw_line = text.substr(cursor, end - cursor);
                cursor = end == text.size() ? text.size() : end + 1U;
                ++line_number;
                ++report.log_lines_scanned;
                if (!raw_line.empty() && raw_line.back() == '\r') {
                    raw_line.remove_suffix(1U);
                }
                if (raw_line.size() > options.maximum_line_bytes) {
                    ++report.oversized_lines_skipped;
                    pending_rust_location.reset();
                    continue;
                }

                const std::string decolored = strip_terminal_escapes(raw_line);
                const std::string lower = lowercase_ascii(decolored);
                const auto stripped = trim(lower);
                if (pending_rust_location.has_value() && stripped.starts_with("-->")) {
                    if (*pending_rust_location < report.diagnostics.size()) {
                        if (const auto parsed = parse_location(trim(decolored), stripped);
                            parsed.has_value()) {
                            report.diagnostics[*pending_rust_location].source_location =
                                safe_location(*parsed);
                        }
                    }
                    pending_rust_location.reset();
                    continue;
                }
                if (stripped.empty()) {
                    continue;
                }

                const auto classification = classify(stripped);
                if (classification.tool == BuildLogTool::rustc &&
                    classification.kind != BuildLogDiagnosticKind::warning) {
                    pending_rust_location = report.diagnostics.size();
                } else if (is_error_line(stripped) || is_warning_line(stripped)) {
                    pending_rust_location.reset();
                }
                if (classification.kind == BuildLogDiagnosticKind::unclassified_error &&
                    !is_error_line(stripped) && !classification.warning) {
                    continue;
                }
                const bool structural_failure =
                    classification.kind == BuildLogDiagnosticKind::build_system_error ||
                    classification.kind == BuildLogDiagnosticKind::configuration_error;
                if (!is_error_line(stripped) && !classification.warning && !structural_failure) {
                    continue;
                }

                BuildLogDiagnostic diagnostic;
                diagnostic.kind = classification.kind;
                diagnostic.tool = classification.tool;
                diagnostic.source_index = source_index;
                diagnostic.log_line = line_number;
                diagnostic.summary = std::string(summary_for(classification.kind));
                diagnostic.diagnostic_code = extract_code(decolored);
                if (const auto location = parse_location(trim(decolored), stripped); location.has_value()) {
                    diagnostic.source_location = safe_location(*location);
                }

                const bool has_prior_candidate =
                    !report.root_cause_candidates.empty() &&
                    report.root_cause_candidates.back().source_index == source_index;
                const bool cascade =
                    (classification.cascade_summary && has_prior_candidate) ||
                    (diagnostic.source_location.has_value() &&
                     is_cascade_error(stripped, classification.kind, *diagnostic.source_location,
                                      report.root_cause_candidates, report.diagnostics, source_index));
                if (classification.warning) {
                    diagnostic.role = BuildLogDiagnosticRole::warning;
                } else if (cascade) {
                    diagnostic.role = BuildLogDiagnosticRole::likely_cascade;
                    if (classification.cascade_summary && has_prior_candidate) {
                        diagnostic.root_cause_candidate_id = report.root_cause_candidates.back().candidate_id;
                    } else {
                        for (auto candidate = report.root_cause_candidates.rbegin();
                             candidate != report.root_cause_candidates.rend(); ++candidate) {
                            if (candidate->source_index == source_index &&
                                candidate->kind == BuildLogDiagnosticKind::missing_dependency &&
                                candidate->source_location.has_value() &&
                                diagnostic.source_location.has_value() &&
                                candidate->source_location->relative_path ==
                                    diagnostic.source_location->relative_path) {
                                diagnostic.root_cause_candidate_id = candidate->candidate_id;
                                break;
                            }
                        }
                    }
                } else {
                    diagnostic.role = BuildLogDiagnosticRole::root_cause_candidate;
                }

                const auto diagnostic_bytes = estimate_diagnostic_bytes(diagnostic);
                if (stop_emitting || report.diagnostics.size() >= options.maximum_diagnostics ||
                    diagnostic_bytes > options.maximum_result_bytes - report.result_bytes) {
                    stop_emitting = true;
                    report.diagnostics_truncated = true;
                    report.result_truncated =
                        report.result_truncated ||
                        diagnostic_bytes > options.maximum_result_bytes - report.result_bytes;
                    ++report.diagnostics_truncated_count;
                    continue;
                }

                const std::size_t diagnostic_index = report.diagnostics.size();
                if (diagnostic.role != BuildLogDiagnosticRole::warning &&
                    !report.first_error_diagnostic_index.has_value()) {
                    report.first_error_diagnostic_index = diagnostic_index;
                }

                if (diagnostic.role == BuildLogDiagnosticRole::likely_cascade) {
                    if (diagnostic.root_cause_candidate_id.has_value()) {
                        const std::size_t cascade_index = *diagnostic.root_cause_candidate_id;
                        const auto candidate_bytes = sizeof(std::size_t);
                        if (cascade_index < report.root_cause_candidates.size() &&
                            candidate_bytes <=
                                options.maximum_result_bytes - report.result_bytes - diagnostic_bytes) {
                            report.root_cause_candidates[cascade_index].diagnostic_indices.reserve(
                                report.root_cause_candidates[cascade_index].diagnostic_indices.size() + 1U);
                            report.result_bytes += diagnostic_bytes;
                            report.diagnostics.push_back(std::move(diagnostic));
                            attach_to_candidate(report, cascade_index, diagnostic_index);
                            continue;
                        }
                        diagnostic.root_cause_candidate_id.reset();
                        report.candidates_truncated = true;
                        ++report.candidates_truncated_count;
                        report.result_truncated = true;
                    }
                }

                if (diagnostic.role != BuildLogDiagnosticRole::warning) {
                    BuildLogRootCauseCandidate candidate;
                    candidate.candidate_id = report.root_cause_candidates.size();
                    candidate.kind = classification.kind;
                    candidate.confidence = classification.confidence;
                    candidate.source_index = source_index;
                    candidate.first_log_line = line_number;
                    candidate.source_location = diagnostic.source_location;
                    candidate.explanation = std::string(explanation_for(classification.kind));
                    candidate.diagnostic_indices.push_back(diagnostic_index);
                    const auto candidate_bytes = estimate_candidate_bytes(candidate);
                    const bool candidate_can_fit =
                        report.root_cause_candidates.size() < options.maximum_candidates &&
                        candidate_bytes <=
                            options.maximum_result_bytes - report.result_bytes - diagnostic_bytes;
                    if (candidate_can_fit) {
                        report.result_bytes += candidate_bytes;
                        diagnostic.root_cause_candidate_id = candidate.candidate_id;
                        report.root_cause_candidates.push_back(std::move(candidate));
                    } else {
                        report.candidates_truncated = true;
                        ++report.candidates_truncated_count;
                        if (report.root_cause_candidates.size() >= options.maximum_candidates ||
                            candidate_bytes >
                                options.maximum_result_bytes - report.result_bytes - diagnostic_bytes) {
                            report.result_truncated =
                                report.result_truncated || candidate_bytes > options.maximum_result_bytes -
                                                                                 report.result_bytes -
                                                                                 diagnostic_bytes;
                        }
                    }
                }

                report.result_bytes += diagnostic_bytes;
                report.diagnostics.push_back(std::move(diagnostic));
            }
        }
        if (cancellation.stop_requested()) {
            throw Cancelled{};
        }
        return report;
    } catch (const Cancelled&) {
        return OperationError{OperationErrorCode::cancelled, "Build log analysis was cancelled."};
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error,
                              "Insufficient memory to analyze build logs."};
    } catch (...) {
        return OperationError{OperationErrorCode::internal_error, "Build log analysis failed unexpectedly."};
    }
}

std::string_view to_string(BuildLogDiagnosticKind kind) noexcept {
    switch (kind) {
    case BuildLogDiagnosticKind::missing_dependency:
        return "missing_dependency";
    case BuildLogDiagnosticKind::compiler_mismatch:
        return "compiler_mismatch";
    case BuildLogDiagnosticKind::linker_failure:
        return "linker_failure";
    case BuildLogDiagnosticKind::configuration_error:
        return "configuration_error";
    case BuildLogDiagnosticKind::compiler_error:
        return "compiler_error";
    case BuildLogDiagnosticKind::build_system_error:
        return "build_system_error";
    case BuildLogDiagnosticKind::unclassified_error:
        return "unclassified_error";
    case BuildLogDiagnosticKind::warning:
        return "warning";
    }
    return "unknown";
}

std::string_view to_string(BuildLogTool tool) noexcept {
    switch (tool) {
    case BuildLogTool::gcc:
        return "gcc";
    case BuildLogTool::clang:
        return "clang";
    case BuildLogTool::msvc:
        return "msvc";
    case BuildLogTool::rustc:
        return "rustc";
    case BuildLogTool::linker:
        return "linker";
    case BuildLogTool::cmake:
        return "cmake";
    case BuildLogTool::ninja:
        return "ninja";
    case BuildLogTool::make:
        return "make";
    case BuildLogTool::unknown:
        return "unknown";
    }
    return "unknown";
}

std::string_view to_string(BuildLogDiagnosticRole role) noexcept {
    switch (role) {
    case BuildLogDiagnosticRole::root_cause_candidate:
        return "root_cause_candidate";
    case BuildLogDiagnosticRole::likely_cascade:
        return "likely_cascade";
    case BuildLogDiagnosticRole::warning:
        return "warning";
    }
    return "unknown";
}

std::string_view to_string(BuildLogCandidateConfidence confidence) noexcept {
    switch (confidence) {
    case BuildLogCandidateConfidence::strong_signal:
        return "strong_signal";
    case BuildLogCandidateConfidence::heuristic:
        return "heuristic";
    }
    return "heuristic";
}

} // namespace nudglet::diagnostics
