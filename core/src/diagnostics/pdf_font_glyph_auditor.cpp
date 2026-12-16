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
           options.maximum_findings > 0U && options.maximum_findings <= kPdfFontAuditorMaximumFindings &&
           options.maximum_text_bytes_per_page > 0U &&
           options.maximum_text_bytes_per_page <= kPdfFontAuditorMaximumTextBytesPerPage &&
           options.maximum_text_bytes > 0U && options.maximum_text_bytes <= kPdfFontAuditorMaximumTextBytes;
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

// qpdf's dictionary maps may expose resource keys without the leading PDF name slash.
[[nodiscard]] std::string normalized_pdf_name(std::string_view raw) {
    std::string name;
    name.reserve(raw.size() + 1U);
    if (raw.empty() || raw.front() != '/') name.push_back('/');
    name.append(raw);
    return name;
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
    path.reserve(std::min(kPdfFontAuditorMaximumResourcePathBytes, parent.size() + child.size() + 2U));
    if (!parent.empty()) {
        path.append(parent);
    }
    path.push_back('/');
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
    if (!base_font.empty() && base_font.front() == '/') base_font.remove_prefix(1U);
    if (base_font.size() < 7U || base_font[6U] != '+') {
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
            const auto safe_name = export_name(normalized_pdf_name(resource_name), report_);
            const std::string child_path = combine_resource_path(parent_path, safe_name, report_);
            inspect_resources(form_resources, page_number, child_path, form_depth + 1U, forms_on_page);
        }
    }

    void inspect_font(const QPDFObjectHandle& font, std::size_t page_number,
                      const std::string& resource_name, const std::string& parent_path) {
        PdfFontAuditorFontUse use;
        use.page_number = page_number;
        use.resource_name = export_name(normalized_pdf_name(resource_name), report_);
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

struct Utf8Tally {
    std::size_t characters{};
    std::size_t unusable{};
};

// Counts valid code points and unusable ones (invalid sequences, U+FFFD, NUL). A final incomplete
// sequence is treated as truncation when the caller says the text may be cut, and as invalid
// otherwise.
[[nodiscard]] Utf8Tally tally_utf8(std::string_view text, bool may_be_truncated) {
    Utf8Tally tally;
    std::size_t index = 0U;
    while (index < text.size()) {
        const auto lead = static_cast<unsigned char>(text[index]);
        if (lead < 0x80U) {
            ++tally.characters;
            if (lead == 0U) ++tally.unusable;
            ++index;
            continue;
        }
        std::size_t length = 0U;
        std::uint32_t code_point = 0U;
        std::uint32_t minimum = 0U;
        if ((lead & 0xe0U) == 0xc0U) {
            length = 2U;
            code_point = lead & 0x1fU;
            minimum = 0x80U;
        } else if ((lead & 0xf0U) == 0xe0U) {
            length = 3U;
            code_point = lead & 0x0fU;
            minimum = 0x800U;
        } else if ((lead & 0xf8U) == 0xf0U) {
            length = 4U;
            code_point = lead & 0x07U;
            minimum = 0x1'0000U;
        } else {
            ++tally.unusable;
            ++index;
            continue;
        }
        if (length > text.size() - index) {
            if (may_be_truncated) {
                break;
            }
            ++tally.unusable;
            break;
        }
        bool valid = true;
        for (std::size_t offset = 1U; offset < length; ++offset) {
            const auto continuation = static_cast<unsigned char>(text[index + offset]);
            if ((continuation & 0xc0U) != 0x80U) {
                valid = false;
                break;
            }
            code_point = (code_point << 6U) | (continuation & 0x3fU);
        }
        if (!valid || code_point < minimum || code_point > 0x10ffffU ||
            (code_point >= 0xd800U && code_point <= 0xdfffU)) {
            ++tally.unusable;
            ++index;
            continue;
        }
        ++tally.characters;
        if (code_point == 0xfffdU || code_point == 0U) ++tally.unusable;
        index += length;
    }
    return tally;
}

// Counts provider-supplied page text without retaining it, then attributes text to font resources
// by page exclusivity. Returns false when cancellation was observed.
bool collect_text_evidence(const PdfFontAuditorOptions& options, std::stop_token cancellation,
                           PdfFontAuditorReport& report) {
    const auto& provider = *options.text_provider;
    // Text coverage cannot be complete when page enumeration stopped early.
    report.text_extraction_complete = report.page_tree_complete;

    std::vector<std::size_t> font_uses_per_page(report.page_count + 1U, 0U);
    for (const auto& use : report.font_uses) {
        if (use.page_number > 0U && use.page_number <= report.page_count) {
            ++font_uses_per_page[use.page_number];
        }
    }

    std::size_t remaining_bytes = options.maximum_text_bytes;
    for (std::size_t page = 1U; page <= report.page_count; ++page) {
        if (cancellation.stop_requested()) return false;
        if (remaining_bytes == 0U) {
            report.text_pages_skipped_due_to_limit += report.page_count - page + 1U;
            report.text_evidence_truncated = true;
            report.text_extraction_complete = false;
            break;
        }

        OperationResult<PdfFontPageText> page_result =
            OperationError{OperationErrorCode::internal_error, "The page-text provider did not return a result."};
        try {
            page_result = provider.extract_page_text(static_cast<std::uint32_t>(page - 1U), cancellation);
        } catch (...) {
            // Record the page as failed instead of aborting the audit on provider code.
            page_result = OperationError{OperationErrorCode::internal_error,
                                         "The page-text provider threw an exception."};
        }
        if (cancellation.stop_requested()) return false;

        ++report.text_pages_attempted;
        PdfFontAuditorPageTextEvidence evidence;
        evidence.page_number = page;
        evidence.font_resource_uses = font_uses_per_page[page];
        if (std::holds_alternative<OperationError>(page_result)) {
            if (std::get<OperationError>(page_result).code == OperationErrorCode::cancelled) {
                return false;
            }
            evidence.provider_failed = true;
            ++report.text_pages_failed;
            report.text_extraction_complete = false;
            report.page_text_evidence.emplace_back(evidence);
            continue;
        }

        auto page_text = std::move(std::get<PdfFontPageText>(page_result));
        const std::size_t allowed =
            std::min({page_text.text_utf8.size(), options.maximum_text_bytes_per_page, remaining_bytes});
        if (allowed < page_text.text_utf8.size()) page_text.truncated = true;
        if (page_text.truncated) {
            report.text_evidence_truncated = true;
            report.text_extraction_complete = false;
        }
        remaining_bytes -= allowed;

        const auto tally = tally_utf8(std::string_view(page_text.text_utf8.data(), allowed),
                                     page_text.truncated);
        evidence.text_obtained = true;
        evidence.text_truncated = page_text.truncated;
        evidence.extracted_characters = tally.characters;
        evidence.unusable_code_points = tally.unusable;
        report.extracted_character_count += tally.characters;
        report.unusable_code_point_count += tally.unusable;
        report.character_extraction_performed = true;
        if (tally.characters == 0U) {
            ++report.text_pages_without_extractable_text;
        } else {
            ++report.text_pages_with_extractable_text;
        }
        report.page_text_evidence.emplace_back(evidence);
    }

    std::map<std::size_t, std::size_t> evidence_by_page;
    for (std::size_t index = 0U; index < report.page_text_evidence.size(); ++index) {
        evidence_by_page[report.page_text_evidence[index].page_number] = index;
    }
    for (auto& use : report.font_uses) {
        const auto found = evidence_by_page.find(use.page_number);
        if (found == evidence_by_page.end()) continue; // Page text was not attempted.
        const auto& evidence = report.page_text_evidence[found->second];
        if (evidence.provider_failed) {
            use.text_extraction = PdfFontTextExtractionStatus::provider_failed;
            ++report.font_uses_with_failed_text_extraction;
        } else if (evidence.extracted_characters == 0U) {
            use.text_extraction = PdfFontTextExtractionStatus::no_extractable_text_observed;
            ++report.font_uses_without_extractable_text;
        } else if (evidence.font_resource_uses == 1U) {
            use.text_extraction =
                PdfFontTextExtractionStatus::extractable_text_attributed_by_page_exclusivity;
            use.attributed_extracted_characters = evidence.extracted_characters;
            ++report.font_uses_with_attributed_text;
        } else {
            use.text_extraction = PdfFontTextExtractionStatus::text_present_but_unattributed;
            ++report.font_uses_with_unattributed_text;
        }
    }

    if (report.unusable_code_point_count > 0U) {
        add_finding(report, options, PdfFontAuditorFindingKind::unusable_unicode_mapping_observed,
                    PdfFontAuditorSeverity::warning,
                    "Extracted page text contains " + std::to_string(report.unusable_code_point_count) +
                        " code point(s) without a usable Unicode mapping (invalid UTF-8, U+FFFD, or NUL); "
                        "per-font attribution is limited.");
    }
    if (!report.text_extraction_complete) {
        std::string message{"Page text extraction was incomplete: "};
        message.append(std::to_string(report.text_pages_failed))
            .append(" failed page(s), ")
            .append(std::to_string(report.text_pages_skipped_due_to_limit))
            .append(" page(s) skipped at the text-byte limit");
        if (!report.page_tree_complete) message.append(", page enumeration incomplete");
        if (report.text_evidence_truncated) message.append(", text truncated");
        message.push_back('.');
        add_finding(report, options, PdfFontAuditorFindingKind::text_extraction_incomplete,
                    PdfFontAuditorSeverity::warning, std::move(message));
    }
    return true;
}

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
    report.text_extraction_available =
        options.text_provider != nullptr && static_cast<bool>(options.text_provider->extract_page_text);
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

    if (report.text_extraction_available) {
        try {
            if (!collect_text_evidence(options, cancellation, report)) {
                return cancelled();
            }
        } catch (const std::exception& error) {
            report.text_extraction_complete = false;
            add_finding(report, options, PdfFontAuditorFindingKind::text_extraction_incomplete,
                        PdfFontAuditorSeverity::warning,
                        std::string("Page-text collection stopped after an internal error: ") + error.what());
        } catch (...) {
            report.text_extraction_complete = false;
            add_finding(report, options, PdfFontAuditorFindingKind::text_extraction_incomplete,
                        PdfFontAuditorSeverity::warning,
                        "Page-text collection stopped after an unclassified internal error.");
        }
    }
    if (cancellation.stop_requested()) {
        return cancelled();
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
    case PdfFontAuditorFindingKind::unusable_unicode_mapping_observed:
        return "unusable_unicode_mapping_observed";
    case PdfFontAuditorFindingKind::text_extraction_incomplete: return "text_extraction_incomplete";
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
    case PdfFontTextExtractionStatus::extractable_text_attributed_by_page_exclusivity:
        return "extractable_text_attributed_by_page_exclusivity";
    case PdfFontTextExtractionStatus::text_present_but_unattributed:
        return "text_present_but_unattributed";
    case PdfFontTextExtractionStatus::no_extractable_text_observed:
        return "no_extractable_text_observed";
    case PdfFontTextExtractionStatus::provider_failed: return "provider_failed";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
