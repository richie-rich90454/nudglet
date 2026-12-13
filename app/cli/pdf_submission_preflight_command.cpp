// SPDX-License-Identifier: GPL-3.0-only
#include "pdf_submission_preflight_command.h"

#include "nudglet/diagnostics/pdf_submission_preflight.h"

#include <CLI/CLI.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {
using json = nlohmann::json;
using namespace nudglet::diagnostics;

struct CommandState {
    std::string input_path;
    std::string profile_path;
};

void fail(std::string_view message, int& exit_code) {
    std::cout << json{{"error", message}}.dump(2) << '\n';
    exit_code = 2;
}

bool allowed_keys(const json& value, std::initializer_list<std::string_view> allowed) {
    if (!value.is_object()) return false;
    return std::all_of(value.begin(), value.end(), [&](const auto& entry) {
        return std::find(allowed.begin(), allowed.end(), entry.key()) != allowed.end();
    });
}

bool read_unsigned(const json& value, std::uint64_t maximum, std::uint64_t& result) {
    if (!value.is_number_integer() && !value.is_number_unsigned()) return false;
    try {
        if (value.is_number_integer() && value.get<std::int64_t>() < 0) return false;
        result = value.get<std::uint64_t>();
        return result <= maximum;
    } catch (const json::exception&) {
        return false;
    }
}

bool read_number(const json& value, double& result) {
    if (!value.is_number()) return false;
    result = value.get<double>();
    return std::isfinite(result);
}

template <typename T>
bool read_optional_unsigned(const json& source, std::string_view key, std::optional<T>& destination,
                            std::uint64_t maximum) {
    const auto found = source.find(std::string(key));
    if (found == source.end()) return true;
    std::uint64_t value = 0U;
    if (!read_unsigned(*found, maximum, value)) return false;
    destination = static_cast<T>(value);
    return true;
}

std::optional<PdfSubmissionOrientation> orientation_from_string(std::string_view value) {
    if (value == "portrait") return PdfSubmissionOrientation::portrait;
    if (value == "landscape") return PdfSubmissionOrientation::landscape;
    if (value == "square") return PdfSubmissionOrientation::square;
    return std::nullopt;
}

std::optional<PdfSubmissionColorSpace> color_space_from_string(std::string_view value) {
    constexpr std::array<std::pair<std::string_view, PdfSubmissionColorSpace>, 10U> values{{
        {"device_gray", PdfSubmissionColorSpace::device_gray},
        {"device_rgb", PdfSubmissionColorSpace::device_rgb},
        {"device_cmyk", PdfSubmissionColorSpace::device_cmyk},
        {"icc_based", PdfSubmissionColorSpace::icc_based},
        {"indexed", PdfSubmissionColorSpace::indexed},
        {"separation", PdfSubmissionColorSpace::separation},
        {"device_n", PdfSubmissionColorSpace::device_n},
        {"pattern", PdfSubmissionColorSpace::pattern},
        {"stencil_mask", PdfSubmissionColorSpace::stencil_mask},
        {"unknown", PdfSubmissionColorSpace::unknown}}};
    const auto found = std::find_if(values.begin(), values.end(), [value](const auto& entry) {
        return entry.first == value;
    });
    if (found == values.end()) return std::nullopt;
    return found->second;
}

