// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_form_annotation_integrity_doctor.h"

#include <qpdf/QPDF.hh>
#include <qpdf/QPDFObjectHandle.hh>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::string_view kDescription{"Nudglet PDF Form & Annotation Integrity Doctor"};
using ObjectIdentity = std::pair<int, int>;

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "PDF form and annotation inspection was cancelled."};
}

[[nodiscard]] bool valid_options(const PdfFormDoctorOptions& options) noexcept {
    return options.maximum_input_bytes > 0U && options.maximum_input_bytes <= kPdfFormDoctorMaximumInputBytes &&
           options.maximum_pages > 0U && options.maximum_pages <= kPdfFormDoctorMaximumPages &&
           options.maximum_tree_nodes > 0U && options.maximum_tree_nodes <= kPdfFormDoctorMaximumTreeNodes &&
           options.maximum_fields > 0U && options.maximum_fields <= kPdfFormDoctorMaximumFields &&
           options.maximum_annotations > 0U && options.maximum_annotations <= kPdfFormDoctorMaximumAnnotations &&
           options.maximum_actions > 0U && options.maximum_actions <= kPdfFormDoctorMaximumActions &&
           options.maximum_depth > 0U && options.maximum_depth <= kPdfFormDoctorMaximumDepth &&
           options.maximum_findings > 0U && options.maximum_findings <= kPdfFormDoctorMaximumFindings;
}

void add_finding(PdfFormDoctorReport& report, const PdfFormDoctorOptions& options,
                 PdfFormDoctorFindingKind kind, PdfFormDoctorSeverity severity, std::string message,
                 std::size_t page_number = 0U, std::size_t field_index = 0U,
                 std::size_t annotation_index = 0U, std::uint32_t object_number = 0U,
                 std::uint16_t generation = 0U) {
    if (report.findings.size() >= options.maximum_findings) {
        report.findings_truncated = true;
        return;
    }
    report.findings.push_back({kind, severity, std::move(message), page_number, field_index,
                               annotation_index, object_number, generation});
}

[[nodiscard]] ObjectIdentity identity_of(const QPDFObjectHandle& object) {
    return {object.getObjectID(), object.getGeneration()};
}

[[nodiscard]] std::uint32_t object_number_of(const QPDFObjectHandle& object) noexcept {
    const int object_number = object.getObjectID();
    if (object_number <= 0) {
        return 0U;
    }
    return static_cast<std::uint32_t>(std::min<unsigned long long>(
        static_cast<unsigned long long>(object_number), std::numeric_limits<std::uint32_t>::max()));
}

[[nodiscard]] std::uint16_t generation_of(const QPDFObjectHandle& object) noexcept {
    const int generation = object.getGeneration();
    if (generation <= 0) {
        return 0U;
    }
    return static_cast<std::uint16_t>(std::min(generation, static_cast<int>(std::numeric_limits<std::uint16_t>::max())));
}

[[nodiscard]] std::string standard_field_type(const QPDFObjectHandle& field_type) {
    if (!field_type.isName()) {
        return "unknown";
    }
    const auto name = field_type.getName();
    if (name == "/Tx" || name == "/Btn" || name == "/Ch" || name == "/Sig") {
        return name.substr(1U);
    }
    return "unknown";
}

[[nodiscard]] std::string safe_subtype(const QPDFObjectHandle& subtype) {
    if (!subtype.isName()) {
        return "unknown";
    }
    const auto name = subtype.getName();
    if (name.size() > 33U || name.empty() || name.front() != '/') {
        return "unknown";
    }
    for (std::size_t index = 1U; index < name.size(); ++index) {
        const auto byte = static_cast<unsigned char>(name[index]);
        if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
              (byte >= '0' && byte <= '9') || byte == '-' || byte == '_')) {
            return "unknown";
        }
    }
    return name.substr(1U);
}

[[nodiscard]] std::string safe_action_type(const QPDFObjectHandle& type) {
    if (!type.isName()) {
        return "unknown";
    }
    const auto name = type.getName();
    constexpr std::array<std::string_view, 20U> kKnown{
        "/GoTo", "/GoToR", "/GoToE", "/Launch", "/Thread", "/URI", "/Sound", "/Movie",
        "/Hide", "/Named", "/SubmitForm", "/ResetForm", "/ImportData", "/JavaScript",
        "/SetOCGState", "/Rendition", "/Trans", "/GoTo3DView", "/Print", "/Unknown"};
    const auto found = std::find(kKnown.begin(), kKnown.end(), name);
    if (found == kKnown.end()) {
        return "unknown";
    }
    return name.substr(1U);
}

[[nodiscard]] bool risky_action_type(std::string_view action) noexcept {
    return action == "unknown" || action == "JavaScript" || action == "Launch" ||
           action == "GoToR" || action == "GoToE" ||
           action == "SubmitForm" || action == "ImportData" || action == "Rendition" || action == "Movie" ||
           action == "Sound" || action == "Hide";
}

[[nodiscard]] bool appearance_stream_is_empty(const QPDFObjectHandle& stream) {
    if (!stream.isStream()) {
        return true;
    }
    const auto length = stream.getDict().getKey("/Length");
    return length.isInteger() && length.getIntValue() == 0;
}

[[nodiscard]] bool appearance_stream_has_resources(const QPDFObjectHandle& stream) {
    if (!stream.isStream()) {
        return false;
    }
    const auto resources = stream.getDict().getKey("/Resources");
    return resources.isDictionary() && !resources.getKeys().empty();
}

[[nodiscard]] PdfFormFieldValueStatus field_value_status(const QPDFObjectHandle& value,
                                                         std::string_view field_type) {
    if (field_type == "unknown") {
        return PdfFormFieldValueStatus::unknown;
    }
    if (value.isNull()) {
        return PdfFormFieldValueStatus::missing;
    }
    if (value.isString()) {
        return value.getUTF8Value().empty() ? PdfFormFieldValueStatus::empty : PdfFormFieldValueStatus::present;
    }
    if (field_type == "Tx" && !value.isString()) {
        return PdfFormFieldValueStatus::malformed;
    }
    if (field_type == "Btn" && !value.isName()) {
        return PdfFormFieldValueStatus::malformed;
    }
    if (field_type == "Btn" && value.isName() && value.getName() == "/Off") {
        return PdfFormFieldValueStatus::empty;
    }
    if (field_type == "Ch" && !value.isName() && !value.isString() && !value.isArray()) {
        return PdfFormFieldValueStatus::malformed;
    }
    if (field_type == "Ch" && value.isArray() && value.getArrayNItems() == 0) {
        return PdfFormFieldValueStatus::empty;
    }
    if (field_type == "Sig" && !value.isDictionary()) {
        return PdfFormFieldValueStatus::malformed;
    }
    return PdfFormFieldValueStatus::present;
}

class Inspector {
  public:
    Inspector(QPDF& pdf, const PdfFormDoctorOptions& options, std::stop_token cancellation,
              PdfFormDoctorReport& report)
        : options_(options), cancellation_(cancellation), report_(report), root_(pdf.getRoot()) {}

