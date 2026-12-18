// SPDX-License-Identifier: GPL-3.0-only
#include "ai_provenance_inspector_command.h"

#include "nudglet/diagnostics/ai_provenance_inspector.h"

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

using nlohmann::json;
using namespace nudglet::diagnostics;

[[nodiscard]] std::filesystem::path path_from_utf8(std::string_view value) {
    return std::filesystem::u8path(value.begin(), value.end());
}

[[nodiscard]] std::optional<std::string> read_bounded_image(const std::filesystem::path& path) {
    constexpr std::size_t maximum_bytes = kAiProvenanceInspectorMaximumInputBytes;
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return std::nullopt;
    BY_HANDLE_FILE_INFORMATION info{};
    LARGE_INTEGER size{};
    const bool valid = GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &info) != 0 &&
                       (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0U &&
                       GetFileSizeEx(file, &size) != 0 && size.QuadPart > 0 &&
                       static_cast<std::uint64_t>(size.QuadPart) <= maximum_bytes;
    if (!valid) {
        CloseHandle(file);
        return std::nullopt;
    }
    std::string bytes;
    try {
        bytes.resize(static_cast<std::size_t>(size.QuadPart));
    } catch (...) {
        CloseHandle(file);
        return std::nullopt;
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto count = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, 1U << 20U));
        DWORD read_count = 0U;
        if (ReadFile(file, bytes.data() + offset, count, &read_count, nullptr) == 0 || read_count == 0U) {
            CloseHandle(file);
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(read_count);
    }
    char trailing{};
    DWORD trailing_count = 0U;
    const bool unchanged = ReadFile(file, &trailing, 1U, &trailing_count, nullptr) != 0 && trailing_count == 0U;
    CloseHandle(file);
    return unchanged ? std::optional<std::string>{std::move(bytes)} : std::nullopt;
#else
    const int descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) return std::nullopt;
    struct stat before {};
    if (::fstat(descriptor, &before) != 0 || !S_ISREG(before.st_mode) || before.st_size <= 0 ||
        static_cast<std::uint64_t>(before.st_size) > maximum_bytes) {
        ::close(descriptor);
        return std::nullopt;
    }
    std::string bytes;
    try {
        bytes.resize(static_cast<std::size_t>(before.st_size));
    } catch (...) {
        ::close(descriptor);
        return std::nullopt;
    }
    std::size_t offset = 0U;
    while (offset < bytes.size()) {
        const auto count = std::min<std::size_t>(bytes.size() - offset, 1U << 20U);
        const auto read_count = ::read(descriptor, bytes.data() + offset, count);
        if (read_count < 0 && errno == EINTR) continue;
        if (read_count <= 0) {
            ::close(descriptor);
            return std::nullopt;
        }
        offset += static_cast<std::size_t>(read_count);
    }
    char trailing{};
    ssize_t trailing_count = 0;
    do {
        trailing_count = ::read(descriptor, &trailing, 1U);
    } while (trailing_count < 0 && errno == EINTR);
    struct stat after {};
    const bool unchanged = trailing_count == 0 && ::fstat(descriptor, &after) == 0 &&
                           after.st_size == before.st_size && after.st_dev == before.st_dev &&
                           after.st_ino == before.st_ino;
    ::close(descriptor);
    return unchanged ? std::optional<std::string>{std::move(bytes)} : std::nullopt;
#endif
}

[[nodiscard]] json serialize(const AiProvenanceInspectorReport& report, bool include_values) {
    json manifests = json::array();
    for (const auto& block : report.c2pa_manifest_blocks) {
        manifests.push_back({{"container", to_string(block.container)},
                             {"byte_offset", block.byte_offset},
                             {"byte_count", block.byte_count},
                             {"source", block.source}});
    }
    json findings = json::array();
    for (const auto& finding : report.findings) {
        json byte_spans = json::array();
        for (const auto& span : finding.byte_spans) {
            byte_spans.push_back({{"byte_offset", span.byte_offset}, {"byte_count", span.byte_count}});
        }
        findings.push_back({{"kind", to_string(finding.kind)},
                            {"status", to_string(finding.status)},
                            {"source", finding.source},
                            {"property", finding.property},
                            {"value", include_values ? json(finding.value) : json(nullptr)},
                            {"byte_offset", finding.byte_offset},
                            {"byte_count", finding.byte_count},
                            {"byte_spans", std::move(byte_spans)}});
    }
    return {{"schema_version", 1},
            {"container", to_string(report.container)},
            {"input_bytes", report.input_bytes},
            {"c2pa_credential_status", to_string(report.c2pa_credential_status)},
            {"signature_status", to_string(report.signature_status)},
            {"generation_metadata_status", to_string(report.generation_metadata_status)},
            {"editing_information_status", to_string(report.editing_information_status)},
            {"embedded_tool_identifier_status", to_string(report.embedded_tool_identifier_status)},
            {"metadata_scan_complete", report.metadata_scan_complete},
            {"metadata_values_included", include_values},
            {"cryptographic_verification_performed", report.cryptographic_verification_performed},
            {"pixel_content_decoded", report.pixel_content_decoded},
            {"verifier", report.verifier},
            {"verifier_explanation", report.verifier_explanation},
            {"c2pa_manifest_blocks", std::move(manifests)},
            {"findings", std::move(findings)},
            {"limitations", report.limitations}};
}

