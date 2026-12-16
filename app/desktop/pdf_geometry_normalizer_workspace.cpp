// SPDX-License-Identifier: GPL-3.0-only
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include "pdf_geometry_normalizer_workspace.h"

#include "nudglet/diagnostics/pdf_geometry_normalizer.h"
#include "nudglet/diagnostics/pdf_geometry_normalizer_qpdf_backend.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <limits>
#include <mutex>
#include <optional>
#include <sstream>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

namespace nudglet::desktop {
namespace {

namespace pdf = nudglet::diagnostics;
using json = nlohmann::json;

constexpr double kPollSeconds = 0.10;
constexpr std::size_t kMaximumPathBytes = 16U << 10U;
constexpr std::size_t kMaximumManifestBytes = 16U << 20U;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kMaximumPaneBytes = 1U << 20U;
constexpr std::size_t kMaximumDisplayedPages = 500U;

enum class Action { choose_facts, plan, cancel, verify, choose_pdf, inspect_pdf, save_copy };
struct ActionContext { void* owner{}; Action action{}; };

struct FileReadResult {
    std::string contents;
    std::string error;
};

struct ParsedPlanInput {
    pdf::PdfGeometryDocumentFacts facts;
    pdf::PdfGeometryNormalizationOptions options;
};

struct PlanCompletion {
    std::string status;
    std::string source_snapshot;
    std::optional<pdf::PdfGeometryNormalizationReport> report;
    std::string summary;
    std::string details;
};

struct VerificationCompletion {
    std::string status;
    std::string details;
};

struct LocalInspectionCompletion {
    std::filesystem::path source_path;
    std::string source_sha256;
    std::optional<pdf::PdfGeometryNormalizationReport> report;
    std::string status;
    std::string summary;
    std::string details;
};

struct LocalSaveCompletion {
    std::optional<pdf::PdfGeometryQpdfSavedCopy> saved_copy;
    std::string status;
    std::string details;
};

struct Completion {
    bool is_load{};
    std::string loaded_facts;
    std::string load_status;
    std::optional<PlanCompletion> plan;
    std::optional<VerificationCompletion> verification;
    std::optional<LocalInspectionCompletion> local_inspection;
    std::optional<LocalSaveCompletion> local_save;
};

using CompletionFunction = std::function<Completion(std::stop_token)>;

[[nodiscard]] bool path_is_remote_or_unclassified(const std::filesystem::path& path) {
#if defined(_WIN32)
    const auto native = path.native();
    if (native.size() >= 2U && (native[0] == L'\\' || native[0] == L'/') &&
        (native[1] == L'\\' || native[1] == L'/')) return true;
    const auto root = path.root_path();
    if (root.empty()) return true;
    const auto type = GetDriveTypeW(root.c_str());
    return type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_CDROM &&
           type != DRIVE_RAMDISK;
#else
    // Portable C++ has no reliable way to distinguish a local POSIX path from a network mount.
    (void)path;
    return false;
#endif
}

[[nodiscard]] FileReadResult read_local_manifest(const std::filesystem::path& path,
                                                 std::stop_token cancellation) {
    FileReadResult result;
    if (path.empty() || path.native().size() * sizeof(std::filesystem::path::value_type) >
                            kMaximumPathBytes) {
        result.error = "The manifest path exceeds the 16 KiB path limit.";
        return result;
    }
    if (path_is_remote_or_unclassified(path)) {
        result.error = "Network and unclassified Windows drives are not opened; choose a local drive.";
        return result;
    }
#if defined(_WIN32)
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        result.error = "The facts manifest could not be opened for local reading.";
        return result;
    }
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    LARGE_INTEGER size{};
    const bool ordinary_file = GetFileType(file) == FILE_TYPE_DISK &&
        GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) != 0 &&
        (attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0U &&
        (attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0U && GetFileSizeEx(file, &size) != 0 &&
        size.QuadPart >= 0;
    if (!ordinary_file || static_cast<unsigned long long>(size.QuadPart) > kMaximumManifestBytes) {
        CloseHandle(file);
        result.error = "Choose an ordinary JSON manifest no larger than 16 MiB.";
        return result;
    }
    result.contents.reserve(static_cast<std::size_t>(size.QuadPart));
    std::array<char, kReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            CloseHandle(file);
            result.contents.clear();
            result.error = "Facts-manifest loading was canceled.";
            return result;
        }
        DWORD count{};
        if (ReadFile(file, chunk.data(), static_cast<DWORD>(chunk.size()), &count, nullptr) == 0) {
            CloseHandle(file);
            result.contents.clear();
            result.error = "The facts manifest could not be read completely.";
            return result;
        }
        if (count == 0U) break;
        if (count > kMaximumManifestBytes - result.contents.size()) {
            CloseHandle(file);
            result.contents.clear();
            result.error = "The facts manifest grew beyond 16 MiB while it was read.";
            return result;
        }
        result.contents.append(chunk.data(), count);
    }
    CloseHandle(file);
#else
    const int file = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (file < 0) {
        result.error = "The facts manifest could not be opened without following its final path component.";
        return result;
    }
    struct stat information {};
    if (::fstat(file, &information) != 0 || !S_ISREG(information.st_mode) || information.st_size < 0 ||
        static_cast<std::uintmax_t>(information.st_size) > kMaximumManifestBytes) {
        ::close(file);
        result.error = "Choose an ordinary JSON manifest no larger than 16 MiB.";
        return result;
    }
    result.contents.reserve(static_cast<std::size_t>(information.st_size));
    std::array<char, kReadChunkBytes> chunk{};
    for (;;) {
        if (cancellation.stop_requested()) {
            ::close(file);
            result.contents.clear();
            result.error = "Facts-manifest loading was canceled.";
            return result;
        }
        const auto count = ::read(file, chunk.data(), chunk.size());
        if (count == 0) break;
        if (count < 0) {
            if (errno == EINTR) continue;
            ::close(file);
            result.contents.clear();
            result.error = "The facts manifest could not be read completely.";
            return result;
        }
        const auto amount = static_cast<std::size_t>(count);
        if (amount > kMaximumManifestBytes - result.contents.size()) {
            ::close(file);
            result.contents.clear();
            result.error = "The facts manifest grew beyond 16 MiB while it was read.";
            return result;
        }
        result.contents.append(chunk.data(), amount);
    }
    ::close(file);
#endif
    if (cancellation.stop_requested()) {
        result.contents.clear();
        result.error = "Facts-manifest loading was canceled.";
    }
    return result;
}

[[nodiscard]] bool parse_finite_number(const json& value, double& output) {
    if (!value.is_number()) return false;
    output = value.get<double>();
    return std::isfinite(output);
}

[[nodiscard]] bool parse_box(const json& value, pdf::PdfGeometryBox& output) {
    if (!value.is_array() || value.size() != 4U) return false;
    std::array<double, 4U> coordinates{};
    for (std::size_t index = 0U; index < coordinates.size(); ++index) {
        if (!parse_finite_number(value[index], coordinates[index])) return false;
    }
    output = {coordinates[0], coordinates[1], coordinates[2], coordinates[3]};
    return true;
}

[[nodiscard]] bool parse_optional_box(const json& object, const char* key,
                                      std::optional<pdf::PdfGeometryBox>& output) {
    if (!object.contains(key) || object[key].is_null()) return true;
    pdf::PdfGeometryBox box;
    if (!parse_box(object[key], box)) return false;
    output = box;
    return true;
}

