// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/url_query_inspector.h"

#include "nudglet/diagnostics/link_rescue.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

struct QueryParameter {
    std::string raw_name;
    std::string raw_value;
    std::optional<std::string> decoded_name;
    std::optional<std::string> decoded_value;
    bool has_equals{};
    UrlQuerySensitivity sensitivity{UrlQuerySensitivity::none};

    [[nodiscard]] std::string_view comparison_name() const noexcept {
        return decoded_name.has_value() ? std::string_view(*decoded_name) : std::string_view(raw_name);
    }

    [[nodiscard]] std::string_view display_name() const noexcept { return comparison_name(); }

    [[nodiscard]] std::string_view comparison_value() const noexcept {
        return decoded_value.has_value() ? std::string_view(*decoded_value) : std::string_view(raw_value);
    }
};

struct ParsedUrl {
    std::string prefix;
    std::string suffix;
    std::vector<QueryParameter> parameters;
    bool has_query{};
};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] bool valid_utf8(std::string_view value) noexcept {
    for (std::size_t index = 0U; index < value.size();) {
        const auto first = static_cast<unsigned char>(value[index]);
        if (first <= 0x7fU) {
            ++index;
            continue;
        }
        std::size_t width = 0U;
        std::uint32_t code_point = 0U;
        if (first >= 0xc2U && first <= 0xdfU) {
            width = 2U;
            code_point = first & 0x1fU;
        } else if (first >= 0xe0U && first <= 0xefU) {
            width = 3U;
            code_point = first & 0x0fU;
        } else if (first >= 0xf0U && first <= 0xf4U) {
            width = 4U;
            code_point = first & 0x07U;
        } else {
            return false;
        }
        if (width > value.size() - index) {
            return false;
        }
        for (std::size_t offset = 1U; offset < width; ++offset) {
            const auto continuation = static_cast<unsigned char>(value[index + offset]);
            if ((continuation & 0xc0U) != 0x80U) {
                return false;
            }
            code_point = (code_point << 6U) | (continuation & 0x3fU);
        }
        if ((width == 3U && code_point < 0x800U) || (width == 4U && code_point < 0x10000U) ||
            (code_point >= 0xd800U && code_point <= 0xdfffU) || code_point > 0x10ffffU) {
            return false;
        }
        index += width;
    }
    return true;
}

[[nodiscard]] bool contains_forbidden_component_byte(std::string_view value) noexcept {
    return std::any_of(value.begin(), value.end(), [](char character) {
        const auto byte = static_cast<unsigned char>(character);
        return byte == 0U || byte < 0x20U || byte == 0x7fU;
    });
}

[[nodiscard]] int hex_value(char character) noexcept {
    if (character >= '0' && character <= '9') {
        return character - '0';
    }
    if (character >= 'a' && character <= 'f') {
        return character - 'a' + 10;
    }
    if (character >= 'A' && character <= 'F') {
        return character - 'A' + 10;
    }
    return -1;
}

[[nodiscard]] std::optional<std::string> decode_component(std::string_view encoded, bool plus_as_space) {
    std::string decoded;
    decoded.reserve(encoded.size());
    for (std::size_t index = 0U; index < encoded.size(); ++index) {
        const auto byte = static_cast<unsigned char>(encoded[index]);
        if (byte == '%') {
            if (index + 2U >= encoded.size()) {
                return std::nullopt;
            }
            const auto high = hex_value(encoded[index + 1U]);
            const auto low = hex_value(encoded[index + 2U]);
            if (high < 0 || low < 0) {
                return std::nullopt;
            }
            decoded.push_back(static_cast<char>((high << 4) | low));
            index += 2U;
        } else if (byte == '+' && plus_as_space) {
            decoded.push_back(' ');
        } else {
            decoded.push_back(static_cast<char>(byte));
        }
    }
    if (!valid_utf8(decoded) || contains_forbidden_component_byte(decoded)) {
        return std::nullopt;
    }
    return decoded;
}