    void inspect() {
        if (!root_.isDictionary()) {
            report_.page_tree_complete = false;
            report_.form_tree_complete = false;
            report_.annotation_traversal_complete = false;
            add_finding(report_, options_, PdfFormDoctorFindingKind::parser_error, PdfFormDoctorSeverity::error,
                        "The PDF catalog is unavailable or malformed.");
            return;
        }
        inspect_form();
        if (cancelled_now()) {
            return;
        }
        const auto open_action = root_.getKey("/OpenAction");
        if (open_action.isDictionary() && open_action.hasKey("/S")) {
            inspect_action_entry(open_action, 0U, 0U, 0U, nullptr);
        } else if (!open_action.isNull() && !open_action.isArray() && !open_action.isName()) {
            mark_action_incomplete(0U, 0U, 0U, open_action);
        }
        inspect_additional_actions(root_.getKey("/AA"), 0U, 0U, 0U, nullptr);
        const auto pages = root_.getKey("/Pages");
        if (!pages.isDictionary()) {
            report_.page_tree_complete = false;
            report_.annotation_traversal_complete = false;
            add_finding(report_, options_, PdfFormDoctorFindingKind::page_tree_incomplete,
                        PdfFormDoctorSeverity::error, "The catalog page tree is missing or malformed.");
            return;
        }
        report_.page_tree_complete = true;
        report_.annotation_traversal_complete = true;
        walk_page_tree(pages, 0U);
        if (report_.page_tree_complete && report_.annotation_traversal_complete) {
            report_missing_widgets();
        }
    }

    [[nodiscard]] bool cancelled_now() const noexcept { return cancellation_.stop_requested(); }

  private:
    const PdfFormDoctorOptions& options_;
    std::stop_token cancellation_;
    PdfFormDoctorReport& report_;
    QPDFObjectHandle root_;
    std::set<ObjectIdentity> visited_page_nodes_;
    std::set<ObjectIdentity> page_objects_;
    std::set<ObjectIdentity> field_objects_;
    std::map<ObjectIdentity, std::size_t> field_widget_ids_;
    std::set<ObjectIdentity> inspected_widget_ids_;
    std::map<std::string, std::vector<std::size_t>> full_name_groups_;
    std::size_t total_field_name_bytes_{};
    std::size_t total_field_entries_examined_{};
    std::size_t total_traversal_nodes_{};
    std::size_t total_action_entries_examined_{};
    std::size_t total_appearance_states_examined_{};
    std::size_t next_duplicate_group_{};

    void mark_form_incomplete(std::string message, std::size_t field_index = 0U,
                              const QPDFObjectHandle& object = QPDFObjectHandle::newNull()) {
        report_.form_tree_complete = false;
        add_finding(report_, options_, PdfFormDoctorFindingKind::field_tree_incomplete,
                    PdfFormDoctorSeverity::warning, std::move(message), 0U, field_index, 0U,
                    object_number_of(object), generation_of(object));
    }

    void mark_annotations_incomplete(std::string message, std::size_t page_number = 0U,
                                     std::size_t annotation_index = 0U,
                                     const QPDFObjectHandle& object = QPDFObjectHandle::newNull()) {
        report_.annotation_traversal_complete = false;
        add_finding(report_, options_, PdfFormDoctorFindingKind::malformed_annotation,
                    PdfFormDoctorSeverity::warning, std::move(message), page_number, 0U, annotation_index,
                    object_number_of(object), generation_of(object));
    }

    void mark_action_incomplete(std::size_t page_number, std::size_t field_index,
                                std::size_t annotation_index, const QPDFObjectHandle& object,
                                PdfAnnotationRecord* annotation_record = nullptr) {
        report_.action_traversal_complete = false;
        if (annotation_record != nullptr) {
            annotation_record->action_structure_complete = false;
        }
        add_finding(report_, options_, PdfFormDoctorFindingKind::action_structure_unknown,
                    PdfFormDoctorSeverity::warning,
                    "Action structure is malformed or exceeded its bounded traversal.", page_number,
                    field_index, annotation_index, object_number_of(object), generation_of(object));
    }

    [[nodiscard]] bool field_has_present_value(std::size_t field_index) const {
        return field_index != 0U && field_index <= report_.fields.size() &&
               report_.fields[field_index - 1U].value_status == PdfFormFieldValueStatus::present;
    }

    void inspect_form() {
        const auto form = root_.getKey("/AcroForm");
        if (form.isNull()) {
            report_.acroform_present = false;
            report_.form_tree_complete = true;
            report_.action_traversal_complete = true;
            add_finding(report_, options_, PdfFormDoctorFindingKind::acroform_absent,
                        PdfFormDoctorSeverity::information, "The PDF catalog has no AcroForm dictionary.");
            return;
        }
        report_.acroform_present = true;
        if (!form.isDictionary()) {
            report_.form_tree_complete = false;
            add_finding(report_, options_, PdfFormDoctorFindingKind::malformed_acroform,
                        PdfFormDoctorSeverity::warning, "The catalog AcroForm entry is not a dictionary.");
            report_.action_traversal_complete = false;
            return;
        }
        report_.form_tree_complete = true;
        report_.action_traversal_complete = true;
        const auto xfa = form.getKey("/XFA");
        report_.xfa_present = !xfa.isNull();
        if (report_.xfa_present) {
            report_.form_tree_complete = false;
            add_finding(report_, options_, PdfFormDoctorFindingKind::xfa_form_unsupported,
                        PdfFormDoctorSeverity::warning,
                        "XFA form data is present; this doctor inspects AcroForm structure only.");
        }
        const auto need_appearances = form.getKey("/NeedAppearances");
        report_.need_appearances_enabled = need_appearances.isBool() && need_appearances.getBoolValue();
        if (!need_appearances.isNull() && !need_appearances.isBool()) {
            mark_form_incomplete("AcroForm NeedAppearances is not a Boolean value.");
        }
        if (report_.need_appearances_enabled) {
            add_finding(report_, options_, PdfFormDoctorFindingKind::need_appearances_enabled,
                        PdfFormDoctorSeverity::warning,
                        "The PDF requests viewer-generated appearances; stored appearance freshness is unknown.");
        }
        const auto fields = form.getKey("/Fields");
        if (!fields.isArray()) {
            report_.form_tree_complete = false;
            add_finding(report_, options_, PdfFormDoctorFindingKind::malformed_acroform,
                        PdfFormDoctorSeverity::warning, "AcroForm Fields is missing or is not an array.");
            inspect_action_entry(form.getKey("/A"), 0U, 0U, 0U, nullptr);
            inspect_additional_actions(form.getKey("/AA"), 0U, 0U, 0U, nullptr);
            return;
        }
        const int field_count = fields.getArrayNItems();
        if (field_count < 0 || static_cast<std::size_t>(field_count) > options_.maximum_fields) {
            mark_form_incomplete("AcroForm field roots exceed the configured field limit.");
            report_.field_records_truncated = true;
            report_.action_traversal_complete = false;
            return;
        }
        for (int index = 0; index < field_count; ++index) {
            if (cancellation_.stop_requested()) {
                return;
            }
            if (total_field_entries_examined_ >= options_.maximum_tree_nodes) {
                report_.field_records_truncated = true;
                mark_form_incomplete("AcroForm field roots exceed the configured traversal budget.");
                break;
            }
            ++total_field_entries_examined_;
            walk_field(fields.getArrayItem(index), {}, "unknown", 0, QPDFObjectHandle::newNull(), 0U);
        }
        report_.field_count = report_.fields.size();
        report_.duplicate_field_name_groups = 0U;
        for (const auto& [name, indices] : full_name_groups_) {
            (void)name;
            if (indices.size() < 2U) {
                continue;
            }
            ++report_.duplicate_field_name_groups;
            const std::string group_id = "duplicate-" + std::to_string(++next_duplicate_group_);
            for (const auto field_index : indices) {
                if (field_index == 0U || field_index > report_.fields.size()) {
                    continue;
                }
                report_.fields[field_index - 1U].duplicate_name_group = group_id;
                const auto& field = report_.fields[field_index - 1U];
                add_finding(report_, options_, PdfFormDoctorFindingKind::duplicate_field_name,
                            PdfFormDoctorSeverity::warning,
                            "Two or more terminal fields have the same fully qualified name.", 0U,
                            field.field_index, 0U, field.object_number, field.generation);
            }
        }
        inspect_action_entry(form.getKey("/A"), 0U, 0U, 0U, nullptr);
        inspect_additional_actions(form.getKey("/AA"), 0U, 0U, 0U, nullptr);
    }