[[nodiscard]] std::optional<std::string> parse_page_facts(const json& value,
                                                          pdf::PdfGeometryPageFacts& page) {
    if (!value.is_object() || !value.contains("page_number") ||
        !value["page_number"].is_number_unsigned() || !value.contains("media_box") ||
        !value.contains("rotation_degrees") || !value["rotation_degrees"].is_number_integer()) {
        return "Each page needs an unsigned page_number, media_box [left,bottom,right,top], and integer rotation_degrees.";
    }
    const auto page_number = value["page_number"].get<std::uint64_t>();
    if (page_number > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max()) ||
        !parse_box(value["media_box"], page.media_box)) {
        return "A page number or MediaBox is outside the supported representation.";
    }
    const auto rotation = value["rotation_degrees"].get<std::int64_t>();
    if (rotation < std::numeric_limits<std::int32_t>::min() ||
        rotation > std::numeric_limits<std::int32_t>::max()) {
        return "A page rotation is outside the supported 32-bit integer range.";
    }
    page.page_number = static_cast<std::size_t>(page_number);
    page.rotation_degrees = static_cast<std::int32_t>(rotation);
    if (!parse_optional_box(value, "crop_box", page.crop_box) ||
        !parse_optional_box(value, "bleed_box", page.bleed_box) ||
        !parse_optional_box(value, "trim_box", page.trim_box) ||
        !parse_optional_box(value, "art_box", page.art_box)) {
        return "Optional page boxes must be null or four-number arrays.";
    }
    if (value.contains("user_unit") && !parse_finite_number(value["user_unit"], page.user_unit)) {
        return "user_unit must be a finite number.";
    }
    return std::nullopt;
}

[[nodiscard]] std::variant<ParsedPlanInput, std::string>
parse_plan_manifest(std::string_view text) {
    if (text.empty()) return std::string("Paste or open a facts manifest before planning.");
    if (text.size() > kMaximumManifestBytes) return std::string("The facts manifest exceeds the 16 MiB limit.");
    try {
        const auto manifest = json::parse(text.begin(), text.end(), nullptr, false);
        if (manifest.is_discarded() || !manifest.is_object() || !manifest.contains("pages") ||
            !manifest["pages"].is_array() || manifest["pages"].empty() ||
            manifest["pages"].size() > pdf::kPdfGeometryNormalizerMaximumPages) {
            return std::string("The manifest must be valid JSON with a nonempty pages array of at most 10,000 entries.");
        }
        ParsedPlanInput parsed;
        if (manifest.contains("source_sha256")) {
            if (!manifest["source_sha256"].is_string() ||
                manifest["source_sha256"].get_ref<const std::string&>().size() > 64U) {
                return std::string("source_sha256 must be an optional string no longer than 64 characters.");
            }
            parsed.facts.source_sha256 = manifest["source_sha256"].get<std::string>();
        }
        parsed.facts.pages.reserve(manifest["pages"].size());
        for (const auto& item : manifest["pages"]) {
            pdf::PdfGeometryPageFacts page;
            if (auto error = parse_page_facts(item, page)) return *error;
            parsed.facts.pages.push_back(std::move(page));
        }
        if (manifest.contains("options")) {
            const auto& options = manifest["options"];
            if (!options.is_object()) return std::string("options must be a JSON object.");
            if (options.contains("canvas_policy")) {
                if (!options["canvas_policy"].is_string()) return std::string("canvas_policy must be a string.");
                const auto policy = options["canvas_policy"].get<std::string>();
                if (policy == "preserve_displayed_page_sizes") {
                    parsed.options.canvas_policy = pdf::PdfGeometryCanvasPolicy::preserve_displayed_page_sizes;
                } else if (policy == "common_canvas_from_largest_page") {
                    parsed.options.canvas_policy = pdf::PdfGeometryCanvasPolicy::common_canvas_from_largest_page;
                } else if (policy == "explicit_canvas") {
                    parsed.options.canvas_policy = pdf::PdfGeometryCanvasPolicy::explicit_canvas;
                } else {
                    return std::string("canvas_policy must be preserve_displayed_page_sizes, common_canvas_from_largest_page, or explicit_canvas.");
                }
            }
            const auto read_number = [&](const char* key, double& destination) {
                return !options.contains(key) || parse_finite_number(options[key], destination);
            };
            if (!read_number("explicit_canvas_width_points", parsed.options.explicit_canvas_width_points) ||
                !read_number("explicit_canvas_height_points", parsed.options.explicit_canvas_height_points) ||
                !read_number("target_origin_x_points", parsed.options.target_origin_x_points) ||
                !read_number("target_origin_y_points", parsed.options.target_origin_y_points)) {
                return std::string("Canvas dimensions and target origins must be finite numbers.");
            }
            if (options.contains("allow_upscaling")) {
                if (!options["allow_upscaling"].is_boolean()) return std::string("allow_upscaling must be boolean.");
                parsed.options.allow_upscaling = options["allow_upscaling"].get<bool>();
            }
        }
        return parsed;
    } catch (const std::exception&) {
        return std::string("The facts manifest could not be represented safely.");
    }
}

[[nodiscard]] std::variant<pdf::PdfGeometryWriterEvidence, std::string>
parse_writer_evidence(std::string_view text) {
    if (text.empty()) return std::string("Paste caller-supplied writer evidence before verification.");
    if (text.size() > kMaximumManifestBytes) return std::string("The writer-evidence manifest exceeds 16 MiB.");
    try {
        const auto manifest = json::parse(text.begin(), text.end(), nullptr, false);
        if (manifest.is_discarded() || !manifest.is_object()) {
            return std::string("Writer evidence must be a JSON object.");
        }
        pdf::PdfGeometryWriterEvidence evidence;
        const auto read_bool = [&](const char* key, bool& destination) {
            if (!manifest.contains(key) || !manifest[key].is_boolean()) return false;
            destination = manifest[key].get<bool>();
            return true;
        };
        if (!read_bool("write_completed", evidence.write_completed) ||
            !read_bool("exact_output_bytes_measured", evidence.exact_output_bytes_measured) ||
            !read_bool("selected_plan_applied", evidence.selected_plan_applied) ||
            !read_bool("output_reopened_and_inspected", evidence.output_reopened_and_inspected) ||
            !read_bool("vector_content_preserved", evidence.vector_content_preserved) ||
            !read_bool("embedded_image_samples_preserved", evidence.embedded_image_samples_preserved)) {
            return std::string("Writer evidence must supply all six boolean evidence fields with true or false values.");
        }
        if (manifest.contains("output_pdf_bytes") && !manifest["output_pdf_bytes"].is_null()) {
            const auto& bytes = manifest["output_pdf_bytes"];
            if (!bytes.is_number_unsigned()) return std::string("output_pdf_bytes must be an unsigned integer or null.");
            const auto amount = bytes.get<std::uint64_t>();
            if (amount > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
                return std::string("output_pdf_bytes is outside the supported representation.");
            }
            evidence.output_pdf_bytes = static_cast<std::size_t>(amount);
        }
        if (manifest.contains("output_sha256")) {
            if (!manifest["output_sha256"].is_string() ||
                manifest["output_sha256"].get_ref<const std::string&>().size() > 64U) {
                return std::string("output_sha256 must be an optional string no longer than 64 characters.");
            }
            evidence.output_sha256 = manifest["output_sha256"].get<std::string>();
        }
        if (!manifest.contains("pages") || !manifest["pages"].is_array() ||
            manifest["pages"].size() > pdf::kPdfGeometryNormalizerMaximumPages) {
            return std::string("pages must be an array of at most 10,000 caller-reopened output page facts.");
        }
        evidence.output_pages.reserve(manifest["pages"].size());
        for (const auto& item : manifest["pages"]) {
            pdf::PdfGeometryPageFacts page;
            if (auto error = parse_page_facts(item, page)) return *error;
            evidence.output_pages.push_back(std::move(page));
        }
        return evidence;
    } catch (const std::exception&) {
        return std::string("The writer-evidence manifest could not be represented safely.");
    }
}

