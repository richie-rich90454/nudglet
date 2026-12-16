// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_submission_preflight.h"

#include "nudglet/diagnostics/pdf_font_glyph_auditor.h"

#include <qpdf/QPDF.hh>
#include <qpdf/QPDFObjectHandle.hh>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::string_view kDescription{"Nudglet PDF Submission Preflight"};
using ObjectIdentity = std::pair<int, int>;

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "PDF submission preflight was cancelled."};
}

[[nodiscard]] bool safe_identifier(std::string_view value, std::size_t maximum) noexcept {
    if (value.empty() || value.size() > maximum) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char character) {
        const auto byte = static_cast<unsigned char>(character);
        return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
               (byte >= '0' && byte <= '9') || character == '_' || character == '-' || character == '.';
    });
}

[[nodiscard]] bool valid_version(std::string_view value) noexcept {
    constexpr std::array<std::string_view, 9U> versions{
        "1.0", "1.1", "1.2", "1.3", "1.4", "1.5", "1.6", "1.7", "2.0"};
    return std::find(versions.begin(), versions.end(), value) != versions.end();
}

[[nodiscard]] bool valid_orientation(PdfSubmissionOrientation value) noexcept {
    return value == PdfSubmissionOrientation::portrait || value == PdfSubmissionOrientation::landscape ||
           value == PdfSubmissionOrientation::square;
}

[[nodiscard]] bool valid_color_space(PdfSubmissionColorSpace value) noexcept {
    switch (value) {
    case PdfSubmissionColorSpace::device_gray:
    case PdfSubmissionColorSpace::device_rgb:
    case PdfSubmissionColorSpace::device_cmyk:
    case PdfSubmissionColorSpace::icc_based:
    case PdfSubmissionColorSpace::indexed:
    case PdfSubmissionColorSpace::separation:
    case PdfSubmissionColorSpace::device_n:
    case PdfSubmissionColorSpace::pattern:
    case PdfSubmissionColorSpace::stencil_mask:
    case PdfSubmissionColorSpace::unknown:
        return true;
    }
    return false;
}

[[nodiscard]] bool valid_signature_policy(PdfSubmissionSignaturePolicy value) noexcept {
    return value == PdfSubmissionSignaturePolicy::unrestricted ||
           value == PdfSubmissionSignaturePolicy::require_signature ||
           value == PdfSubmissionSignaturePolicy::require_structurally_valid_signature ||
           value == PdfSubmissionSignaturePolicy::forbid_signature;
}

[[nodiscard]] bool valid_pdfa_level(std::string_view value) noexcept {
    constexpr std::array<std::string_view, 11U> values{
        "PDF/A-1a", "PDF/A-1b", "PDF/A-2a", "PDF/A-2b", "PDF/A-2u", "PDF/A-3a",
        "PDF/A-3b", "PDF/A-3u", "PDF/A-4", "PDF/A-4e", "PDF/A-4f"};
    return std::find(values.begin(), values.end(), value) != values.end();
}

[[nodiscard]] bool valid_profile(const PdfSubmissionPreflightProfile& profile) {
    if (!safe_identifier(profile.profile_id, 64U) ||
        profile.allowed_orientations.size() > kPdfSubmissionPreflightMaximumProfileEntries ||
        profile.allowed_pdf_versions.size() > kPdfSubmissionPreflightMaximumProfileEntries ||
        profile.allowed_image_color_spaces.size() > kPdfSubmissionPreflightMaximumProfileEntries ||
        profile.required_info_properties.size() > kPdfSubmissionPreflightMaximumProfileEntries ||
        !valid_signature_policy(profile.signature_policy)) {
        return false;
    }
    if (profile.minimum_file_size_bytes && profile.maximum_file_size_bytes &&
        *profile.minimum_file_size_bytes > *profile.maximum_file_size_bytes) {
        return false;
    }
    constexpr std::uint64_t maximum_profile_file_size = 1ULL << 40U;
    if ((profile.minimum_file_size_bytes && *profile.minimum_file_size_bytes > maximum_profile_file_size) ||
        (profile.maximum_file_size_bytes && *profile.maximum_file_size_bytes > maximum_profile_file_size)) {
        return false;
    }
    if (profile.minimum_page_count && profile.maximum_page_count &&
        *profile.minimum_page_count > *profile.maximum_page_count) {
        return false;
    }
    if ((profile.minimum_page_count && *profile.minimum_page_count > kPdfSubmissionPreflightMaximumPages) ||
        (profile.maximum_page_count && *profile.maximum_page_count > kPdfSubmissionPreflightMaximumPages)) {
        return false;
    }
    if (profile.page_dimension_bounds) {
        const auto& bounds = *profile.page_dimension_bounds;
        if (!std::isfinite(bounds.minimum_width_points) || !std::isfinite(bounds.maximum_width_points) ||
            !std::isfinite(bounds.minimum_height_points) || !std::isfinite(bounds.maximum_height_points) ||
            bounds.minimum_width_points <= 0.0 || bounds.minimum_height_points <= 0.0 ||
            bounds.maximum_width_points < bounds.minimum_width_points ||
            bounds.maximum_height_points < bounds.minimum_height_points ||
            bounds.maximum_width_points > kPdfSubmissionPreflightMaximumPageDimensionPoints ||
            bounds.maximum_height_points > kPdfSubmissionPreflightMaximumPageDimensionPoints) {
            return false;
        }
    }
    if (profile.minimum_image_dpi && (!std::isfinite(*profile.minimum_image_dpi) ||
                                      *profile.minimum_image_dpi <= 0.0 ||
                                      *profile.minimum_image_dpi > kPdfSubmissionPreflightMaximumDpi)) {
        return false;
    }
    std::set<PdfSubmissionOrientation> orientations;
    for (const auto orientation : profile.allowed_orientations) {
        if (!valid_orientation(orientation) || !orientations.insert(orientation).second) {
            return false;
        }
    }
    std::set<std::string> versions;
    for (const auto& version : profile.allowed_pdf_versions) {
        if (!valid_version(version) || !versions.insert(version).second) {
            return false;
        }
    }
    std::set<PdfSubmissionColorSpace> colors;
    for (const auto color : profile.allowed_image_color_spaces) {
        if (!valid_color_space(color) || !colors.insert(color).second) {
            return false;
        }
    }
    std::set<std::string> properties;
    std::size_t metadata_bytes = 0U;
    for (const auto& property : profile.required_info_properties) {
        if (property.name.empty() || property.name.size() > 64U ||
            !std::all_of(property.name.begin(), property.name.end(), [](char character) {
                const auto byte = static_cast<unsigned char>(character);
                return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                       (byte >= '0' && byte <= '9') || character == '_' || character == '-';
            }) || !properties.insert(property.name).second) {
            return false;
        }
        metadata_bytes += property.name.size();
        if (property.expected_text_value) {
            if (property.expected_text_value->size() > kPdfSubmissionPreflightMaximumMetadataBytes - metadata_bytes) {
                return false;
            }
            metadata_bytes += property.expected_text_value->size();
        }
        if (metadata_bytes > kPdfSubmissionPreflightMaximumMetadataBytes) {
            return false;
        }
    }
    return !profile.required_pdfa_conformance || valid_pdfa_level(*profile.required_pdfa_conformance);
}