bool parse_profile(const json& document, PdfSubmissionPreflightProfile& profile, std::string& error) {
    if (!document.is_object() || !allowed_keys(document, {"profile", "image_placements"}) ||
        !document.contains("profile") || !document["profile"].is_object() ||
        (document.contains("image_placements") && !document["image_placements"].is_array())) {
        error = "Expected an object containing profile and optional image_placements.";
        return false;
    }
    const auto& input = document["profile"];
    if (!allowed_keys(input, {"profile_id", "minimum_file_size_bytes", "maximum_file_size_bytes",
            "minimum_page_count", "maximum_page_count", "page_dimension_bounds", "allowed_orientations",
            "allowed_pdf_versions", "require_embedded_fonts", "minimum_image_dpi",
            "allowed_image_color_spaces", "required_info_properties", "require_xmp_metadata",
            "signature_policy", "required_pdfa_conformance"}) ||
        !input.contains("profile_id") || !input["profile_id"].is_string()) {
        error = "The profile has unknown properties or lacks a string profile_id.";
        return false;
    }
    profile.profile_id = input["profile_id"].get<std::string>();
    if (!read_optional_unsigned(input, "minimum_file_size_bytes", profile.minimum_file_size_bytes, 1ULL << 40U) ||
        !read_optional_unsigned(input, "maximum_file_size_bytes", profile.maximum_file_size_bytes, 1ULL << 40U) ||
        !read_optional_unsigned(input, "minimum_page_count", profile.minimum_page_count, kPdfSubmissionPreflightMaximumPages) ||
        !read_optional_unsigned(input, "maximum_page_count", profile.maximum_page_count, kPdfSubmissionPreflightMaximumPages)) {
        error = "A file-size or page-count limit is invalid or outside its supported range.";
        return false;
    }
    if (input.contains("page_dimension_bounds")) {
        const auto& bounds = input["page_dimension_bounds"];
        if (!allowed_keys(bounds, {"minimum_width_points", "maximum_width_points",
                                   "minimum_height_points", "maximum_height_points"}) || bounds.size() != 4U) {
            error = "page_dimension_bounds requires exactly four point dimensions.";
            return false;
        }
        PdfSubmissionDimensionBounds parsed;
        if (!read_number(bounds["minimum_width_points"], parsed.minimum_width_points) ||
            !read_number(bounds["maximum_width_points"], parsed.maximum_width_points) ||
            !read_number(bounds["minimum_height_points"], parsed.minimum_height_points) ||
            !read_number(bounds["maximum_height_points"], parsed.maximum_height_points)) {
            error = "Page dimension bounds must be finite numbers.";
            return false;
        }
        profile.page_dimension_bounds = parsed;
    }
    if (input.contains("allowed_orientations")) {
        const auto& values = input["allowed_orientations"];
        if (!values.is_array() || values.size() > kPdfSubmissionPreflightMaximumProfileEntries) {
            error = "allowed_orientations must be a bounded array.";
            return false;
        }
        for (const auto& value : values) {
            if (!value.is_string()) { error = "Orientation entries must be strings."; return false; }
            const auto parsed = orientation_from_string(value.get<std::string>());
            if (!parsed) { error = "An orientation value is unsupported."; return false; }
            profile.allowed_orientations.push_back(*parsed);
        }
    }
    if (input.contains("allowed_pdf_versions")) {
        const auto& values = input["allowed_pdf_versions"];
        if (!values.is_array() || values.size() > kPdfSubmissionPreflightMaximumProfileEntries) {
            error = "allowed_pdf_versions must be a bounded array.";
            return false;
        }
        for (const auto& value : values) {
            if (!value.is_string()) { error = "PDF version entries must be strings."; return false; }
            profile.allowed_pdf_versions.push_back(value.get<std::string>());
        }
    }
    if (input.contains("require_embedded_fonts")) {
        if (!input["require_embedded_fonts"].is_boolean()) { error = "require_embedded_fonts must be boolean."; return false; }
        profile.require_embedded_fonts = input["require_embedded_fonts"].get<bool>();
    }
    if (input.contains("minimum_image_dpi")) {
        double dpi = 0.0;
        if (!read_number(input["minimum_image_dpi"], dpi)) { error = "minimum_image_dpi must be finite."; return false; }
        profile.minimum_image_dpi = dpi;
    }
    if (input.contains("allowed_image_color_spaces")) {
        const auto& values = input["allowed_image_color_spaces"];
        if (!values.is_array() || values.size() > kPdfSubmissionPreflightMaximumProfileEntries) {
            error = "allowed_image_color_spaces must be a bounded array.";
            return false;
        }
        for (const auto& value : values) {
            if (!value.is_string()) { error = "Color-space entries must be strings."; return false; }
            const auto parsed = color_space_from_string(value.get<std::string>());
            if (!parsed) { error = "An image color-space value is unsupported."; return false; }
            profile.allowed_image_color_spaces.push_back(*parsed);
        }
    }
    if (input.contains("required_info_properties")) {
        const auto& values = input["required_info_properties"];
        if (!values.is_array() || values.size() > kPdfSubmissionPreflightMaximumProfileEntries) {
            error = "required_info_properties must be a bounded array.";
            return false;
        }
        for (const auto& value : values) {
            if (!allowed_keys(value, {"name", "expected_text_value"}) || !value.contains("name") ||
                !value["name"].is_string() ||
                (value.contains("expected_text_value") && !value["expected_text_value"].is_string())) {
                error = "Each required Info property requires a name and optional expected_text_value.";
                return false;
            }
            PdfSubmissionRequiredProperty property;
            property.name = value["name"].get<std::string>();
            if (value.contains("expected_text_value")) property.expected_text_value = value["expected_text_value"].get<std::string>();
            profile.required_info_properties.push_back(std::move(property));
        }
    }
    if (input.contains("require_xmp_metadata")) {
        if (!input["require_xmp_metadata"].is_boolean()) { error = "require_xmp_metadata must be boolean."; return false; }
        profile.require_xmp_metadata = input["require_xmp_metadata"].get<bool>();
    }
    if (input.contains("signature_policy")) {
        if (!input["signature_policy"].is_string()) { error = "signature_policy must be a string."; return false; }
        const auto value = input["signature_policy"].get<std::string>();
        if (value == "unrestricted") profile.signature_policy = PdfSubmissionSignaturePolicy::unrestricted;
        else if (value == "require_signature") profile.signature_policy = PdfSubmissionSignaturePolicy::require_signature;
        else if (value == "require_structurally_valid_signature") profile.signature_policy = PdfSubmissionSignaturePolicy::require_structurally_valid_signature;
        else if (value == "forbid_signature") profile.signature_policy = PdfSubmissionSignaturePolicy::forbid_signature;
        else { error = "signature_policy is unsupported."; return false; }
    }
    if (input.contains("required_pdfa_conformance")) {
        if (!input["required_pdfa_conformance"].is_string()) { error = "required_pdfa_conformance must be a string."; return false; }
        profile.required_pdfa_conformance = input["required_pdfa_conformance"].get<std::string>();
    }
    return true;
}