    void walk_field(const QPDFObjectHandle& field, const std::string& inherited_name,
                    const std::string& inherited_type, std::uint32_t inherited_flags,
                    const QPDFObjectHandle& inherited_value, std::size_t depth) {
        if (cancellation_.stop_requested()) {
            return;
        }
        if (depth > options_.maximum_depth || total_traversal_nodes_ >= options_.maximum_tree_nodes ||
            report_.fields.size() >= options_.maximum_fields) {
            report_.field_records_truncated = report_.fields.size() >= options_.maximum_fields;
            report_.form_tree_complete = false;
            add_finding(report_, options_, PdfFormDoctorFindingKind::traversal_limit,
                        PdfFormDoctorSeverity::warning, "Form traversal reached a configured node, depth, or field limit.");
            return;
        }
        ++total_traversal_nodes_;
        ++report_.field_nodes_visited;
        if (!field.isDictionary()) {
            mark_form_incomplete("A field-tree entry is not a dictionary.");
            return;
        }
        const auto identity = identity_of(field);
        if (identity.first > 0 && !field_objects_.insert(identity).second) {
            mark_form_incomplete("A repeated or cyclic field object was encountered.", 0U, field);
            return;
        }

        std::string full_name = inherited_name;
        const auto partial_name = field.getKey("/T");
        if (!partial_name.isNull()) {
            if (!partial_name.isString()) {
                mark_form_incomplete("A field name entry is not a PDF string.", 0U, field);
                full_name.clear();
            } else {
                const auto raw_bytes = partial_name.getStringValue();
                if (raw_bytes.size() > kPdfFormDoctorMaximumFieldNameBytes ||
                    raw_bytes.size() > kPdfFormDoctorMaximumTotalFieldNameBytes - total_field_name_bytes_) {
                    mark_form_incomplete("A field name exceeded the bounded name-evidence budget.", 0U, field);
                    full_name.clear();
                } else {
                    total_field_name_bytes_ += raw_bytes.size();
                    const auto decoded = partial_name.getUTF8Value();
                    if (decoded.size() > kPdfFormDoctorMaximumFieldNameBytes ||
                        inherited_name.size() + decoded.size() + (inherited_name.empty() ? 0U : 1U) >
                            kPdfFormDoctorMaximumFieldNameBytes) {
                        mark_form_incomplete("A fully qualified field name exceeded the bounded name limit.",
                                             0U, field);
                        full_name.clear();
                    } else if (decoded.empty()) {
                        full_name.clear();
                    } else {
                        if (!full_name.empty()) {
                            full_name.push_back('.');
                        }
                        full_name += decoded;
                    }
                }
            }
        }

        std::string field_type = inherited_type;
        const auto local_type = field.getKey("/FT");
        if (!local_type.isNull()) {
            field_type = standard_field_type(local_type);
            if (field_type == "unknown") {
                mark_form_incomplete("A field type is missing, malformed, or outside supported AcroForm types.",
                                     0U, field);
            }
        }
        std::uint32_t flags = inherited_flags;
        const auto local_flags = field.getKey("/Ff");
        if (!local_flags.isNull()) {
            long long flag_value = 0;
            if (!local_flags.getValueAsInt(flag_value) || flag_value < 0 ||
                static_cast<unsigned long long>(flag_value) > std::numeric_limits<std::uint32_t>::max()) {
                mark_form_incomplete("A field flag value is malformed.", 0U, field);
            } else {
                flags = static_cast<std::uint32_t>(flag_value);
            }
        }
        auto value = inherited_value;
        if (field.hasKey("/V")) {
            value = field.getKey("/V");
        }

        const auto kids = field.getKey("/Kids");
        std::vector<QPDFObjectHandle> child_fields;
        std::vector<QPDFObjectHandle> widget_kids;
        bool child_list_complete = true;
        if (!kids.isNull()) {
            if (!kids.isArray()) {
                mark_form_incomplete("A field Kids entry is not an array.", 0U, field);
                child_list_complete = false;
            } else {
                const int kid_count = kids.getArrayNItems();
                if (kid_count < 0) {
                    mark_form_incomplete("A field Kids array is malformed.", 0U, field);
                    child_list_complete = false;
                } else {
                    for (int index = 0; index < kid_count; ++index) {
                        if (cancellation_.stop_requested()) {
                            return;
                        }
                        if (total_field_entries_examined_ >= options_.maximum_tree_nodes) {
                            report_.field_records_truncated = true;
                            mark_form_incomplete("Field Kids traversal reached its configured entry budget.",
                                                 0U, field);
                            child_list_complete = false;
                            break;
                        }
                        ++total_field_entries_examined_;
                        const auto kid = kids.getArrayItem(index);
                        if (kid.isDictionary() && safe_subtype(kid.getKey("/Subtype")) == "Widget") {
                            widget_kids.push_back(kid);
                        } else {
                            child_fields.push_back(kid);
                        }
                    }
                }
            }
        }
        const bool terminal = child_list_complete && child_fields.empty();
        const bool merged_widget = safe_subtype(field.getKey("/Subtype")) == "Widget";
        PdfFormFieldRecord record;
        record.field_index = report_.fields.size() + 1U;
        record.object_number = object_number_of(field);
        record.generation = generation_of(field);
        record.field_type = field_type;
        record.full_name_present = !full_name.empty();
        record.terminal_field = terminal;
        record.required = (flags & 0x02U) != 0U;
        record.widget_count = widget_kids.size() + (merged_widget ? 1U : 0U);
        record.value_status = terminal ? field_value_status(value, field_type) : PdfFormFieldValueStatus::unknown;
        report_.fields.emplace_back(std::move(record));
        if (terminal) {
            ++report_.terminal_field_count;
            if (!full_name.empty()) {
                full_name_groups_[full_name].push_back(report_.fields.back().field_index);
            }
            if (report_.fields.back().value_status == PdfFormFieldValueStatus::missing ||
                report_.fields.back().value_status == PdfFormFieldValueStatus::empty) {
                add_finding(report_, options_, PdfFormDoctorFindingKind::missing_field_value,
                            report_.fields.back().required ? PdfFormDoctorSeverity::warning
                                                          : PdfFormDoctorSeverity::information,
                            report_.fields.back().required
                                ? "A required terminal field has no nonempty value."
                                : "A terminal field has no nonempty value.",
                            0U, report_.fields.back().field_index, 0U,
                            report_.fields.back().object_number, report_.fields.back().generation);
            } else if (report_.fields.back().value_status == PdfFormFieldValueStatus::malformed) {
                add_finding(report_, options_, PdfFormDoctorFindingKind::malformed_field,
                            PdfFormDoctorSeverity::warning, "A terminal field value does not match its declared field type.",
                            0U, report_.fields.back().field_index, 0U,
                            report_.fields.back().object_number, report_.fields.back().generation);
            }
        }
        const auto field_index = report_.fields.back().field_index;
        if (merged_widget) {
            const auto widget_identity = identity_of(field);
            if (widget_identity.first > 0) {
                field_widget_ids_.insert_or_assign(widget_identity, field_index);
            } else {
                report_.form_tree_complete = false;
                add_finding(report_, options_, PdfFormDoctorFindingKind::widget_parent_unresolved,
                            PdfFormDoctorSeverity::information,
                            "A direct merged widget field cannot be matched reliably to a page annotation.",
                            0U, field_index, 0U, object_number_of(field), generation_of(field));
            }
        }
        inspect_action_entry(field.getKey("/A"), 0U, field_index, 0U, nullptr);
        inspect_additional_actions(field.getKey("/AA"), 0U, field_index, 0U, nullptr);

        for (const auto& widget : widget_kids) {
            if (total_traversal_nodes_ >= options_.maximum_tree_nodes) {
                report_.form_tree_complete = false;
                report_.field_records_truncated = true;
                add_finding(report_, options_, PdfFormDoctorFindingKind::traversal_limit,
                            PdfFormDoctorSeverity::warning,
                            "Widget field traversal reached the configured node limit.", 0U, field_index,
                            0U, object_number_of(widget), generation_of(widget));
                break;
            }
            const auto widget_identity = identity_of(widget);
            if (widget_identity.first > 0 && !field_objects_.insert(widget_identity).second) {
                continue;
            }
            if (widget_identity.first > 0) {
                field_widget_ids_.insert_or_assign(widget_identity, field_index);
            } else {
                report_.form_tree_complete = false;
                add_finding(report_, options_, PdfFormDoctorFindingKind::widget_parent_unresolved,
                            PdfFormDoctorSeverity::information,
                            "A direct widget field cannot be matched reliably to a page annotation.",
                            0U, field_index, 0U, object_number_of(widget), generation_of(widget));
            }
            ++total_traversal_nodes_;
            ++report_.field_nodes_visited;
        }
        for (const auto& kid : child_fields) {
            if (cancellation_.stop_requested()) {
                return;
            }
            walk_field(kid, full_name, field_type, flags, value, depth + 1U);
        }
    }