[[nodiscard]] bool valid_options(const PdfSubmissionPreflightOptions& options) noexcept {
    return options.maximum_input_bytes > 0U &&
           options.maximum_input_bytes <= kPdfSubmissionPreflightMaximumInputBytes &&
           options.maximum_pages > 0U && options.maximum_pages <= kPdfSubmissionPreflightMaximumPages &&
           options.maximum_tree_nodes > 0U && options.maximum_tree_nodes <= kPdfSubmissionPreflightMaximumTreeNodes &&
           options.maximum_images > 0U && options.maximum_images <= kPdfSubmissionPreflightMaximumImages &&
           options.maximum_image_placements <= kPdfSubmissionPreflightMaximumImagePlacements &&
           options.maximum_findings > 0U && options.maximum_findings <= kPdfSubmissionPreflightMaximumFindings;
}

[[nodiscard]] bool valid_placement_evidence(std::span<const PdfSubmissionImagePlacementEvidence> placements,
                                            const PdfSubmissionPreflightOptions& options) {
    if (placements.size() > options.maximum_image_placements) {
        return false;
    }
    std::set<std::tuple<std::size_t, std::int32_t, std::int32_t>> identities;
    for (const auto& placement : placements) {
        if (placement.image_object_number <= 0 || placement.image_generation < 0 || placement.page_number == 0U ||
            placement.page_number > options.maximum_pages || !std::isfinite(placement.minimum_display_width_points) ||
            !std::isfinite(placement.minimum_display_height_points) || placement.minimum_display_width_points <= 0.0 ||
            placement.minimum_display_height_points <= 0.0 ||
            placement.minimum_display_width_points > kPdfSubmissionPreflightMaximumPageDimensionPoints ||
            placement.minimum_display_height_points > kPdfSubmissionPreflightMaximumPageDimensionPoints ||
            placement.occurrence_count == 0U || placement.occurrence_count > 1'000'000U ||
            !safe_identifier(placement.evidence_source_id, 64U) ||
            !identities.emplace(placement.page_number, placement.image_object_number, placement.image_generation).second) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] int object_number(const QPDFObjectHandle& object) noexcept {
    return object.getObjectID();
}

[[nodiscard]] int generation_number(const QPDFObjectHandle& object) noexcept {
    return object.getObjectID() == 0 ? 0 : object.getGeneration();
}

[[nodiscard]] ObjectIdentity identity_of(const QPDFObjectHandle& object) noexcept {
    return {object_number(object), generation_number(object)};
}

[[nodiscard]] std::optional<double> numeric_value(const QPDFObjectHandle& object) {
    if (!object.isNumber()) {
        return std::nullopt;
    }
    const double value = object.getNumericValue();
    return std::isfinite(value) ? std::optional<double>{value} : std::nullopt;
}

[[nodiscard]] std::optional<double> positive_number(const QPDFObjectHandle& object, double maximum) {
    const auto value = numeric_value(object);
    if (!value || *value <= 0.0 || *value > maximum) {
        return std::nullopt;
    }
    return value;
}

[[nodiscard]] PdfSubmissionOrientation orientation_for(double width, double height) noexcept {
    const double tolerance = std::max(width, height) * 0.005;
    if (std::abs(width - height) <= tolerance) {
        return PdfSubmissionOrientation::square;
    }
    return width > height ? PdfSubmissionOrientation::landscape : PdfSubmissionOrientation::portrait;
}

[[nodiscard]] PdfSubmissionColorSpace classify_color_space(const QPDFObjectHandle& image) {
    if (image.getKey("/ImageMask").isBool() && image.getKey("/ImageMask").getBoolValue()) {
        return PdfSubmissionColorSpace::stencil_mask;
    }
    auto value = image.getKey("/ColorSpace");
    std::string name;
    if (value.isName()) {
        name = value.getName();
    } else if (value.isArray() && value.getArrayNItems() > 0) {
        const auto base = value.getArrayItem(0);
        if (base.isName()) {
            name = base.getName();
        }
    }
    if (name == "/DeviceGray" || name == "/G") return PdfSubmissionColorSpace::device_gray;
    if (name == "/DeviceRGB" || name == "/RGB") return PdfSubmissionColorSpace::device_rgb;
    if (name == "/DeviceCMYK" || name == "/CMYK") return PdfSubmissionColorSpace::device_cmyk;
    if (name == "/ICCBased") return PdfSubmissionColorSpace::icc_based;
    if (name == "/Indexed" || name == "/I") return PdfSubmissionColorSpace::indexed;
    if (name == "/Separation") return PdfSubmissionColorSpace::separation;
    if (name == "/DeviceN") return PdfSubmissionColorSpace::device_n;
    if (name == "/Pattern") return PdfSubmissionColorSpace::pattern;
    return PdfSubmissionColorSpace::unknown;
}

void add_finding(PdfSubmissionPreflightReport& report, const PdfSubmissionPreflightOptions& options,
                 PdfSubmissionFindingKind kind, PdfSubmissionFindingSeverity severity, std::string message,
                 std::size_t page_number = 0U, std::string subject = {}) {
    if (message.size() > kPdfSubmissionPreflightMaximumMessageBytes) {
        message.resize(kPdfSubmissionPreflightMaximumMessageBytes);
        report.messages_truncated = true;
    }
    if (subject.size() > 64U) {
        subject.resize(64U);
        report.messages_truncated = true;
    }
    if (report.findings.size() >= options.maximum_findings) {
        report.findings_truncated = true;
        return;
    }
    report.findings.push_back({kind, severity, std::move(message), page_number, std::move(subject)});
}

[[nodiscard]] bool has_error(const PdfSubmissionPreflightReport& report) noexcept {
    return std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.severity == PdfSubmissionFindingSeverity::error;
    });
}

[[nodiscard]] bool has_unresolved_evidence(const PdfSubmissionPreflightReport& report) noexcept {
    return report.findings_truncated || std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.severity == PdfSubmissionFindingSeverity::warning;
    });
}

class Inspector {
  public:
    Inspector(QPDF& pdf, const PdfSubmissionPreflightProfile& profile,
              std::span<const PdfSubmissionImagePlacementEvidence> placements,
              const PdfSubmissionPreflightOptions& options, std::stop_token cancellation,
              PdfSubmissionPreflightReport& report)
        : pdf_(pdf), profile_(profile), placements_(placements), options_(options), cancellation_(cancellation),
          report_(report) {}

    void inspect() {
        const auto root = pdf_.getRoot();
        if (!root.isDictionary()) {
            report_.page_tree_complete = false;
            report_.image_resource_traversal_complete = false;
            add_finding(report_, options_, PdfSubmissionFindingKind::page_tree_incomplete,
                        PdfSubmissionFindingSeverity::error, "The PDF catalog is missing or invalid.");
            return;
        }
        walk_page_tree(root.getKey("/Pages"), 0U, QPDFObjectHandle::newNull(), QPDFObjectHandle::newNull(),
                       QPDFObjectHandle::newNull());
        if (cancellation_.stop_requested()) return;
        inspect_metadata(root);
        if (cancellation_.stop_requested()) return;
        inspect_signatures(root);
        apply_image_placement_evidence();
        if (profile_.required_pdfa_conformance) {
            add_finding(report_, options_, PdfSubmissionFindingKind::required_pdfa_conformance_unavailable,
                        PdfSubmissionFindingSeverity::warning,
                        "Requested " + *profile_.required_pdfa_conformance + " conformance was not validated; no PDF/A validator is configured.");
        }
    }