[[nodiscard]] std::string number(double value) {
    std::array<char, 64U> buffer{};
    const auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value,
                                             std::chars_format::general, 10);
    if (error == std::errc{}) return std::string(buffer.data(), end);
    std::ostringstream stream;
    stream << std::setprecision(10) << value;
    return stream.str();
}

[[nodiscard]] std::string box_text(const pdf::PdfGeometryBox& box) {
    return "[" + number(box.left) + ", " + number(box.bottom) + ", " +
           number(box.right) + ", " + number(box.top) + "]";
}

[[nodiscard]] std::string optional_box_text(const std::optional<pdf::PdfGeometryBox>& box) {
    return box ? box_text(*box) : "not supplied";
}

void append_bounded(std::string& output, std::string_view text, bool& truncated) {
    if (truncated) return;
    if (text.size() > kMaximumPaneBytes - std::min(output.size(), kMaximumPaneBytes)) {
        constexpr std::string_view marker = "\n[Further entries hidden at the 1 MiB display limit.]\n";
        const auto remaining = kMaximumPaneBytes - std::min(output.size(), kMaximumPaneBytes);
        if (remaining >= marker.size()) output.append(marker);
        truncated = true;
        return;
    }
    output.append(text);
}

[[nodiscard]] std::pair<std::string, std::string>
format_plan(const pdf::PdfGeometryNormalizationReport& report, bool inspected_pdf = false) {
    std::string summary;
    summary.reserve(4U << 10U);
    if (inspected_pdf) {
        summary.append("Plan generated from page facts inspected directly from the selected local PDF with qpdf.\n\n");
    } else {
        summary.append("Plan generated from caller-supplied page facts. No PDF bytes were opened or inspected.\n\n");
    }
    summary.append("Canvas policy: ").append(pdf::to_string(report.canvas_policy)).append("\n");
    summary.append(inspected_pdf ? "Pages inspected from local PDF: " : "Pages in supplied manifest: ")
        .append(std::to_string(report.page_count)).append("\n");
    summary.append("Mixed displayed page sizes: ").append(report.mixed_displayed_page_sizes ? "yes\n" : "no\n");
    summary.append("Mixed page rotations: ").append(report.mixed_page_rotations ? "yes\n" : "no\n");
    summary.append("Vector content preserved by plan: ").append(report.vector_content_preserved_by_plan ? "yes — plan only\n" : "no\n");
    summary.append("Embedded image samples resampled by plan: ").append(report.embedded_image_samples_resampled_by_plan ? "yes\n" : "no\n");
    summary.append("PDF output written: ").append(report.pdf_output_written ? "yes\n" : "no\n");
    summary.append("PDF change confirmed: ").append(report.pdf_change_confirmed ? "yes\n" : "no\n");
    summary.append("Findings: ").append(std::to_string(report.findings.size()));
    if (report.findings_truncated) summary.append(" (core findings capped)");
    summary.append("\nSource SHA-256 ");
    if (report.source_sha256.empty()) summary.append("available: no\n");
    else summary.append(inspected_pdf ? "measured from inspected PDF: yes\n" : "supplied: yes; caller-measured\n");
    summary.append("\nThe transform matrices are proposed geometry instructions. They have not been applied to a PDF.\n");

    std::string details;
    details.reserve(std::min<std::size_t>(report.pages.size() * 900U + report.findings.size() * 220U,
                                          kMaximumPaneBytes));
    bool truncated = false;
    constexpr std::size_t kPagesPerDisplay = kMaximumDisplayedPages;
    const auto page_count = std::min(report.pages.size(), kPagesPerDisplay);
    details.append("Page transforms shown: ").append(std::to_string(page_count)).append(" of ")
        .append(std::to_string(report.page_count)).append("\n");
    for (std::size_t index = 0U; index < page_count; ++index) {
        const auto& page = report.pages[index];
        std::string block;
        block.reserve(1200U);
        block.append("\nPage ").append(std::to_string(page.page_number)).append("\n");
        block.append(inspected_pdf ? "  Inspected source MediaBox: " : "  Caller MediaBox: ")
            .append(box_text(page.source_media_box)).append("\n");
        block.append(inspected_pdf ? "  Inspected source CropBox: " : "  Caller CropBox: ")
            .append(optional_box_text(page.source_crop_box)).append("\n");
        block.append(inspected_pdf ? "  Inspected source BleedBox: " : "  Caller BleedBox: ")
            .append(optional_box_text(page.source_bleed_box)).append("\n");
        block.append(inspected_pdf ? "  Inspected source TrimBox: " : "  Caller TrimBox: ")
            .append(optional_box_text(page.source_trim_box)).append("\n");
        block.append(inspected_pdf ? "  Inspected source ArtBox: " : "  Caller ArtBox: ")
            .append(optional_box_text(page.source_art_box)).append("\n");
        block.append("  Output MediaBox: ").append(box_text(page.output_media_box)).append("\n");
        block.append("  Output CropBox: ").append(optional_box_text(page.output_crop_box)).append("\n");
        block.append("  Output BleedBox: ").append(optional_box_text(page.output_bleed_box)).append("\n");
        block.append("  Output TrimBox: ").append(optional_box_text(page.output_trim_box)).append("\n");
        block.append("  Output ArtBox: ").append(optional_box_text(page.output_art_box)).append("\n");
        block.append("  Rotation: raw ").append(std::to_string(page.raw_source_rotation_degrees))
            .append("°, normalized source ").append(std::to_string(page.source_rotation_degrees))
            .append("°, output ").append(std::to_string(page.output_rotation_degrees)).append("°\n");
        block.append("  UserUnit: ").append(number(page.source_user_unit)).append(" → ")
            .append(number(page.output_user_unit)).append("\n");
        block.append("  Displayed source: ").append(number(page.displayed_source_width_points))
            .append(" × ").append(number(page.displayed_source_height_points)).append(" pt\n");
        block.append("  Target canvas: ").append(number(page.target_canvas_width_points))
            .append(" × ").append(number(page.target_canvas_height_points)).append(" pt\n");
        block.append("  Uniform content scale: ").append(number(page.uniform_content_scale)).append("\n");
        block.append("  Content matrix [a b c d e f]: ")
            .append(number(page.content_transform.a)).append(" ")
            .append(number(page.content_transform.b)).append(" ")
            .append(number(page.content_transform.c)).append(" ")
            .append(number(page.content_transform.d)).append(" ")
            .append(number(page.content_transform.e)).append(" ")
            .append(number(page.content_transform.f)).append("\n");
        block.append("  Translation required: ").append(page.origin_translation_required ? "yes" : "no")
            .append("; rotation transform: ").append(page.rotation_transform_required ? "yes" : "no")
            .append("; scaling: ").append(page.scale_transform_required ? "yes" : "no")
            .append("; displayed size changed: ").append(page.page_size_changed ? "yes\n" : "no\n");
        append_bounded(details, block, truncated);
        if (truncated) break;
    }
    if (!truncated && page_count < report.pages.size()) {
        append_bounded(details, "\n[Desktop display capped at 500 page plans; all pages were considered by the planner.]\n",
                       truncated);
    }
    append_bounded(details, "\nFindings\n", truncated);
    for (const auto& finding : report.findings) {
        std::string line;
        line.reserve(600U);
        line.append("\n").append(pdf::to_string(finding.severity)).append("  ")
            .append(pdf::to_string(finding.kind));
        if (finding.page_number) line.append("  Page ").append(std::to_string(*finding.page_number));
        else line.append("  Document-wide");
        line.append("\n  ").append(finding.explanation).append("\n");
        append_bounded(details, line, truncated);
        if (truncated) break;
    }
    if (report.findings.empty()) append_bounded(details, "\nNo planner findings were reported. This is not PDF validation.\n", truncated);
    append_bounded(details, "\nUnsupported coverage disclosed by the planner\n", truncated);
    for (const auto& limitation : report.unsupported_coverage) {
        append_bounded(details, "• ", truncated);
        append_bounded(details, limitation, truncated);
        append_bounded(details, "\n", truncated);
    }
    return {std::move(summary), std::move(details)};
}