bool parse_placements(const json& document, std::vector<PdfSubmissionImagePlacementEvidence>& output,
                      std::string& error) {
    if (!document.contains("image_placements")) return true;
    const auto& values = document["image_placements"];
    if (!values.is_array() || values.size() > kPdfSubmissionPreflightMaximumImagePlacements) {
        error = "image_placements exceeds its bounded entry limit.";
        return false;
    }
    for (const auto& value : values) {
        if (!allowed_keys(value, {"image_object_number", "image_generation", "page_number",
                "minimum_display_width_points", "minimum_display_height_points", "occurrence_count",
                "all_occurrences_accounted_for", "evidence_source_id"})) {
            error = "An image placement has unknown properties.";
            return false;
        }
        for (const auto key : {"image_object_number", "image_generation", "page_number", "minimum_display_width_points",
                               "minimum_display_height_points", "occurrence_count", "all_occurrences_accounted_for", "evidence_source_id"}) {
            if (!value.contains(key)) { error = "An image placement is missing a required property."; return false; }
        }
        std::uint64_t object = 0U, generation = 0U, page = 0U, occurrences = 0U;
        if (!read_unsigned(value["image_object_number"], static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()), object) || object == 0U ||
            !read_unsigned(value["image_generation"], static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()), generation) ||
            !read_unsigned(value["page_number"], kPdfSubmissionPreflightMaximumPages, page) ||
            !read_unsigned(value["occurrence_count"], 1'000'000U, occurrences) ||
            !value["all_occurrences_accounted_for"].is_boolean() || !value["evidence_source_id"].is_string()) {
            error = "An image placement has invalid object, page, count or coverage values.";
            return false;
        }
        PdfSubmissionImagePlacementEvidence placement;
        placement.image_object_number = static_cast<std::int32_t>(object);
        placement.image_generation = static_cast<std::int32_t>(generation);
        placement.page_number = static_cast<std::size_t>(page);
        placement.occurrence_count = static_cast<std::size_t>(occurrences);
        placement.all_occurrences_accounted_for = value["all_occurrences_accounted_for"].get<bool>();
        placement.evidence_source_id = value["evidence_source_id"].get<std::string>();
        if (!read_number(value["minimum_display_width_points"], placement.minimum_display_width_points) ||
            !read_number(value["minimum_display_height_points"], placement.minimum_display_height_points)) {
            error = "Image placement dimensions must be finite numbers.";
            return false;
        }
        output.push_back(std::move(placement));
    }
    return true;
}

std::optional<std::string> read_text_file(const std::filesystem::path& path, std::size_t maximum_bytes) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) return std::nullopt;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > maximum_bytes || size > std::numeric_limits<std::size_t>::max()) return std::nullopt;
    std::ifstream file(path, std::ios::binary);
    if (!file) return std::nullopt;
    std::string data(static_cast<std::size_t>(size), '\0');
    file.read(data.data(), static_cast<std::streamsize>(data.size()));
    if (!file && !data.empty()) return std::nullopt;
    return data;
}

std::optional<std::string> read_pdf_file(const std::filesystem::path& path, std::size_t maximum_bytes) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) return std::nullopt;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > maximum_bytes || size > std::numeric_limits<std::size_t>::max()) return std::nullopt;
    std::ifstream file(path, std::ios::binary);
    if (!file) return std::nullopt;
    std::string data(static_cast<std::size_t>(size), '\0');
    file.read(data.data(), static_cast<std::streamsize>(data.size()));
    if (!file && !data.empty()) return std::nullopt;
    return data;
}