    [[nodiscard]] bool cancelled_now() const noexcept { return cancellation_.stop_requested(); }

  private:
    QPDF& pdf_;
    const PdfSubmissionPreflightProfile& profile_;
    std::span<const PdfSubmissionImagePlacementEvidence> placements_;
    const PdfSubmissionPreflightOptions& options_;
    std::stop_token cancellation_;
    PdfSubmissionPreflightReport& report_;
    std::set<ObjectIdentity> visited_page_nodes_;
    std::set<ObjectIdentity> visited_pages_;
    std::set<ObjectIdentity> visited_signature_values_;
    std::size_t visited_tree_nodes_{};
    std::size_t encountered_page_count_{};
    std::size_t visited_resource_entries_{};
    bool tree_traversal_stopped_{};
    bool resource_traversal_stopped_{};

    void traversal_limit(std::string message, std::size_t page_number = 0U) {
        report_.page_tree_complete = false;
        report_.image_resource_traversal_complete = false;
        add_finding(report_, options_, PdfSubmissionFindingKind::traversal_limit,
                    PdfSubmissionFindingSeverity::warning, std::move(message), page_number);
    }

    void walk_page_tree(const QPDFObjectHandle& node, std::size_t depth,
                        QPDFObjectHandle inherited_box, QPDFObjectHandle inherited_rotation,
                        QPDFObjectHandle inherited_resources) {
        if (cancellation_.stop_requested() || tree_traversal_stopped_) return;
        if (depth > 128U || visited_tree_nodes_ >= options_.maximum_tree_nodes) {
            traversal_limit("Page tree traversal reached its depth or node limit.");
            tree_traversal_stopped_ = true;
            return;
        }
        if (!node.isDictionary()) {
            report_.page_tree_complete = false;
            report_.image_resource_traversal_complete = false;
            add_finding(report_, options_, PdfSubmissionFindingKind::page_tree_incomplete,
                        PdfSubmissionFindingSeverity::warning, "A page-tree node is not a dictionary.");
            return;
        }
        ++visited_tree_nodes_;
        const auto identity = identity_of(node);
        if (identity.first > 0 && !visited_page_nodes_.insert(identity).second) {
            report_.page_tree_complete = false;
            report_.image_resource_traversal_complete = false;
            add_finding(report_, options_, PdfSubmissionFindingKind::page_tree_incomplete,
                        PdfSubmissionFindingSeverity::warning, "A cycle or repeated node was found in the page tree.");
            return;
        }
        const auto media_box = node.hasKey("/MediaBox") ? node.getKey("/MediaBox") : inherited_box;
        const auto rotation = node.hasKey("/Rotate") ? node.getKey("/Rotate") : inherited_rotation;
        const auto resources = node.hasKey("/Resources") ? node.getKey("/Resources") : inherited_resources;
        const auto type = node.getKey("/Type");
        if (type.isName() && type.getName() == "/Page") {
            if (encountered_page_count_ >= options_.maximum_pages) {
                traversal_limit("Page count exceeded the configured traversal limit.");
                tree_traversal_stopped_ = true;
                return;
            }
            if (identity.first > 0 && !visited_pages_.insert(identity).second) {
                report_.page_tree_complete = false;
                add_finding(report_, options_, PdfSubmissionFindingKind::page_tree_incomplete,
                            PdfSubmissionFindingSeverity::warning, "A page object was referenced more than once.");
                return;
            }
            const std::size_t page_number = ++encountered_page_count_;
            inspect_page_box(node, media_box, rotation, page_number);
            if (!resources.isDictionary()) {
                report_.image_resource_traversal_complete = false;
                add_finding(report_, options_, PdfSubmissionFindingKind::image_resource_traversal_incomplete,
                            PdfSubmissionFindingSeverity::warning,
                            "Page resources are missing or invalid; image resources may be unobserved.", page_number);
            } else {
                std::set<ObjectIdentity> forms_on_page;
                inspect_resources(resources, page_number, "", 0U, forms_on_page);
            }
            return;
        }
        const auto kids = node.getKey("/Kids");
        if (!kids.isArray()) {
            report_.page_tree_complete = false;
            report_.image_resource_traversal_complete = false;
            add_finding(report_, options_, PdfSubmissionFindingKind::page_tree_incomplete,
                        PdfSubmissionFindingSeverity::warning, "A page-tree /Kids entry is missing or invalid.");
            return;
        }
        const int count = kids.getArrayNItems();
        for (int index = 0; index < count; ++index) {
            if (cancellation_.stop_requested()) return;
            walk_page_tree(kids.getArrayItem(index), depth + 1U, media_box, rotation, resources);
            if (tree_traversal_stopped_) return;
        }
    }