    void inspect_action_entry(const QPDFObjectHandle& action, std::size_t page_number,
                              std::size_t field_index, std::size_t annotation_index,
                              PdfAnnotationRecord* annotation_record) {
        if (action.isNull()) {
            return;
        }
        std::set<ObjectIdentity> ancestors;
        walk_action(action, page_number, field_index, annotation_index, annotation_record, 0U, ancestors);
    }

    void inspect_additional_actions(const QPDFObjectHandle& actions, std::size_t page_number,
                                   std::size_t field_index, std::size_t annotation_index,
                                   PdfAnnotationRecord* annotation_record) {
        if (actions.isNull()) {
            return;
        }
        if (!actions.isDictionary()) {
            mark_action_incomplete(page_number, field_index, annotation_index, actions, annotation_record);
            return;
        }
        const auto entries = actions.getDictAsMap();
        for (const auto& [trigger, action] : entries) {
            (void)trigger;
            if (cancellation_.stop_requested()) {
                return;
            }
            if (total_action_entries_examined_ >= options_.maximum_actions) {
                mark_action_incomplete(page_number, field_index, annotation_index, actions, annotation_record);
                break;
            }
            inspect_action_entry(action, page_number, field_index, annotation_index, annotation_record);
        }
    }

    void walk_action(const QPDFObjectHandle& action, std::size_t page_number,
                     std::size_t field_index, std::size_t annotation_index,
                     PdfAnnotationRecord* annotation_record, std::size_t depth,
                     std::set<ObjectIdentity>& ancestors) {
        if (cancellation_.stop_requested()) {
            return;
        }
        if (depth > options_.maximum_depth ||
            total_action_entries_examined_ >= options_.maximum_actions ||
            report_.action_nodes_visited >= options_.maximum_actions) {
            mark_action_incomplete(page_number, field_index, annotation_index, action, annotation_record);
            return;
        }
        ++total_action_entries_examined_;
        if (action.isArray()) {
            ++report_.action_nodes_visited;
            const int count = action.getArrayNItems();
            if (count < 0 || static_cast<std::size_t>(count) > options_.maximum_actions) {
                mark_action_incomplete(page_number, field_index, annotation_index, action, annotation_record);
                return;
            }
            for (int index = 0; index < count; ++index) {
                if (cancellation_.stop_requested()) {
                    return;
                }
                if (total_action_entries_examined_ >= options_.maximum_actions) {
                    mark_action_incomplete(page_number, field_index, annotation_index, action,
                                           annotation_record);
                    break;
                }
                walk_action(action.getArrayItem(index), page_number, field_index, annotation_index,
                            annotation_record, depth + 1U, ancestors);
            }
            return;
        }
        if (!action.isDictionary()) {
            mark_action_incomplete(page_number, field_index, annotation_index, action, annotation_record);
            return;
        }
        ++report_.action_nodes_visited;
        const auto identity = identity_of(action);
        if (identity.first > 0 && !ancestors.insert(identity).second) {
            mark_action_incomplete(page_number, field_index, annotation_index, action, annotation_record);
            return;
        }
        const auto type = action.getKey("/S");
        if (!type.isName()) {
            mark_action_incomplete(page_number, field_index, annotation_index, action, annotation_record);
        } else {
            const auto safe_type = safe_action_type(type);
            if (annotation_record != nullptr &&
                std::find(annotation_record->action_types.begin(), annotation_record->action_types.end(), safe_type) ==
                    annotation_record->action_types.end()) {
                annotation_record->action_types.push_back(safe_type);
            }
            add_finding(report_, options_, PdfFormDoctorFindingKind::embedded_action,
                        risky_action_type(safe_type) ? PdfFormDoctorSeverity::warning
                                                     : PdfFormDoctorSeverity::information,
                        "An embedded PDF action is present; it was not executed or semantically validated.",
                        page_number, field_index, annotation_index, object_number_of(action), generation_of(action));
        }
        const auto next = action.getKey("/Next");
        if (!next.isNull()) {
            if (!next.isDictionary() && !next.isArray()) {
                mark_action_incomplete(page_number, field_index, annotation_index, action, annotation_record);
            } else {
                walk_action(next, page_number, field_index, annotation_index, annotation_record,
                            depth + 1U, ancestors);
            }
        }
        if (identity.first > 0) {
            ancestors.erase(identity);
        }
    }