json report_to_json(const PdfSubmissionPreflightReport& report) {
    json pages = json::array();
    for (const auto& page : report.pages) pages.push_back({{"page_number", page.page_number},
        {"width_points", page.width_points}, {"height_points", page.height_points},
        {"rotation_degrees", page.rotation_degrees}, {"orientation", to_string(page.orientation)}});
    json images = json::array();
    for (const auto& image : report.images) images.push_back({{"page_number", image.page_number},
        {"object_number", image.object_number}, {"generation", image.generation},
        {"resource_path", image.resource_path}, {"pixel_width", image.pixel_width},
        {"pixel_height", image.pixel_height}, {"color_space", to_string(image.color_space)},
        {"minimum_effective_dpi_x", image.minimum_effective_dpi_x ? json(*image.minimum_effective_dpi_x) : json(nullptr)},
        {"minimum_effective_dpi_y", image.minimum_effective_dpi_y ? json(*image.minimum_effective_dpi_y) : json(nullptr)},
        {"occurrence_count", image.occurrence_count}, {"placement_evidence_complete", image.placement_evidence_complete},
        {"placement_evidence_source_id", image.placement_evidence_source_id}});
    json findings = json::array();
    for (const auto& finding : report.findings) findings.push_back({{"kind", to_string(finding.kind)},
        {"severity", to_string(finding.severity)}, {"message", finding.message},
        {"page_number", finding.page_number}, {"subject", finding.subject}});
    return json{{"schema_version", 1}, {"profile_id", report.profile_id}, {"input_bytes", report.input_bytes},
        {"page_count", report.page_count}, {"pdf_version", report.pdf_version},
        {"embedded_font_use_count", report.embedded_font_use_count}, {"font_use_count", report.font_use_count},
        {"image_count", report.image_count}, {"signature_field_count", report.signature_field_count},
        {"signed_signature_count", report.signed_signature_count},
        {"structurally_valid_signature_count", report.structurally_valid_signature_count},
        {"info_property_names", report.info_property_names}, {"pages", std::move(pages)}, {"images", std::move(images)},
        {"findings", std::move(findings)}, {"qpdf_warning_count", report.qpdf_warning_count},
        {"parsing_completed", report.parsing_completed}, {"page_tree_complete", report.page_tree_complete},
        {"image_resource_traversal_complete", report.image_resource_traversal_complete},
        {"font_embedding_evidence_complete", report.font_embedding_evidence_complete},
        {"info_dictionary_inspected", report.info_dictionary_inspected}, {"xmp_metadata_present", report.xmp_metadata_present},
        {"signature_structure_inspected", report.signature_structure_inspected},
        {"signature_cryptographic_validation_performed", report.signature_cryptographic_validation_performed},
        {"pdfa_conformance_validated", report.pdfa_conformance_validated},
        {"findings_truncated", report.findings_truncated}, {"messages_truncated", report.messages_truncated},
        {"readiness", to_string(report.readiness)}};
}
} // namespace

void register_pdf_submission_preflight_command(CLI::App* pdf_command, int& operation_exit_code) {
    auto state = std::make_shared<CommandState>();
    auto* command = pdf_command->add_subcommand("submission-preflight",
        "Check a PDF against a bounded submission profile.");
    command->add_option("input", state->input_path, "Selected PDF file.")->required();
    command->add_option("--profile", state->profile_path,
        "UTF-8 JSON profile and optional image placement evidence.")->required();
    command->callback([state, &operation_exit_code]() {
        const auto profile_text = read_text_file(std::filesystem::u8path(state->profile_path), 1U << 20U);
        if (!profile_text) { fail("Could not read the profile as a bounded regular file.", operation_exit_code); return; }
        const auto document = json::parse(*profile_text, nullptr, false);
        PdfSubmissionPreflightProfile profile;
        std::vector<PdfSubmissionImagePlacementEvidence> placements;
        std::string error;
        if (document.is_discarded() || !parse_profile(document, profile, error) ||
            !parse_placements(document, placements, error)) {
            fail(error.empty() ? "The profile is not valid JSON." : error, operation_exit_code);
            return;
        }
        const auto pdf = read_pdf_file(std::filesystem::u8path(state->input_path),
                                       kPdfSubmissionPreflightMaximumInputBytes);
        if (!pdf) { fail("Could not read the selected PDF as a bounded regular file.", operation_exit_code); return; }
        const auto bytes = std::as_bytes(std::span<const char>(pdf->data(), pdf->size()));
        const auto inspected = inspect_pdf_submission(bytes, profile, placements);
        if (const auto* error_value = std::get_if<nudglet::OperationError>(&inspected)) {
            fail(error_value->message, operation_exit_code);
            return;
        }
        const auto& report = std::get<PdfSubmissionPreflightReport>(inspected);
        std::cout << report_to_json(report).dump(2) << '\n';
        if (report.readiness != PdfSubmissionReadiness::ready) operation_exit_code = 1;
    });
}