[[nodiscard]] std::string encode_component(std::string_view value, bool plus_as_space) {
    constexpr char kHex[] = "0123456789ABCDEF";
    std::string encoded;
    encoded.reserve(value.size());
    for (const char character : value) {
        const auto byte = static_cast<unsigned char>(character);
        const bool unreserved = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                               (byte >= '0' && byte <= '9') || byte == '-' || byte == '.' || byte == '_' ||
                               byte == '~';
        if (unreserved) {
            encoded.push_back(character);
        } else if (byte == ' ' && plus_as_space) {
            encoded.push_back('+');
        } else {
            encoded.push_back('%');
            encoded.push_back(kHex[byte >> 4U]);
            encoded.push_back(kHex[byte & 0x0fU]);
        }
    }
    return encoded;
}

[[nodiscard]] unsigned char ascii_lower(unsigned char value) noexcept {
    return value >= 'A' && value <= 'Z' ? static_cast<unsigned char>(value + ('a' - 'A')) : value;
}

[[nodiscard]] std::string compact_parameter_name(std::string_view name) {
    std::string compact;
    compact.reserve(name.size());
    for (const char character : name) {
        const auto byte = ascii_lower(static_cast<unsigned char>(character));
        if ((byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9')) {
            compact.push_back(static_cast<char>(byte));
        }
    }
    return compact;
}

[[nodiscard]] bool has_sensitive_name_fragment(std::string_view compact_name) noexcept {
    static constexpr std::array<std::string_view, 22U> kSensitiveFragments{
        "authorization", "password", "passwd", "pwd", "token", "secret", "apikey", "cookie",
        "sessionid", "credential", "privatekey", "publickey", "signingkey", "encryptionkey",
        "signature", "bearer", "oauth", "csrf", "nonce", "jwt", "authcode", "state"};
    return std::any_of(kSensitiveFragments.begin(), kSensitiveFragments.end(), [compact_name](std::string_view token) {
        return compact_name.find(token) != std::string_view::npos;
    });
}

[[nodiscard]] bool is_credential_name(std::string_view name) {
    const auto compact = compact_parameter_name(name);
    return compact == "auth" || compact == "key" || compact == "code" || compact == "session" ||
           compact == "setcookie" || compact == "proxyauthorization" || has_sensitive_name_fragment(compact);
}

[[nodiscard]] bool is_personal_information_name(std::string_view name) {
    const auto compact = compact_parameter_name(name);
    static constexpr std::array<std::string_view, 12U> kPersonalTokens{
        "email", "phone", "mobile", "ssn", "socialsecurity", "birthdate", "dateofbirth",
        "dob", "address", "passport", "taxid", "nationalid"};
    return std::any_of(kPersonalTokens.begin(), kPersonalTokens.end(), [compact](std::string_view token) {
        return compact == token || compact.ends_with(token);
    });
}

[[nodiscard]] bool looks_like_email(std::string_view value) noexcept {
    const auto at = value.find('@');
    if (at == std::string_view::npos || at == 0U || at + 3U >= value.size() ||
        value.find('@', at + 1U) != std::string_view::npos) {
        return false;
    }
    if (value.find_first_of(" \t\r\n<>(),;:\"") != std::string_view::npos) {
        return false;
    }
    const auto dot = value.find('.', at + 1U);
    return dot != std::string_view::npos && dot + 1U < value.size() && value[dot + 1U] != '.' &&
           value.back() != '.';
}

[[nodiscard]] bool looks_like_phone(std::string_view value) noexcept {
    std::size_t digits = 0U;
    for (const char character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte >= '0' && byte <= '9') {
            ++digits;
            continue;
        }
        if (character != '+' && character != '-' && character != '(' && character != ')' && character != ' ' &&
            character != '.') {
            return false;
        }
    }
    return digits >= 7U && digits <= 15U;
}

[[nodiscard]] UrlQuerySensitivity sensitivity_for(std::string_view name,
                                                   const std::optional<std::string>& decoded_value) {
    if (is_credential_name(name)) {
        return UrlQuerySensitivity::credential;
    }
    if (is_personal_information_name(name) ||
        (decoded_value.has_value() &&
         (looks_like_email(*decoded_value) || looks_like_phone(*decoded_value)))) {
        return UrlQuerySensitivity::personal_information;
    }
    return UrlQuerySensitivity::none;
}