    [[nodiscard]] PdfAnnotationAppearanceStatus inspect_appearance(
        const QPDFObjectHandle& annotation, bool is_widget, std::size_t page_number,
        std::size_t annotation_index, std::size_t field_index = 0U) {
        const auto mark_unknown = [this, page_number, annotation_index, field_index,
                                   &annotation]() {
            report_.annotation_traversal_complete = false;
            add_finding(report_, options_, PdfFormDoctorFindingKind::appearance_structure_unknown,
                        PdfFormDoctorSeverity::warning,
                        "Appearance state traversal exceeded its configured bound; structure is unknown.",
                        page_number, field_index, annotation_index,
                        object_number_of(annotation), generation_of(annotation));
            return PdfAnnotationAppearanceStatus::unknown;
        };
        const bool has_value = field_has_present_value(field_index);
        const auto appearance = annotation.getKey("/AP");
        if (appearance.isNull()) {
            if (is_widget) {
                add_finding(report_, options_, PdfFormDoctorFindingKind::appearance_missing,
                            PdfFormDoctorSeverity::warning,
                            "A widget annotation has no appearance dictionary.", page_number, field_index,
                            annotation_index, object_number_of(annotation), generation_of(annotation));
                if (has_value) {
                    add_finding(report_, options_, PdfFormDoctorFindingKind::appearance_stream_missing_for_value,
                                PdfFormDoctorSeverity::warning,
                                "A widget has a nonempty field value but no appearance stream.", page_number,
                                field_index, annotation_index, object_number_of(annotation),
                                generation_of(annotation));
                }
                return PdfAnnotationAppearanceStatus::missing;
            }
            return PdfAnnotationAppearanceStatus::not_applicable;
        }
        if (!appearance.isDictionary()) {
            add_finding(report_, options_, PdfFormDoctorFindingKind::appearance_malformed,
                        PdfFormDoctorSeverity::warning, "An annotation appearance entry is not a dictionary.",
                        page_number, field_index, annotation_index, object_number_of(annotation), generation_of(annotation));
            return PdfAnnotationAppearanceStatus::malformed;
        }
        const auto normal = appearance.getKey("/N");
        if (normal.isNull()) {
            add_finding(report_, options_, PdfFormDoctorFindingKind::appearance_normal_missing,
                        PdfFormDoctorSeverity::warning,
                        "An annotation appearance dictionary has no normal (/N) appearance entry.",
                        page_number, field_index, annotation_index, object_number_of(annotation),
                        generation_of(annotation));
            if (has_value) {
                add_finding(report_, options_, PdfFormDoctorFindingKind::appearance_stream_missing_for_value,
                            PdfFormDoctorSeverity::warning,
                            "A widget has a nonempty field value but no normal appearance entry.", page_number,
                            field_index, annotation_index, object_number_of(annotation),
                            generation_of(annotation));
            }
            return PdfAnnotationAppearanceStatus::malformed;
        }
        if (normal.isStream() && appearance_stream_is_empty(normal)) {
            add_finding(report_, options_, PdfFormDoctorFindingKind::appearance_normal_missing,
                        PdfFormDoctorSeverity::warning,
                        "An annotation normal appearance stream is empty.", page_number, field_index,
                        annotation_index, object_number_of(annotation), generation_of(annotation));
            if (has_value) {
                add_finding(report_, options_, PdfFormDoctorFindingKind::appearance_stream_missing_for_value,
                            PdfFormDoctorSeverity::warning,
                            "A widget has a nonempty field value but an empty normal appearance stream.",
                            page_number, field_index, annotation_index, object_number_of(annotation),
                            generation_of(annotation));
            }
            return PdfAnnotationAppearanceStatus::malformed;
        }
        bool normal_valid = normal.isStream();
        if (normal.isDictionary()) {
            const auto normal_states = normal.getDictAsMap();
            if (normal_states.empty()) {
                add_finding(report_, options_, PdfFormDoctorFindingKind::appearance_normal_missing,
                            PdfFormDoctorSeverity::warning,
                            "An annotation normal appearance state dictionary is empty.", page_number,
                            field_index, annotation_index, object_number_of(annotation),
                            generation_of(annotation));
                if (has_value) {
                    add_finding(report_, options_, PdfFormDoctorFindingKind::appearance_stream_missing_for_value,
                                PdfFormDoctorSeverity::warning,
                                "A widget has a nonempty field value but no usable normal appearance state.",
                                page_number, field_index, annotation_index, object_number_of(annotation),
                                generation_of(annotation));
                }
                return PdfAnnotationAppearanceStatus::malformed;
            }
            normal_valid = true;
            if (normal_states.size() > options_.maximum_tree_nodes - total_appearance_states_examined_) {
                return mark_unknown();
            }
            for (const auto& [state_name, state_appearance] : normal_states) {
                (void)state_name;
                ++total_appearance_states_examined_;
                if (!state_appearance.isStream()) {
                    normal_valid = false;
                    break;
                }
            }
            const auto appearance_state = annotation.getKey("/AS");
            if (!appearance_state.isNull() &&
                (!appearance_state.isName() || !normal.hasKey(appearance_state.getName()))) {
                normal_valid = false;
            }
        }
        for (const auto key : {"/R", "/D"}) {
            const auto alternate = appearance.getKey(key);
            if (!alternate.isNull()) {
                bool alternate_valid = alternate.isStream();
                if (alternate.isDictionary()) {
                    const auto states = alternate.getDictAsMap();
                    alternate_valid = !states.empty();
                    if (states.size() > options_.maximum_tree_nodes - total_appearance_states_examined_) {
                        return mark_unknown();
                    }
                    for (const auto& [state_name, state_appearance] : states) {
                        (void)state_name;
                        ++total_appearance_states_examined_;
                        if (!state_appearance.isStream()) {
                            alternate_valid = false;
                            break;
                        }
                    }
                }
                if (!alternate_valid) {
                    normal_valid = false;
                }
            }
        }
        if (!normal_valid) {
            add_finding(report_, options_, PdfFormDoctorFindingKind::appearance_malformed,
                        PdfFormDoctorSeverity::warning,
                        "An annotation normal appearance is missing or does not resolve to a stream/state dictionary.",
                        page_number, field_index, annotation_index, object_number_of(annotation), generation_of(annotation));
            if (has_value) {
                add_finding(report_, options_, PdfFormDoctorFindingKind::appearance_stream_missing_for_value,
                            PdfFormDoctorSeverity::warning,
                            "A widget has a nonempty field value but no usable normal appearance stream.",
                            page_number, field_index, annotation_index, object_number_of(annotation),
                            generation_of(annotation));
            }
            return PdfAnnotationAppearanceStatus::malformed;
        }
        if (has_value) {
            QPDFObjectHandle effective_normal = normal;
            if (normal.isDictionary()) {
                const auto appearance_state = annotation.getKey("/AS");
                effective_normal = appearance_state.isName()
                    ? normal.getKey(appearance_state.getName())
                    : QPDFObjectHandle::newNull();
            }
            if (effective_normal.isStream() && appearance_stream_is_empty(effective_normal)) {
                add_finding(report_, options_, PdfFormDoctorFindingKind::appearance_normal_missing,
                            PdfFormDoctorSeverity::warning,
                            "A widget with a nonempty field value has an empty normal appearance stream.",
                            page_number, field_index, annotation_index, object_number_of(annotation),
                            generation_of(annotation));
            } else if (effective_normal.isStream() &&
                       !appearance_stream_has_resources(effective_normal)) {
                add_finding(report_, options_, PdfFormDoctorFindingKind::appearance_resources_missing,
                            PdfFormDoctorSeverity::warning,
                            "A widget with a nonempty field value has a normal appearance stream without usable resources.",
                            page_number, field_index, annotation_index, object_number_of(annotation),
                            generation_of(annotation));
            }
        }
        report_.appearance_freshness_validated = false;
        add_finding(report_, options_, PdfFormDoctorFindingKind::appearance_freshness_unknown,
                    PdfFormDoctorSeverity::information,
                    "Appearance structure is present, but visual freshness and semantic correspondence are unknown.",
                    page_number, field_index, annotation_index, object_number_of(annotation), generation_of(annotation));
        return PdfAnnotationAppearanceStatus::present;
    }

