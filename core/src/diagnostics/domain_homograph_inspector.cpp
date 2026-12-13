// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/domain_homograph_inspector.h"

#include <unicode/uchar.h>
#include <unicode/uidna.h>
#include <unicode/uscript.h>
#include <unicode/uspoof.h>
#include <unicode/utf8.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {
namespace {

using UidnaHandle = std::unique_ptr<UIDNA, decltype(&uidna_close)>;
using SpoofHandle = std::unique_ptr<USpoofChecker, decltype(&uspoof_close)>;

struct ParsedDomain {
    std::string unicode_domain;
    std::string ascii_domain;
    std::string visual_skeleton;
    std::vector<std::string> input_labels;
    std::vector<std::string> unicode_labels;
    std::vector<std::string> ascii_labels;
};

[[nodiscard]] bool is_label_separator(UChar32 code_point) noexcept {
    return code_point == '.' || code_point == 0x3002 || code_point == 0xFF0E || code_point == 0xFF61;
}

[[nodiscard]] OperationResult<std::vector<std::string>> split_input_labels(std::string_view domain) {
    std::vector<std::string> labels;
    std::size_t label_start = 0U;
    const auto length = static_cast<int32_t>(domain.size());
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(domain.data());
    int32_t offset = 0;
    while (offset < length) {
        const auto code_point_start = offset;
        UChar32 code_point = 0;
        U8_NEXT(bytes, offset, length, code_point);
        if (code_point < 0) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "The domain contains invalid UTF-8 at byte offset " +
                                      std::to_string(code_point_start) + "."};
        }
        if (u_isUWhiteSpace(code_point) || u_iscntrl(code_point) || code_point == '/' || code_point == '\\' ||
            code_point == '?' || code_point == '#' || code_point == '@' || code_point == ':') {
            return OperationError{OperationErrorCode::invalid_input,
                                  "Enter a bare domain name without whitespace, a URL, user-info, or a port."};
        }
        if (is_label_separator(code_point)) {
            labels.emplace_back(domain.substr(label_start,
                                              static_cast<std::size_t>(code_point_start) - label_start));
            label_start = static_cast<std::size_t>(offset);
        }
    }
    labels.emplace_back(domain.substr(label_start));
    if (!labels.empty() && labels.back().empty()) {
        labels.pop_back(); // A single terminal root dot is allowed; IDNA validates all other empties.
    }
    return labels;
}

[[nodiscard]] std::vector<std::string> split_mapped_labels(std::string_view domain) {
    std::vector<std::string> labels;
    auto effective_size = domain.size();
    if (effective_size > 0U && domain.back() == '.') {
        --effective_size;
    }
    std::size_t start = 0U;
    while (start <= effective_size) {
        const auto dot = domain.find('.', start);
        const auto end = dot == std::string_view::npos || dot >= effective_size ? effective_size : dot;
        labels.emplace_back(domain.substr(start, end - start));
        if (end == effective_size) {
            break;
        }
        start = end + 1U;
    }
    return labels;
}

[[nodiscard]] std::string uidna_error_names(std::uint32_t errors) {
    struct ErrorName {
        std::uint32_t bit;
        std::string_view name;
    };
    constexpr std::array error_names{
        ErrorName{UIDNA_ERROR_EMPTY_LABEL, "empty_label"},
        ErrorName{UIDNA_ERROR_LABEL_TOO_LONG, "label_too_long"},
        ErrorName{UIDNA_ERROR_DOMAIN_NAME_TOO_LONG, "domain_name_too_long"},
        ErrorName{UIDNA_ERROR_LEADING_HYPHEN, "leading_hyphen"},
        ErrorName{UIDNA_ERROR_TRAILING_HYPHEN, "trailing_hyphen"},
        ErrorName{UIDNA_ERROR_HYPHEN_3_4, "hyphens_in_positions_3_and_4"},
        ErrorName{UIDNA_ERROR_LEADING_COMBINING_MARK, "leading_combining_mark"},
        ErrorName{UIDNA_ERROR_DISALLOWED, "disallowed_code_point"},
        ErrorName{UIDNA_ERROR_PUNYCODE, "punycode_error"},
        ErrorName{UIDNA_ERROR_LABEL_HAS_DOT, "dot_inside_label"},
        ErrorName{UIDNA_ERROR_INVALID_ACE_LABEL, "invalid_ace_label"},
        ErrorName{UIDNA_ERROR_BIDI, "bidi_rule"},
        ErrorName{UIDNA_ERROR_CONTEXTJ, "contextj_rule"},
        ErrorName{UIDNA_ERROR_CONTEXTO_PUNCTUATION, "contexto_punctuation_rule"},
        ErrorName{UIDNA_ERROR_CONTEXTO_DIGITS, "contexto_digit_rule"},
    };

    std::string result;
    for (const auto& error : error_names) {
        if ((errors & error.bit) == 0U) {
            continue;
        }
        if (!result.empty()) {
            result += ", ";
        }
        result += error.name;
    }
    if (result.empty()) {
        result = "unknown_idna_error";
    }
    return result;
}