[[nodiscard]] std::optional<std::string> normalize_url(std::string_view url) {
    if (url.empty() || url.size() > kUrlQueryInspectorMaximumUrlBytes) {
        return std::nullopt;
    }
    LinkRescueOptions options;
    options.remove_tracking_parameters = false;
    options.detect_duplicate_parameters = false;
    const auto normalized = clean_link_url(url, options);
    if (const auto* error = std::get_if<OperationError>(&normalized)) {
        static_cast<void>(error);
        return std::nullopt;
    }
    const auto& canonical_url = std::get<LinkRescueResult>(normalized).url;
    if (canonical_url.size() > kUrlQueryInspectorMaximumUrlBytes) {
        return std::nullopt;
    }
    return canonical_url;
}

[[nodiscard]] OperationResult<ParsedUrl> parse_url(std::string_view url, bool plus_as_space) {
    const auto normalized = normalize_url(url);
    if (!normalized.has_value()) {
        return invalid_input("The input must be a valid absolute HTTP(S) URL of at most 8 KiB.");
    }
    ParsedUrl parsed;
    const auto query_marker = normalized->find('?');
    const auto fragment_marker = normalized->find('#');
    parsed.has_query = query_marker != std::string::npos &&
                       (fragment_marker == std::string::npos || query_marker < fragment_marker);
    if (!parsed.has_query) {
        parsed.prefix = *normalized;
        return parsed;
    }
    parsed.prefix = normalized->substr(0U, query_marker);
    const auto query_end = fragment_marker == std::string::npos ? normalized->size() : fragment_marker;
    parsed.suffix = fragment_marker == std::string::npos ? std::string{} : normalized->substr(fragment_marker);
    const auto query = std::string_view(*normalized).substr(query_marker + 1U, query_end - query_marker - 1U);
    if (query.empty()) {
        return parsed;
    }

    std::size_t start = 0U;
    for (;;) {
        if (parsed.parameters.size() >= kUrlQueryInspectorMaximumParameters) {
            return invalid_input("The URL query contains more than 1,000 parameters.");
        }
        const auto separator = query.find('&', start);
        const auto end = separator == std::string_view::npos ? query.size() : separator;
        const auto raw = query.substr(start, end - start);
        const auto equals = raw.find('=');
        QueryParameter parameter;
        parameter.raw_name = std::string(raw.substr(0U, equals));
        parameter.has_equals = equals != std::string_view::npos;
        if (parameter.has_equals) {
            parameter.raw_value = std::string(raw.substr(equals + 1U));
        }
        parameter.decoded_name = decode_component(parameter.raw_name, plus_as_space);
        if (parameter.has_equals) {
            parameter.decoded_value = decode_component(parameter.raw_value, plus_as_space);
        }
        const auto comparison_name = parameter.decoded_name.has_value()
                                         ? std::string_view(*parameter.decoded_name)
                                         : std::string_view(parameter.raw_name);
        parameter.sensitivity = !parameter.decoded_name.has_value() ||
                                        (parameter.has_equals && !parameter.decoded_value.has_value())
                                    ? UrlQuerySensitivity::credential
                                    : sensitivity_for(comparison_name, parameter.decoded_value);
        parsed.parameters.push_back(std::move(parameter));
        if (separator == std::string_view::npos) {
            break;
        }
        start = separator + 1U;
    }
    return parsed;
}

[[nodiscard]] bool valid_edit_component(std::string_view value) noexcept {
    return !value.empty() && value.size() <= kUrlQueryInspectorMaximumEditComponentBytes &&
           valid_utf8(value) && !contains_forbidden_component_byte(value);
}

[[nodiscard]] bool valid_edit_value(std::string_view value) noexcept {
    return value.size() <= kUrlQueryInspectorMaximumEditComponentBytes && valid_utf8(value) &&
           !contains_forbidden_component_byte(value);
}

[[nodiscard]] std::string edit_key(const UrlQueryEdit& edit) {
    return edit.name;
}

[[nodiscard]] bool edit_matches(const QueryParameter& parameter, std::string_view name) noexcept {
    return parameter.comparison_name() == name;
}