    void inspect_page_box(const QPDFObjectHandle& page, const QPDFObjectHandle& media_box,
                          const QPDFObjectHandle& rotation,
                          std::size_t page_number) {
        if (!media_box.isArray() || media_box.getArrayNItems() != 4) {
            report_.page_tree_complete = false;
            add_finding(report_, options_, PdfSubmissionFindingKind::page_tree_incomplete,
                        PdfSubmissionFindingSeverity::warning,
                        "Page has no usable inherited or local MediaBox.", page_number);
            return;
        }
        std::array<double, 4U> coordinates{};
        for (int index = 0; index < 4; ++index) {
            const auto number = numeric_value(media_box.getArrayItem(index));
            if (!number) {
                report_.page_tree_complete = false;
                add_finding(report_, options_, PdfSubmissionFindingKind::page_tree_incomplete,
                            PdfSubmissionFindingSeverity::warning, "Page MediaBox contains a non-numeric coordinate.",
                            page_number);
                return;
            }
            coordinates[static_cast<std::size_t>(index)] = *number;
        }
        double user_unit = 1.0;
        // UserUnit is a page property rather than an inheritable property.
        if (page.isDictionary() && page.hasKey("/UserUnit")) {
            const auto parsed = positive_number(page.getKey("/UserUnit"), 75'000.0);
            if (!parsed) {
                report_.page_tree_complete = false;
                add_finding(report_, options_, PdfSubmissionFindingKind::page_tree_incomplete,
                            PdfSubmissionFindingSeverity::warning, "Page /UserUnit is invalid.", page_number);
                return;
            }
            user_unit = *parsed;
        }
        double width = std::abs(coordinates[2U] - coordinates[0U]) * user_unit;
        double height = std::abs(coordinates[3U] - coordinates[1U]) * user_unit;
        if (!std::isfinite(width) || !std::isfinite(height) || width <= 0.0 || height <= 0.0 ||
            width > 100'000'000.0 || height > 100'000'000.0) {
            report_.page_tree_complete = false;
            add_finding(report_, options_, PdfSubmissionFindingKind::page_tree_incomplete,
                        PdfSubmissionFindingSeverity::warning, "Page MediaBox dimensions are invalid or out of range.",
                        page_number);
            return;
        }
        int degrees = 0;
        if (!rotation.isNull()) {
            const auto value = numeric_value(rotation);
            if (!value || std::trunc(*value) != *value || std::abs(*value) > 36'000.0) {
                report_.page_tree_complete = false;
                add_finding(report_, options_, PdfSubmissionFindingKind::page_tree_incomplete,
                            PdfSubmissionFindingSeverity::warning, "Page /Rotate is invalid.", page_number);
                return;
            }
            degrees = static_cast<int>(*value);
            degrees %= 360;
            if (degrees < 0) degrees += 360;
            if (degrees % 90 != 0) {
                report_.page_tree_complete = false;
                add_finding(report_, options_, PdfSubmissionFindingKind::page_tree_incomplete,
                            PdfSubmissionFindingSeverity::warning,
                            "Page /Rotate is not a multiple of 90 degrees; orientation may be ambiguous.", page_number);
            }
        }
        if (degrees == 90 || degrees == 270) std::swap(width, height);
        PdfSubmissionPageRecord record{page_number, width, height, degrees, orientation_for(width, height)};
        report_.pages.push_back(record);
        if (profile_.page_dimension_bounds) {
            const auto& bounds = *profile_.page_dimension_bounds;
            if (width < bounds.minimum_width_points || width > bounds.maximum_width_points ||
                height < bounds.minimum_height_points || height > bounds.maximum_height_points) {
                add_finding(report_, options_, PdfSubmissionFindingKind::page_dimensions_out_of_range,
                            PdfSubmissionFindingSeverity::error,
                            "Page dimensions fall outside the submission profile bounds.", page_number);
            }
        }
        if (!profile_.allowed_orientations.empty() &&
            std::find(profile_.allowed_orientations.begin(), profile_.allowed_orientations.end(), record.orientation) ==
                profile_.allowed_orientations.end()) {
            add_finding(report_, options_, PdfSubmissionFindingKind::orientation_not_allowed,
                        PdfSubmissionFindingSeverity::error, "Page orientation is not allowed by the profile.",
                        page_number);
        }
    }

    void inspect_resources(const QPDFObjectHandle& resources, std::size_t page_number,
                           const std::string& path, std::size_t form_depth,
                           std::set<ObjectIdentity>& forms_on_page) {
        if (cancellation_.stop_requested() || resource_traversal_stopped_) return;
        const auto xobjects = resources.getKey("/XObject");
        if (xobjects.isNull()) return;
        if (!xobjects.isDictionary()) {
            report_.image_resource_traversal_complete = false;
            add_finding(report_, options_, PdfSubmissionFindingKind::image_resource_traversal_incomplete,
                        PdfSubmissionFindingSeverity::warning,
                        "A resource /XObject value is not a dictionary.", page_number);
            return;
        }
        for (const auto& resource_name : xobjects.getKeys()) {
            if (cancellation_.stop_requested()) return;
            if (visited_resource_entries_ >= options_.maximum_tree_nodes) {
                report_.image_resource_traversal_complete = false;
                add_finding(report_, options_, PdfSubmissionFindingKind::traversal_limit,
                            PdfSubmissionFindingSeverity::warning,
                            "Image and Form resource traversal reached its configured node limit.", page_number);
                resource_traversal_stopped_ = true;
                return;
            }
            ++visited_resource_entries_;
            const std::string key = resource_name.starts_with('/') ? resource_name : "/" + resource_name;
            const auto object = xobjects.getKey(key);
            if (!object.isStream()) continue;
            const auto subtype = object.getDict().getKey("/Subtype");
            if (path.size() > kPdfSubmissionPreflightMaximumResourcePathBytes ||
                key.size() > kPdfSubmissionPreflightMaximumResourcePathBytes - path.size()) {
                report_.image_resource_traversal_complete = false;
                add_finding(report_, options_, PdfSubmissionFindingKind::image_resource_traversal_incomplete,
                            PdfSubmissionFindingSeverity::warning, "An image resource path exceeded the report bound.",
                            page_number);
                continue;
            }
            const std::string resource_path = path + key;
            if (subtype.isName() && subtype.getName() == "/Image") {
                add_image(object, page_number, resource_path);
            } else if (subtype.isName() && subtype.getName() == "/Form") {
                const auto identity = identity_of(object);
                if (identity.first > 0 && !forms_on_page.insert(identity).second) continue;
                if (form_depth >= 32U) {
                    report_.image_resource_traversal_complete = false;
                    add_finding(report_, options_, PdfSubmissionFindingKind::image_resource_traversal_incomplete,
                                PdfSubmissionFindingSeverity::warning,
                                "Nested Form XObject traversal exceeded its depth limit.", page_number);
                    continue;
                }
                const auto form_resources = object.getDict().getKey("/Resources");
                if (!form_resources.isDictionary()) {
                    report_.image_resource_traversal_complete = false;
                    add_finding(report_, options_, PdfSubmissionFindingKind::image_resource_traversal_incomplete,
                                PdfSubmissionFindingSeverity::warning,
                                "A Form XObject has no usable resource dictionary.", page_number);
                    continue;
                }
                inspect_resources(form_resources, page_number, resource_path + "/", form_depth + 1U,
                                  forms_on_page);
            }
        }
    }

    void add_image(const QPDFObjectHandle& image, std::size_t page_number, std::string resource_path) {
        if (report_.images.size() >= options_.maximum_images) {
            report_.image_resource_traversal_complete = false;
            add_finding(report_, options_, PdfSubmissionFindingKind::traversal_limit,
                        PdfSubmissionFindingSeverity::warning, "Image resource count exceeded its configured limit.",
                        page_number);
            return;
        }
        const auto dictionary = image.getDict();
        const auto width = positive_number(dictionary.getKey("/Width"), 1'000'000.0);
        const auto height = positive_number(dictionary.getKey("/Height"), 1'000'000.0);
        if (!width || !height || std::trunc(*width) != *width || std::trunc(*height) != *height) {
            report_.image_resource_traversal_complete = false;
            add_finding(report_, options_, PdfSubmissionFindingKind::image_resource_traversal_incomplete,
                        PdfSubmissionFindingSeverity::warning,
                        "An image XObject has missing or invalid pixel dimensions.", page_number);
            return;
        }
        report_.images.push_back({page_number, object_number(image), generation_number(image),
                                  std::move(resource_path), static_cast<std::uint32_t>(*width),
                                  static_cast<std::uint32_t>(*height), classify_color_space(dictionary), {}, {},
                                  0U, false, {}});
    }

    void inspect_metadata(const QPDFObjectHandle& root) {
        const auto trailer = pdf_.getTrailer();
        const auto info = trailer.getKey("/Info");
        report_.info_dictionary_inspected = true;
        if (!info.isNull() && !info.isDictionary()) {
            report_.info_dictionary_inspected = false;
            add_finding(report_, options_, PdfSubmissionFindingKind::metadata_inspection_incomplete,
                        PdfSubmissionFindingSeverity::warning, "The trailer /Info entry is not a dictionary.");
        } else if (info.isDictionary()) {
            for (const auto& key : info.getKeys()) {
                if (report_.info_property_names.size() >= kPdfSubmissionPreflightMaximumProfileEntries) {
                    add_finding(report_, options_, PdfSubmissionFindingKind::metadata_inspection_incomplete,
                                PdfSubmissionFindingSeverity::warning,
                                "The Info dictionary contains more properties than the report can enumerate.");
                    report_.info_dictionary_inspected = false;
                    break;
                }
                const std::string_view normalized = key.starts_with('/') ? std::string_view(key).substr(1U)
                                                                          : std::string_view(key);
                if (normalized.size() <= 64U) report_.info_property_names.emplace_back(normalized);
            }
        }
        const auto metadata = root.getKey("/Metadata");
        report_.xmp_metadata_present = metadata.isStream();
        if (!metadata.isNull() && !metadata.isStream()) {
            add_finding(report_, options_, PdfSubmissionFindingKind::metadata_inspection_incomplete,
                        PdfSubmissionFindingSeverity::warning, "Catalog /Metadata is present but is not a stream.");
        }
        for (const auto& property : profile_.required_info_properties) {
            const std::string key = "/" + property.name;
            const auto value = info.isDictionary() ? info.getKey(key) : QPDFObjectHandle::newNull();
            if (value.isNull()) {
                if (report_.info_dictionary_inspected) {
                    add_finding(report_, options_, PdfSubmissionFindingKind::required_metadata_property_missing,
                                PdfSubmissionFindingSeverity::error,
                                "Required Info property is missing.", 0U, property.name);
                } else {
                    add_finding(report_, options_, PdfSubmissionFindingKind::metadata_inspection_incomplete,
                                PdfSubmissionFindingSeverity::warning,
                                "Required Info property could not be checked because Info inspection is incomplete.",
                                0U, property.name);
                }
            } else if (property.expected_text_value) {
                bool matches = false;
                if (value.isString()) {
                    try {
                        matches = value.getUTF8Value() == *property.expected_text_value;
                    } catch (const std::exception&) {
                        matches = false;
                    }
                }
                if (!matches) {
                    add_finding(report_, options_, PdfSubmissionFindingKind::required_metadata_value_mismatch,
                                PdfSubmissionFindingSeverity::error,
                                "Required Info property does not match the expected text value.", 0U, property.name);
                }
            }
        }
        if (profile_.require_xmp_metadata && !report_.xmp_metadata_present) {
            add_finding(report_, options_, PdfSubmissionFindingKind::xmp_metadata_missing,
                        PdfSubmissionFindingSeverity::error,
                        "The profile requires an XMP metadata stream in the PDF catalog.");
        }
    }

    [[nodiscard]] bool valid_byte_range(const QPDFObjectHandle& value) const {
        if (!value.isArray()) return false;
        const int count = value.getArrayNItems();
        if (count < 4 || count % 2 != 0 || count > 32) return false;
        std::uint64_t previous_end = 0U;
        for (int index = 0; index < count; index += 2) {
            const auto offset_object = value.getArrayItem(index);
            const auto length_object = value.getArrayItem(index + 1);
            if (!offset_object.isInteger() || !length_object.isInteger()) return false;
            const auto signed_offset = offset_object.getIntValue();
            const auto signed_length = length_object.getIntValue();
            if (signed_offset < 0 || signed_length < 0) return false;
            const auto offset = static_cast<std::uint64_t>(signed_offset);
            const auto length = static_cast<std::uint64_t>(signed_length);
            if (length == 0U || offset < previous_end || offset > report_.input_bytes ||
                length > report_.input_bytes - static_cast<std::size_t>(offset)) return false;
            if (index == 0 && offset != 0U) return false;
            previous_end = offset + length;
        }
        return true;
    }

    void inspect_signatures(const QPDFObjectHandle& root) {
        report_.signature_structure_inspected = true;
        const auto acro_form = root.getKey("/AcroForm");
        if (!acro_form.isNull() && !acro_form.isDictionary()) {
            report_.signature_structure_inspected = false;
            add_finding(report_, options_, PdfSubmissionFindingKind::metadata_inspection_incomplete,
                        PdfSubmissionFindingSeverity::warning,
                        "Catalog /AcroForm is not a dictionary; signature inspection is incomplete.");
        }
        if (acro_form.isDictionary()) {
            const auto fields = acro_form.getKey("/Fields");
            if (!fields.isArray()) {
                report_.signature_structure_inspected = false;
                add_finding(report_, options_, PdfSubmissionFindingKind::metadata_inspection_incomplete,
                            PdfSubmissionFindingSeverity::warning,
                            "AcroForm /Fields is not an array; signature inspection is incomplete.");
            } else {
                std::set<ObjectIdentity> visited_fields;
                std::size_t nodes = 0U;
                const int count = fields.getArrayNItems();
                for (int index = 0; index < count; ++index) {
                    if (nodes >= options_.maximum_tree_nodes) {
                        report_.signature_structure_inspected = false;
                        add_finding(report_, options_, PdfSubmissionFindingKind::traversal_limit,
                                    PdfSubmissionFindingSeverity::warning,
                                    "Signature field traversal reached its configured node limit.");
                        break;
                    }
                    inspect_field(fields.getArrayItem(index), false, visited_fields, nodes, 0U);
                }
            }
        }
        const auto permissions = root.getKey("/Perms");
        if (!permissions.isNull()) {
            if (!permissions.isDictionary()) {
                report_.signature_structure_inspected = false;
                add_finding(report_, options_, PdfSubmissionFindingKind::metadata_inspection_incomplete,
                            PdfSubmissionFindingSeverity::warning,
                            "Catalog /Perms is not a dictionary; document permission signatures are incomplete.");
            } else {
                const auto doc_mdp = permissions.getKey("/DocMDP");
                if (!doc_mdp.isNull()) inspect_signature_value(doc_mdp);
            }
        }
        if (profile_.signature_policy == PdfSubmissionSignaturePolicy::require_signature &&
            report_.signed_signature_count == 0U) {
            add_finding(report_, options_, PdfSubmissionFindingKind::signature_required_but_missing,
                        PdfSubmissionFindingSeverity::error, "The profile requires a signed signature field.");
        }
        const bool has_signed = report_.signed_signature_count > 0U;
        if (profile_.signature_policy == PdfSubmissionSignaturePolicy::require_structurally_valid_signature &&
            report_.structurally_valid_signature_count == 0U) {
            add_finding(report_, options_, PdfSubmissionFindingKind::signature_required_but_missing,
                        PdfSubmissionFindingSeverity::error,
                        "The profile requires a signature with a structurally valid ByteRange.");
        }
        if (profile_.signature_policy == PdfSubmissionSignaturePolicy::forbid_signature &&
            report_.signed_signature_count > 0U) {
            add_finding(report_, options_, PdfSubmissionFindingKind::signature_forbidden,
                        PdfSubmissionFindingSeverity::error, "The PDF contains a signed signature field.");
        }
        if (has_signed) {
            add_finding(report_, options_, PdfSubmissionFindingKind::signature_cryptographic_validity_unchecked,
                        PdfSubmissionFindingSeverity::warning,
                        "Signature presence and ByteRange structure do not establish cryptographic validity or trust.");
        }
    }

    void inspect_field(const QPDFObjectHandle& field, bool inherited_signature_field,
                       std::set<ObjectIdentity>& visited, std::size_t& nodes, std::size_t depth) {
        if (cancellation_.stop_requested()) return;
        if (depth > 64U || nodes >= options_.maximum_tree_nodes || !field.isDictionary()) {
            report_.signature_structure_inspected = false;
            add_finding(report_, options_, PdfSubmissionFindingKind::traversal_limit,
                        PdfSubmissionFindingSeverity::warning,
                        "Signature field traversal reached its depth, node, or structure limit.");
            return;
        }
        ++nodes;
        const auto identity = identity_of(field);
        if (identity.first > 0 && !visited.insert(identity).second) return;
        const auto type = field.getKey("/FT");
        const bool signature_field = (type.isName() && type.getName() == "/Sig") || inherited_signature_field;
        const auto value = field.getKey("/V");
        const auto partial_name = field.getKey("/T");
        if (signature_field && (!value.isNull() || partial_name.isString())) {
            ++report_.signature_field_count;
        }
        if (signature_field && !value.isNull()) {
            inspect_signature_value(value);
        }
        const auto kids = field.getKey("/Kids");
        if (kids.isArray()) {
            const int count = kids.getArrayNItems();
            for (int index = 0; index < count; ++index) {
                inspect_field(kids.getArrayItem(index), signature_field, visited, nodes, depth + 1U);
            }
        } else if (!kids.isNull() && !kids.isArray()) {
            report_.signature_structure_inspected = false;
            add_finding(report_, options_, PdfSubmissionFindingKind::metadata_inspection_incomplete,
                        PdfSubmissionFindingSeverity::warning,
                        "A signature field has a non-array /Kids value; field traversal is incomplete.");
        }
    }

    void inspect_signature_value(const QPDFObjectHandle& value) {
        if (!value.isDictionary()) {
            add_finding(report_, options_, PdfSubmissionFindingKind::signature_byte_range_malformed,
                        PdfSubmissionFindingSeverity::warning,
                        "A signature value is not a signature dictionary.");
            return;
        }
        const auto identity = identity_of(value);
        if (identity.first > 0 && !visited_signature_values_.insert(identity).second) return;
        ++report_.signed_signature_count;
        if (valid_byte_range(value.getKey("/ByteRange"))) {
            ++report_.structurally_valid_signature_count;
        } else {
            add_finding(report_, options_, PdfSubmissionFindingKind::signature_byte_range_malformed,
                        PdfSubmissionFindingSeverity::warning,
                        "A signed field has a missing, malformed, or out-of-file ByteRange.");
        }
    }

    void apply_image_placement_evidence() {
        using PlacementKey = std::tuple<std::size_t, std::int32_t, std::int32_t>;
        std::map<PlacementKey, const PdfSubmissionImagePlacementEvidence*> evidence_by_image;
        for (const auto& placement : placements_) {
            evidence_by_image.emplace(PlacementKey{placement.page_number, placement.image_object_number,
                                                   placement.image_generation}, &placement);
        }
        std::set<std::tuple<std::size_t, std::int32_t, std::int32_t>> matched;
        for (auto& image : report_.images) {
            if (image.object_number <= 0) continue;
            const PlacementKey key{image.page_number, image.object_number, image.generation};
            const auto found = evidence_by_image.find(key);
            if (found == evidence_by_image.end()) continue;
            const auto& evidence = *found->second;
            matched.insert(key);
            image.minimum_effective_dpi_x = static_cast<double>(image.pixel_width) * 72.0 /
                                             evidence.minimum_display_width_points;
            image.minimum_effective_dpi_y = static_cast<double>(image.pixel_height) * 72.0 /
                                             evidence.minimum_display_height_points;
            if (!std::isfinite(*image.minimum_effective_dpi_x) ||
                !std::isfinite(*image.minimum_effective_dpi_y) ||
                *image.minimum_effective_dpi_x > kPdfSubmissionPreflightMaximumDpi ||
                *image.minimum_effective_dpi_y > kPdfSubmissionPreflightMaximumDpi) {
                invalid_placement_evidence_ = true;
                image.minimum_effective_dpi_x.reset();
                image.minimum_effective_dpi_y.reset();
            }
            image.occurrence_count = evidence.occurrence_count;
            image.placement_evidence_complete = evidence.all_occurrences_accounted_for;
            image.placement_evidence_source_id = evidence.evidence_source_id;
        }
        for (const auto& placement : placements_) {
            if (!matched.contains({placement.page_number, placement.image_object_number, placement.image_generation})) {
                // Evidence is strictly bound to an image resource observed in this PDF and page.
                unmatched_placement_evidence_ = true;
            }
        }
    }

  public:
    [[nodiscard]] std::size_t page_count() const noexcept { return encountered_page_count_; }
    [[nodiscard]] bool has_unmatched_placement_evidence() const noexcept { return unmatched_placement_evidence_; }
    [[nodiscard]] bool has_invalid_placement_evidence() const noexcept { return invalid_placement_evidence_; }

  private:
    bool unmatched_placement_evidence_{};
    bool invalid_placement_evidence_{};
};

void evaluate_document_facts(const PdfSubmissionPreflightProfile& profile,
                             const PdfSubmissionPreflightOptions& options,
                             PdfSubmissionPreflightReport& report) {
    if (profile.minimum_file_size_bytes && report.input_bytes < *profile.minimum_file_size_bytes) {
        add_finding(report, options, PdfSubmissionFindingKind::file_size_below_minimum,
                    PdfSubmissionFindingSeverity::error, "PDF file size is below the profile minimum.");
    }
    if (profile.maximum_file_size_bytes && report.input_bytes > *profile.maximum_file_size_bytes) {
        add_finding(report, options, PdfSubmissionFindingKind::file_size_above_maximum,
                    PdfSubmissionFindingSeverity::error, "PDF file size exceeds the profile maximum.");
    }
    if (report.pdf_version.empty()) {
        add_finding(report, options, PdfSubmissionFindingKind::pdf_version_not_allowed,
                    PdfSubmissionFindingSeverity::warning, "PDF version could not be determined.");
    } else if (!profile.allowed_pdf_versions.empty() &&
        std::find(profile.allowed_pdf_versions.begin(), profile.allowed_pdf_versions.end(), report.pdf_version) ==
            profile.allowed_pdf_versions.end()) {
        add_finding(report, options, PdfSubmissionFindingKind::pdf_version_not_allowed,
                    PdfSubmissionFindingSeverity::error, "PDF version is not allowed by the profile.");
    }
    if (report.page_tree_complete) {
        if (profile.minimum_page_count && report.page_count < *profile.minimum_page_count) {
            add_finding(report, options, PdfSubmissionFindingKind::page_count_below_minimum,
                        PdfSubmissionFindingSeverity::error, "Page count is below the profile minimum.");
        }
        if (profile.maximum_page_count && report.page_count > *profile.maximum_page_count) {
            add_finding(report, options, PdfSubmissionFindingKind::page_count_above_maximum,
                        PdfSubmissionFindingSeverity::error, "Page count exceeds the profile maximum.");
        }
    } else if (profile.minimum_page_count || profile.maximum_page_count) {
        add_finding(report, options, PdfSubmissionFindingKind::page_tree_incomplete,
                    PdfSubmissionFindingSeverity::warning,
                    "Page count requirement could not be fully evaluated because page traversal is incomplete.");
    }
    if (profile.minimum_image_dpi) {
        if (!report.image_resource_traversal_complete) {
            add_finding(report, options, PdfSubmissionFindingKind::image_resource_traversal_incomplete,
                        PdfSubmissionFindingSeverity::warning,
                        "Image resolution requirements could not be checked for every resource.");
        }
        for (const auto& image : report.images) {
            if (!image.minimum_effective_dpi_x || !image.minimum_effective_dpi_y ||
                !image.placement_evidence_complete) {
                add_finding(report, options, PdfSubmissionFindingKind::image_resolution_evidence_unavailable,
                            PdfSubmissionFindingSeverity::warning,
                            "Image DPI cannot be confirmed without complete caller-supplied placement evidence.",
                            image.page_number, image.resource_path);
                continue;
            }
            if (*image.minimum_effective_dpi_x < *profile.minimum_image_dpi ||
                *image.minimum_effective_dpi_y < *profile.minimum_image_dpi) {
                add_finding(report, options, PdfSubmissionFindingKind::image_resolution_below_minimum,
                            PdfSubmissionFindingSeverity::error,
                            "Image effective resolution is below the profile minimum.", image.page_number,
                            image.resource_path);
            }
        }
    }
    if (!profile.allowed_image_color_spaces.empty()) {
        if (!report.image_resource_traversal_complete) {
            add_finding(report, options, PdfSubmissionFindingKind::image_resource_traversal_incomplete,
                        PdfSubmissionFindingSeverity::warning,
                        "Allowed image color spaces could not be checked for all page resources.");
        }
        for (const auto& image : report.images) {
            if (image.color_space == PdfSubmissionColorSpace::unknown) {
                add_finding(report, options, PdfSubmissionFindingKind::image_color_space_unknown,
                            PdfSubmissionFindingSeverity::warning,
                            "Image color space could not be classified.", image.page_number, image.resource_path);
            } else if (std::find(profile.allowed_image_color_spaces.begin(),
                                 profile.allowed_image_color_spaces.end(), image.color_space) ==
                       profile.allowed_image_color_spaces.end()) {
                add_finding(report, options, PdfSubmissionFindingKind::image_color_space_not_allowed,
                            PdfSubmissionFindingSeverity::error,
                            "Image color space is not allowed by the profile.", image.page_number, image.resource_path);
            }
        }
    }
    if (profile.require_embedded_fonts && !report.font_embedding_evidence_complete) {
        add_finding(report, options, PdfSubmissionFindingKind::font_embedding_evidence_incomplete,
                    PdfSubmissionFindingSeverity::warning,
                    "Font embedding could not be confirmed for every font resource use.");
    }
}

} // namespace