    void walk_page_tree(const QPDFObjectHandle& node, std::size_t depth) {
        if (cancellation_.stop_requested()) {
            return;
        }
        if (depth > options_.maximum_depth || total_traversal_nodes_ >= options_.maximum_tree_nodes) {
            report_.page_tree_complete = false;
            report_.annotation_traversal_complete = false;
            add_finding(report_, options_, PdfFormDoctorFindingKind::traversal_limit,
                        PdfFormDoctorSeverity::warning, "Page-tree traversal reached a configured node or depth limit.");
            return;
        }
        ++report_.page_tree_nodes_visited;
        ++total_traversal_nodes_;
        if (!node.isDictionary()) {
            report_.page_tree_complete = false;
            report_.annotation_traversal_complete = false;
            add_finding(report_, options_, PdfFormDoctorFindingKind::page_tree_incomplete,
                        PdfFormDoctorSeverity::warning, "A page-tree node is not a dictionary.");
            return;
        }
        const auto identity = identity_of(node);
        if (identity.first > 0 && !visited_page_nodes_.insert(identity).second) {
            report_.page_tree_complete = false;
            report_.annotation_traversal_complete = false;
            add_finding(report_, options_, PdfFormDoctorFindingKind::page_tree_incomplete,
                        PdfFormDoctorSeverity::warning, "A repeated or cyclic page-tree object was encountered.",
                        0U, 0U, 0U, object_number_of(node), generation_of(node));
            return;
        }
        const auto type = node.getKey("/Type");
        if (type.isName() && type.getName() == "/Page") {
            if (report_.page_count >= options_.maximum_pages) {
                report_.page_tree_complete = false;
                report_.annotation_traversal_complete = false;
                add_finding(report_, options_, PdfFormDoctorFindingKind::traversal_limit,
                            PdfFormDoctorSeverity::warning, "Page enumeration reached its configured page limit.");
                return;
            }
            ++report_.page_count;
            if (identity.first > 0) {
                page_objects_.insert(identity);
            }
            inspect_additional_actions(node.getKey("/AA"), report_.page_count, 0U, 0U, nullptr);
            inspect_page_annotations(node, report_.page_count);
            return;
        }
        const auto kids = node.getKey("/Kids");
        if (!kids.isArray()) {
            report_.page_tree_complete = false;
            report_.annotation_traversal_complete = false;
            add_finding(report_, options_, PdfFormDoctorFindingKind::page_tree_incomplete,
                        PdfFormDoctorSeverity::warning, "A page-tree node has no valid Kids array.");
            return;
        }
        const int count = kids.getArrayNItems();
        if (count < 0 || static_cast<std::size_t>(count) >
                             options_.maximum_tree_nodes - total_traversal_nodes_) {
            report_.page_tree_complete = false;
            report_.annotation_traversal_complete = false;
            add_finding(report_, options_, PdfFormDoctorFindingKind::traversal_limit,
                        PdfFormDoctorSeverity::warning, "Page-tree children exceed the remaining traversal budget.");
            return;
        }
        for (int index = 0; index < count; ++index) {
            if (cancellation_.stop_requested()) {
                return;
            }
            walk_page_tree(kids.getArrayItem(index), depth + 1U);
        }
    }

    void inspect_page_annotations(const QPDFObjectHandle& page, std::size_t page_number) {
        const auto annotations = page.getKey("/Annots");
        if (annotations.isNull()) {
            return;
        }
        if (!annotations.isArray()) {
            mark_annotations_incomplete("A page Annots entry is not an array.", page_number);
            return;
        }
        const int count = annotations.getArrayNItems();
        if (count < 0 || static_cast<std::size_t>(count) >
                             options_.maximum_annotations - report_.annotation_count) {
            report_.annotation_records_truncated = true;
            mark_annotations_incomplete("Page annotations exceed the configured annotation limit.", page_number);
            return;
        }
        for (int index = 0; index < count; ++index) {
            if (cancellation_.stop_requested()) {
                return;
            }
            inspect_annotation(annotations.getArrayItem(index), page_number);
        }
    }

    void inspect_annotation(const QPDFObjectHandle& annotation, std::size_t page_number) {
        if (report_.annotation_count >= options_.maximum_annotations) {
            report_.annotation_records_truncated = true;
            mark_annotations_incomplete("Annotation traversal reached the configured annotation limit.", page_number);
            return;
        }
        ++report_.annotation_count;
        const auto annotation_index = report_.annotation_count;
        if (!annotation.isDictionary()) {
            mark_annotations_incomplete("A page annotation does not resolve to a dictionary.",
                                        page_number, annotation_index, annotation);
            return;
        }
        const auto subtype_obj = annotation.getKey("/Subtype");
        const auto subtype = safe_subtype(subtype_obj);
        if (subtype == "unknown") {
            mark_annotations_incomplete("An annotation subtype is missing or malformed.",
                                        page_number, annotation_index, annotation);
        }
        PdfAnnotationRecord record;
        record.annotation_index = annotation_index;
        record.page_number = page_number;
        record.object_number = object_number_of(annotation);
        record.generation = generation_of(annotation);
        record.subtype_name = subtype;
        record.action_structure_complete = true;
        record.external_target_semantics_known = false;
        const auto flags_obj = annotation.getKey("/F");
        long long flags = 0;
        if (!flags_obj.isNull() && (!flags_obj.getValueAsInt(flags) || flags < 0 ||
                                   static_cast<unsigned long long>(flags) >
                                       std::numeric_limits<std::uint32_t>::max())) {
            mark_annotations_incomplete("Annotation flags are malformed.", page_number, annotation_index, annotation);
        } else {
            record.flags = static_cast<std::uint32_t>(flags);
            record.hidden_or_not_viewable = (record.flags & (0x01U | 0x02U | 0x20U)) != 0U;
        }
        const bool is_widget = subtype == "Widget";
        std::size_t widget_field_index = 0U;
        if (is_widget) {
            ++report_.widget_annotation_count;
            const auto widget_identity = identity_of(annotation);
            if (widget_identity.first > 0) {
                if (const auto widget = field_widget_ids_.find(widget_identity);
                    widget != field_widget_ids_.end()) {
                    widget_field_index = widget->second;
                    inspected_widget_ids_.insert(widget_identity);
                }
            }
            const auto parent = annotation.getKey("/Parent");
            if (!parent.isNull() && parent.isDictionary()) {
                const auto parent_identity = identity_of(parent);
                if (parent_identity.first > 0 && !field_objects_.contains(parent_identity)) {
                    add_finding(report_, options_, PdfFormDoctorFindingKind::widget_parent_unresolved,
                                PdfFormDoctorSeverity::warning,
                                "A widget parent is not present in the inspected AcroForm field tree.",
                                page_number, 0U, annotation_index, object_number_of(annotation), generation_of(annotation));
                }
            } else if (!parent.isNull()) {
                add_finding(report_, options_, PdfFormDoctorFindingKind::widget_parent_unresolved,
                            PdfFormDoctorSeverity::warning, "A widget Parent entry is not a field dictionary.",
                            page_number, 0U, annotation_index, object_number_of(annotation), generation_of(annotation));
            } else if (!field_objects_.contains(widget_identity)) {
                add_finding(report_, options_, PdfFormDoctorFindingKind::widget_parent_unresolved,
                            PdfFormDoctorSeverity::warning,
                            "A widget has no Parent entry and is not present as a merged AcroForm field.",
                            page_number, 0U, annotation_index, object_number_of(annotation), generation_of(annotation));
            }
            record.appearance_status =
                inspect_appearance(annotation, true, page_number, annotation_index, widget_field_index);
        } else {
            record.appearance_status = inspect_appearance(annotation, false, page_number, annotation_index);
        }
        if (record.hidden_or_not_viewable) {
            ++report_.hidden_annotation_count;
            add_finding(report_, options_, PdfFormDoctorFindingKind::hidden_annotation,
                        PdfFormDoctorSeverity::warning,
                        "An annotation has Invisible, Hidden, or NoView flags.", page_number, 0U,
                        annotation_index, object_number_of(annotation), generation_of(annotation));
        }
        inspect_action_entry(annotation.getKey("/A"), page_number, 0U, annotation_index, &record);
        inspect_additional_actions(annotation.getKey("/AA"), page_number, 0U, annotation_index, &record);
        if (subtype == "Link") {
            inspect_link_target(annotation, page_number, annotation_index, record);
        }
        report_.annotations.emplace_back(std::move(record));
    }