[[nodiscard]] OperationResult<bool> apply_edits(ParsedUrl& parsed, std::span<const UrlQueryEdit> edits,
                                                bool plus_as_space) {
    if (edits.size() > kUrlQueryInspectorMaximumEdits) {
        return invalid_input("At most 256 URL query edits may be applied at once.");
    }
    constexpr std::size_t kMaximumTotalEditBytes =
        2U * kUrlQueryInspectorMaximumEdits * kUrlQueryInspectorMaximumEditComponentBytes;
    std::size_t total_edit_bytes = 0U;
    for (const auto& edit : edits) {
        if ((edit.action != UrlQueryEditAction::set && edit.action != UrlQueryEditAction::append &&
             edit.action != UrlQueryEditAction::remove) ||
            !valid_edit_component(edit.name) || edit.name.size() > kUrlQueryInspectorMaximumEditComponentBytes ||
            (edit.action != UrlQueryEditAction::remove && !valid_edit_value(edit.value)) ||
            (edit.action == UrlQueryEditAction::remove && !edit.value.empty())) {
            return invalid_input("An edit name or value is invalid UTF-8, contains controls, or exceeds 1 KiB.");
        }
        if (edit.name.size() > kMaximumTotalEditBytes - total_edit_bytes ||
            edit.value.size() > kMaximumTotalEditBytes - total_edit_bytes - edit.name.size()) {
            return invalid_input("The total URL query edit text exceeds its 512 KiB limit.");
        }
        total_edit_bytes += edit.name.size() + edit.value.size();

        if (edit.action == UrlQueryEditAction::remove) {
            std::erase_if(parsed.parameters, [&](const QueryParameter& parameter) {
                return edit_matches(parameter, edit_key(edit));
            });
            continue;
        }

        QueryParameter replacement;
        replacement.raw_name = encode_component(edit.name, plus_as_space);
        replacement.raw_value = encode_component(edit.value, plus_as_space);
        replacement.decoded_name = edit.name;
        replacement.decoded_value = edit.value;
        replacement.has_equals = true;
        replacement.sensitivity = sensitivity_for(edit.name, replacement.decoded_value);
        if (edit.action == UrlQueryEditAction::append) {
            // Appended values stay grouped with the existing values of the same parameter while
            // the relative order of every other parameter is preserved.
            const auto last = std::find_if(parsed.parameters.rbegin(), parsed.parameters.rend(),
                                           [&](const QueryParameter& parameter) {
                                               return edit_matches(parameter, edit.name);
                                           });
            if (last == parsed.parameters.rend()) {
                parsed.parameters.push_back(std::move(replacement));
            } else {
                parsed.parameters.insert(last.base(), std::move(replacement));
            }
        } else {
            const auto first = std::find_if(parsed.parameters.begin(), parsed.parameters.end(),
                                            [&](const QueryParameter& parameter) {
                                                return edit_matches(parameter, edit.name);
                                            });
            if (first == parsed.parameters.end()) {
                parsed.parameters.push_back(std::move(replacement));
            } else {
                *first = std::move(replacement);
                const auto first_index = static_cast<std::size_t>(std::distance(parsed.parameters.begin(), first));
                auto current = parsed.parameters.begin() + static_cast<std::ptrdiff_t>(first_index + 1U);
                parsed.parameters.erase(std::remove_if(current, parsed.parameters.end(), [&](const QueryParameter& parameter) {
                    return edit_matches(parameter, edit.name);
                }), parsed.parameters.end());
            }
        }
        if (parsed.parameters.size() > kUrlQueryInspectorMaximumParameters) {
            return invalid_input("The edited URL query contains more than 1,000 parameters.");
        }
    }
    return true;
}

[[nodiscard]] bool add_bounded_url_size(std::size_t& size, std::size_t addition) noexcept {
    if (addition > kUrlQueryInspectorMaximumUrlBytes ||
        size > kUrlQueryInspectorMaximumUrlBytes - addition) {
        return false;
    }
    size += addition;
    return true;
}

