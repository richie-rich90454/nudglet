// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/pdf_font_glyph_auditor.h"

#include <qpdf/QPDF.hh>
#include <qpdf/QPDFObjectHandle.hh>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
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

constexpr std::string_view kDescription{"Nudglet PDF Font & Glyph Auditor"};
using ObjectIdentity = std::pair<int, int>;

[[nodiscard]] OperationError invalid_input(std::string message) {
    return {OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled() {
    return {OperationErrorCode::cancelled, "PDF font inspection was cancelled."};
}

[[nodiscard]] bool valid_options(const PdfFontAuditorOptions& options) noexcept {
    return options.maximum_input_bytes > 0U && options.maximum_input_bytes <= kPdfFontAuditorMaximumInputBytes &&
           options.maximum_pages > 0U && options.maximum_pages <= kPdfFontAuditorMaximumPages &&
           options.maximum_tree_nodes > 0U && options.maximum_tree_nodes <= kPdfFontAuditorMaximumTreeNodes &&
           options.maximum_font_uses > 0U && options.maximum_font_uses <= kPdfFontAuditorMaximumFontUses &&
           options.maximum_form_depth <= kPdfFontAuditorMaximumFormDepth &&
           options.maximum_findings > 0U && options.maximum_findings <= kPdfFontAuditorMaximumFindings;
}

void add_finding(PdfFontAuditorReport& report, const PdfFontAuditorOptions& options,
                 PdfFontAuditorFindingKind kind, PdfFontAuditorSeverity severity, std::string message,
                 std::size_t page_number = 0U) {
    if (message.size() > kPdfFontAuditorMaximumMessageBytes) {
        message.resize(kPdfFontAuditorMaximumMessageBytes);
        report.messages_truncated = true;
    }
    if (report.findings.size() >= options.maximum_findings) {
        report.findings_truncated = true;
        return;
    }
    report.findings.push_back({kind, severity, std::move(message), page_number});
}

[[nodiscard]] ObjectIdentity identity_of(const QPDFObjectHandle& object) {
    return {object.getObjectID(), object.getGeneration()};
}

[[nodiscard]] std::string name_or_empty(const QPDFObjectHandle& value) {
    return value.isName() ? value.getName() : std::string{};
}

[[nodiscard]] std::string export_name(std::string_view raw, PdfFontAuditorReport& report) {
    constexpr char kHex[] = "0123456789ABCDEF";
    std::string safe;
    safe.reserve(std::min(raw.size(), kPdfFontAuditorMaximumExportedNameBytes));
    for (const unsigned char byte : raw) {
        const bool printable = byte >= 0x21U && byte <= 0x7eU && byte != '%' && byte != '\\';
        const std::size_t required = printable ? 1U : 3U;
        if (required > kPdfFontAuditorMaximumExportedNameBytes - safe.size()) {
            report.resource_names_truncated = true;
            break;
        }
        if (printable) {
            safe.push_back(static_cast<char>(byte));
        } else {
            safe.push_back('%');
            safe.push_back(kHex[byte >> 4U]);
            safe.push_back(kHex[byte & 0x0fU]);
        }
    }
    if (safe.size() < raw.size()) report.resource_names_truncated = true;
    return safe;
}

[[nodiscard]] std::string combine_resource_path(std::string_view parent, std::string_view child,
                                                PdfFontAuditorReport& report) {
    std::string path;
    path.reserve(std::min(kPdfFontAuditorMaximumResourcePathBytes, parent.size() + child.size() + 1U));
    if (!parent.empty()) {
        path.append(parent);
        path.push_back('/');
    }
    const auto component = !child.empty() && child.front() == '/' ? child.substr(1U) : child;
    path.append(component);
    if (path.size() > kPdfFontAuditorMaximumResourcePathBytes) {
        path.resize(kPdfFontAuditorMaximumResourcePathBytes - 3U);
        const auto percent = path.rfind('%');
        if (percent != std::string::npos && path.size() - percent < 3U) path.resize(percent);
        path.append("...");
        report.resource_names_truncated = true;
    }
    return path;
}

[[nodiscard]] bool has_subset_prefix(std::string_view base_font) noexcept {
    if (base_font.size() < 8U || base_font[7U] != '+') {
        return false;
    }
    return std::all_of(base_font.begin(), base_font.begin() + 6,
                       [](char c) { return c >= 'A' && c <= 'Z'; });
}

[[nodiscard]] bool is_standard_base14_font(std::string_view base_font) noexcept {
    constexpr std::array<std::string_view, 14U> standard_fonts{
        "/Courier", "/Courier-Bold", "/Courier-Oblique", "/Courier-BoldOblique", "/Helvetica",
        "/Helvetica-Bold", "/Helvetica-Oblique", "/Helvetica-BoldOblique", "/Times-Roman",
        "/Times-Bold", "/Times-Italic", "/Times-BoldItalic", "/Symbol", "/ZapfDingbats"};
    return std::find(standard_fonts.begin(), standard_fonts.end(), base_font) != standard_fonts.end();
}

[[nodiscard]] PdfFontUnicodeMapStatus unicode_map_status(const QPDFObjectHandle& font) {
    if (!font.isDictionary()) {
        return PdfFontUnicodeMapStatus::unknown;
    }
    if (!font.hasKey("/ToUnicode")) {
        return PdfFontUnicodeMapStatus::absent;
    }
    const auto map = font.getKey("/ToUnicode");
    return map.isStream() ? PdfFontUnicodeMapStatus::stream_present
                          : PdfFontUnicodeMapStatus::invalid_reference;
}

[[nodiscard]] PdfFontUnicodeMapStatus combine_unicode_maps(const QPDFObjectHandle& font) {
    auto status = unicode_map_status(font);
    if (status == PdfFontUnicodeMapStatus::stream_present || !font.isDictionary()) {
        return status;
    }
    const auto descendants = font.getKey("/DescendantFonts");
    if (!descendants.isArray()) {
        return status;
    }
    const int count = descendants.getArrayNItems();
    for (int index = 0; index < count; ++index) {
        const auto descendant = descendants.getArrayItem(index);
        if (!descendant.isDictionary()) {
            continue;
        }
        const auto descendant_status = unicode_map_status(descendant);
        if (descendant_status == PdfFontUnicodeMapStatus::stream_present) {
            return descendant_status;
        }
        if (descendant_status == PdfFontUnicodeMapStatus::invalid_reference) {
            status = descendant_status;
        }
    }
    return status;
}

[[nodiscard]] PdfFontProgramStatus font_program_status(const QPDFObjectHandle& font) {
    if (!font.isDictionary()) {
        return PdfFontProgramStatus::unknown;
    }
    const auto subtype = name_or_empty(font.getKey("/Subtype"));
    if (subtype == "/Type3") {
        const auto char_procs = font.getKey("/CharProcs");
        return char_procs.isDictionary() ? PdfFontProgramStatus::embedded_program_found
                                         : PdfFontProgramStatus::unknown;
    }

    bool valid_descriptor_seen = false;
    const auto inspect_descriptor = [&valid_descriptor_seen](const QPDFObjectHandle& candidate) {
        if (!candidate.isDictionary()) {
            return PdfFontProgramStatus::unknown;
        }
        valid_descriptor_seen = true;
        constexpr std::array<std::string_view, 3U> keys{"/FontFile", "/FontFile2", "/FontFile3"};
        for (const auto key : keys) {
            if (candidate.hasKey(std::string(key))) {
                const auto program = candidate.getKey(std::string(key));
                if (program.isStream()) {
                    return PdfFontProgramStatus::embedded_program_found;
                }
                if (!program.isNull()) {
                    return PdfFontProgramStatus::unknown;
                }
            }
        }
        return PdfFontProgramStatus::no_embedded_program_reference;
    };

    if (font.hasKey("/FontDescriptor")) {
        const auto result = inspect_descriptor(font.getKey("/FontDescriptor"));
        if (result != PdfFontProgramStatus::unknown) {
            return result;
        }
        return PdfFontProgramStatus::unknown;
    }
    const auto descendants = font.getKey("/DescendantFonts");
    if (descendants.isArray()) {
        const int count = descendants.getArrayNItems();
        if (count > 64) {
            return PdfFontProgramStatus::unknown;
        }
        for (int index = 0; index < count; ++index) {
            const auto descendant = descendants.getArrayItem(index);
            if (!descendant.isDictionary()) {
                continue;
            }
            if (!descendant.hasKey("/FontDescriptor")) {
                continue;
            }
            const auto result = inspect_descriptor(descendant.getKey("/FontDescriptor"));
            if (result != PdfFontProgramStatus::unknown) {
                return result;
            }
        }
    }
    if (valid_descriptor_seen) {
        return PdfFontProgramStatus::no_embedded_program_reference;
    }
    if (is_standard_base14_font(name_or_empty(font.getKey("/BaseFont")))) {
        return PdfFontProgramStatus::no_embedded_program_reference;
    }
    return PdfFontProgramStatus::unknown;
}

class Inspector {
  public:
    Inspector(QPDF& pdf, const PdfFontAuditorOptions& options, std::stop_token cancellation,
              PdfFontAuditorReport& report)
        : pdf_(pdf), options_(options), cancellation_(cancellation), report_(report) {}

    void inspect() {
        auto root = pdf_.getRoot();
        if (!root.isDictionary()) {
            report_.page_tree_complete = false;
            add_finding(report_, options_, PdfFontAuditorFindingKind::page_tree_incomplete,
                        PdfFontAuditorSeverity::error, "The PDF catalog is missing or is not a dictionary.");
            return;
        }
        const auto pages = root.getKey("/Pages");
        if (!pages.isDictionary()) {
            report_.page_tree_complete = false;
            add_finding(report_, options_, PdfFontAuditorFindingKind::page_tree_incomplete,
                        PdfFontAuditorSeverity::error, "The PDF catalog /Pages entry is missing or invalid.");
            return;
        }
        report_.page_tree_complete = true;
        walk_page_tree(pages, 0U);
    }

    [[nodiscard]] bool cancelled_now() const noexcept { return cancellation_.stop_requested(); }

  private:
    QPDF& pdf_;
    const PdfFontAuditorOptions& options_;
    std::stop_token cancellation_;
    PdfFontAuditorReport& report_;
    std::set<ObjectIdentity> visited_tree_nodes_;
    std::set<ObjectIdentity> visited_pages_;
    std::set<ObjectIdentity> visited_forms_;

    void incomplete_tree(std::string message, std::size_t page_number = 0U) {
        report_.page_tree_complete = false;
        add_finding(report_, options_, PdfFontAuditorFindingKind::page_tree_incomplete,
                    PdfFontAuditorSeverity::warning, std::move(message), page_number);
    }

    void incomplete_resources(std::string message, std::size_t page_number) {
        report_.resource_traversal_complete = false;
        add_finding(report_, options_, PdfFontAuditorFindingKind::resource_traversal_incomplete,
                    PdfFontAuditorSeverity::warning, std::move(message), page_number);
    }

    void walk_page_tree(const QPDFObjectHandle& node, std::size_t depth) {
        if (cancellation_.stop_requested()) {
            return;
        }
        if (depth > 128U || report_.page_tree_nodes_visited >= options_.maximum_tree_nodes) {
            incomplete_tree("Page-tree traversal reached its configured node or depth bound.");
            return;
        }
        ++report_.page_tree_nodes_visited;
        if (!node.isDictionary()) {
            incomplete_tree("A page-tree child is not a dictionary.");
            return;
        }
        const auto node_id = identity_of(node);
        if (node_id.first > 0 && !visited_tree_nodes_.insert(node_id).second) {
            incomplete_tree("A repeated or cyclic page-tree object was encountered.");
            return;
        }
        const auto type = name_or_empty(node.getKey("/Type"));
        if (type == "/Page") {
            if (node_id.first > 0 && !visited_pages_.insert(node_id).second) {
                incomplete_tree("The same page object appears more than once in the page tree.");
                return;
            }
            if (report_.page_count >= options_.maximum_pages) {
                incomplete_tree("Page enumeration stopped at the configured page limit.");
                return;
            }
            ++report_.page_count;
            inspect_page(node, report_.page_count);
            return;
        }
        const auto kids = node.getKey("/Kids");
        if (!kids.isArray()) {
            incomplete_tree("A page-tree node has no valid /Kids array.");
            return;
        }
        const int count = kids.getArrayNItems();
        if (count < 0 || static_cast<std::size_t>(count) >
                             options_.maximum_tree_nodes - report_.page_tree_nodes_visited) {
            incomplete_tree("Page-tree children exceed the remaining traversal budget.");
            return;
        }
        for (int index = 0; index < count; ++index) {
            if (cancellation_.stop_requested()) {
                return;
            }
            walk_page_tree(kids.getArrayItem(index), depth + 1U);
        }
    }

    [[nodiscard]] QPDFObjectHandle inherited_resources(const QPDFObjectHandle& page, std::size_t page_number) {
        QPDFObjectHandle current = page;
        std::set<ObjectIdentity> ancestors;
        for (std::size_t depth = 0U; depth < 128U; ++depth) {
            if (!current.isDictionary()) {
                incomplete_resources("A page parent is not a dictionary; inherited resources are incomplete.", page_number);
                return QPDFObjectHandle::newNull();
            }
            const auto id = identity_of(current);
            if (id.first > 0 && !ancestors.insert(id).second) {
                incomplete_resources("A cycle was found while resolving inherited page resources.", page_number);
                return QPDFObjectHandle::newNull();
            }
            if (current.hasKey("/Resources")) {
                const auto resources = current.getKey("/Resources");
                if (!resources.isDictionary()) {
                    incomplete_resources("An inherited /Resources entry is not a dictionary.", page_number);
                    return QPDFObjectHandle::newNull();
                }
                return resources;
            }
            const auto parent = current.getKey("/Parent");
            if (parent.isNull()) {
                return QPDFObjectHandle::newNull();
            }
            current = parent;
        }
        incomplete_resources("Inherited page resources exceeded the parent-chain depth limit.", page_number);
        return QPDFObjectHandle::newNull();
    }

    void inspect_page(const QPDFObjectHandle& page, std::size_t page_number) {
        const auto resources = inherited_resources(page, page_number);
        if (resources.isNull()) {
            ++report_.pages_without_resource_dictionary;
            return;
        }
        std::set<ObjectIdentity> forms_on_page;
        inspect_resources(resources, page_number, {}, 0U, forms_on_page);
    }

    void inspect_resources(const QPDFObjectHandle& resources, std::size_t page_number,
                           const std::string& parent_path, std::size_t form_depth,
                           std::set<ObjectIdentity>& forms_on_page) {
        if (cancellation_.stop_requested()) {
            return;
        }
        if (!resources.isDictionary()) {
            incomplete_resources("A resource dictionary is malformed.", page_number);
            return;
        }
        const auto fonts = resources.getKey("/Font");
        if (!fonts.isNull()) {
            if (!fonts.isDictionary()) {
                incomplete_resources("A /Font resource entry is not a dictionary.", page_number);
            } else {
                const auto font_map = fonts.getDictAsMap();
                for (const auto& [resource_name, font] : font_map) {
                    if (cancellation_.stop_requested()) {
                        return;
                    }
                    if (report_.font_uses.size() >= options_.maximum_font_uses) {
                        report_.font_use_list_truncated = true;
                        report_.resource_traversal_complete = false;
                        return;
                    }
                    inspect_font(font, page_number, resource_name, parent_path);
                }
            }
        }

        const auto xobjects = resources.getKey("/XObject");
        if (xobjects.isNull()) {
            return;
        }
        if (!xobjects.isDictionary()) {
            incomplete_resources("An /XObject resource entry is not a dictionary.", page_number);
            return;
        }
        const auto xobject_map = xobjects.getDictAsMap();
        for (const auto& [resource_name, xobject] : xobject_map) {
            if (cancellation_.stop_requested()) {
                return;
            }
            if (!xobject.isStream()) {
                continue;
            }
            const auto dict = xobject.getDict();
            if (name_or_empty(dict.getKey("/Subtype")) != "/Form") {
                continue;
            }
            const auto form_id = identity_of(xobject);
            if (form_id.first > 0 && !forms_on_page.insert(form_id).second) {
                continue;
            }
            ++report_.form_xobjects_visited;
            if (form_depth >= options_.maximum_form_depth) {
                incomplete_resources("Nested Form XObject traversal reached its configured depth limit.", page_number);
                continue;
            }
            if (report_.form_xobjects_visited > options_.maximum_tree_nodes) {
                incomplete_resources("Form XObject traversal reached its configured node limit.", page_number);
                return;
            }
            const auto form_resources = dict.getKey("/Resources");
            if (!form_resources.isDictionary()) {
                incomplete_resources("A reachable Form XObject has no readable /Resources dictionary.", page_number);
                continue;
            }
            const auto safe_name = export_name(resource_name, report_);
            const std::string child_path = combine_resource_path(parent_path, safe_name, report_);
            inspect_resources(form_resources, page_number, child_path, form_depth + 1U, forms_on_page);
        }
    }

    void inspect_font(const QPDFObjectHandle& font, std::size_t page_number,
                      const std::string& resource_name, const std::string& parent_path) {
        PdfFontAuditorFontUse use;
        use.page_number = page_number;
        use.resource_name = export_name(resource_name, report_);
        use.resource_path = combine_resource_path(parent_path, use.resource_name, report_);
        if (!font.isDictionary()) {
            ++report_.font_resource_uses;
            ++report_.font_uses_with_unknown_embedding_status;
            add_finding(report_, options_, PdfFontAuditorFindingKind::malformed_font_resource,
                        PdfFontAuditorSeverity::warning,
                        "A page font resource does not resolve to a font dictionary.", page_number);
            use.program_status = PdfFontProgramStatus::unknown;
            use.unicode_map_status = PdfFontUnicodeMapStatus::unknown;
            report_.font_uses.emplace_back(std::move(use));
            return;
        }

        const auto id = identity_of(font);
        if (id.first > 0) {
            use.object_number = id.first;
            use.generation = id.second;
        }
        const auto base_font_name = name_or_empty(font.getKey("/BaseFont"));
        use.base_font_name = export_name(base_font_name, report_);
        use.subtype = export_name(name_or_empty(font.getKey("/Subtype")), report_);
        use.standard_base14_font = is_standard_base14_font(base_font_name);
        use.subset_prefix_declared = has_subset_prefix(base_font_name);

        const auto encoding = font.getKey("/Encoding");
        if (encoding.isName()) {
            use.encoding_name = export_name(encoding.getName(), report_);
        } else if (encoding.isDictionary()) {
            use.encoding_name = export_name(name_or_empty(encoding.getKey("/BaseEncoding")), report_);
            const auto differences = encoding.getKey("/Differences");
            use.encoding_differences_present = !differences.isNull();
        }

        use.program_status = font_program_status(font);
        switch (use.program_status) {
        case PdfFontProgramStatus::embedded_program_found:
            use.substitution_risk = PdfFontSubstitutionRisk::not_indicated_by_embedding_evidence;
            break;
        case PdfFontProgramStatus::no_embedded_program_reference:
            use.substitution_risk = use.standard_base14_font
                                        ? PdfFontSubstitutionRisk::not_indicated_by_embedding_evidence
                                        : PdfFontSubstitutionRisk::elevated_due_to_missing_program;
            break;
        case PdfFontProgramStatus::unknown:
            use.substitution_risk = PdfFontSubstitutionRisk::unknown;
            break;
        }
        use.unicode_map_status = combine_unicode_maps(font);
        ++report_.font_resource_uses;
        switch (use.program_status) {
        case PdfFontProgramStatus::embedded_program_found:
            ++report_.font_uses_with_embedded_programs;
            break;
        case PdfFontProgramStatus::no_embedded_program_reference:
            ++report_.font_uses_without_embedded_program_references;
            add_finding(report_, options_, PdfFontAuditorFindingKind::missing_font_program,
                        use.standard_base14_font ? PdfFontAuditorSeverity::information
                                                 : PdfFontAuditorSeverity::warning,
                        use.standard_base14_font
                            ? "No embedded font program reference was found for a standard Base 14 font."
                            : "No embedded font program reference was found for this font resource.",
                        page_number);
            break;
        case PdfFontProgramStatus::unknown:
            ++report_.font_uses_with_unknown_embedding_status;
            add_finding(report_, options_, PdfFontAuditorFindingKind::malformed_font_resource,
                        PdfFontAuditorSeverity::warning,
                        "Font embedding status could not be established from a valid font descriptor.", page_number);
            break;
        }
        if (use.unicode_map_status == PdfFontUnicodeMapStatus::absent) {
            add_finding(report_, options_, PdfFontAuditorFindingKind::unicode_map_absent,
                        PdfFontAuditorSeverity::information,
                        "No explicit ToUnicode stream was found; character extraction and glyph support remain unknown.",
                        page_number);
        } else if (use.unicode_map_status == PdfFontUnicodeMapStatus::invalid_reference) {
            add_finding(report_, options_, PdfFontAuditorFindingKind::malformed_font_resource,
                        PdfFontAuditorSeverity::warning,
                        "The font ToUnicode entry is present but does not resolve to a stream.", page_number);
        }
        report_.font_uses.emplace_back(std::move(use));
    }
};

} // namespace

OperationResult<PdfFontAuditorReport>
inspect_pdf_fonts(std::span<const std::byte> pdf_bytes, const PdfFontAuditorOptions& options,
                  std::stop_token cancellation) {
    if (!valid_options(options) || pdf_bytes.empty() || pdf_bytes.size() > options.maximum_input_bytes) {
        return invalid_input("PDF bytes or font-auditor limits are outside the supported bounds.");
    }
    if (cancellation.stop_requested()) {
        return cancelled();
    }

    PdfFontAuditorReport report;
    report.input_bytes = pdf_bytes.size();
    report.resource_traversal_complete = true;
    report.character_extraction_performed = false;
    report.unsupported_glyph_detection_performed = false;
    report.unicode_map_contents_validated = false;

    QPDF pdf;
    pdf.setSuppressWarnings(true);
    pdf.setMaxWarnings(256U);
    pdf.setAttemptRecovery(true);
    try {
        pdf.processMemoryFile(kDescription.data(), reinterpret_cast<const char*>(pdf_bytes.data()), pdf_bytes.size());
        report.parsing_completed = true;
    } catch (const std::exception& error) {
        report.page_tree_complete = false;
        add_finding(report, options, PdfFontAuditorFindingKind::parser_error, PdfFontAuditorSeverity::error,
                    std::string("qpdf could not parse the PDF: ") + error.what());
        return report;
    } catch (...) {
        report.page_tree_complete = false;
        add_finding(report, options, PdfFontAuditorFindingKind::parser_error, PdfFontAuditorSeverity::error,
                    "qpdf could not parse the PDF because an unclassified library error occurred.");
        return report;
    }
    if (cancellation.stop_requested()) {
        return cancelled();
    }

    const auto warnings = pdf.getWarnings();
    report.qpdf_warning_count = warnings.size();
    for (const auto& warning : warnings) {
        if (cancellation.stop_requested()) {
            return cancelled();
        }
        add_finding(report, options, PdfFontAuditorFindingKind::qpdf_warning,
                    PdfFontAuditorSeverity::warning, warning.what());
    }

    try {
        Inspector inspector(pdf, options, cancellation, report);
        inspector.inspect();
        if (inspector.cancelled_now()) {
            return cancelled();
        }
    } catch (const std::exception& error) {
        report.resource_traversal_complete = false;
        add_finding(report, options, PdfFontAuditorFindingKind::resource_traversal_incomplete,
                    PdfFontAuditorSeverity::warning,
                    std::string("qpdf could not complete page-resource inspection: ") + error.what());
    } catch (...) {
        report.resource_traversal_complete = false;
        add_finding(report, options, PdfFontAuditorFindingKind::resource_traversal_incomplete,
                    PdfFontAuditorSeverity::warning,
                    "qpdf could not complete page-resource inspection because of an unclassified error.");
    }
    return report;
}

const char* to_string(PdfFontAuditorFindingKind kind) noexcept {
    switch (kind) {
    case PdfFontAuditorFindingKind::missing_font_program: return "missing_font_program";
    case PdfFontAuditorFindingKind::unicode_map_absent: return "unicode_map_absent";
    case PdfFontAuditorFindingKind::malformed_font_resource: return "malformed_font_resource";
    case PdfFontAuditorFindingKind::page_tree_incomplete: return "page_tree_incomplete";
    case PdfFontAuditorFindingKind::resource_traversal_incomplete: return "resource_traversal_incomplete";
    case PdfFontAuditorFindingKind::qpdf_warning: return "qpdf_warning";
    case PdfFontAuditorFindingKind::parser_error: return "parser_error";
    }
    return "unknown";
}

const char* to_string(PdfFontAuditorSeverity severity) noexcept {
    switch (severity) {
    case PdfFontAuditorSeverity::information: return "information";
    case PdfFontAuditorSeverity::warning: return "warning";
    case PdfFontAuditorSeverity::error: return "error";
    }
    return "unknown";
}

const char* to_string(PdfFontProgramStatus status) noexcept {
    switch (status) {
    case PdfFontProgramStatus::embedded_program_found: return "embedded_program_found";
    case PdfFontProgramStatus::no_embedded_program_reference: return "no_embedded_program_reference";
    case PdfFontProgramStatus::unknown: return "unknown";
    }
    return "unknown";
}

const char* to_string(PdfFontSubstitutionRisk risk) noexcept {
    switch (risk) {
    case PdfFontSubstitutionRisk::elevated_due_to_missing_program: return "elevated_due_to_missing_program";
    case PdfFontSubstitutionRisk::not_indicated_by_embedding_evidence:
        return "not_indicated_by_embedding_evidence";
    case PdfFontSubstitutionRisk::unknown: return "unknown";
    }
    return "unknown";
}

const char* to_string(PdfFontUnicodeMapStatus status) noexcept {
    switch (status) {
    case PdfFontUnicodeMapStatus::stream_present: return "stream_present";
    case PdfFontUnicodeMapStatus::absent: return "absent";
    case PdfFontUnicodeMapStatus::invalid_reference: return "invalid_reference";
    case PdfFontUnicodeMapStatus::unknown: return "unknown";
    }
    return "unknown";
}

const char* to_string(PdfFontGlyphCoverageStatus status) noexcept {
    switch (status) {
    case PdfFontGlyphCoverageStatus::not_evaluated: return "not_evaluated";
    }
    return "unknown";
}

const char* to_string(PdfFontTextExtractionStatus status) noexcept {
    switch (status) {
    case PdfFontTextExtractionStatus::unavailable: return "unavailable";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