OperationResult<PdfSubmissionPreflightReport>
inspect_pdf_submission(std::span<const std::byte> pdf_bytes,
                       const PdfSubmissionPreflightProfile& profile,
                       std::span<const PdfSubmissionImagePlacementEvidence> image_placements,
                       const PdfSubmissionPreflightOptions& options,
                       std::stop_token cancellation) {
    if (!valid_options(options) || !valid_profile(profile) ||
        !valid_placement_evidence(image_placements, options) || pdf_bytes.empty() ||
        pdf_bytes.size() > options.maximum_input_bytes) {
        return invalid_input("PDF submission input, profile, placement evidence, or limits are outside supported bounds.");
    }
    if (cancellation.stop_requested()) return cancelled();

    PdfSubmissionPreflightReport report;
    report.profile_id = profile.profile_id;
    report.input_bytes = pdf_bytes.size();
    report.page_tree_complete = true;
    report.image_resource_traversal_complete = true;
    report.font_embedding_evidence_complete = false;
    report.info_dictionary_inspected = false;
    report.signature_structure_inspected = false;

    QPDF pdf;
    pdf.setSuppressWarnings(true);
    pdf.setMaxWarnings(256U);
    pdf.setAttemptRecovery(true);
    try {
        pdf.processMemoryFile(kDescription.data(), reinterpret_cast<const char*>(pdf_bytes.data()), pdf_bytes.size());
        report.parsing_completed = true;
        report.pdf_version = pdf.getPDFVersion();
    } catch (const std::exception&) {
        report.page_tree_complete = false;
        report.image_resource_traversal_complete = false;
        add_finding(report, options, PdfSubmissionFindingKind::parser_error,
                    PdfSubmissionFindingSeverity::error, "qpdf could not parse the PDF input.");
        report.readiness = PdfSubmissionReadiness::not_ready;
        return report;
    } catch (...) {
        report.page_tree_complete = false;
        report.image_resource_traversal_complete = false;
        add_finding(report, options, PdfSubmissionFindingKind::parser_error,
                    PdfSubmissionFindingSeverity::error, "PDF parsing stopped after an unclassified qpdf error.");
        report.readiness = PdfSubmissionReadiness::not_ready;
        return report;
    }
    if (cancellation.stop_requested()) return cancelled();
    const auto warnings = pdf.getWarnings();
    report.qpdf_warning_count = warnings.size();
    if (!warnings.empty()) {
        add_finding(report, options, PdfSubmissionFindingKind::parser_recovery_warning,
                    PdfSubmissionFindingSeverity::warning,
                    "qpdf emitted recovery warnings; the report may be based on repaired in-memory structure.");
    }
    if (warnings.size() >= 256U) {
        report.page_tree_complete = false;
        report.image_resource_traversal_complete = false;
    }

    Inspector inspector(pdf, profile, image_placements, options, cancellation, report);
    try {
        inspector.inspect();
    } catch (const std::exception&) {
        report.page_tree_complete = false;
        report.image_resource_traversal_complete = false;
        add_finding(report, options, PdfSubmissionFindingKind::page_tree_incomplete,
                    PdfSubmissionFindingSeverity::warning,
                    "Bounded page, metadata, image, or signature inspection stopped after a qpdf error.");
    } catch (...) {
        report.page_tree_complete = false;
        report.image_resource_traversal_complete = false;
        add_finding(report, options, PdfSubmissionFindingKind::page_tree_incomplete,
                    PdfSubmissionFindingSeverity::warning,
                    "PDF submission inspection stopped after an unclassified error.");
    }
    if (inspector.cancelled_now() || cancellation.stop_requested()) return cancelled();
    report.page_count = inspector.page_count();
    report.image_count = report.images.size();

    PdfFontAuditorOptions font_options;
    font_options.maximum_input_bytes = std::min(options.maximum_input_bytes, kPdfFontAuditorMaximumInputBytes);
    font_options.maximum_pages = std::min(options.maximum_pages, kPdfFontAuditorMaximumPages);
    font_options.maximum_tree_nodes = std::min(options.maximum_tree_nodes, kPdfFontAuditorMaximumTreeNodes);
    font_options.maximum_font_uses = kPdfFontAuditorMaximumFontUses;
    font_options.maximum_findings = std::min(options.maximum_findings, kPdfFontAuditorMaximumFindings);
    const auto font_result = inspect_pdf_fonts(pdf_bytes, font_options, cancellation);
    if (std::holds_alternative<PdfFontAuditorReport>(font_result)) {
        const auto& fonts = std::get<PdfFontAuditorReport>(font_result);
        report.font_use_count = fonts.font_resource_uses;
        report.embedded_font_use_count = fonts.font_uses_with_embedded_programs;
        report.font_embedding_evidence_complete = fonts.parsing_completed && fonts.page_tree_complete &&
                                                  fonts.resource_traversal_complete &&
                                                  !fonts.font_use_list_truncated &&
                                                  fonts.font_uses_with_unknown_embedding_status == 0U;
        if (profile.require_embedded_fonts && report.font_embedding_evidence_complete &&
            fonts.font_uses_without_embedded_program_references > 0U) {
            add_finding(report, options, PdfSubmissionFindingKind::required_font_embedding_missing,
                        PdfSubmissionFindingSeverity::error,
                        "One or more font resource uses have no embedded font-program reference.");
        }
    } else if (std::holds_alternative<OperationError>(font_result)) {
        if (std::get<OperationError>(font_result).code == OperationErrorCode::cancelled) return cancelled();
        report.font_embedding_evidence_complete = false;
    }
    if (cancellation.stop_requested()) return cancelled();
    if (inspector.has_unmatched_placement_evidence()) {
        return invalid_input("Image placement evidence referenced an image resource or page not found in the PDF.");
    }
    if (inspector.has_invalid_placement_evidence()) {
        return invalid_input("Image placement evidence produces an out-of-range effective DPI value.");
    }

    evaluate_document_facts(profile, options, report);
    if (has_error(report)) report.readiness = PdfSubmissionReadiness::not_ready;
    else if (has_unresolved_evidence(report)) report.readiness = PdfSubmissionReadiness::incomplete;
    else report.readiness = PdfSubmissionReadiness::ready;
    return report;
}