[[nodiscard]] OperationResult<std::string> idna_convert(const UIDNA* idna, std::string_view input,
                                                        bool to_ascii) {
    if (input.size() > static_cast<std::size_t>(std::numeric_limits<int32_t>::max())) {
        return OperationError{OperationErrorCode::invalid_input, "The domain is too large to process."};
    }
    const auto capacity = input.size() * 4U + 64U;
    if (capacity > static_cast<std::size_t>(std::numeric_limits<int32_t>::max())) {
        return OperationError{OperationErrorCode::invalid_input, "The domain is too large to process."};
    }
    std::vector<char> output(capacity);
    UIDNAInfo info = UIDNA_INFO_INITIALIZER;
    UErrorCode status = U_ZERO_ERROR;
    const auto input_length = static_cast<int32_t>(input.size());
    const auto written = to_ascii
                             ? uidna_nameToASCII_UTF8(idna, input.data(), input_length, output.data(),
                                                      static_cast<int32_t>(output.size()), &info, &status)
                             : uidna_nameToUnicodeUTF8(idna, input.data(), input_length, output.data(),
                                                       static_cast<int32_t>(output.size()), &info, &status);
    if (U_FAILURE(status) || written < 0 || static_cast<std::size_t>(written) > output.size()) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not convert a domain using UTS #46."};
    }
    if (info.errors != 0U) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The domain does not satisfy IDNA validation: " +
                                  uidna_error_names(info.errors) + "."};
    }
    return std::string(output.data(), static_cast<std::size_t>(written));
}

[[nodiscard]] OperationResult<std::string> make_skeleton(const USpoofChecker* checker,
                                                          std::string_view text) {
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<int32_t>::max())) {
        return OperationError{OperationErrorCode::invalid_input, "The domain is too large to process."};
    }
    const auto capacity = text.size() * 4U + 64U;
    if (capacity > static_cast<std::size_t>(std::numeric_limits<int32_t>::max())) {
        return OperationError{OperationErrorCode::invalid_input, "The domain is too large to process."};
    }
    std::vector<char> output(capacity);
    UErrorCode status = U_ZERO_ERROR;
    auto written = uspoof_getSkeletonUTF8(checker, 0, text.data(), static_cast<int32_t>(text.size()),
                                          output.data(), static_cast<int32_t>(output.size()), &status);
    if (status == U_BUFFER_OVERFLOW_ERROR) {
        if (written < 0) {
            return OperationError{OperationErrorCode::internal_error,
                                  "ICU returned an invalid size for a domain skeleton."};
        }
        output.resize(static_cast<std::size_t>(written));
        status = U_ZERO_ERROR;
        written = uspoof_getSkeletonUTF8(checker, 0, text.data(), static_cast<int32_t>(text.size()),
                                         output.data(), static_cast<int32_t>(output.size()), &status);
    }
    if (U_FAILURE(status) || written < 0 || static_cast<std::size_t>(written) > output.size()) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not calculate a Unicode confusable skeleton."};
    }
    return std::string(output.data(), static_cast<std::size_t>(written));
}