[[nodiscard]] bool needs_review(const AiProvenanceInspectorReport& report) {
    if (!report.metadata_scan_complete || report.container == AiProvenanceContainer::unknown) return true;
    if (report.c2pa_credential_status == AiProvenanceStatus::unverified ||
        report.c2pa_credential_status == AiProvenanceStatus::unsupported ||
        report.signature_status == AiProvenanceStatus::unverified ||
        report.signature_status == AiProvenanceStatus::unsupported ||
        report.generation_metadata_status == AiProvenanceStatus::unverified ||
        report.generation_metadata_status == AiProvenanceStatus::unsupported ||
        report.editing_information_status == AiProvenanceStatus::unverified ||
        report.editing_information_status == AiProvenanceStatus::unsupported ||
        report.embedded_tool_identifier_status == AiProvenanceStatus::unverified ||
        report.embedded_tool_identifier_status == AiProvenanceStatus::unsupported) return true;
    return false;
}

void print_error(const nudglet::OperationError& error, bool as_json, int& exit_code) {
    if (as_json) {
        std::cout << json{{"error", {{"code", nudglet::to_string(error.code)},
                                      {"message", error.message}}}}.dump(2) << '\n';
    } else {
        std::cerr << error.message << '\n';
    }
    exit_code = error.code == nudglet::OperationErrorCode::cancelled ? 130 : 2;
}

struct AiProvenanceInspectorCliState {
    std::string input_path;
    bool include_values{};
    bool as_json{};
};

} // namespace

void register_ai_provenance_inspector_command(CLI::App* image_app, int& operation_exit_code) {
    auto* command = image_app->add_subcommand(
        "provenance", "Inspect image provenance metadata without classifying the image as AI-generated or human-created.");
    // CLI11 stores references to these targets, so the state must outlive this registration function.
    auto state = std::make_shared<AiProvenanceInspectorCliState>();
    command->add_option("file", state->input_path, "Explicitly selected local JPEG, PNG, WebP, classic TIFF, or SVG image.")->required();
    command->add_flag("--include-values", state->include_values,
                      "Include bounded metadata values in the report; values can contain personal information.");
    command->add_flag("--json", state->as_json, "Write the structured report as JSON.");
    command->callback([state, &operation_exit_code]() {
        auto& input_path = state->input_path;
        auto& include_values = state->include_values;
        auto& as_json = state->as_json;
        const auto bytes = read_bounded_image(path_from_utf8(input_path));
        if (!bytes) {
            print_error({nudglet::OperationErrorCode::io_error,
                         "The selected image could not be read as a bounded ordinary file."}, as_json,
                        operation_exit_code);
            return;
        }
        const auto input = std::as_bytes(std::span<const char>(bytes->data(), bytes->size()));
        const auto inspected = inspect_ai_image_provenance(input);
        if (const auto* error = std::get_if<nudglet::OperationError>(&inspected)) {
            print_error(*error, as_json, operation_exit_code);
            return;
        }
        const auto& report = std::get<AiProvenanceInspectorReport>(inspected);
        if (as_json) {
            std::cout << serialize(report, include_values).dump(2) << '\n';
        } else {
            std::cout << "Container: " << to_string(report.container) << "\n"
                      << "C2PA credential: " << to_string(report.c2pa_credential_status) << "\n"
                      << "Signature: " << to_string(report.signature_status) << "\n"
                      << "Generation metadata: " << to_string(report.generation_metadata_status) << "\n"
                      << "Editing information: " << to_string(report.editing_information_status) << "\n"
                      << "Embedded tool identifiers: " << to_string(report.embedded_tool_identifier_status) << "\n"
                      << "Metadata scan: " << (report.metadata_scan_complete ? "complete within supported scope" : "limited") << "\n"
                      << "Cryptographic verification: " << (report.cryptographic_verification_performed ? "performed" : "not performed") << "\n"
                      << "Pixel content: not decoded; missing metadata does not establish image origin.\n";
            for (const auto& finding : report.findings) {
                std::cout << '[' << to_string(finding.status) << "] " << to_string(finding.kind)
                          << " from " << finding.source;
                if (!finding.property.empty()) std::cout << " (" << finding.property << ')';
                if (include_values && !finding.value.empty()) std::cout << ": " << finding.value;
                if (finding.byte_spans.empty()) {
                    std::cout << " (source location unavailable)";
                } else if (finding.byte_spans.size() == 1U) {
                    std::cout << " at byte " << finding.byte_offset;
                } else {
                    std::cout << " at source spans";
                    const auto shown = std::min<std::size_t>(finding.byte_spans.size(), 8U);
                    for (std::size_t index = 0U; index < shown; ++index) {
                        const auto& span = finding.byte_spans[index];
                        std::cout << ' ' << span.byte_offset << '+' << span.byte_count;
                    }
                    if (shown < finding.byte_spans.size()) {
                        std::cout << " (" << finding.byte_spans.size() - shown << " more)";
                    }
                }
                std::cout << '\n';
            }
            for (const auto& limitation : report.limitations) std::cout << "Limitation: " << limitation << '\n';
        }
        if (needs_review(report)) operation_exit_code = 1;
    });
}