[[nodiscard]] std::pair<std::string, std::string>
format_local_pdf_review(const pdf::PdfGeometryQpdfInspection& inspection,
                        const pdf::PdfGeometryNormalizationReport& report) {
    auto formatted = format_plan(report, true);
    formatted.first.append("\nqpdf object count: ").append(std::to_string(inspection.object_count)).append("\n");
    formatted.first.append("qpdf stream count: ").append(std::to_string(inspection.stream_count)).append("\n");
    formatted.first.append("qpdf warnings: ").append(inspection.qpdf_warnings_free ? "none reported\n" : "reported; see limitations below\n");

    std::string details;
    details.reserve(std::min<std::size_t>(formatted.second.size() + 4096U, kMaximumPaneBytes));
    bool truncated = false;
    append_bounded(details, "Direct PDF inspection coverage (qpdf)\n", truncated);
    append_bounded(details, "Objects inspected: ", truncated);
    append_bounded(details, std::to_string(inspection.object_count), truncated);
    append_bounded(details, "; streams inspected: ", truncated);
    append_bounded(details, std::to_string(inspection.stream_count), truncated);
    append_bounded(details, inspection.qpdf_warnings_free ? "; no qpdf warnings reported.\n" : "; qpdf reported warnings.\n", truncated);
    append_bounded(details, "\nInspector limitations and unsupported coverage\n", truncated);
    if (inspection.limitations.empty()) {
        append_bounded(details, "No additional inspector limitations were reported.\n", truncated);
    } else {
        for (const auto& limitation : inspection.limitations) {
            append_bounded(details, "• ", truncated);
            append_bounded(details, limitation, truncated);
            append_bounded(details, "\n", truncated);
        }
    }
    append_bounded(details, "\nPlanner page review and findings\n", truncated);
    append_bounded(details, formatted.second, truncated);
    return {std::move(formatted.first), std::move(details)};
}

[[nodiscard]] std::string format_saved_copy(const pdf::PdfGeometryQpdfSavedCopy& saved) {
    std::string details;
    details.reserve(2048U);
    details.append("Verified normalized copy saved to the explicitly selected destination.\n\n");
    details.append("Output PDF bytes: ").append(std::to_string(saved.exact_output_bytes)).append("\n");
    details.append("Output SHA-256: ").append(saved.output_sha256).append("\n");
    details.append("Exact output readback verified: ").append(saved.exact_readback_verified ? "yes\n" : "no\n");
    details.append("Page geometry verification: ").append(pdf::to_string(saved.verification.status)).append("\n");
    details.append("Pages normalized: ").append(std::to_string(saved.plan.page_count)).append("\n");
    details.append("Vector streams preserved without rasterization: ")
        .append(saved.verification.vector_content_preservation_confirmed ? "yes\n" : "not independently established\n");
    details.append("Embedded image samples resampled: ")
        .append(saved.plan.embedded_image_samples_resampled_by_plan ? "yes\n" : "no\n");
    details.append("\nThe backend reopened the saved copy and verified its page geometry and preserved content-stream fingerprints.\n");
    return details;
}