std::string_view to_string(PdfSubmissionOrientation value) noexcept {
    switch (value) {
    case PdfSubmissionOrientation::portrait: return "portrait";
    case PdfSubmissionOrientation::landscape: return "landscape";
    case PdfSubmissionOrientation::square: return "square";
    }
    return "unknown";
}

std::string_view to_string(PdfSubmissionColorSpace value) noexcept {
    switch (value) {
    case PdfSubmissionColorSpace::device_gray: return "device_gray";
    case PdfSubmissionColorSpace::device_rgb: return "device_rgb";
    case PdfSubmissionColorSpace::device_cmyk: return "device_cmyk";
    case PdfSubmissionColorSpace::icc_based: return "icc_based";
    case PdfSubmissionColorSpace::indexed: return "indexed";
    case PdfSubmissionColorSpace::separation: return "separation";
    case PdfSubmissionColorSpace::device_n: return "device_n";
    case PdfSubmissionColorSpace::pattern: return "pattern";
    case PdfSubmissionColorSpace::stencil_mask: return "stencil_mask";
    case PdfSubmissionColorSpace::unknown: return "unknown";
    }
    return "unknown";
}

std::string_view to_string(PdfSubmissionReadiness value) noexcept {
    switch (value) {
    case PdfSubmissionReadiness::ready: return "ready";
    case PdfSubmissionReadiness::not_ready: return "not_ready";
    case PdfSubmissionReadiness::incomplete: return "incomplete";
    }
    return "unknown";
}