    void report_missing_widgets() {
        for (const auto& [identity, field_index] : field_widget_ids_) {
            if (inspected_widget_ids_.contains(identity)) {
                continue;
            }
            report_.form_tree_complete = false;
            const auto field = std::find_if(report_.fields.begin(), report_.fields.end(),
                                            [field_index](const auto& item) {
                                                return item.field_index == field_index;
                                            });
            add_finding(report_, options_, PdfFormDoctorFindingKind::widget_missing_page_annotation,
                        PdfFormDoctorSeverity::warning,
                        "A widget listed by the field tree was not found on any enumerated page.", 0U,
                        field_index, 0U,
                        field == report_.fields.end() ? 0U : field->object_number,
                        field == report_.fields.end() ? 0U : field->generation);
        }
    }

    void inspect_link_target(const QPDFObjectHandle& annotation, std::size_t page_number,
                             std::size_t annotation_index, PdfAnnotationRecord& record) {
        const auto destination = annotation.getKey("/Dest");
        if (!destination.isNull()) {
            inspect_destination(destination, page_number, annotation_index, annotation);
            return;
        }
        const auto action = annotation.getKey("/A");
        if (!action.isDictionary()) {
            add_finding(report_, options_, PdfFormDoctorFindingKind::link_target_missing,
                        PdfFormDoctorSeverity::warning,
                        "A link annotation has neither a destination nor a recognized action target.",
                        page_number, 0U, annotation_index, object_number_of(annotation), generation_of(annotation));
            return;
        }
        const auto type = action.getKey("/S");
        if (type.isName() && type.getName() == "/GoTo") {
            const auto local_destination = action.getKey("/D");
            if (local_destination.isNull()) {
                add_finding(report_, options_, PdfFormDoctorFindingKind::link_target_missing,
                            PdfFormDoctorSeverity::warning, "A local GoTo link action has no destination.",
                            page_number, 0U, annotation_index, object_number_of(annotation), generation_of(annotation));
            } else {
                inspect_destination(local_destination, page_number, annotation_index, annotation);
            }
            return;
        }
        if (type.isName() && type.getName() == "/URI") {
            const auto uri = action.getKey("/URI");
            if (!uri.isString() || uri.getStringValue().empty()) {
                add_finding(report_, options_, PdfFormDoctorFindingKind::link_target_missing,
                            PdfFormDoctorSeverity::warning, "A URI link action has no nonempty URI value.",
                            page_number, 0U, annotation_index, object_number_of(annotation), generation_of(annotation));
                return;
            }
            record.external_target_semantics_known = false;
            add_finding(report_, options_, PdfFormDoctorFindingKind::external_link_target_unchecked,
                        PdfFormDoctorSeverity::information,
                        "A link has an external target; target reachability and safety were not checked.",
                        page_number, 0U, annotation_index, object_number_of(annotation), generation_of(annotation));
            return;
        }
        if (type.isName() && (type.getName() == "/GoToR" || type.getName() == "/GoToE" ||
                              type.getName() == "/Launch")) {
            if (action.getKey("/F").isNull() || action.getKey("/D").isNull()) {
                if (type.getName() == "/GoToR") {
                    add_finding(report_, options_, PdfFormDoctorFindingKind::link_target_missing,
                                PdfFormDoctorSeverity::warning,
                                "A remote link action has no file or destination value.", page_number,
                                0U, annotation_index, object_number_of(annotation), generation_of(annotation));
                    return;
                }
            }
            record.external_target_semantics_known = false;
            add_finding(report_, options_, PdfFormDoctorFindingKind::external_link_target_unchecked,
                        PdfFormDoctorSeverity::information,
                        "A link uses a remote, embedded, or launch action; target behavior was not checked.",
                        page_number, 0U, annotation_index, object_number_of(annotation), generation_of(annotation));
            return;
        }
        add_finding(report_, options_, PdfFormDoctorFindingKind::link_target_missing,
                    PdfFormDoctorSeverity::warning,
                    "A link annotation action is not a recognized local or external link action.",
                    page_number, 0U, annotation_index, object_number_of(annotation), generation_of(annotation));
    }

    void inspect_destination(const QPDFObjectHandle& destination, std::size_t page_number,
                             std::size_t annotation_index, const QPDFObjectHandle& annotation) {
        QPDFObjectHandle resolved = destination;
        if (destination.isName()) {
            const auto legacy_destinations = root_.getKey("/Dests");
            if (legacy_destinations.isDictionary()) {
                resolved = legacy_destinations.getKey(destination.getName());
                if (resolved.isDictionary()) {
                    resolved = resolved.getKey("/D");
                }
            } else {
                resolved = QPDFObjectHandle::newNull();
            }
            if (resolved.isNull()) {
                add_finding(report_, options_, PdfFormDoctorFindingKind::link_destination_unresolved,
                            PdfFormDoctorSeverity::information,
                            "A named link destination could not be resolved by the supported legacy destination lookup.",
                            page_number, 0U, annotation_index, object_number_of(annotation), generation_of(annotation));
                return;
            }
        } else if (destination.isString()) {
            // String-named destinations may live in a PDF name tree, which is not traversed here.
            add_finding(report_, options_, PdfFormDoctorFindingKind::link_destination_unresolved,
                        PdfFormDoctorSeverity::information,
                        "A string-named destination requires a name-tree lookup that is not implemented.",
                        page_number, 0U, annotation_index, object_number_of(annotation), generation_of(annotation));
            return;
        }
        if (!resolved.isArray()) {
            add_finding(report_, options_, PdfFormDoctorFindingKind::link_destination_invalid,
                        PdfFormDoctorSeverity::warning, "A local link destination is not a destination array.",
                        page_number, 0U, annotation_index, object_number_of(annotation), generation_of(annotation));
            return;
        }
        const int count = resolved.getArrayNItems();
        if (count < 2) {
            add_finding(report_, options_, PdfFormDoctorFindingKind::link_destination_invalid,
                        PdfFormDoctorSeverity::warning, "A local destination array has too few entries.",
                        page_number, 0U, annotation_index, object_number_of(annotation), generation_of(annotation));
            return;
        }
        const auto target_page = resolved.getArrayItem(0);
        const auto mode = resolved.getArrayItem(1);
        const auto target_identity = identity_of(target_page);
        const bool known_page = target_page.isDictionary() && target_identity.first > 0 &&
                                page_objects_.contains(target_identity);
        constexpr std::array<std::string_view, 8U> modes{
            "/XYZ", "/Fit", "/FitH", "/FitV", "/FitR", "/FitB", "/FitBH", "/FitBV"};
        const bool known_mode = mode.isName() &&
            std::find(modes.begin(), modes.end(), mode.getName()) != modes.end();
        if (!known_page || !known_mode) {
            add_finding(report_, options_, PdfFormDoctorFindingKind::link_destination_invalid,
                        PdfFormDoctorSeverity::warning,
                        "A local destination does not reference an enumerated page and recognized view mode.",
                        page_number, 0U, annotation_index, object_number_of(annotation), generation_of(annotation));
        }
    }
};

} // namespace