[[nodiscard]] OperationResult<ParsedDomain> parse_domain(const UIDNA* idna, const USpoofChecker* checker,
                                                         std::string_view domain) {
    if (domain.empty()) {
        return OperationError{OperationErrorCode::invalid_input, "Enter a domain name."};
    }
    if (domain.size() > kDomainHomographMaximumDomainBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "Domain Inspector accepts up to 4 KiB of UTF-8 per domain."};
    }
    auto input_labels_result = split_input_labels(domain);
    if (const auto* error = std::get_if<OperationError>(&input_labels_result)) {
        return *error;
    }

    auto ascii_result = idna_convert(idna, domain, true);
    if (const auto* error = std::get_if<OperationError>(&ascii_result)) {
        return *error;
    }
    auto unicode_result = idna_convert(idna, std::get<std::string>(ascii_result), false);
    if (const auto* error = std::get_if<OperationError>(&unicode_result)) {
        return *error;
    }

    ParsedDomain parsed;
    parsed.ascii_domain = std::get<std::string>(std::move(ascii_result));
    parsed.unicode_domain = std::get<std::string>(std::move(unicode_result));
    parsed.input_labels = std::get<std::vector<std::string>>(std::move(input_labels_result));
    std::transform(parsed.ascii_domain.begin(), parsed.ascii_domain.end(), parsed.ascii_domain.begin(),
                   [](unsigned char character) {
                       return static_cast<char>(character >= 'A' && character <= 'Z' ? character + ('a' - 'A')
                                                                                     : character);
                   });
    parsed.ascii_labels = split_mapped_labels(parsed.ascii_domain);
    parsed.unicode_labels = split_mapped_labels(parsed.unicode_domain);
    if (parsed.ascii_labels.empty() || parsed.ascii_labels.size() > 127U ||
        parsed.ascii_labels.size() != parsed.unicode_labels.size() ||
        parsed.ascii_labels.size() != parsed.input_labels.size()) {
        return OperationError{OperationErrorCode::invalid_input,
                              "The domain has an invalid number of IDNA labels."};
    }
    for (std::size_t index = 0U; index < parsed.ascii_labels.size(); ++index) {
        const auto& label = parsed.ascii_labels[index];
        if (label.empty() || label.size() > 63U) {
            return OperationError{OperationErrorCode::invalid_input,
                                  "A domain label is empty or exceeds the 63-byte DNS limit."};
        }
    }
    auto skeleton_result = make_skeleton(checker, parsed.unicode_domain);
    if (const auto* error = std::get_if<OperationError>(&skeleton_result)) {
        return *error;
    }
    parsed.visual_skeleton = std::get<std::string>(std::move(skeleton_result));
    return parsed;
}

[[nodiscard]] std::string script_short_name(UScriptCode script) {
    const auto* name = uscript_getShortName(script);
    return name == nullptr ? "Zzzz" : name;
}

[[nodiscard]] bool is_allowed_east_asian_script_set(const std::set<UScriptCode>& scripts) {
    const bool is_japanese_set = std::all_of(scripts.begin(), scripts.end(), [](UScriptCode script) {
        return script == USCRIPT_HAN || script == USCRIPT_HIRAGANA || script == USCRIPT_KATAKANA;
    });
    if (is_japanese_set) {
        return true;
    }
    return std::all_of(scripts.begin(), scripts.end(), [](UScriptCode script) {
               return script == USCRIPT_HAN || script == USCRIPT_HANGUL;
           });
}