std::string_view to_string(PdfSubmissionFindingSeverity value) noexcept {
    switch (value) {
    case PdfSubmissionFindingSeverity::information: return "information";
    case PdfSubmissionFindingSeverity::warning: return "warning";
    case PdfSubmissionFindingSeverity::error: return "error";
    }
    return "unknown";
}

std::string_view to_string(PdfSubmissionFindingKind value) noexcept {
    switch (value) {
    case PdfSubmissionFindingKind::file_size_below_minimum: return "file_size_below_minimum";
    case PdfSubmissionFindingKind::file_size_above_maximum: return "file_size_above_maximum";
    case PdfSubmissionFindingKind::page_count_below_minimum: return "page_count_below_minimum";
    case PdfSubmissionFindingKind::page_count_above_maximum: return "page_count_above_maximum";
    case PdfSubmissionFindingKind::page_dimensions_out_of_range: return "page_dimensions_out_of_range";
    case PdfSubmissionFindingKind::orientation_not_allowed: return "orientation_not_allowed";
    case PdfSubmissionFindingKind::pdf_version_not_allowed: return "pdf_version_not_allowed";
    case PdfSubmissionFindingKind::required_font_embedding_missing: return "required_font_embedding_missing";
    case PdfSubmissionFindingKind::font_embedding_evidence_incomplete: return "font_embedding_evidence_incomplete";
    case PdfSubmissionFindingKind::image_resolution_below_minimum: return "image_resolution_below_minimum";
    case PdfSubmissionFindingKind::image_resolution_evidence_unavailable: return "image_resolution_evidence_unavailable";
    case PdfSubmissionFindingKind::image_color_space_not_allowed: return "image_color_space_not_allowed";
    case PdfSubmissionFindingKind::image_color_space_unknown: return "image_color_space_unknown";
    case PdfSubmissionFindingKind::required_metadata_property_missing: return "required_metadata_property_missing";
    case PdfSubmissionFindingKind::required_metadata_value_mismatch: return "required_metadata_value_mismatch";
    case PdfSubmissionFindingKind::xmp_metadata_missing: return "xmp_metadata_missing";
    case PdfSubmissionFindingKind::signature_required_but_missing: return "signature_required_but_missing";
    case PdfSubmissionFindingKind::signature_forbidden: return "signature_forbidden";
    case PdfSubmissionFindingKind::signature_byte_range_malformed: return "signature_byte_range_malformed";
    case PdfSubmissionFindingKind::signature_cryptographic_validity_unchecked: return "signature_cryptographic_validity_unchecked";
    case PdfSubmissionFindingKind::required_pdfa_conformance_unavailable: return "required_pdfa_conformance_unavailable";
    case PdfSubmissionFindingKind::parser_recovery_warning: return "parser_recovery_warning";
    case PdfSubmissionFindingKind::page_tree_incomplete: return "page_tree_incomplete";
    case PdfSubmissionFindingKind::image_resource_traversal_incomplete: return "image_resource_traversal_incomplete";
    case PdfSubmissionFindingKind::metadata_inspection_incomplete: return "metadata_inspection_incomplete";
    case PdfSubmissionFindingKind::parser_error: return "parser_error";
    case PdfSubmissionFindingKind::traversal_limit: return "traversal_limit";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