[[nodiscard]] std::string format_verification(const pdf::PdfGeometryNormalizationVerification& result) {
    std::string text;
    text.reserve(1600U);
    text.append("Verification status: ").append(pdf::to_string(result.status)).append("\n\n");
    text.append("Writer-evidence fields complete: ").append(result.writer_evidence_complete ? "yes\n" : "no\n");
    text.append("Output page geometry matched plan: ").append(result.output_geometry_verified ? "yes\n" : "no\n");
    text.append("Vector content preservation confirmed by supplied attestation: ")
        .append(result.vector_content_preservation_confirmed ? "yes\n" : "no\n");
    text.append("Embedded image samples preservation confirmed by supplied attestation: ")
        .append(result.embedded_image_samples_preservation_confirmed ? "yes\n" : "no\n");
    text.append("Normalized output verified by the API from supplied evidence: ")
        .append(result.normalized_output_verified ? "yes\n" : "no\n");
    text.append("PDF change confirmed from differing supplied SHA-256 digests: ")
        .append(result.pdf_change_confirmed ? "yes\n" : "no\n");
    text.append("Exact output bytes measured: ");
    if (result.exact_output_pdf_bytes) text.append(std::to_string(*result.exact_output_pdf_bytes)).append("\n");
    else text.append("no\n");
    text.append("\nThese results check the caller's evidence fields and supplied reopened page facts. This workspace does not open the written PDF or independently inspect vector or image preservation.\n");
    return text;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_manifest(std::string& error) {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a caller-supplied PDF geometry facts manifest");
    chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("JSON files\t*.json\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The native file picker could not open.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string path_text(filename);
    if (path_text.size() > kMaximumPathBytes) {
        error = "The manifest path exceeds the 16 KiB path limit.";
        return std::nullopt;
    }
    try {
        return std::filesystem::u8path(path_text);
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::optional<std::filesystem::path> choose_pdf_path(
    std::string_view title, bool save, std::string& error) {
    Fl_Native_File_Chooser chooser;
    const std::string title_text(title);
    chooser.title(title_text.c_str());
    chooser.type(save ? Fl_Native_File_Chooser::BROWSE_SAVE_FILE : Fl_Native_File_Chooser::BROWSE_FILE);
    chooser.options(0);
    chooser.filter("PDF files\t*.pdf\nAll files\t*");
    if (chooser.show() != 0) {
        if (chooser.errmsg() != nullptr) error = "The native file picker could not open.";
        return std::nullopt;
    }
    const char* filename = chooser.filename();
    if (filename == nullptr || filename[0] == '\0') return std::nullopt;
    const std::string path_text(filename);
    if (path_text.size() > kMaximumPathBytes) {
        error = "The PDF path exceeds the 16 KiB path limit.";
        return std::nullopt;
    }
    try {
        return std::filesystem::u8path(path_text);
    } catch (const std::exception&) {
        error = "The selected path could not be represented as UTF-8.";
        return std::nullopt;
    }
}

[[nodiscard]] std::filesystem::path make_private_stage_path(
    const std::filesystem::path& output_path) {
    static std::atomic<std::uint64_t> sequence{};
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto nonce = std::to_string(static_cast<std::uint64_t>(tick)) + "-" +
                       std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed));
#if defined(_WIN32)
    std::filesystem::path::string_type name = L".nudglet-pdf-geometry-";
    name.append(nonce.begin(), nonce.end());
    name.append(L".stage.pdf");
#else
    std::filesystem::path::string_type name = ".nudglet-pdf-geometry-" + nonce + ".stage.pdf";
#endif
    return output_path.parent_path() / std::filesystem::path(std::move(name));
}

[[nodiscard]] bool publish_without_overwrite(const std::filesystem::path& stage,
                                             const std::filesystem::path& destination,
                                             bool& stage_removed) {
    stage_removed = false;
#if defined(_WIN32)
    if (MoveFileW(stage.c_str(), destination.c_str()) == 0) return false;
    stage_removed = true;
    return true;
#else
    if (::link(stage.c_str(), destination.c_str()) != 0) return false;
    if (::unlink(stage.c_str()) == 0) stage_removed = true;
    return true;
#endif
}

void remove_created_stage(const std::filesystem::path& stage) noexcept {
    std::error_code error;
    (void)std::filesystem::remove(stage, error);
}

void set_label(Fl_Box* box, std::string_view text) {
    if (box != nullptr) box->copy_label(std::string(text).c_str());
}

Fl_Multiline_Output* make_output(int x, int y, int width, int height) {
    auto* output = new Fl_Multiline_Output(x, y, width, height);
    output->textsize(12);
    output->maximum_size(static_cast<int>(kMaximumPaneBytes));
    output->wrap(1);
    return output;
}

Fl_Multiline_Input* make_input(int x, int y, int width, int height) {
    auto* input = new Fl_Multiline_Input(x, y, width, height);
    input->textsize(12);
    input->maximum_size(static_cast<int>(kMaximumManifestBytes));
    input->wrap(1);
    return input;
}

} // namespace

class PdfGeometryNormalizerWorkspace::Impl final {
public:
    explicit Impl(Fl_Tabs& parent) : parent_(&parent) { build_ui(); }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        cancellation_.request_stop();
        if (worker_.joinable()) {
            worker_.request_stop();
            worker_.join();
        }
        if (page_ != nullptr) {
            parent_->remove(page_);
            delete page_;
        }
    }

private:
    static void action_callback(Fl_Widget*, void* data) {
        auto* context = static_cast<ActionContext*>(data);
        if (context == nullptr || context->owner == nullptr) return;
        static_cast<Impl*>(context->owner)->handle_action(context->action);
    }

    static void facts_changed_callback(Fl_Widget*, void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self != nullptr) self->invalidate_plan();
    }

    static void poll_callback(void* data) {
        auto* self = static_cast<Impl*>(data);
        if (self == nullptr) return;
        self->poll_scheduled_ = false;
        self->poll_completion();
        if (self->busy_) self->schedule_poll();
    }

    void schedule_poll() {
        if (poll_scheduled_) return;
        poll_scheduled_ = true;
        Fl::add_timeout(kPollSeconds, poll_callback, this);
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = ActionContext{this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void build_ui() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int left = x + 16;
        const int full = std::max(180, width - 32);

        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "PDF Geometry Normalizer");
        page_->begin();
        auto* intro = new Fl_Box(left, y + 8, full, 46,
            "Review caller-supplied geometry facts or inspect a bounded local PDF with qpdf. The local PDF path can save a verified normalized copy after you review its page geometry and coverage.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);
        cancel_button_ = new Fl_Button(left + 190, y + 60, 90, 32, "Cancel");
        cancel_button_->deactivate();
        status_ = new Fl_Box(left + 292, y + 58, std::max(100, full - 292), 36,
                             "No PDF facts have been inspected; provide a JSON facts manifest.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        status_->labelsize(12);

        workspace_tabs_ = new Fl_Tabs(left, y + 101, full, std::max(200, height - 113));
        workspace_tabs_->begin();

        facts_tab_ = new Fl_Group(left, y + 124, full, std::max(170, height - 136), "Facts manifest");
        facts_tab_->begin();
        auto* facts_note = new Fl_Box(left + 10, y + 130, std::max(150, full - 20), 40,
            "Every page box, rotation, UserUnit, and source digest below is caller-supplied. These are facts supplied by you or a configured PDF provider and are never verified against a PDF here. This caller-facts preview does not parse or write PDF bytes; loading a manifest does not open its referenced PDF.");
        facts_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        facts_note->labelsize(11);
        choose_facts_button_ = new Fl_Button(left + 10, y + 174, 190, 32, "Open facts manifest…");
        plan_button_ = new Fl_Button(left + 210, y + 174, 170, 32, "Plan transform");
        plan_button_->labelfont(FL_BOLD);
        facts_input_ = make_input(left + 10, y + 214, std::max(120, full - 20),
                                  std::max(110, height - 244));
        facts_input_->value("{\n  \"pages\": []\n}\n");
        facts_input_->callback(facts_changed_callback, this);
        bind(choose_facts_button_, Action::choose_facts, 0U);
        bind(plan_button_, Action::plan, 1U);
        facts_tab_->end();

        plan_tab_ = new Fl_Group(left, y + 124, full, std::max(170, height - 136), "Plan preview");
        plan_tab_->begin();
        auto* plan_summary_caption = new Fl_Box(left + 10, y + 130, std::max(120, full - 20), 22,
                                                "Transform summary — plan only");
        plan_summary_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        plan_summary_caption->labelfont(FL_BOLD);
        plan_summary_ = make_output(left + 10, y + 154, std::max(120, full - 20), 150);
        plan_summary_->value("No plan is available. Plan the caller-supplied facts first.");
        auto* plan_details_caption = new Fl_Box(left + 10, y + 312, std::max(120, full - 20), 22,
                                                "Per-page transform preview, findings, and unsupported coverage");
        plan_details_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        plan_details_caption->labelfont(FL_BOLD);
        plan_details_ = make_output(left + 10, y + 336, std::max(120, full - 20),
                                    std::max(100, height - 352));
        plan_details_->value("No page transforms are available yet.");
        plan_tab_->end();

        evidence_tab_ = new Fl_Group(left, y + 124, full, std::max(170, height - 136), "Writer evidence");
        evidence_tab_->begin();
        auto* evidence_note = new Fl_Box(left + 10, y + 130, std::max(150, full - 20), 50,
            "Optional: supply evidence from a separate PDF writer and parser. All fields are caller attestations or reopened facts; this workspace cannot independently inspect them.");
        evidence_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        evidence_note->labelsize(11);
        verify_button_ = new Fl_Button(left + 10, y + 184, 210, 32, "Check supplied evidence");
        verify_button_->deactivate();
        auto* evidence_caption = new Fl_Box(left + 10, y + 222, std::max(120, full - 20), 22,
                                            "Caller-supplied writer-evidence JSON");
        evidence_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        evidence_input_ = make_input(left + 10, y + 246, std::max(120, full - 20),
                                     std::max(100, (height - 340) / 2));
        evidence_input_->value("{\n  \"write_completed\": false,\n  \"exact_output_bytes_measured\": false,\n  \"output_pdf_bytes\": null,\n  \"selected_plan_applied\": false,\n  \"output_reopened_and_inspected\": false,\n  \"vector_content_preserved\": false,\n  \"embedded_image_samples_preserved\": false,\n  \"output_sha256\": \"\",\n  \"pages\": []\n}\n");
        auto* verification_caption = new Fl_Box(left + 10, y + 252 + std::max(100, (height - 340) / 2),
                                                std::max(120, full - 20), 22,
                                                "Evidence-check result — not an independent PDF inspection");
        verification_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        verification_caption->labelfont(FL_BOLD);
        verification_output_ = make_output(left + 10,
            y + 276 + std::max(100, (height - 340) / 2), std::max(120, full - 20),
            std::max(80, height - (300 + std::max(100, (height - 340) / 2))));
        verification_output_->value("No writer evidence has been checked.");
        bind(verify_button_, Action::verify, 2U);
        evidence_tab_->end();

        local_pdf_tab_ = new Fl_Group(left, y + 124, full, std::max(170, height - 136), "Local PDF");
        local_pdf_tab_->begin();
        auto* local_pdf_note = new Fl_Box(left + 10, y + 130, std::max(150, full - 20), 54,
            "Inspect one regular local PDF (up to 128 MiB) with qpdf. Page geometry, findings, and unsupported coverage are shown before saving. Supported edits preserve vector streams and embedded image samples without rasterization; unsupported document structures fail closed.");
        local_pdf_note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        local_pdf_note->labelsize(11);
        choose_pdf_button_ = new Fl_Button(left + 10, y + 190, 170, 32, "Open local PDF…");
        inspect_pdf_button_ = new Fl_Button(left + 190, y + 190, 150, 32, "Inspect PDF");
        inspect_pdf_button_->deactivate();
        save_copy_button_ = new Fl_Button(left + 350, y + 190, 210, 32, "Save normalized copy…");
        save_copy_button_->deactivate();
        local_pdf_status_ = new Fl_Box(left + 10, y + 228, std::max(120, full - 20), 36,
                                       "No local PDF has been selected.");
        local_pdf_status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        local_pdf_status_->labelsize(11);
        auto* local_pdf_summary_caption = new Fl_Box(left + 10, y + 268, std::max(120, full - 20), 22,
                                                     "Local PDF review — transform summary");
        local_pdf_summary_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        local_pdf_summary_caption->labelfont(FL_BOLD);
        local_pdf_summary_ = make_output(left + 10, y + 292, std::max(120, full - 20), 112);
        local_pdf_summary_->value("Open and inspect a local PDF to review its measured page geometry.");
        auto* local_pdf_details_caption = new Fl_Box(left + 10, y + 410, std::max(120, full - 20), 22,
                                                    "Per-page geometry, findings, and qpdf support coverage");
        local_pdf_details_caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        local_pdf_details_caption->labelfont(FL_BOLD);
        local_pdf_details_ = make_output(left + 10, y + 434, std::max(120, full - 20),
                                         std::max(100, height - 450));
        local_pdf_details_->value("No local PDF inspection is available.");
        bind(choose_pdf_button_, Action::choose_pdf, 3U);
        bind(inspect_pdf_button_, Action::inspect_pdf, 4U);
        bind(save_copy_button_, Action::save_copy, 5U);
        local_pdf_tab_->end();

        workspace_tabs_->end();
        page_->end();
        parent_->end();
    }

    void set_busy(bool busy) {
        busy_ = busy;
        if (choose_facts_button_ != nullptr) busy ? choose_facts_button_->deactivate() : choose_facts_button_->activate();
        if (plan_button_ != nullptr) busy ? plan_button_->deactivate() : plan_button_->activate();
        if (choose_pdf_button_ != nullptr) busy ? choose_pdf_button_->deactivate() : choose_pdf_button_->activate();
        if (inspect_pdf_button_ != nullptr) {
            if (busy || selected_pdf_path_.empty()) inspect_pdf_button_->deactivate();
            else inspect_pdf_button_->activate();
        }
        if (save_copy_button_ != nullptr) {
            if (busy || !local_reviewed_plan_) save_copy_button_->deactivate();
            else save_copy_button_->activate();
        }
        if (facts_input_ != nullptr) busy ? facts_input_->deactivate() : facts_input_->activate();
        if (evidence_input_ != nullptr) busy ? evidence_input_->deactivate() : evidence_input_->activate();
        if (cancel_button_ != nullptr) busy ? cancel_button_->activate() : cancel_button_->deactivate();
        if (verify_button_ != nullptr) {
            if (busy || !plan_) verify_button_->deactivate();
            else verify_button_->activate();
        }
    }

    void invalidate_plan() {
        if (busy_) return;
        plan_.reset();
        plan_source_snapshot_.clear();
        if (plan_summary_ != nullptr) plan_summary_->value("Facts changed. Build a new plan before reviewing writer evidence.");
        if (plan_details_ != nullptr) plan_details_->value("");
        if (verification_output_ != nullptr) verification_output_->value("Facts changed; any previous verification result was cleared.");
        if (verify_button_ != nullptr) verify_button_->deactivate();
        if (status_ != nullptr) set_label(status_, "Facts changed. Any old plan and evidence result are invalidated.");
    }

    void invalidate_local_review(std::string_view message) {
        local_reviewed_plan_.reset();
        local_reviewed_source_sha256_.clear();
        const std::string text(message);
        if (local_pdf_summary_ != nullptr) local_pdf_summary_->value(text.c_str());
        if (local_pdf_details_ != nullptr) local_pdf_details_->value("");
        if (save_copy_button_ != nullptr) save_copy_button_->deactivate();
        if (local_pdf_status_ != nullptr) set_label(local_pdf_status_, text);
    }

    void handle_action(Action action) {
        switch (action) {
        case Action::choose_facts:
            begin_load_facts();
            break;
        case Action::plan:
            begin_plan();
            break;
        case Action::cancel:
            if (busy_) {
                cancellation_.request_stop();
                set_label(status_, "Cancellation requested. Local file reading and writing observe it between bounded operations; qpdf may finish its current parse first.");
                cancel_button_->deactivate();
            }
            break;
        case Action::verify:
            begin_verification();
            break;
        case Action::choose_pdf:
            choose_local_pdf();
            break;
        case Action::inspect_pdf:
            begin_local_inspection();
            break;
        case Action::save_copy:
            begin_save_copy();
            break;
        }
    }

    void launch(CompletionFunction job, std::string_view status) {
        if (busy_) return;
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(completion_mutex_);
            completion_.reset();
        }
        cancellation_ = std::stop_source{};
        const auto token = cancellation_.get_token();
        set_busy(true);
        set_label(status_, status);
        try {
            worker_ = std::jthread([this, token, job = std::move(job)](std::stop_token thread_stop) mutable {
                Completion completed;
                try {
                    completed = job(token);
                } catch (const std::exception&) {
                    completed.load_status = "The bounded local geometry operation stopped after an internal processing error.";
                } catch (...) {
                    completed.load_status = "The bounded local geometry operation stopped after an internal processing error.";
                }
                if (token.stop_requested() || thread_stop.stop_requested()) {
                    completed = Completion{};
                    completed.load_status = "Operation canceled; no partial result was retained.";
                }
                std::lock_guard lock(completion_mutex_);
                completion_ = std::move(completed);
            });
            schedule_poll();
        } catch (const std::exception&) {
            set_busy(false);
            set_label(status_, "The local geometry worker could not be started.");
        }
    }

    void begin_load_facts() {
        if (busy_) return;
        std::string error;
        const auto selected = choose_manifest(error);
        if (!selected) {
            if (!error.empty()) set_label(status_, error);
            return;
        }
        const auto path = *selected;
        launch([path](std::stop_token token) {
            Completion completed;
            auto read = read_local_manifest(path, token);
            if (!read.error.empty()) {
                completed.load_status = std::move(read.error);
                return completed;
            }
            if (read.contents.empty()) {
                completed.load_status = "The selected facts manifest is empty.";
                return completed;
            }
            completed.is_load = true;
            completed.loaded_facts = std::move(read.contents);
            completed.load_status = "Caller-supplied facts manifest loaded locally; referenced PDF bytes were not opened.";
            return completed;
        }, "Reading a bounded local facts manifest…");
    }

    void choose_local_pdf() {
        if (busy_) return;
        std::string error;
        const auto selected = choose_pdf_path("Choose a local PDF to inspect", false, error);
        if (!selected) {
            if (!error.empty()) set_label(status_, error);
            return;
        }
        if (path_is_remote_or_unclassified(*selected)) {
            set_label(status_, "Network and unclassified Windows drives are not opened; choose a local drive.");
            return;
        }
        selected_pdf_path_ = *selected;
        invalidate_local_review("A new local PDF is selected. Inspect it before reviewing or saving a copy.");
        if (inspect_pdf_button_ != nullptr) inspect_pdf_button_->activate();
        set_label(status_, "Local PDF selected. Inspect its page geometry and coverage before saving a copy.");
    }

    void begin_local_inspection() {
        if (busy_) return;
        if (selected_pdf_path_.empty()) {
            set_label(status_, "Choose a local PDF before inspection.");
            return;
        }
        const auto source_path = selected_pdf_path_;
        invalidate_local_review("A local PDF inspection is running. Saving stays disabled until review completes.");
        launch([source_path](std::stop_token token) {
            Completion completed;
            LocalInspectionCompletion local;
            local.source_path = source_path;
            auto inspected = pdf::inspect_pdf_geometry_file(source_path, {}, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&inspected)) {
                local.status = "Local PDF inspection could not complete (";
                local.status.append(nudglet::to_string(error->code)).append("): ").append(error->message);
                completed.local_inspection = std::move(local);
                return completed;
            }
            if (token.stop_requested()) {
                local.status = "Local PDF inspection was canceled; no review was retained.";
                completed.local_inspection = std::move(local);
                return completed;
            }
            auto inspection = std::get<pdf::PdfGeometryQpdfInspection>(std::move(inspected));
            if (inspection.document_facts.source_sha256.size() != 64U) {
                local.status = "The inspector did not provide a complete source digest; saving is disabled.";
                completed.local_inspection = std::move(local);
                return completed;
            }
            auto planned = pdf::plan_pdf_geometry_normalization(inspection.document_facts, {}, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&planned)) {
                local.status = "The inspected page facts could not be planned (";
                local.status.append(nudglet::to_string(error->code)).append("): ").append(error->message);
                completed.local_inspection = std::move(local);
                return completed;
            }
            if (token.stop_requested()) {
                local.status = "Local PDF planning was canceled; no review was retained.";
                completed.local_inspection = std::move(local);
                return completed;
            }
            local.report = std::get<pdf::PdfGeometryNormalizationReport>(std::move(planned));
            local.source_sha256 = local.report->source_sha256;
            auto formatted = format_local_pdf_review(inspection, *local.report);
            local.summary = std::move(formatted.first);
            local.details = std::move(formatted.second);
            local.status = "Local PDF inspected with qpdf. Review the page transforms and disclosed coverage before saving a copy.";
            completed.local_inspection = std::move(local);
            return completed;
        }, "Inspecting the bounded local PDF with qpdf and planning page transforms…");
    }

    void begin_save_copy() {
        if (busy_) return;
        if (!local_reviewed_plan_ || local_reviewed_source_sha256_.size() != 64U ||
            selected_pdf_path_.empty() || local_reviewed_path_ != selected_pdf_path_) {
            set_label(status_, "Inspect and review the currently selected local PDF before saving a copy.");
            return;
        }
        std::string error;
        const auto selected_output = choose_pdf_path("Save a normalized PDF copy", true, error);
        if (!selected_output) {
            if (!error.empty()) set_label(status_, error);
            return;
        }
        if (path_is_remote_or_unclassified(*selected_output)) {
            set_label(status_, "Network and unclassified Windows drives are not used for PDF output; choose a local drive.");
            return;
        }
        const auto source_path = selected_pdf_path_;
        const auto output_path = *selected_output;
        const auto reviewed_sha256 = local_reviewed_source_sha256_;
        launch([source_path, output_path, reviewed_sha256](std::stop_token token) {
            Completion completed;
            LocalSaveCompletion save;
            const auto stage_path = make_private_stage_path(output_path);
            auto normalized = pdf::normalize_pdf_geometry_file(source_path, stage_path, {}, {}, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&normalized)) {
                save.status = "The normalized copy could not be prepared safely (";
                save.status.append(nudglet::to_string(error->code)).append("): ").append(error->message);
                completed.local_save = std::move(save);
                return completed;
            }
            auto saved = std::get<pdf::PdfGeometryQpdfSavedCopy>(std::move(normalized));
            if (token.stop_requested()) {
                remove_created_stage(stage_path);
                save.status = "Copy saving was canceled; the staged copy was removed and no destination was published.";
                completed.local_save = std::move(save);
                return completed;
            }
            if (saved.plan.source_sha256 != reviewed_sha256) {
                remove_created_stage(stage_path);
                save.status = "The source PDF changed after review. No destination copy was published; inspect it again.";
                completed.local_save = std::move(save);
                return completed;
            }
            bool stage_removed = false;
            if (!publish_without_overwrite(stage_path, output_path, stage_removed)) {
                remove_created_stage(stage_path);
                save.status = "The selected destination already exists or could not be published safely. No copy was saved.";
                completed.local_save = std::move(save);
                return completed;
            }
            saved.output_path = output_path;
            save.details = format_saved_copy(saved);
            if (!stage_removed) {
                save.details.append("\nThe verified destination is complete; a private staging link remains because it could not be removed.");
            }
            save.status = "Verified normalized PDF copy saved. The destination was created without overwriting an existing file.";
            save.saved_copy = std::move(saved);
            completed.local_save = std::move(save);
            return completed;
        }, "Normalizing the reviewed PDF, verifying a staged copy, and saving without overwrite…");
        if (local_pdf_status_ != nullptr) {
            set_label(local_pdf_status_, "Preparing a staged copy. The chosen destination is not published until digest and output verification succeed.");
        }
    }

    void begin_plan() {
        const char* raw = facts_input_->value();
        const std::string source_snapshot = raw == nullptr ? std::string{} : std::string(raw);
        if (source_snapshot.size() > kMaximumManifestBytes) {
            set_label(status_, "The facts manifest exceeds the 16 MiB limit.");
            return;
        }
        launch([source_snapshot](std::stop_token token) {
            Completion completed;
            PlanCompletion plan_result;
            plan_result.source_snapshot = source_snapshot;
            auto parsed = parse_plan_manifest(source_snapshot);
            if (const auto* error = std::get_if<std::string>(&parsed)) {
                plan_result.status = *error;
                completed.plan = std::move(plan_result);
                return completed;
            }
            if (token.stop_requested()) {
                plan_result.status = "Geometry planning was canceled after manifest parsing.";
                completed.plan = std::move(plan_result);
                return completed;
            }
            auto input = std::get<ParsedPlanInput>(std::move(parsed));
            auto planned = pdf::plan_pdf_geometry_normalization(input.facts, input.options, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&planned)) {
                plan_result.status = "Geometry planning could not complete (";
                plan_result.status.append(nudglet::to_string(error->code)).append("): ").append(error->message);
            } else if (token.stop_requested()) {
                plan_result.status = "Geometry planning was canceled; no partial plan was retained.";
            } else {
                plan_result.report = std::get<pdf::PdfGeometryNormalizationReport>(std::move(planned));
                auto formatted = format_plan(*plan_result.report);
                plan_result.summary = std::move(formatted.first);
                plan_result.details = std::move(formatted.second);
                plan_result.status = "Transform plan ready from caller-supplied facts. No PDF output was written.";
            }
            completed.plan = std::move(plan_result);
            return completed;
        }, "Parsing the caller-supplied manifest and planning page transforms…");
        plan_.reset();
        plan_source_snapshot_.clear();
        if (verification_output_ != nullptr) verification_output_->value("A new plan is running; the previous evidence result was cleared.");
        if (verify_button_ != nullptr) verify_button_->deactivate();
    }

    void begin_verification() {
        if (!plan_) {
            set_label(status_, "Build a current plan before checking writer evidence.");
            return;
        }
        const char* raw_facts = facts_input_->value();
        const std::string current_facts = raw_facts == nullptr ? std::string{} : std::string(raw_facts);
        if (current_facts != plan_source_snapshot_) {
            invalidate_plan();
            set_label(status_, "Facts changed after planning. Rebuild the plan before verification.");
            return;
        }
        const char* raw_evidence = evidence_input_->value();
        const std::string evidence_source = raw_evidence == nullptr ? std::string{} : std::string(raw_evidence);
        if (evidence_source.size() > kMaximumManifestBytes) {
            set_label(status_, "The writer-evidence manifest exceeds the 16 MiB limit.");
            return;
        }
        const auto report = *plan_;
        launch([report, evidence_source](std::stop_token token) {
            Completion completed;
            VerificationCompletion verification;
            auto parsed = parse_writer_evidence(evidence_source);
            if (const auto* error = std::get_if<std::string>(&parsed)) {
                verification.status = *error;
                completed.verification = std::move(verification);
                return completed;
            }
            if (token.stop_requested()) {
                verification.status = "Writer-evidence verification was canceled after manifest parsing.";
                completed.verification = std::move(verification);
                return completed;
            }
            auto evidence = std::get<pdf::PdfGeometryWriterEvidence>(std::move(parsed));
            auto verified = pdf::verify_pdf_geometry_normalization(report, evidence, 0.01, token);
            if (const auto* error = std::get_if<nudglet::OperationError>(&verified)) {
                verification.status = "Evidence check could not complete (";
                verification.status.append(nudglet::to_string(error->code)).append("): ").append(error->message);
            } else if (token.stop_requested()) {
                verification.status = "Writer-evidence verification was canceled; no result was retained.";
            } else {
                verification.details = format_verification(std::get<pdf::PdfGeometryNormalizationVerification>(verified));
                verification.status = "The core checked the supplied evidence against the plan. It did not inspect the actual output PDF.";
            }
            completed.verification = std::move(verification);
            return completed;
        }, "Checking caller-supplied writer evidence against the current plan…");
    }

    void poll_completion() {
        std::optional<Completion> completed;
        {
            std::lock_guard lock(completion_mutex_);
            if (!completion_) return;
            completed = std::move(completion_);
            completion_.reset();
        }
        if (worker_.joinable()) worker_.join();
        set_busy(false);
        if (completed->is_load) {
            facts_input_->value(completed->loaded_facts.c_str());
            invalidate_plan();
            if (!completed->load_status.empty()) set_label(status_, completed->load_status);
        } else if (completed->plan) {
            auto& result = *completed->plan;
            plan_summary_->value(result.summary.empty() ? result.status.c_str() : result.summary.c_str());
            plan_details_->value(result.details.c_str());
            if (result.report) {
                plan_source_snapshot_ = std::move(result.source_snapshot);
                plan_ = std::move(result.report);
            } else {
                plan_.reset();
                plan_source_snapshot_.clear();
            }
            if (verify_button_ != nullptr) {
                if (plan_) verify_button_->activate();
                else verify_button_->deactivate();
            }
            if (!result.status.empty()) set_label(status_, result.status);
        } else if (completed->verification) {
            auto& result = *completed->verification;
            verification_output_->value(result.details.empty() ? result.status.c_str() : result.details.c_str());
            if (!result.status.empty()) set_label(status_, result.status);
        } else if (completed->local_inspection) {
            auto& result = *completed->local_inspection;
            if (local_pdf_summary_ != nullptr) {
                local_pdf_summary_->value(result.summary.empty() ? result.status.c_str() : result.summary.c_str());
            }
            if (local_pdf_details_ != nullptr) local_pdf_details_->value(result.details.c_str());
            if (result.report) {
                local_reviewed_path_ = result.source_path;
                local_reviewed_source_sha256_ = std::move(result.source_sha256);
                local_reviewed_plan_ = std::move(result.report);
                if (save_copy_button_ != nullptr) save_copy_button_->activate();
            } else {
                local_reviewed_path_.clear();
                local_reviewed_source_sha256_.clear();
                local_reviewed_plan_.reset();
                if (save_copy_button_ != nullptr) save_copy_button_->deactivate();
            }
            if (local_pdf_status_ != nullptr && !result.status.empty()) set_label(local_pdf_status_, result.status);
            if (!result.status.empty()) set_label(status_, result.status);
        } else if (completed->local_save) {
            auto& result = *completed->local_save;
            if (local_pdf_summary_ != nullptr && result.saved_copy && !result.details.empty()) {
                std::string summary = local_pdf_summary_->value() == nullptr
                    ? std::string{} : std::string(local_pdf_summary_->value());
                summary.append("\n\nSaved copy result\n").append(result.details);
                if (summary.size() > kMaximumPaneBytes) summary.resize(kMaximumPaneBytes);
                local_pdf_summary_->value(summary.c_str());
            }
            if (local_pdf_status_ != nullptr && !result.status.empty()) set_label(local_pdf_status_, result.status);
            if (!result.status.empty()) set_label(status_, result.status);
        } else if (!completed->load_status.empty()) {
            set_label(status_, completed->load_status);
        }
        page_->redraw();
    }

    Fl_Tabs* parent_{};
    Fl_Group* page_{};
    Fl_Tabs* workspace_tabs_{};
    Fl_Group* facts_tab_{};
    Fl_Group* plan_tab_{};
    Fl_Group* evidence_tab_{};
    Fl_Group* local_pdf_tab_{};
    Fl_Button* choose_facts_button_{};
    Fl_Button* plan_button_{};
    Fl_Button* cancel_button_{};
    Fl_Button* verify_button_{};
    Fl_Button* choose_pdf_button_{};
    Fl_Button* inspect_pdf_button_{};
    Fl_Button* save_copy_button_{};
    Fl_Box* status_{};
    Fl_Box* local_pdf_status_{};
    Fl_Multiline_Input* facts_input_{};
    Fl_Multiline_Input* evidence_input_{};
    Fl_Multiline_Output* plan_summary_{};
    Fl_Multiline_Output* plan_details_{};
    Fl_Multiline_Output* verification_output_{};
    Fl_Multiline_Output* local_pdf_summary_{};
    Fl_Multiline_Output* local_pdf_details_{};
    std::optional<pdf::PdfGeometryNormalizationReport> plan_;
    std::optional<pdf::PdfGeometryNormalizationReport> local_reviewed_plan_;
    std::filesystem::path selected_pdf_path_;
    std::filesystem::path local_reviewed_path_;
    std::string local_reviewed_source_sha256_;
    std::string plan_source_snapshot_;
    std::jthread worker_;
    std::stop_source cancellation_;
    std::mutex completion_mutex_;
    std::optional<Completion> completion_;
    std::array<ActionContext, 6U> contexts_{};
    bool busy_{};
    bool poll_scheduled_{};
};

PdfGeometryNormalizerWorkspace::PdfGeometryNormalizerWorkspace(Fl_Tabs& parent_tabs)
    : impl_(std::make_unique<Impl>(parent_tabs)) {}

PdfGeometryNormalizerWorkspace::~PdfGeometryNormalizerWorkspace() = default;

} // namespace nudglet::desktop