[[nodiscard]] bool is_ascii_skeleton_domain_candidate(std::string_view skeleton) {
    if (skeleton.empty() || skeleton.size() > 253U) {
        return false;
    }
    auto effective_size = skeleton.size();
    if (skeleton.back() == '.') {
        --effective_size;
    }
    if (effective_size == 0U) {
        return false;
    }
    std::size_t start = 0U;
    while (start < effective_size) {
        const auto dot = skeleton.find('.', start);
        const auto end = dot == std::string_view::npos || dot >= effective_size ? effective_size : dot;
        const auto label = skeleton.substr(start, end - start);
        if (label.empty() || label.size() > 63U || label.front() == '-' || label.back() == '-') {
            return false;
        }
        for (const auto character : label) {
            if (!((character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') ||
                  character == '-')) {
                return false;
            }
        }
        if (end == effective_size) {
            break;
        }
        start = end + 1U;
    }
    return true;
}

void retain_finding(DomainHomographReport& report, DomainHomographFindingKind kind,
                    DomainHomographConfidence confidence, std::optional<std::size_t> label_index,
                    std::optional<std::uint32_t> code_point,
                    std::optional<std::size_t> unicode_domain_byte_offset, std::string detail,
                    std::string explanation) {
    ++report.finding_count;
    if (report.findings.size() >= kDomainHomographMaximumRetainedFindings) {
        report.findings_truncated = true;
        return;
    }
    report.findings.push_back(DomainHomographFinding{kind, confidence, label_index, code_point,
                                                      unicode_domain_byte_offset, std::nullopt, std::move(detail),
                                                      std::move(explanation)});
}

[[nodiscard]] OperationResult<DomainHomographReport>
build_report(const ParsedDomain& parsed, std::string_view original,
             const USpoofChecker* checker) {
    DomainHomographReport report;
    report.input_domain = std::string(original);
    report.unicode_domain = parsed.unicode_domain;
    report.ascii_domain = parsed.ascii_domain;
    report.visual_skeleton = parsed.visual_skeleton;
    report.labels.reserve(parsed.unicode_labels.size());
    report.findings.reserve(std::min(parsed.unicode_domain.size(), kDomainHomographMaximumRetainedFindings));

    std::size_t unicode_byte_base = 0U;
    for (std::size_t label_index = 0U; label_index < parsed.unicode_labels.size(); ++label_index) {
        const auto& unicode_label = parsed.unicode_labels[label_index];
        const auto& ascii_label = parsed.ascii_labels[label_index];
        const auto& input_label = parsed.input_labels[label_index];
        auto label_skeleton_result = make_skeleton(checker, unicode_label);
        if (const auto* error = std::get_if<OperationError>(&label_skeleton_result)) {
            return *error;
        }

        DomainHomographLabel label;
        label.index = label_index;
        label.unicode_label = unicode_label;
        label.ascii_label = ascii_label;
        label.visual_skeleton = std::get<std::string>(std::move(label_skeleton_result));
        label.contains_non_ascii = std::any_of(unicode_label.begin(), unicode_label.end(),
                                               [](unsigned char character) { return character >= 0x80U; });
        label.was_punycode_in_input = input_label.size() >= 4U &&
                                      (input_label[0] == 'x' || input_label[0] == 'X') &&
                                      (input_label[1] == 'n' || input_label[1] == 'N') &&
                                      input_label[2] == '-' && input_label[3] == '-';
        report.contains_internationalized_labels |= label.contains_non_ascii;
        report.input_contains_punycode |= label.was_punycode_in_input;

        std::set<UScriptCode> scripts;
        const auto label_length = static_cast<int32_t>(unicode_label.size());
        const auto* label_bytes = reinterpret_cast<const std::uint8_t*>(unicode_label.data());
        int32_t offset = 0;
        while (offset < label_length) {
            const auto code_point_byte_offset = offset;
            UChar32 code_point = 0;
            U8_NEXT(label_bytes, offset, label_length, code_point);
            if (code_point < 0) {
                return OperationError{OperationErrorCode::internal_error,
                                      "ICU returned invalid UTF-8 for a validated domain."};
            }
            UErrorCode script_status = U_ZERO_ERROR;
            const auto script = uscript_getScript(code_point, &script_status);
            if (U_FAILURE(script_status)) {
                return OperationError{OperationErrorCode::internal_error,
                                      "ICU could not determine a Unicode character's script."};
            }
            if (script != USCRIPT_COMMON && script != USCRIPT_INHERITED && script != USCRIPT_UNKNOWN) {
                scripts.insert(script);
            }

            if (u_hasBinaryProperty(code_point, UCHAR_DEFAULT_IGNORABLE_CODE_POINT)) {
                retain_finding(report, DomainHomographFindingKind::default_ignorable_character,
                               DomainHomographConfidence::high, label_index,
                               static_cast<std::uint32_t>(code_point),
                               unicode_byte_base + static_cast<std::size_t>(code_point_byte_offset),
                               "U+" + std::to_string(static_cast<std::uint32_t>(code_point)),
                               "This code point is Unicode default-ignorable. IDNA processing may reject or "
                               "map it; the character itself does not establish deceptive intent.");
            }

            if (code_point > 0x7F && u_isalnum(code_point)) {
                const auto character_size = static_cast<std::size_t>(offset - code_point_byte_offset);
                const auto character = unicode_label.substr(static_cast<std::size_t>(code_point_byte_offset),
                                                            character_size);
                auto character_skeleton_result = make_skeleton(checker, character);
                if (const auto* error = std::get_if<OperationError>(&character_skeleton_result)) {
                    return *error;
                }
                const auto& character_skeleton = std::get<std::string>(character_skeleton_result);
                const bool ascii_alphanumeric_skeleton =
                    !character_skeleton.empty() &&
                    std::all_of(character_skeleton.begin(), character_skeleton.end(), [](unsigned char value) {
                        return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
                               (value >= '0' && value <= '9');
                    });
                if (ascii_alphanumeric_skeleton && character_skeleton != character) {
                    retain_finding(report, DomainHomographFindingKind::confusable_character,
                                   DomainHomographConfidence::medium, label_index,
                                   static_cast<std::uint32_t>(code_point),
                                   unicode_byte_base + static_cast<std::size_t>(code_point_byte_offset),
                                   "U+" + std::to_string(static_cast<std::uint32_t>(code_point)) + " → " +
                                       character_skeleton,
                                   "The UTS #39 skeleton maps this character to ASCII letters or digits. "
                                   "This is a visual-similarity heuristic, not evidence about the domain's "
                                   "owner or intent.");
                }
            }
        }

        for (const auto script : scripts) {
            label.scripts.push_back(script_short_name(script));
        }
        label.has_mixed_scripts = scripts.size() > 1U && !is_allowed_east_asian_script_set(scripts);
        if (label.has_mixed_scripts) {
            std::string script_list;
            for (const auto& script : label.scripts) {
                if (!script_list.empty()) {
                    script_list += ", ";
                }
                script_list += script;
            }
            retain_finding(report, DomainHomographFindingKind::mixed_scripts,
                           DomainHomographConfidence::medium, label_index, std::nullopt,
                           unicode_byte_base, script_list,
                           "This label contains characters from multiple Unicode scripts. Script mixing "
                           "can be legitimate and is a review cue only; Japanese and Korean writing "
                           "combinations are not flagged by this heuristic.");
        }
        if (label.contains_non_ascii || label.was_punycode_in_input) {
            retain_finding(report,
                           label.was_punycode_in_input
                               ? DomainHomographFindingKind::punycode_input_label
                               : DomainHomographFindingKind::internationalized_label,
                           DomainHomographConfidence::informational, label_index, std::nullopt,
                           unicode_byte_base,
                           label.was_punycode_in_input ? ascii_label : unicode_label,
                           label.was_punycode_in_input
                               ? "This input label used the IDNA ASCII-compatible Punycode form shown in the "
                                 "report. Punycode is a representation, not a maliciousness signal."
                               : "This label contains non-ASCII Unicode characters and is represented in "
                                 "ASCII form for DNS compatibility.");
        }

        unicode_byte_base += unicode_label.size();
        if (label_index + 1U < parsed.unicode_labels.size() ||
            (!parsed.unicode_domain.empty() && parsed.unicode_domain.back() == '.')) {
            ++unicode_byte_base;
        }
        report.labels.push_back(std::move(label));
    }

    report.visual_skeleton_is_ascii_domain_candidate =
        report.contains_internationalized_labels && is_ascii_skeleton_domain_candidate(report.visual_skeleton) &&
        report.visual_skeleton != report.ascii_domain;
    if (report.visual_skeleton_is_ascii_domain_candidate) {
        retain_finding(report, DomainHomographFindingKind::ascii_skeleton_candidate,
                       DomainHomographConfidence::high, std::nullopt, std::nullopt, std::nullopt,
                       report.visual_skeleton,
                       "The UTS #39 skeleton is an ASCII-looking domain candidate. This is a Unicode "
                       "similarity aid, not a comparison against registered domains and not evidence of "
                       "impersonation or maliciousness.");
    }
    return report;
}

} // namespace