[[nodiscard]] bool rendered_url_fits(const ParsedUrl& parsed, bool preserve_empty_query) noexcept {
    std::size_t size = 0U;
    if (!add_bounded_url_size(size, parsed.prefix.size()) ||
        !add_bounded_url_size(size, parsed.suffix.size())) {
        return false;
    }
    if (!parsed.parameters.empty() || (parsed.has_query && preserve_empty_query)) {
        if (!add_bounded_url_size(size, 1U)) {
            return false;
        }
        for (std::size_t index = 0U; index < parsed.parameters.size(); ++index) {
            const auto& parameter = parsed.parameters[index];
            if ((index > 0U && !add_bounded_url_size(size, 1U)) ||
                !add_bounded_url_size(size, parameter.raw_name.size()) ||
                (parameter.has_equals &&
                 (!add_bounded_url_size(size, 1U) || !add_bounded_url_size(size, parameter.raw_value.size())))) {
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] std::string render_url(const ParsedUrl& parsed, bool reveal_sensitive_values,
                                    bool preserve_empty_query, bool plus_as_space) {
    std::string output = parsed.prefix;
    if (!parsed.parameters.empty() || (parsed.has_query && preserve_empty_query)) {
        output.push_back('?');
        for (std::size_t index = 0U; index < parsed.parameters.size(); ++index) {
            if (index > 0U) {
                output.push_back('&');
            }
            const auto& parameter = parsed.parameters[index];
            // Render the normalized encoding of the decoded values so the preview is
            // unambiguous for the selected '+' convention (for example a literal '+' becomes %2B).
            output.append(parameter.decoded_name.has_value()
                              ? encode_component(*parameter.decoded_name, plus_as_space)
                              : parameter.raw_name);
            if (parameter.has_equals) {
                output.push_back('=');
                if (parameter.sensitivity != UrlQuerySensitivity::none && !reveal_sensitive_values) {
                    output.append("REDACTED");
                } else if (parameter.decoded_value.has_value()) {
                    output.append(encode_component(*parameter.decoded_value, plus_as_space));
                } else {
                    output.append(parameter.raw_value);
                }
            }
        }
    }
    output.append(parsed.suffix);
    return output;
}

[[nodiscard]] UrlQueryComparison compare_queries(const ParsedUrl& before, const ParsedUrl& after) {
    struct Values {
        std::vector<std::pair<bool, std::string>> before;
        std::vector<std::pair<bool, std::string>> after;
        std::string display_name;
        bool sensitive{};
    };
    std::map<std::string, Values, std::less<>> by_name;
    for (const auto& parameter : before.parameters) {
        auto& values = by_name[std::string(parameter.comparison_name())];
        if (values.display_name.empty()) {
            values.display_name = std::string(parameter.display_name());
        }
        values.before.emplace_back(parameter.has_equals, std::string(parameter.comparison_value()));
        values.sensitive = values.sensitive || parameter.sensitivity != UrlQuerySensitivity::none;
    }
    for (const auto& parameter : after.parameters) {
        auto& values = by_name[std::string(parameter.comparison_name())];
        if (values.display_name.empty()) {
            values.display_name = std::string(parameter.display_name());
        }
        values.after.emplace_back(parameter.has_equals, std::string(parameter.comparison_value()));
        values.sensitive = values.sensitive || parameter.sensitivity != UrlQuerySensitivity::none;
    }

    UrlQueryComparison comparison;
    comparison.changes.reserve(by_name.size());
    for (auto& [key, values] : by_name) {
        static_cast<void>(key);
        const auto before_count = values.before.size();
        const auto after_count = values.after.size();
        UrlQueryChangeKind kind = UrlQueryChangeKind::unchanged;
        if (before_count == 0U) {
            kind = UrlQueryChangeKind::added;
        } else if (after_count == 0U) {
            kind = UrlQueryChangeKind::removed;
        } else if (values.before != values.after) {
            kind = UrlQueryChangeKind::changed;
        }
        switch (kind) {
        case UrlQueryChangeKind::unchanged:
            ++comparison.unchanged_count;
            break;
        case UrlQueryChangeKind::added:
            ++comparison.added_count;
            break;
        case UrlQueryChangeKind::removed:
            ++comparison.removed_count;
            break;
        case UrlQueryChangeKind::changed:
            ++comparison.changed_count;
            break;
        }
        comparison.changes.push_back(
            UrlQueryChange{std::move(values.display_name), kind, before_count, after_count, values.sensitive});
    }
    return comparison;
}

[[nodiscard]] UrlQueryReport make_report(const ParsedUrl& original, const ParsedUrl* edited,
                                         const UrlQueryInspectorOptions& options,
                                         std::optional<UrlQueryComparison> comparison) {
    UrlQueryReport report;
    report.sensitive_values_revealed = options.reveal_sensitive_values;
    report.normalized_url = render_url(original, options.reveal_sensitive_values,
                                       original.parameters.empty(), options.plus_as_space);
    if (edited != nullptr) {
        report.edited_url = render_url(*edited, options.reveal_sensitive_values, false, options.plus_as_space);
    }
    report.parameter_count = original.parameters.size();
    report.comparison = std::move(comparison);
    report.parameters.reserve(original.parameters.size());
    std::map<std::string, std::size_t, std::less<>> first_position;
    for (std::size_t index = 0U; index < original.parameters.size(); ++index) {
        const auto& parameter = original.parameters[index];
        const auto position = index + 1U;
        const auto name = std::string(parameter.display_name());
        std::optional<std::size_t> duplicate_of;
        const auto [iterator, inserted] = first_position.emplace(std::string(parameter.comparison_name()), position);
        if (!inserted) {
            duplicate_of = iterator->second;
            report.duplicate_positions.emplace_back(iterator->second, position);
        }
        if (!parameter.has_equals) {
            ++report.missing_value_count;
            report.missing_value_positions.push_back(position);
        }
        const bool redacted = parameter.has_equals && parameter.sensitivity != UrlQuerySensitivity::none &&
                              !options.reveal_sensitive_values;
        std::optional<std::string> value;
        if (parameter.has_equals && !redacted) {
            value = parameter.decoded_value.has_value() ? *parameter.decoded_value : parameter.raw_value;
        }
        if (parameter.has_equals && parameter.sensitivity != UrlQuerySensitivity::none) {
            ++report.sensitive_value_count;
        }
        report.parameters.push_back(UrlQueryParameterView{name, std::move(value), position, duplicate_of,
                                                          parameter.sensitivity, parameter.has_equals, redacted,
                                                          (parameter.has_equals && !parameter.decoded_value.has_value()) ||
                                                              !parameter.decoded_name.has_value()});
    }
    report.duplicate_parameter_count = report.duplicate_positions.size();
    return report;
}

} // namespace

OperationResult<UrlQueryReport> inspect_url_query(const UrlQueryInspectionRequest& request,
                                                  const UrlQueryInspectorOptions& options) {
    if (request.url.size() > kUrlQueryInspectorMaximumUrlBytes || request.edits.size() >
                                                                        kUrlQueryInspectorMaximumEdits) {
        return invalid_input("The URL or edit list exceeds the supported limit.");
    }
    auto parsed_result = parse_url(request.url, options.plus_as_space);
    if (const auto* error = std::get_if<OperationError>(&parsed_result)) {
        return *error;
    }
    auto parsed = std::get<ParsedUrl>(std::move(parsed_result));
    const auto original = parsed;

    std::optional<UrlQueryComparison> comparison;
    if (request.comparison_url.has_value()) {
        auto comparison_result = parse_url(*request.comparison_url, options.plus_as_space);
        if (const auto* error = std::get_if<OperationError>(&comparison_result)) {
            return *error;
        }
        const auto& compared = std::get<ParsedUrl>(comparison_result);
        comparison = compare_queries(parsed, compared);
    }
    const bool has_edits = !request.edits.empty();
    if (has_edits) {
        auto applied = apply_edits(parsed, request.edits, options.plus_as_space);
        if (const auto* error = std::get_if<OperationError>(&applied)) {
            return *error;
        }
        if (!rendered_url_fits(parsed, false)) {
            return invalid_input("The edited URL exceeds the 8 KiB limit.");
        }
    }
    return make_report(original, has_edits ? &parsed : nullptr, options, std::move(comparison));
}

std::string_view to_string(UrlQueryEditAction action) noexcept {
    switch (action) {
    case UrlQueryEditAction::set:
        return "set";
    case UrlQueryEditAction::append:
        return "append";
    case UrlQueryEditAction::remove:
        return "remove";
    }
    return "unknown";
}

std::string_view to_string(UrlQuerySensitivity sensitivity) noexcept {
    switch (sensitivity) {
    case UrlQuerySensitivity::none:
        return "none";
    case UrlQuerySensitivity::credential:
        return "credential";
    case UrlQuerySensitivity::personal_information:
        return "personal_information";
    }
    return "unknown";
}

std::string_view to_string(UrlQueryChangeKind kind) noexcept {
    switch (kind) {
    case UrlQueryChangeKind::unchanged:
        return "unchanged";
    case UrlQueryChangeKind::added:
        return "added";
    case UrlQueryChangeKind::removed:
        return "removed";
    case UrlQueryChangeKind::changed:
        return "changed";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