OperationResult<PdfFormDoctorReport>
inspect_pdf_forms_and_annotations(std::span<const std::byte> pdf_bytes,
                                  const PdfFormDoctorOptions& options,
                                  std::stop_token cancellation) {
    if (!valid_options(options) || pdf_bytes.empty() || pdf_bytes.size() > options.maximum_input_bytes) {
        return invalid_input("PDF bytes or form-doctor limits are outside the supported bounds.");
    }
    if (cancellation.stop_requested()) {
        return cancelled();
    }

    PdfFormDoctorReport report;
    report.input_bytes = pdf_bytes.size();
    report.appearance_stream_semantics_validated = false;
    report.appearance_freshness_validated = false;
    report.action_execution_or_external_targets_checked = false;
    report.appearance_semantics_coverage = PdfFormDoctorCoverage::unavailable;
    report.action_semantics_coverage = PdfFormDoctorCoverage::unavailable;
    report.action_traversal_complete = true;

    QPDF pdf;
    pdf.setSuppressWarnings(true);
    pdf.setMaxWarnings(256U);
    pdf.setAttemptRecovery(true);
    try {
        pdf.processMemoryFile(kDescription.data(), reinterpret_cast<const char*>(pdf_bytes.data()), pdf_bytes.size());
        report.parsing_completed = true;
    } catch (const std::exception&) {
        report.page_tree_complete = false;
        report.form_tree_complete = false;
        report.annotation_traversal_complete = false;
        report.action_traversal_complete = false;
        add_finding(report, options, PdfFormDoctorFindingKind::parser_error,
                    PdfFormDoctorSeverity::error, "qpdf could not parse the PDF input.");
        return report;
    } catch (...) {
        report.page_tree_complete = false;
        report.form_tree_complete = false;
        report.annotation_traversal_complete = false;
        report.action_traversal_complete = false;
        add_finding(report, options, PdfFormDoctorFindingKind::parser_error,
                    PdfFormDoctorSeverity::error, "qpdf failed while parsing the PDF input.");
        return report;
    }
    if (cancellation.stop_requested()) {
        return cancelled();
    }

    const auto warnings = pdf.getWarnings();
    report.qpdf_warning_count = warnings.size();
    if (!warnings.empty()) {
        add_finding(report, options, PdfFormDoctorFindingKind::qpdf_warning,
                    PdfFormDoctorSeverity::warning,
                    "qpdf emitted one or more recovery warnings; they are not reproduced to avoid exposing document data.");
    }
    if (warnings.size() >= 256U) {
        report.page_tree_complete = false;
        report.form_tree_complete = false;
        report.annotation_traversal_complete = false;
        report.action_traversal_complete = false;
    }

    try {
        Inspector inspector(pdf, options, cancellation, report);
        inspector.inspect();
        if (inspector.cancelled_now()) {
            return cancelled();
        }
    } catch (const std::exception&) {
        report.form_tree_complete = false;
        report.annotation_traversal_complete = false;
        report.action_traversal_complete = false;
        add_finding(report, options, PdfFormDoctorFindingKind::field_tree_incomplete,
                    PdfFormDoctorSeverity::warning,
                    "qpdf could not complete bounded form or annotation traversal.");
    } catch (...) {
        report.form_tree_complete = false;
        report.annotation_traversal_complete = false;
        report.action_traversal_complete = false;
        add_finding(report, options, PdfFormDoctorFindingKind::field_tree_incomplete,
                    PdfFormDoctorSeverity::warning,
                    "Form or annotation traversal stopped after an unclassified qpdf error.");
    }
    report.field_count = report.fields.size();
    return report;
}

const char* to_string(PdfFormDoctorFindingKind kind) noexcept {
    switch (kind) {
    case PdfFormDoctorFindingKind::acroform_absent: return "acroform_absent";
    case PdfFormDoctorFindingKind::malformed_acroform: return "malformed_acroform";
    case PdfFormDoctorFindingKind::xfa_form_unsupported: return "xfa_form_unsupported";
    case PdfFormDoctorFindingKind::page_tree_incomplete: return "page_tree_incomplete";
    case PdfFormDoctorFindingKind::field_tree_incomplete: return "field_tree_incomplete";
    case PdfFormDoctorFindingKind::malformed_field: return "malformed_field";
    case PdfFormDoctorFindingKind::duplicate_field_name: return "duplicate_field_name";
    case PdfFormDoctorFindingKind::missing_field_value: return "missing_field_value";
    case PdfFormDoctorFindingKind::widget_parent_unresolved: return "widget_parent_unresolved";
    case PdfFormDoctorFindingKind::widget_missing_page_annotation: return "widget_missing_page_annotation";
    case PdfFormDoctorFindingKind::appearance_missing: return "appearance_missing";
    case PdfFormDoctorFindingKind::appearance_malformed: return "appearance_malformed";
    case PdfFormDoctorFindingKind::appearance_normal_missing: return "appearance_normal_missing";
    case PdfFormDoctorFindingKind::appearance_stream_missing_for_value: return "appearance_stream_missing_for_value";
    case PdfFormDoctorFindingKind::appearance_resources_missing: return "appearance_resources_missing";
    case PdfFormDoctorFindingKind::appearance_structure_unknown: return "appearance_structure_unknown";
    case PdfFormDoctorFindingKind::appearance_freshness_unknown: return "appearance_freshness_unknown";
    case PdfFormDoctorFindingKind::need_appearances_enabled: return "need_appearances_enabled";
    case PdfFormDoctorFindingKind::hidden_annotation: return "hidden_annotation";
    case PdfFormDoctorFindingKind::malformed_annotation: return "malformed_annotation";
    case PdfFormDoctorFindingKind::link_target_missing: return "link_target_missing";
    case PdfFormDoctorFindingKind::link_destination_invalid: return "link_destination_invalid";
    case PdfFormDoctorFindingKind::link_destination_unresolved: return "link_destination_unresolved";
    case PdfFormDoctorFindingKind::external_link_target_unchecked: return "external_link_target_unchecked";
    case PdfFormDoctorFindingKind::embedded_action: return "embedded_action";
    case PdfFormDoctorFindingKind::action_structure_unknown: return "action_structure_unknown";
    case PdfFormDoctorFindingKind::traversal_limit: return "traversal_limit";
    case PdfFormDoctorFindingKind::qpdf_warning: return "qpdf_warning";
    case PdfFormDoctorFindingKind::parser_error: return "parser_error";
    }
    return "unknown";
}

const char* to_string(PdfFormDoctorSeverity severity) noexcept {
    switch (severity) {
    case PdfFormDoctorSeverity::information: return "information";
    case PdfFormDoctorSeverity::warning: return "warning";
    case PdfFormDoctorSeverity::error: return "error";
    }
    return "unknown";
}

const char* to_string(PdfFormFieldValueStatus status) noexcept {
    switch (status) {
    case PdfFormFieldValueStatus::present: return "present";
    case PdfFormFieldValueStatus::missing: return "missing";
    case PdfFormFieldValueStatus::empty: return "empty";
    case PdfFormFieldValueStatus::malformed: return "malformed";
    case PdfFormFieldValueStatus::unknown: return "unknown";
    }
    return "unknown";
}

const char* to_string(PdfAnnotationAppearanceStatus status) noexcept {
    switch (status) {
    case PdfAnnotationAppearanceStatus::present: return "present";
    case PdfAnnotationAppearanceStatus::missing: return "missing";
    case PdfAnnotationAppearanceStatus::malformed: return "malformed";
    case PdfAnnotationAppearanceStatus::unknown: return "unknown";
    case PdfAnnotationAppearanceStatus::not_applicable: return "not_applicable";
    }
    return "unknown";
}

const char* to_string(PdfFormDoctorCoverage coverage) noexcept {
    switch (coverage) {
    case PdfFormDoctorCoverage::complete: return "complete";
    case PdfFormDoctorCoverage::partial: return "partial";
    case PdfFormDoctorCoverage::unavailable: return "unavailable";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