OperationResult<DomainHomographReport> inspect_domain_homograph(std::string_view domain,
                                                                const DomainHomographOptions& options) {
    UErrorCode status = U_ZERO_ERROR;
    constexpr std::uint32_t idna_flags = UIDNA_USE_STD3_RULES | UIDNA_CHECK_BIDI | UIDNA_CHECK_CONTEXTJ |
                                         UIDNA_CHECK_CONTEXTO | UIDNA_NONTRANSITIONAL_TO_ASCII |
                                         UIDNA_NONTRANSITIONAL_TO_UNICODE;
    UidnaHandle idna(uidna_openUTS46(idna_flags, &status), &uidna_close);
    if (U_FAILURE(status) || idna == nullptr) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not initialize IDNA domain validation."};
    }
    status = U_ZERO_ERROR;
    SpoofHandle checker(uspoof_open(&status), &uspoof_close);
    if (U_FAILURE(status) || checker == nullptr) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not initialize Unicode confusable checks."};
    }
    status = U_ZERO_ERROR;
    uspoof_setChecks(checker.get(), USPOOF_CONFUSABLE, &status);
    if (U_FAILURE(status)) {
        return OperationError{OperationErrorCode::internal_error,
                              "ICU could not configure Unicode confusable checks."};
    }

    auto parsed_result = parse_domain(idna.get(), checker.get(), domain);
    if (const auto* error = std::get_if<OperationError>(&parsed_result)) {
        return *error;
    }
    auto report_result = build_report(std::get<ParsedDomain>(parsed_result), domain, checker.get());
    if (const auto* error = std::get_if<OperationError>(&report_result)) {
        return *error;
    }
    auto report = std::get<DomainHomographReport>(std::move(report_result));

    if (options.comparison_domain.has_value()) {
        auto reference_result = parse_domain(idna.get(), checker.get(), *options.comparison_domain);
        if (const auto* error = std::get_if<OperationError>(&reference_result)) {
            return OperationError{error->code, "The comparison domain is invalid: " + error->message};
        }
        const auto& reference = std::get<ParsedDomain>(reference_result);
        DomainHomographComparison comparison;
        comparison.reference_unicode_domain = reference.unicode_domain;
        comparison.reference_ascii_domain = reference.ascii_domain;
        comparison.reference_visual_skeleton = reference.visual_skeleton;
        comparison.domains_identical = report.unicode_domain == reference.unicode_domain;
        comparison.skeletons_match = report.visual_skeleton == reference.visual_skeleton;
        if (comparison.skeletons_match && !comparison.domains_identical) {
            retain_finding(report, DomainHomographFindingKind::matching_reference_skeleton,
                           DomainHomographConfidence::high, std::nullopt, std::nullopt, std::nullopt,
                           reference.unicode_domain,
                           "The inspected domain and supplied reference have the same UTS #39 skeleton. "
                           "This indicates a Unicode visual-similarity pattern only; it does not show that "
                           "the domains are related or that either is malicious.");
        }
        report.comparison = std::move(comparison);
    }
    return report;
}

std::string to_string(DomainHomographFindingKind kind) {
    switch (kind) {
    case DomainHomographFindingKind::internationalized_label:
        return "internationalized_label";
    case DomainHomographFindingKind::punycode_input_label:
        return "punycode_input_label";
    case DomainHomographFindingKind::mixed_scripts:
        return "mixed_scripts";
    case DomainHomographFindingKind::confusable_character:
        return "confusable_character";
    case DomainHomographFindingKind::ascii_skeleton_candidate:
        return "ascii_skeleton_candidate";
    case DomainHomographFindingKind::matching_reference_skeleton:
        return "matching_reference_skeleton";
    case DomainHomographFindingKind::default_ignorable_character:
        return "default_ignorable_character";
    }
    return "unknown";
}

std::string to_string(DomainHomographConfidence confidence) {
    switch (confidence) {
    case DomainHomographConfidence::informational:
        return "informational";
    case DomainHomographConfidence::low:
        return "low";
    case DomainHomographConfidence::medium:
        return "medium";
    case DomainHomographConfidence::high:
        return "high";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
