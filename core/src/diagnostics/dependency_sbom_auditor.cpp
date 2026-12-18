// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/dependency_sbom_auditor.h"

#include <nlohmann/json.hpp>
#include <toml++/toml.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <new>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

using Json = nlohmann::json;

struct Cancelled final {};
struct ResourceLimit final {};
struct DuplicateJsonKey final {};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] bool valid_utf8(std::string_view text) noexcept {
    for (std::size_t index = 0U; index < text.size();) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7FU) {
            ++index;
            continue;
        }
        std::size_t length = 0U;
        std::uint32_t code_point = 0U;
        if (first >= 0xC2U && first <= 0xDFU) {
            length = 2U;
            code_point = static_cast<std::uint32_t>(first & 0x1FU);
        } else if (first >= 0xE0U && first <= 0xEFU) {
            length = 3U;
            code_point = static_cast<std::uint32_t>(first & 0x0FU);
        } else if (first >= 0xF0U && first <= 0xF4U) {
            length = 4U;
            code_point = static_cast<std::uint32_t>(first & 0x07U);
        } else {
            return false;
        }
        if (length > text.size() - index) {
            return false;
        }
        for (std::size_t offset = 1U; offset < length; ++offset) {
            const auto next = static_cast<unsigned char>(text[index + offset]);
            if ((next & 0xC0U) != 0x80U) {
                return false;
            }
            code_point = (code_point << 6U) | static_cast<std::uint32_t>(next & 0x3FU);
        }
        if ((length == 2U && code_point < 0x80U) || (length == 3U && code_point < 0x800U) ||
            (length == 4U && code_point < 0x10000U) || code_point > 0x10FFFFU ||
            (code_point >= 0xD800U && code_point <= 0xDFFFU)) {
            return false;
        }
        index += length;
    }
    return true;
}

[[nodiscard]] bool safe_relative_path(std::string_view path) noexcept {
    if (path.empty() || path.size() > 4'096U || !valid_utf8(path) || path.front() == '/' ||
        path.find('\\') != std::string_view::npos ||
        (path.size() >= 2U && ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z')) &&
         path[1] == ':')) {
        return false;
    }
    std::size_t segment_start = 0U;
    for (std::size_t index = 0U; index <= path.size(); ++index) {
        if (index == path.size() || path[index] == '/') {
            const auto segment = path.substr(segment_start, index - segment_start);
            if (segment == "..") {
                return false;
            }
            segment_start = index + 1U;
            continue;
        }
        const auto byte = static_cast<unsigned char>(path[index]);
        if (byte < 0x20U || byte == 0x7FU) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::string pointer_child(std::string_view parent, std::string_view token) {
    std::string result(parent);
    result.push_back('/');
    for (const char value : token) {
        if (value == '~') {
            result += "~0";
        } else if (value == '/') {
            result += "~1";
        } else {
            result.push_back(value);
        }
    }
    return result;
}

[[nodiscard]] std::string parent_directory(std::string_view path) {
    const auto separator = path.find_last_of('/');
    return separator == std::string_view::npos ? std::string{} : std::string(path.substr(0U, separator));
}

[[nodiscard]] bool safe_identifier(std::string_view text, std::size_t maximum = 512U) noexcept {
    if (text.empty() || text.size() > maximum || !valid_utf8(text)) {
        return false;
    }
    for (const char value : text) {
        const auto byte = static_cast<unsigned char>(value);
        if (byte <= 0x20U || byte == 0x7FU || value == ':' || value == '\\') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool safe_package_name(std::string_view name, std::string_view ecosystem) noexcept {
    if (name.empty() || name.size() > 512U || !valid_utf8(name)) {
        return false;
    }
    if (ecosystem == "npm" && name.front() == '@') {
        const auto slash = name.find('/');
        if (slash <= 1U || slash == std::string_view::npos ||
            name.find('/', slash + 1U) != std::string_view::npos || slash + 1U >= name.size()) {
            return false;
        }
    }
    for (const char value : name) {
        const bool alpha = (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z');
        const bool digit = value >= '0' && value <= '9';
        const bool common = alpha || digit || value == '.' || value == '-' || value == '_' || value == '~';
        if (common || (ecosystem == "npm" && (value == '@' || value == '/'))) {
            continue;
        }
        return false;
    }
    return true;
}

[[nodiscard]] std::optional<std::string> safe_version(std::string_view value) {
    if (value.empty() || value.size() > 256U) {
        return std::nullopt;
    }
    for (const char byte : value) {
        const bool allowed = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                             (byte >= '0' && byte <= '9') || byte == '.' || byte == '-' || byte == '+' ||
                             byte == '_' || byte == '!';
        if (!allowed) {
            return std::nullopt;
        }
    }
    return std::string(value);
}

[[nodiscard]] std::optional<std::string> safe_constraint(std::string_view value) {
    if (value.empty() || value.size() > 256U || !valid_utf8(value)) {
        return std::nullopt;
    }
    for (const char byte : value) {
        const bool allowed = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                             (byte >= '0' && byte <= '9') || byte == '.' || byte == '-' || byte == '+' ||
                             byte == '_' || byte == '*' || byte == '^' || byte == '~' || byte == '<' ||
                             byte == '>' || byte == '=' || byte == '|' || byte == ' ';
        if (!allowed) {
            return std::nullopt;
        }
    }
    return std::string(value);
}

[[nodiscard]] std::string purl_encode_segment(std::string_view value) {
    constexpr char kHex[] = "0123456789ABCDEF";
    std::string encoded;
    for (const char raw : value) {
        const auto byte = static_cast<unsigned char>(raw);
        const bool unreserved = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                                (byte >= '0' && byte <= '9') || byte == '.' || byte == '-' || byte == '_' ||
                                byte == '~';
        if (unreserved) {
            encoded.push_back(raw);
        } else {
            encoded.push_back('%');
            encoded.push_back(kHex[byte >> 4U]);
            encoded.push_back(kHex[byte & 0x0FU]);
        }
    }
    return encoded;
}

[[nodiscard]] std::string make_purl(std::string_view ecosystem, std::string_view name,
                                    const std::optional<std::string>& version) {
    std::string encoded_name;
    std::size_t start = 0U;
    for (;;) {
        const auto separator = name.find('/', start);
        if (!encoded_name.empty()) {
            encoded_name.push_back('/');
        }
        encoded_name += purl_encode_segment(name.substr(
            start, separator == std::string_view::npos ? name.size() - start : separator - start));
        if (separator == std::string_view::npos) {
            break;
        }
        start = separator + 1U;
    }
    std::string purl = "pkg:" + std::string(ecosystem) + "/" + encoded_name;
    if (version.has_value()) {
        purl.push_back('@');
        purl += purl_encode_segment(*version);
    }
    return purl;
}

[[nodiscard]] bool json_nesting_exceeds_limit(std::string_view text, std::stop_token cancellation) {
    bool in_string = false;
    bool escaped = false;
    std::size_t depth = 0U;
    for (std::size_t index = 0U; index < text.size(); ++index) {
        if ((index & 0xFFFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const char byte = text[index];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (byte == '\\') {
                escaped = true;
            } else if (byte == '"') {
                in_string = false;
            }
            continue;
        }
        if (byte == '"') {
            in_string = true;
        } else if (byte == '{' || byte == '[') {
            if (++depth > kDependencySbomMaximumDepth) {
                return true;
            }
        } else if ((byte == '}' || byte == ']') && depth > 0U) {
            --depth;
        }
    }
    return false;
}

[[nodiscard]] std::size_t check_json_tree(const Json& root, std::stop_token cancellation) {
    std::vector<std::pair<const Json*, std::size_t>> pending{{&root, 0U}};
    std::size_t nodes = 0U;
    while (!pending.empty()) {
        if ((nodes & 0x3FFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const auto [node, depth] = pending.back();
        pending.pop_back();
        if (++nodes > kDependencySbomMaximumNodes || depth > kDependencySbomMaximumDepth) {
            throw ResourceLimit{};
        }
        if (node->is_array()) {
            for (const auto& child : *node) {
                pending.emplace_back(&child, depth + 1U);
            }
        } else if (node->is_object()) {
            for (auto it = node->begin(); it != node->end(); ++it) {
                pending.emplace_back(&it.value(), depth + 1U);
            }
        }
    }
    return nodes;
}

[[nodiscard]] Json parse_json_document(std::string_view text, std::stop_token cancellation,
                                       std::size_t& node_budget) {
    if (json_nesting_exceeds_limit(text, cancellation)) {
        throw ResourceLimit{};
    }
    std::vector<std::set<std::string, std::less<>>> object_keys;
    bool duplicate = false;
    const auto callback = [&](int, Json::parse_event_t event, Json& parsed) {
        if (cancellation.stop_requested()) {
            throw Cancelled{};
        }
        if (event == Json::parse_event_t::object_start) {
            object_keys.emplace_back();
        } else if (event == Json::parse_event_t::key) {
            const auto key = parsed.get<std::string>();
            if (object_keys.empty() || !object_keys.back().insert(key).second) {
                duplicate = true;
            }
        } else if (event == Json::parse_event_t::object_end) {
            if (!object_keys.empty()) {
                object_keys.pop_back();
            }
        }
        return true;
    };
    Json parsed = Json::parse(text.begin(), text.end(), callback, true, false);
    if (duplicate) {
        throw DuplicateJsonKey{};
    }
    const auto nodes = check_json_tree(parsed, cancellation);
    if (nodes > kDependencySbomMaximumNodes - std::min(kDependencySbomMaximumNodes, node_budget)) {
        throw ResourceLimit{};
    }
    node_budget += nodes;
    return parsed;
}

[[nodiscard]] std::size_t check_toml_tree(const toml::node& root, std::stop_token cancellation) {
    std::vector<std::pair<const toml::node*, std::size_t>> pending{{&root, 0U}};
    std::size_t nodes = 0U;
    while (!pending.empty()) {
        if ((nodes & 0x3FFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const auto [node, depth] = pending.back();
        pending.pop_back();
        if (++nodes > kDependencySbomMaximumNodes || depth > kDependencySbomMaximumDepth) {
            throw ResourceLimit{};
        }
        if (const auto* table = node->as_table()) {
            for (const auto& [key, child] : *table) {
                static_cast<void>(key);
                pending.emplace_back(&child, depth + 1U);
            }
        } else if (const auto* array = node->as_array()) {
            for (const auto& child : *array) {
                pending.emplace_back(&child, depth + 1U);
            }
        }
    }
    return nodes;
}

[[nodiscard]] bool is_spdx_license_id(std::string_view id) {
    static const std::set<std::string, std::less<>> known{"0BSD",
                                                          "AFL-3.0",
                                                          "AGPL-1.0-only",
                                                          "AGPL-1.0-or-later",
                                                          "AGPL-3.0-only",
                                                          "AGPL-3.0-or-later",
                                                          "Apache-1.1",
                                                          "Apache-2.0",
                                                          "Artistic-1.0",
                                                          "Artistic-2.0",
                                                          "BSD-2-Clause",
                                                          "BSD-3-Clause",
                                                          "BSD-4-Clause",
                                                          "BSL-1.0",
                                                          "CC-BY-3.0",
                                                          "CC-BY-4.0",
                                                          "CC0-1.0",
                                                          "CDDL-1.0",
                                                          "CDDL-1.1",
                                                          "CPL-1.0",
                                                          "EPL-1.0",
                                                          "EPL-2.0",
                                                          "EUPL-1.1",
                                                          "EUPL-1.2",
                                                          "GPL-1.0-only",
                                                          "GPL-1.0-or-later",
                                                          "GPL-2.0-only",
                                                          "GPL-2.0-or-later",
                                                          "GPL-3.0-only",
                                                          "GPL-3.0-or-later",
                                                          "ISC",
                                                          "Intel",
                                                          "JSON",
                                                          "LGPL-2.0-only",
                                                          "LGPL-2.0-or-later",
                                                          "LGPL-2.1-only",
                                                          "LGPL-2.1-or-later",
                                                          "LGPL-3.0-only",
                                                          "LGPL-3.0-or-later",
                                                          "MIT",
                                                          "MIT-0",
                                                          "MPL-1.1",
                                                          "MPL-2.0",
                                                          "MS-PL",
                                                          "MS-RL",
                                                          "NCSA",
                                                          "OFL-1.1",
                                                          "OpenSSL",
                                                          "OSL-3.0",
                                                          "PostgreSQL",
                                                          "Python-2.0",
                                                          "Ruby",
                                                          "Unlicense",
                                                          "Unicode-DFS-2016",
                                                          "WTFPL",
                                                          "Zlib"};
    if (known.contains(id)) {
        return true;
    }
    constexpr std::string_view prefix = "LicenseRef-";
    if (!id.starts_with(prefix) || id.size() == prefix.size()) {
        return false;
    }
    return std::all_of(id.begin() + static_cast<std::ptrdiff_t>(prefix.size()), id.end(),
                       [](unsigned char byte) {
                           return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                                  (byte >= '0' && byte <= '9') || byte == '.' || byte == '-';
                       });
}

struct LicenseNode {
    enum class Kind { license, conjunction, disjunction } kind{Kind::license};
    std::string license;
    bool with_exception{};
    std::vector<LicenseNode> children;
};

class LicenseExpressionParser {
  public:
    explicit LicenseExpressionParser(std::string_view text) : text_(text) {}

    [[nodiscard]] std::optional<LicenseNode> parse() {
        if (text_.empty() || text_.size() > 256U) {
            return std::nullopt;
        }
        auto expression = parse_or();
        skip_space();
        if (!expression.has_value() || offset_ != text_.size() || !all_identifiers_known_) {
            return std::nullopt;
        }
        return expression;
    }

  private:
    void skip_space() {
        while (offset_ < text_.size() && text_[offset_] == ' ') {
            ++offset_;
        }
    }

    [[nodiscard]] bool consume_keyword(std::string_view keyword) {
        skip_space();
        if (text_.substr(offset_, keyword.size()) != keyword) {
            return false;
        }
        const auto end = offset_ + keyword.size();
        if ((offset_ > 0U && token_character(text_[offset_ - 1U])) ||
            (end < text_.size() && token_character(text_[end]))) {
            return false;
        }
        offset_ = end;
        return true;
    }

    [[nodiscard]] static bool token_character(char byte) noexcept {
        return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || (byte >= '0' && byte <= '9') ||
               byte == '-' || byte == '.' || byte == '+';
    }

    [[nodiscard]] std::optional<LicenseNode> parse_or() {
        auto first = parse_and();
        if (!first.has_value()) {
            return std::nullopt;
        }
        std::vector<LicenseNode> children;
        children.push_back(std::move(*first));
        while (consume_keyword("OR")) {
            auto next = parse_and();
            if (!next.has_value()) {
                return std::nullopt;
            }
            children.push_back(std::move(*next));
        }
        if (children.size() == 1U) {
            return std::move(children.front());
        }
        return LicenseNode{LicenseNode::Kind::disjunction, {}, false, std::move(children)};
    }

    [[nodiscard]] std::optional<LicenseNode> parse_and() {
        auto first = parse_primary();
        if (!first.has_value()) {
            return std::nullopt;
        }
        std::vector<LicenseNode> children;
        children.push_back(std::move(*first));
        while (consume_keyword("AND")) {
            auto next = parse_primary();
            if (!next.has_value()) {
                return std::nullopt;
            }
            children.push_back(std::move(*next));
        }
        if (children.size() == 1U) {
            return std::move(children.front());
        }
        return LicenseNode{LicenseNode::Kind::conjunction, {}, false, std::move(children)};
    }

    [[nodiscard]] std::optional<LicenseNode> parse_primary() {
        skip_space();
        if (offset_ >= text_.size()) {
            return std::nullopt;
        }
        if (text_[offset_] == '(') {
            ++offset_;
            auto nested = parse_or();
            skip_space();
            if (!nested.has_value() || offset_ >= text_.size() || text_[offset_] != ')') {
                return std::nullopt;
            }
            ++offset_;
            return nested;
        }
        const auto start = offset_;
        while (offset_ < text_.size() && token_character(text_[offset_])) {
            ++offset_;
        }
        if (start == offset_) {
            return std::nullopt;
        }
        std::string license(text_.substr(start, offset_ - start));
        if (!is_spdx_license_id(license)) {
            all_identifiers_known_ = false;
        }
        bool with_exception = false;
        const auto before_with = offset_;
        if (consume_keyword("WITH")) {
            skip_space();
            const auto exception_start = offset_;
            while (offset_ < text_.size() && token_character(text_[offset_])) {
                ++offset_;
            }
            if (exception_start == offset_) {
                return std::nullopt;
            }
            const auto exception = text_.substr(exception_start, offset_ - exception_start);
            static const std::set<std::string, std::less<>> known_exceptions{
                "Autoconf-exception-3.0",  "Bison-exception-2.2",
                "Classpath-exception-2.0", "Classpath-exception-2.0 OR CPE",
                "Font-exception-2.0",      "GCC-exception-2.0",
                "GCC-exception-3.1",       "LLVM-exception",
                "OpenSSL-exception"};
            if (!known_exceptions.contains(exception)) {
                all_identifiers_known_ = false;
            }
            with_exception = true;
        } else {
            offset_ = before_with;
        }
        return LicenseNode{LicenseNode::Kind::license, std::move(license), with_exception, {}};
    }

    std::string_view text_;
    std::size_t offset_{};
    bool all_identifiers_known_{true};
};

using LicenseTerm = std::set<std::string, std::less<>>;
using LicenseAlternatives = std::vector<LicenseTerm>;

[[nodiscard]] std::optional<LicenseAlternatives> license_alternatives(const LicenseNode& expression,
                                                                      std::size_t budget = 256U) {
    if (expression.kind == LicenseNode::Kind::license) {
        if (expression.with_exception) {
            return LicenseAlternatives{LicenseTerm{}};
        }
        return LicenseAlternatives{LicenseTerm{expression.license}};
    }
    if (expression.kind == LicenseNode::Kind::disjunction) {
        LicenseAlternatives result;
        for (const auto& child : expression.children) {
            auto alternatives = license_alternatives(child, budget);
            if (!alternatives.has_value() ||
                alternatives->size() > budget - std::min(budget, result.size())) {
                return std::nullopt;
            }
            for (auto& term : *alternatives) {
                result.push_back(std::move(term));
            }
        }
        return result;
    }
    LicenseAlternatives result{LicenseTerm{}};
    for (const auto& child : expression.children) {
        auto alternatives = license_alternatives(child, budget);
        if (!alternatives.has_value() || alternatives->empty() ||
            result.size() > budget / alternatives->size()) {
            return std::nullopt;
        }
        LicenseAlternatives combined;
        combined.reserve(result.size() * alternatives->size());
        for (const auto& existing : result) {
            for (const auto& next : *alternatives) {
                auto merged = existing;
                merged.insert(next.begin(), next.end());
                combined.push_back(std::move(merged));
            }
        }
        result = std::move(combined);
    }
    return result;
}

[[nodiscard]] bool known_license_conflict(std::string_view first, std::string_view second) noexcept {
    const auto matches = [first, second](std::string_view left, std::string_view right) {
        return (first == left && second == right) || (first == right && second == left);
    };
    // Deliberately conservative and narrow. Other combinations are not evaluated.
    return matches("GPL-2.0-only", "Apache-2.0") || matches("GPL-2.0-only", "GPL-3.0-only");
}

[[nodiscard]] bool license_expressions_may_conflict(const LicenseNode& project,
                                                    const LicenseNode& dependency) {
    const auto project_options = license_alternatives(project);
    const auto dependency_options = license_alternatives(dependency);
    if (!project_options.has_value() || !dependency_options.has_value() || project_options->empty() ||
        dependency_options->empty()) {
        return false;
    }
    for (const auto& project_term : *project_options) {
        for (const auto& dependency_term : *dependency_options) {
            bool this_combination_conflicts = false;
            for (const auto& project_license : project_term) {
                for (const auto& dependency_license : dependency_term) {
                    if (known_license_conflict(project_license, dependency_license)) {
                        this_combination_conflicts = true;
                    }
                }
            }
            if (!this_combination_conflicts) {
                return false;
            }
        }
    }
    return true;
}

struct LicenseDeclaration {
    std::optional<std::string> expression;
    bool invalid_or_unrecognized{};
};

[[nodiscard]] LicenseDeclaration parse_license_declaration(const Json& value) {
    const Json* text_value = &value;
    if (value.is_object()) {
        const auto it = value.find("type");
        if (it == value.end()) {
            return LicenseDeclaration{{}, true};
        }
        text_value = &*it;
    }
    if (!text_value->is_string()) {
        return LicenseDeclaration{{}, true};
    }
    const auto source = text_value->get<std::string>();
    const auto parsed = LicenseExpressionParser(source).parse();
    if (!parsed.has_value()) {
        return LicenseDeclaration{{}, true};
    }
    return LicenseDeclaration{source, false};
}

[[nodiscard]] LicenseDeclaration parse_license_declaration(const toml::node& value) {
    const auto text = value.value<std::string>();
    if (!text.has_value()) {
        return LicenseDeclaration{{}, true};
    }
    const auto parsed = LicenseExpressionParser(*text).parse();
    if (!parsed.has_value()) {
        return LicenseDeclaration{{}, true};
    }
    return LicenseDeclaration{*text, false};
}

struct DraftEdge {
    std::string target_key;
    std::string source_file;
    std::string source_locator;
    bool resolved{};
};

struct PackageDraft {
    std::string key;
    std::string graph_group;
    std::string ecosystem;
    std::string name;
    std::optional<std::string> version;
    std::optional<std::string> version_constraint;
    std::string install_path;
    DependencySbomResolution resolution{DependencySbomResolution::unresolved};
    DependencySbomScope scope{DependencySbomScope::unknown};
    DependencySbomUsage usage{DependencySbomUsage::unknown};
    std::optional<std::string> license_expression;
    bool license_invalid{};
    std::string source_file;
    std::string source_locator;
    std::optional<std::string> license_source_file;
    std::optional<std::string> license_source_locator;
    std::vector<DraftEdge> edges;
};

struct CandidateBucket {
    PackageDraft* unique_candidate{};
    std::size_t count{};

    void add(PackageDraft* package) noexcept {
        if (count == 0U) {
            unique_candidate = package;
            count = 1U;
        } else {
            unique_candidate = nullptr;
            count = 2U;
        }
    }
};

struct ManifestDependency {
    std::string group;
    std::string ecosystem;
    std::string name;
    std::optional<std::string> constraint;
    DependencySbomUsage usage{DependencySbomUsage::required};
    std::string source_file;
    std::string source_locator;
    std::string install_path;
    bool exact_version_reference{};
};

struct ProjectDraft {
    std::string group;
    std::string name;
    std::optional<std::string> version;
    std::optional<std::string> license_expression;
    bool license_invalid{};
    std::string source_file;
    std::string source_locator;
    std::optional<std::string> license_source_file;
    std::optional<std::string> license_source_locator;
};

struct ParsedInput {
    std::vector<PackageDraft> packages;
    std::vector<ManifestDependency> manifest_dependencies;
    std::vector<ProjectDraft> projects;
    std::vector<DependencySbomFinding> findings;
    bool findings_truncated{};
};

void add_document_finding(ParsedInput& parsed, DependencySbomFindingKind kind,
                          DependencySbomFindingSeverity severity, const DependencySbomDocument& document,
                          std::string locator, std::string message) {
    if (parsed.findings.size() >= kDependencySbomMaximumFindings) {
        parsed.findings_truncated = true;
        return;
    }
    parsed.findings.push_back(DependencySbomFinding{
        kind, severity, std::string(document.relative_path), std::move(locator), {}, {}, std::move(message)});
}

[[nodiscard]] const Json* json_member(const Json& value, std::string_view key) {
    if (!value.is_object()) {
        return nullptr;
    }
    const auto found = value.find(std::string(key));
    return found == value.end() ? nullptr : &*found;
}

[[nodiscard]] std::optional<std::string> json_safe_string(const Json* value, std::size_t maximum = 512U) {
    if (value == nullptr || !value->is_string()) {
        return std::nullopt;
    }
    const auto text = value->get<std::string>();
    if (!safe_identifier(text, maximum)) {
        return std::nullopt;
    }
    return text;
}

[[nodiscard]] std::optional<std::string> json_safe_version(const Json* value) {
    if (value == nullptr || !value->is_string()) {
        return std::nullopt;
    }
    return safe_version(value->get<std::string>());
}

[[nodiscard]] std::string npm_install_path(std::string_view parent, std::string_view name) {
    if (parent.empty()) {
        return "node_modules/" + std::string(name);
    }
    return std::string(parent) + "/node_modules/" + std::string(name);
}

[[nodiscard]] std::optional<std::string> npm_name_from_install_path(std::string_view path) {
    constexpr std::string_view marker = "node_modules/";
    const auto index = path.rfind(marker);
    if (index == std::string_view::npos) {
        return std::nullopt;
    }
    auto remainder = path.substr(index + marker.size());
    if (remainder.empty()) {
        return std::nullopt;
    }
    const auto slash = remainder.find('/');
    if (remainder.front() == '@') {
        if (slash == std::string_view::npos) {
            return std::nullopt;
        }
        const auto package_end = remainder.find('/', slash + 1U);
        remainder =
            remainder.substr(0U, package_end == std::string_view::npos ? remainder.size() : package_end);
    } else if (slash != std::string_view::npos) {
        remainder = remainder.substr(0U, slash);
    }
    if (!safe_identifier(remainder)) {
        return std::nullopt;
    }
    return std::string(remainder);
}

[[nodiscard]] bool valid_npm_install_path(std::string_view path) {
    if (path.size() > 4'096U || !path.starts_with("node_modules/")) {
        return false;
    }
    std::vector<std::string_view> segments;
    std::size_t start = 0U;
    for (std::size_t index = 0U; index <= path.size(); ++index) {
        if (index != path.size() && path[index] != '/') {
            const auto byte = static_cast<unsigned char>(path[index]);
            if (byte < 0x21U || byte == 0x7FU || path[index] == '\\') {
                return false;
            }
            continue;
        }
        const auto segment = path.substr(start, index - start);
        if (segment.empty() || segment == "." || segment == "..") {
            return false;
        }
        segments.push_back(segment);
        start = index + 1U;
    }
    std::size_t index = 0U;
    while (index < segments.size()) {
        if (segments[index] != "node_modules" || ++index >= segments.size()) {
            return false;
        }
        if (segments[index].front() == '@') {
            if (segments[index].size() < 2U || ++index >= segments.size() ||
                segments[index] == "node_modules") {
                return false;
            }
        }
        ++index;
    }
    return !segments.empty() && segments.front() == "node_modules";
}

[[nodiscard]] std::optional<std::string> npm_parent_install_path(std::string_view path) {
    constexpr std::string_view marker = "/node_modules/";
    const auto nested = path.rfind(marker);
    if (nested != std::string_view::npos) {
        return std::string(path.substr(0U, nested));
    }
    if (path.starts_with("node_modules/")) {
        return std::string{};
    }
    return std::nullopt;
}

[[nodiscard]] std::optional<std::string>
npm_resolve_path(std::string_view parent_package_path, std::string_view dependency_name,
                 const std::map<std::string, std::string, std::less<>>& package_by_path) {
    std::string current(parent_package_path);
    for (std::size_t attempt = 0U; attempt < 128U; ++attempt) {
        const auto candidate = npm_install_path(current, dependency_name);
        if (package_by_path.contains(candidate)) {
            return candidate;
        }
        const auto parent = npm_parent_install_path(current);
        if (!parent.has_value() || parent->empty()) {
            const auto root_candidate = npm_install_path({}, dependency_name);
            if (package_by_path.contains(root_candidate)) {
                return root_candidate;
            }
            return std::nullopt;
        }
        current = *parent;
    }
    return std::nullopt;
}

[[nodiscard]] std::string json_pointer_for_package_path(std::string_view install_path) {
    return pointer_child("/packages", install_path);
}

[[nodiscard]] DependencySbomUsage npm_usage(std::string_view field) noexcept {
    if (field == "optionalDependencies") {
        return DependencySbomUsage::optional;
    }
    if (field == "devDependencies") {
        return DependencySbomUsage::development;
    }
    if (field == "peerDependencies") {
        return DependencySbomUsage::peer;
    }
    return DependencySbomUsage::required;
}

void parse_npm_dependency_map(const Json* dependencies, std::string_view field, std::string_view parent_key,
                              std::string_view parent_install_path, const DependencySbomDocument& document,
                              std::string_view source_locator, std::vector<ManifestDependency>& output,
                              std::stop_token cancellation) {
    if (dependencies == nullptr || !dependencies->is_object()) {
        return;
    }
    std::size_t index = 0U;
    for (auto it = dependencies->begin(); it != dependencies->end(); ++it) {
        if ((index++ & 0x3FFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        if (!safe_package_name(it.key(), "npm")) {
            continue;
        }
        std::optional<std::string> constraint;
        if (it.value().is_string()) {
            constraint = safe_constraint(it.value().get<std::string>());
        } else if (it.value().is_object()) {
            const auto* version = json_member(it.value(), "version");
            if (version != nullptr && version->is_string()) {
                constraint = safe_constraint(version->get<std::string>());
            }
        }
        auto locator = pointer_child(source_locator, field);
        locator = pointer_child(locator, it.key());
        output.push_back(ManifestDependency{std::string(parent_key), "npm", it.key(), std::move(constraint),
                                            npm_usage(field), std::string(document.relative_path),
                                            std::move(locator),
                                            npm_install_path(parent_install_path, it.key())});
    }
}

void parse_package_json(const Json& root, const DependencySbomDocument& document, ParsedInput& parsed,
                        std::stop_token cancellation) {
    const auto group = parent_directory(document.relative_path);
    ProjectDraft project{group, "project", {}, {}, false, std::string(document.relative_path), ""};
    if (const auto name = json_safe_string(json_member(root, "name"));
        name.has_value() && safe_package_name(*name, "npm")) {
        project.name = *name;
    }
    project.version = json_safe_version(json_member(root, "version"));
    if (const auto* license = json_member(root, "license")) {
        const auto declaration = parse_license_declaration(*license);
        project.license_expression = declaration.expression;
        project.license_invalid = declaration.invalid_or_unrecognized;
        project.license_source_file = std::string(document.relative_path);
        project.license_source_locator = "/license";
    }
    parsed.projects.push_back(project);
    for (const auto field : {"dependencies", "devDependencies", "optionalDependencies", "peerDependencies"}) {
        parse_npm_dependency_map(json_member(root, field), field, group, {}, document, "",
                                 parsed.manifest_dependencies, cancellation);
    }
}

struct NpmPackageInfo {
    PackageDraft package;
    const Json* dependency_data{};
};

void parse_npm_package_lock(const Json& root, const DependencySbomDocument& document, ParsedInput& parsed,
                            std::stop_token cancellation) {
    const auto group = parent_directory(document.relative_path);
    const auto* lock_version = json_member(root, "lockfileVersion");
    if (lock_version != nullptr &&
        (!lock_version->is_number_integer() ||
         (lock_version->get<std::int64_t>() < 1 || lock_version->get<std::int64_t>() > 3))) {
        add_document_finding(parsed, DependencySbomFindingKind::unsupported_lockfile_feature,
                             DependencySbomFindingSeverity::warning, document, "/lockfileVersion",
                             "This npm lockfile version is outside the supported version 1-3 profile.");
        return;
    }
    std::map<std::string, std::string, std::less<>> package_by_path;
    std::vector<NpmPackageInfo> packages;
    const Json* root_package_entry = nullptr;
    if (const auto* package_table = json_member(root, "packages");
        package_table != nullptr && package_table->is_object()) {
        std::size_t index = 0U;
        for (auto it = package_table->begin(); it != package_table->end(); ++it) {
            if ((index++ & 0x3FFU) == 0U && cancellation.stop_requested()) {
                throw Cancelled{};
            }
            if (it.key().empty()) {
                if (!it.value().is_object()) {
                    continue;
                }
                root_package_entry = &it.value();
                ProjectDraft project{
                    group,       "project", json_safe_version(json_member(it.value(), "version")),
                    {},          false,     std::string(document.relative_path),
                    "/packages/"};
                if (const auto name = json_safe_string(json_member(it.value(), "name")); name.has_value()) {
                    project.name = *name;
                }
                if (const auto* license = json_member(it.value(), "license")) {
                    const auto declaration = parse_license_declaration(*license);
                    project.license_expression = declaration.expression;
                    project.license_invalid = declaration.invalid_or_unrecognized;
                    project.license_source_file = std::string(document.relative_path);
                    project.license_source_locator = pointer_child("/packages/", "license");
                }
                parsed.projects.push_back(std::move(project));
                continue;
            }
            if (!valid_npm_install_path(it.key())) {
                add_document_finding(
                    parsed, DependencySbomFindingKind::malformed_document,
                    DependencySbomFindingSeverity::warning, document, pointer_child("/packages", it.key()),
                    "A package installation path is outside the supported npm lockfile profile.");
                continue;
            }
            const auto name_from_path = npm_name_from_install_path(it.key());
            const auto name = json_safe_string(json_member(it.value(), "name"));
            const auto package_name = name.has_value() ? name : name_from_path;
            if (!package_name.has_value() || !safe_package_name(*package_name, "npm") ||
                !it.value().is_object()) {
                continue;
            }
            PackageDraft package;
            package.key = "npm:" + group + ":" + it.key();
            package.graph_group = group;
            package.ecosystem = "npm";
            package.name = *package_name;
            package.version = json_safe_version(json_member(it.value(), "version"));
            package.install_path = it.key();
            package.resolution = package.version.has_value() ? DependencySbomResolution::lockfile_resolved
                                                             : DependencySbomResolution::unresolved;
            package.source_file = std::string(document.relative_path);
            package.source_locator = json_pointer_for_package_path(it.key());
            if (const auto* license = json_member(it.value(), "license")) {
                const auto declaration = parse_license_declaration(*license);
                package.license_expression = declaration.expression;
                package.license_invalid = declaration.invalid_or_unrecognized;
                package.license_source_file = std::string(document.relative_path);
                package.license_source_locator = pointer_child(package.source_locator, "license");
            }
            package_by_path.emplace(it.key(), package.key);
            packages.push_back(NpmPackageInfo{std::move(package), &it.value()});
        }
    }

    // package-lock v1 uses the nested `dependencies` tree. Reconstruct its installed paths and edges.
    if (package_by_path.empty()) {
        const auto* root_dependencies = json_member(root, "dependencies");
        std::function<void(const Json*, std::string_view, bool)> visit_dependencies;
        visit_dependencies = [&](const Json* dependencies, std::string_view parent_path, bool direct) {
            if (dependencies == nullptr || !dependencies->is_object()) {
                return;
            }
            for (auto it = dependencies->begin(); it != dependencies->end(); ++it) {
                if (cancellation.stop_requested()) {
                    throw Cancelled{};
                }
                if (!safe_package_name(it.key(), "npm") || !it.value().is_object()) {
                    continue;
                }
                const auto install_path = npm_install_path(parent_path, it.key());
                PackageDraft package;
                package.key = "npm:" + group + ":" + install_path;
                package.graph_group = group;
                package.ecosystem = "npm";
                package.name = json_safe_string(json_member(it.value(), "name")).value_or(it.key());
                package.version = json_safe_version(json_member(it.value(), "version"));
                package.install_path = install_path;
                package.resolution = package.version.has_value() ? DependencySbomResolution::lockfile_resolved
                                                                 : DependencySbomResolution::unresolved;
                package.scope = direct ? DependencySbomScope::direct : DependencySbomScope::transitive;
                package.source_file = std::string(document.relative_path);
                package.source_locator = pointer_child(pointer_child("/dependencies", it.key()), "version");
                if (const auto* license = json_member(it.value(), "license")) {
                    const auto declaration = parse_license_declaration(*license);
                    package.license_expression = declaration.expression;
                    package.license_invalid = declaration.invalid_or_unrecognized;
                    package.license_source_file = std::string(document.relative_path);
                    package.license_source_locator =
                        pointer_child(pointer_child("/dependencies", it.key()), "license");
                }
                package_by_path.emplace(install_path, package.key);
                if (direct) {
                    auto usage = DependencySbomUsage::required;
                    if (const auto* dev = json_member(it.value(), "dev");
                        dev != nullptr && dev->is_boolean() && dev->get<bool>()) {
                        usage = DependencySbomUsage::development;
                    } else if (const auto* optional = json_member(it.value(), "optional");
                               optional != nullptr && optional->is_boolean() && optional->get<bool>()) {
                        usage = DependencySbomUsage::optional;
                    }
                    parsed.manifest_dependencies.push_back(
                        ManifestDependency{group, "npm", package.name, package.version, usage,
                                           std::string(document.relative_path),
                                           pointer_child("/dependencies", it.key()), install_path});
                }
                packages.push_back(NpmPackageInfo{std::move(package), &it.value()});
                visit_dependencies(json_member(it.value(), "dependencies"), install_path, false);
            }
        };
        visit_dependencies(root_dependencies, {}, true);
    }

    // Root declarations from a lockfile itself identify direct dependencies. The manifest is
    // reconciled with lockfile records after every input has been parsed.
    if (root_package_entry != nullptr) {
        for (const auto field :
             {"dependencies", "devDependencies", "optionalDependencies", "peerDependencies"}) {
            parse_npm_dependency_map(json_member(*root_package_entry, field), field, group, {}, document,
                                     "/packages/", parsed.manifest_dependencies, cancellation);
        }
    }

    std::vector<PackageDraft> unresolved_packages;
    for (auto& info : packages) {
        if (info.package.scope != DependencySbomScope::direct) {
            info.package.scope = DependencySbomScope::unknown;
        }
        const auto* entry = info.dependency_data;
        for (const auto field : {"dependencies", "optionalDependencies", "peerDependencies"}) {
            const auto* requirements = json_member(*entry, field);
            if (requirements == nullptr || !requirements->is_object()) {
                continue;
            }
            for (auto req = requirements->begin(); req != requirements->end(); ++req) {
                if (!safe_package_name(req.key(), "npm")) {
                    continue;
                }
                const auto target_path =
                    npm_resolve_path(info.package.install_path, req.key(), package_by_path);
                std::string target_key;
                bool resolved = false;
                if (target_path.has_value()) {
                    const auto target = package_by_path.find(*target_path);
                    if (target != package_by_path.end()) {
                        target_key = target->second;
                        resolved = true;
                    }
                }
                const auto locator = pointer_child(
                    pointer_child(json_pointer_for_package_path(info.package.install_path), field),
                    req.key());
                if (!resolved) {
                    PackageDraft placeholder;
                    placeholder.key = "placeholder:npm:" + group + ":" + info.package.key + ":" + req.key();
                    placeholder.graph_group = group;
                    placeholder.ecosystem = "npm";
                    placeholder.name = req.key();
                    if (req.value().is_string()) {
                        placeholder.version_constraint = safe_constraint(req.value().get<std::string>());
                    }
                    placeholder.resolution = DependencySbomResolution::unresolved;
                    placeholder.scope = DependencySbomScope::unknown;
                    placeholder.usage = npm_usage(field);
                    placeholder.source_file = std::string(document.relative_path);
                    placeholder.source_locator = locator;
                    target_key = placeholder.key;
                    unresolved_packages.push_back(std::move(placeholder));
                    add_document_finding(
                        parsed, DependencySbomFindingKind::unresolved_dependency,
                        DependencySbomFindingSeverity::warning, document, locator,
                        "A lockfile dependency could not be resolved uniquely to a locked package.");
                }
                info.package.edges.push_back(
                    DraftEdge{target_key, std::string(document.relative_path), locator, resolved});
            }
        }
    }
    for (auto& info : packages) {
        parsed.packages.push_back(std::move(info.package));
    }
    for (auto& package : unresolved_packages) {
        parsed.packages.push_back(std::move(package));
    }
}

[[nodiscard]] const toml::node* toml_child(const toml::node* node, std::string_view key) {
    if (node == nullptr || node->as_table() == nullptr) {
        return nullptr;
    }
    return node->as_table()->get(std::string(key));
}

[[nodiscard]] std::optional<std::string> toml_safe_string(const toml::node* node,
                                                          std::size_t maximum = 512U) {
    if (node == nullptr) {
        return std::nullopt;
    }
    const auto value = node->value<std::string>();
    if (!value.has_value() || !safe_identifier(*value, maximum)) {
        return std::nullopt;
    }
    return value;
}

[[nodiscard]] std::optional<std::string> toml_safe_version(const toml::node* node) {
    if (node == nullptr) {
        return std::nullopt;
    }
    const auto value = node->value<std::string>();
    return value.has_value() ? safe_version(*value) : std::nullopt;
}

[[nodiscard]] std::optional<std::string> toml_constraint(const toml::node* node) {
    if (node == nullptr) {
        return std::nullopt;
    }
    const auto value = node->value<std::string>();
    return value.has_value() ? safe_constraint(*value) : std::nullopt;
}

struct CargoDependencySpec {
    std::string package_name;
    std::optional<std::string> constraint;
    DependencySbomUsage usage{DependencySbomUsage::required};
    std::string locator;
};

void read_cargo_dependency_table(const toml::node* dependencies, std::string_view group,
                                 DependencySbomUsage usage, const DependencySbomDocument& document,
                                 std::string_view locator_prefix, const toml::table* workspace_dependencies,
                                 std::vector<ManifestDependency>& output, std::stop_token cancellation) {
    const auto* table = dependencies == nullptr ? nullptr : dependencies->as_table();
    if (table == nullptr) {
        return;
    }
    std::size_t visited = 0U;
    for (const auto& [key, value] : *table) {
        if ((visited++ & 0x3FFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const std::string alias{key.str()};
        if (!safe_package_name(alias, "cargo")) {
            continue;
        }
        const auto dependency_locator = pointer_child(locator_prefix, alias);
        std::string name = alias;
        std::optional<std::string> constraint;
        auto actual_usage = usage;
        bool inherits_workspace = false;
        if (const auto string_value = value.value<std::string>(); string_value.has_value()) {
            constraint = safe_constraint(*string_value);
        } else if (const auto* dependency_table = value.as_table()) {
            if (const auto* package = dependency_table->get("package")) {
                if (const auto package_name = toml_safe_string(package); package_name.has_value()) {
                    name = *package_name;
                }
            }
            constraint = toml_constraint(dependency_table->get("version"));
            if (const auto* optional = dependency_table->get("optional")) {
                if (const auto value_bool = optional->value<bool>(); value_bool.has_value() && *value_bool) {
                    actual_usage = DependencySbomUsage::optional;
                }
            }
            if (const auto* workspace = dependency_table->get("workspace")) {
                const auto value_bool = workspace->value<bool>();
                inherits_workspace = value_bool.has_value() && *value_bool;
            }
        } else {
            continue;
        }

        if (inherits_workspace && workspace_dependencies != nullptr) {
            const auto* inherited = workspace_dependencies->get(alias);
            if (const auto* inherited_table = inherited == nullptr ? nullptr : inherited->as_table()) {
                if (const auto* package = inherited_table->get("package")) {
                    if (const auto package_name = toml_safe_string(package); package_name.has_value()) {
                        name = *package_name;
                    }
                }
                if (!constraint.has_value()) {
                    constraint = toml_constraint(inherited_table->get("version"));
                }
            } else if (inherited != nullptr && !constraint.has_value()) {
                const auto inherited_value = inherited->value<std::string>();
                if (inherited_value.has_value()) {
                    constraint = safe_constraint(*inherited_value);
                }
            }
        }

        if (!safe_package_name(name, "cargo")) {
            continue;
        }
        output.push_back(ManifestDependency{std::string(group),
                                            "cargo",
                                            std::move(name),
                                            std::move(constraint),
                                            actual_usage,
                                            std::string(document.relative_path),
                                            dependency_locator,
                                            {}});
    }
}

void parse_cargo_manifest(const toml::table& root, const DependencySbomDocument& document,
                          ParsedInput& parsed, std::stop_token cancellation) {
    const auto group = parent_directory(document.relative_path);
    const auto* package = root.get("package");
    if (package != nullptr && package->as_table() != nullptr) {
        ProjectDraft project{group,
                             toml_safe_string(toml_child(package, "name")).value_or("project"),
                             toml_safe_version(toml_child(package, "version")),
                             {},
                             false,
                             std::string(document.relative_path),
                             "/package"};
        if (const auto* license = toml_child(package, "license")) {
            const auto declaration = parse_license_declaration(*license);
            project.license_expression = declaration.expression;
            project.license_invalid = declaration.invalid_or_unrecognized;
            project.license_source_file = std::string(document.relative_path);
            project.license_source_locator = "/package/license";
        }
        parsed.projects.push_back(std::move(project));
    }

    const auto* workspace = root.get("workspace");
    const auto* workspace_dependencies = toml_child(workspace, "dependencies");
    const auto* workspace_dependency_table =
        workspace_dependencies == nullptr ? nullptr : workspace_dependencies->as_table();
    for (const auto& [field, usage] : std::array<std::pair<std::string_view, DependencySbomUsage>, 3>{
             std::pair{"dependencies", DependencySbomUsage::required},
             std::pair{"dev-dependencies", DependencySbomUsage::development},
             std::pair{"build-dependencies", DependencySbomUsage::development}}) {
        read_cargo_dependency_table(root.get(std::string(field)), group, usage, document,
                                    "/" + std::string(field), workspace_dependency_table,
                                    parsed.manifest_dependencies, cancellation);
    }

    if (const auto* targets = root.get("target"); targets != nullptr && targets->as_table() != nullptr) {
        for (const auto& [target, target_node] : *targets->as_table()) {
            const std::string target_name{target.str()};
            for (const auto& [field, usage] : std::array<std::pair<std::string_view, DependencySbomUsage>, 3>{
                     std::pair{"dependencies", DependencySbomUsage::required},
                     std::pair{"dev-dependencies", DependencySbomUsage::development},
                     std::pair{"build-dependencies", DependencySbomUsage::development}}) {
                const auto locator = pointer_child(pointer_child("/target", target_name), field);
                read_cargo_dependency_table(toml_child(&target_node, field), group, usage, document, locator,
                                            workspace_dependency_table, parsed.manifest_dependencies,
                                            cancellation);
            }
        }
    }
}

struct CargoDependencyReference {
    std::string name;
    std::optional<std::string> version;
    std::optional<std::string> source;
};

[[nodiscard]] std::optional<CargoDependencyReference>
parse_cargo_dependency_reference(std::string_view text) {
    if (text.empty() || text.size() > 4'096U) {
        return std::nullopt;
    }
    const auto first_space = text.find(' ');
    const auto name = text.substr(0U, first_space);
    if (!safe_package_name(name, "cargo")) {
        return std::nullopt;
    }
    CargoDependencyReference reference{std::string(name), {}, {}};
    if (first_space == std::string_view::npos) {
        return reference;
    }
    auto remainder = text.substr(first_space + 1U);
    while (!remainder.empty() && remainder.front() == ' ') {
        remainder.remove_prefix(1U);
    }
    const auto second_space = remainder.find(' ');
    const auto candidate_version = remainder.substr(0U, second_space);
    if (!candidate_version.empty() && candidate_version.front() != '(') {
        reference.version = safe_version(candidate_version);
    }
    if (second_space != std::string_view::npos) {
        auto source_text = remainder.substr(second_space + 1U);
        while (!source_text.empty() && source_text.front() == ' ') {
            source_text.remove_prefix(1U);
        }
        if (source_text.size() >= 2U && source_text.front() == '(' && source_text.back() == ')') {
            reference.source = std::string(source_text.substr(1U, source_text.size() - 2U));
        }
    } else if (!candidate_version.empty() && candidate_version.front() == '(' &&
               candidate_version.back() == ')') {
        reference.source = std::string(candidate_version.substr(1U, candidate_version.size() - 2U));
    }
    return reference;
}

void parse_cargo_lock(const toml::table& root, const DependencySbomDocument& document, ParsedInput& parsed,
                      std::stop_token cancellation) {
    const auto group = parent_directory(document.relative_path);
    const auto* package_array_node = root.get("package");
    const auto* package_array = package_array_node == nullptr ? nullptr : package_array_node->as_array();
    if (package_array == nullptr) {
        add_document_finding(parsed, DependencySbomFindingKind::malformed_document,
                             DependencySbomFindingSeverity::error, document, "/package",
                             "Cargo.lock does not contain the required package array.");
        return;
    }
    struct CargoPackageInfo {
        PackageDraft package;
        std::optional<std::string> source;
        const toml::array* dependency_array{};
    };
    struct CargoCandidateBucket {
        CargoPackageInfo* unique_candidate{};
        std::size_t count{};

        void add(CargoPackageInfo* package) noexcept {
            if (count == 0U) {
                unique_candidate = package;
                count = 1U;
            } else {
                unique_candidate = nullptr;
                count = 2U;
            }
        }
    };
    std::vector<CargoPackageInfo> packages;
    std::size_t index = 0U;
    for (const auto& node : *package_array) {
        if ((index & 0x3FFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const auto locator = pointer_child("/package", std::to_string(index));
        const auto* package = node.as_table();
        if (package == nullptr) {
            ++index;
            continue;
        }
        const auto name = toml_safe_string(package->get("name"));
        const auto version = toml_safe_version(package->get("version"));
        if (!name.has_value() || !safe_package_name(*name, "cargo")) {
            ++index;
            continue;
        }
        const auto source_value = package->get("source");
        const auto source_text =
            source_value == nullptr ? std::optional<std::string>{} : source_value->value<std::string>();
        PackageDraft draft;
        draft.key = "cargo:" + group + ":" + std::to_string(index) + ":" + *name +
                    (version.has_value() ? "@" + *version : "");
        draft.graph_group = group;
        draft.ecosystem = "cargo";
        draft.name = *name;
        draft.version = version;
        draft.install_path = std::to_string(index);
        draft.resolution = version.has_value() ? DependencySbomResolution::lockfile_resolved
                                               : DependencySbomResolution::unresolved;
        draft.source_file = std::string(document.relative_path);
        draft.source_locator = locator;
        if (const auto* license = package->get("license")) {
            const auto declaration = parse_license_declaration(*license);
            draft.license_expression = declaration.expression;
            draft.license_invalid = declaration.invalid_or_unrecognized;
            draft.license_source_file = std::string(document.relative_path);
            draft.license_source_locator = pointer_child(locator, "license");
        }
        const auto* dependencies = package->get("dependencies");
        const auto* dependency_array = dependencies == nullptr ? nullptr : dependencies->as_array();
        packages.push_back(CargoPackageInfo{std::move(draft), source_text, dependency_array});
        ++index;
    }

    using NameKey = std::string_view;
    using NameVersionKey = std::pair<std::string_view, std::string_view>;
    using NameSourceKey = std::pair<std::string_view, std::string_view>;
    using ExactKey = std::tuple<std::string_view, std::string_view, std::string_view>;
    std::map<NameKey, CargoCandidateBucket, std::less<>> by_name;
    std::map<NameVersionKey, CargoCandidateBucket> by_name_version;
    std::map<NameSourceKey, CargoCandidateBucket> by_name_source;
    std::map<ExactKey, CargoCandidateBucket> by_exact;
    for (auto& package : packages) {
        if ((static_cast<std::size_t>(&package - packages.data()) & 0x3FFU) == 0U &&
            cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const std::string_view name = package.package.name;
        const std::optional<std::string_view> version =
            package.package.version.has_value() ? std::optional<std::string_view>(*package.package.version)
                                                : std::nullopt;
        const std::optional<std::string_view> source =
            package.source.has_value() ? std::optional<std::string_view>(*package.source) : std::nullopt;
        by_name[name].add(&package);
        if (version.has_value()) {
            by_name_version[{name, *version}].add(&package);
        }
        if (source.has_value()) {
            by_name_source[{name, *source}].add(&package);
            if (version.has_value()) {
                by_exact[{name, *version, *source}].add(&package);
            }
        }
    }
    const auto find_candidates =
        [&](const CargoDependencyReference& reference) -> const CargoCandidateBucket* {
        const std::string_view name = reference.name;
        const std::optional<std::string_view> version =
            reference.version.has_value() ? std::optional<std::string_view>(*reference.version)
                                          : std::nullopt;
        const std::optional<std::string_view> source =
            reference.source.has_value() ? std::optional<std::string_view>(*reference.source) : std::nullopt;
        if (version.has_value() && source.has_value()) {
            const auto found = by_exact.find({name, *version, *source});
            return found == by_exact.end() ? nullptr : &found->second;
        }
        if (version.has_value()) {
            const auto found = by_name_version.find({name, *version});
            return found == by_name_version.end() ? nullptr : &found->second;
        }
        if (source.has_value()) {
            const auto found = by_name_source.find({name, *source});
            return found == by_name_source.end() ? nullptr : &found->second;
        }
        const auto found = by_name.find(name);
        return found == by_name.end() ? nullptr : &found->second;
    };

    // A source-less package referenced by another lockfile package is a local path dependency.
    // Unreferenced source-less records are workspace roots and become direct manifest declarations.
    std::vector<bool> referenced(packages.size(), false);
    for (std::size_t package_index = 0U; package_index < packages.size(); ++package_index) {
        if ((package_index & 0x3FFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const auto* dependencies = packages[package_index].dependency_array;
        if (dependencies == nullptr) {
            continue;
        }
        for (const auto& dependency_node : *dependencies) {
            const auto dependency_text = dependency_node.value<std::string>();
            if (dependency_text.has_value()) {
                const auto reference = parse_cargo_dependency_reference(*dependency_text);
                if (reference.has_value()) {
                    const auto* candidates = find_candidates(*reference);
                    if (candidates != nullptr && candidates->count == 1U &&
                        candidates->unique_candidate != nullptr) {
                        const auto target_index =
                            static_cast<std::size_t>(candidates->unique_candidate - packages.data());
                        referenced[target_index] = true;
                    }
                }
            }
        }
    }

    std::vector<bool> is_project_root(packages.size(), false);
    for (std::size_t package_index = 0U; package_index < packages.size(); ++package_index) {
        const auto& info = packages[package_index];
        if (!info.source.has_value() && !referenced[package_index]) {
            is_project_root[package_index] = true;
            ProjectDraft project{group,
                                 info.package.name,
                                 info.package.version,
                                 info.package.license_expression,
                                 info.package.license_invalid,
                                 std::string(document.relative_path),
                                 info.package.source_locator};
            project.license_source_file = info.package.license_source_file;
            project.license_source_locator = info.package.license_source_locator;
            parsed.projects.push_back(std::move(project));
        }
    }

    std::vector<PackageDraft> unresolved_packages;
    for (std::size_t package_index = 0U; package_index < packages.size(); ++package_index) {
        if ((package_index & 0x3FFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        auto& info = packages[package_index];
        if (info.dependency_array == nullptr) {
            continue;
        }
        std::size_t dependency_index = 0U;
        for (const auto& dependency_node : *info.dependency_array) {
            if ((dependency_index & 0x3FFU) == 0U && cancellation.stop_requested()) {
                throw Cancelled{};
            }
            const auto dependency_text = dependency_node.value<std::string>();
            if (!dependency_text.has_value()) {
                ++dependency_index;
                continue;
            }
            const auto reference = parse_cargo_dependency_reference(*dependency_text);
            if (!reference.has_value()) {
                ++dependency_index;
                continue;
            }
            const auto locator = pointer_child(pointer_child(info.package.source_locator, "dependencies"),
                                               std::to_string(dependency_index));
            if (is_project_root[package_index]) {
                parsed.manifest_dependencies.push_back(ManifestDependency{group,
                                                                          "cargo",
                                                                          reference->name,
                                                                          reference->version,
                                                                          DependencySbomUsage::required,
                                                                          std::string(document.relative_path),
                                                                          locator,
                                                                          {},
                                                                          true});
                ++dependency_index;
                continue;
            }
            const auto* candidates = find_candidates(*reference);
            const bool resolved =
                candidates != nullptr && candidates->count == 1U && candidates->unique_candidate != nullptr;
            std::string target_key;
            if (resolved) {
                target_key = candidates->unique_candidate->package.key;
            } else {
                PackageDraft placeholder;
                placeholder.key = "placeholder:cargo:" + group + ":" + info.package.key + ":" +
                                  std::to_string(dependency_index);
                placeholder.graph_group = group;
                placeholder.ecosystem = "cargo";
                placeholder.name = reference->name;
                placeholder.version = reference->version;
                placeholder.resolution = DependencySbomResolution::unresolved;
                placeholder.scope = DependencySbomScope::unknown;
                placeholder.source_file = std::string(document.relative_path);
                placeholder.source_locator = locator;
                target_key = placeholder.key;
                unresolved_packages.push_back(std::move(placeholder));
                add_document_finding(
                    parsed, DependencySbomFindingKind::unresolved_dependency,
                    DependencySbomFindingSeverity::warning, document, locator,
                    "A Cargo lockfile dependency could not be resolved uniquely to a package record.");
            }
            info.package.edges.push_back(
                DraftEdge{target_key, std::string(document.relative_path), locator, resolved});
            ++dependency_index;
        }
    }

    for (std::size_t package_index = 0U; package_index < packages.size(); ++package_index) {
        if (is_project_root[package_index]) {
            continue;
        }
        parsed.packages.push_back(std::move(packages[package_index].package));
    }
    for (auto& package : unresolved_packages) {
        parsed.packages.push_back(std::move(package));
    }
}

void parse_vcpkg_manifest(const Json& root, const DependencySbomDocument& document, ParsedInput& parsed,
                          std::stop_token cancellation) {
    const auto group = parent_directory(document.relative_path);
    ProjectDraft project{group, "project", {}, {}, false, std::string(document.relative_path), ""};
    if (const auto name = json_safe_string(json_member(root, "name"));
        name.has_value() && safe_package_name(*name, "vcpkg")) {
        project.name = *name;
    }
    for (const auto version_field : {"version", "version-string", "version-semver", "version-date"}) {
        if (const auto version = json_safe_version(json_member(root, version_field)); version.has_value()) {
            project.version = version;
            break;
        }
    }
    if (const auto* license = json_member(root, "license")) {
        const auto declaration = parse_license_declaration(*license);
        project.license_expression = declaration.expression;
        project.license_invalid = declaration.invalid_or_unrecognized;
        project.license_source_file = std::string(document.relative_path);
        project.license_source_locator = "/license";
    }
    parsed.projects.push_back(std::move(project));

    const auto* dependencies = json_member(root, "dependencies");
    if (dependencies == nullptr || !dependencies->is_array()) {
        return;
    }
    for (std::size_t index = 0U; index < dependencies->size(); ++index) {
        if ((index & 0x3FFU) == 0U && cancellation.stop_requested()) {
            throw Cancelled{};
        }
        const auto& dependency = (*dependencies)[index];
        const auto locator = pointer_child("/dependencies", std::to_string(index));
        std::optional<std::string> name;
        std::optional<std::string> constraint;
        if (dependency.is_string()) {
            name = json_safe_string(&dependency);
            if (name.has_value() && !safe_package_name(*name, "vcpkg")) {
                name.reset();
            }
        } else if (dependency.is_object()) {
            name = json_safe_string(json_member(dependency, "name"));
            if (name.has_value() && !safe_package_name(*name, "vcpkg")) {
                name.reset();
            }
            constraint = json_safe_string(json_member(dependency, "version>="), 256U);
            if (constraint.has_value()) {
                constraint = safe_constraint(*constraint);
            }
        }
        if (!name.has_value()) {
            add_document_finding(parsed, DependencySbomFindingKind::malformed_document,
                                 DependencySbomFindingSeverity::warning, document, locator,
                                 "A vcpkg dependency entry has no supported package name.");
            continue;
        }
        parsed.manifest_dependencies.push_back(ManifestDependency{group,
                                                                  "vcpkg",
                                                                  *name,
                                                                  std::move(constraint),
                                                                  DependencySbomUsage::required,
                                                                  std::string(document.relative_path),
                                                                  locator,
                                                                  {}});
    }
}

[[nodiscard]] std::string lower_ascii(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (const char value : text) {
        result.push_back(value >= 'A' && value <= 'Z' ? static_cast<char>(value + ('a' - 'A')) : value);
    }
    return result;
}

[[nodiscard]] bool duplicate_toml_error(const toml::parse_error& error) {
    const auto description = lower_ascii(error.description());
    return description.find("duplicate") != std::string::npos ||
           description.find("already defined") != std::string::npos ||
           description.find("already exists") != std::string::npos ||
           description.find("previously defined") != std::string::npos;
}

void parse_document(const DependencySbomDocument& document, ParsedInput& parsed, std::size_t& node_budget,
                    std::stop_token cancellation) {
    if (cancellation.stop_requested()) {
        throw Cancelled{};
    }
    if (document.format == DependencySbomFormat::cargo_manifest ||
        document.format == DependencySbomFormat::cargo_lock) {
        std::optional<toml::table> parsed_toml;
        try {
            parsed_toml = toml::parse(std::string(document.contents));
        } catch (const toml::parse_error& error) {
            const auto kind = duplicate_toml_error(error) ? DependencySbomFindingKind::duplicate_key
                                                          : DependencySbomFindingKind::malformed_document;
            add_document_finding(parsed, kind, DependencySbomFindingSeverity::error, document, "",
                                 kind == DependencySbomFindingKind::duplicate_key
                                     ? "The TOML document contains a duplicate key and was not inspected."
                                     : "The TOML document is malformed and was not inspected.");
            return;
        }
        const auto& toml_document = *parsed_toml;
        const auto nodes = check_toml_tree(toml_document, cancellation);
        if (nodes > kDependencySbomMaximumNodes - std::min(kDependencySbomMaximumNodes, node_budget)) {
            throw ResourceLimit{};
        }
        node_budget += nodes;
        if (document.format == DependencySbomFormat::cargo_manifest) {
            parse_cargo_manifest(toml_document, document, parsed, cancellation);
        } else {
            parse_cargo_lock(toml_document, document, parsed, cancellation);
        }
        return;
    }
    try {
        const auto json = parse_json_document(document.contents, cancellation, node_budget);
        if (!json.is_object()) {
            add_document_finding(parsed, DependencySbomFindingKind::malformed_document,
                                 DependencySbomFindingSeverity::error, document, "",
                                 "The JSON document root must be an object.");
            return;
        }
        switch (document.format) {
        case DependencySbomFormat::npm_package_json:
            parse_package_json(json, document, parsed, cancellation);
            break;
        case DependencySbomFormat::npm_package_lock:
            parse_npm_package_lock(json, document, parsed, cancellation);
            break;
        case DependencySbomFormat::vcpkg_manifest:
            parse_vcpkg_manifest(json, document, parsed, cancellation);
            break;
        case DependencySbomFormat::cargo_manifest:
        case DependencySbomFormat::cargo_lock:
            break;
        }
    } catch (const DuplicateJsonKey&) {
        add_document_finding(parsed, DependencySbomFindingKind::duplicate_key,
                             DependencySbomFindingSeverity::error, document, "",
                             "The JSON document contains a duplicate object key and was not inspected.");
    } catch (const Json::parse_error&) {
        add_document_finding(parsed, DependencySbomFindingKind::malformed_document,
                             DependencySbomFindingSeverity::error, document, "",
                             "The JSON document is malformed and was not inspected.");
    }
}

[[nodiscard]] std::string lower_hex(std::uint32_t value) {
    constexpr char digits[] = "0123456789abcdef";
    std::string output(8U, '0');
    for (std::size_t index = 0U; index < 8U; ++index) {
        const auto shift = static_cast<unsigned int>((7U - index) * 4U);
        output[index] = digits[(value >> shift) & 0x0FU];
    }
    return output;
}

[[nodiscard]] std::string sha256_hex(std::string_view input) {
    constexpr std::array<std::uint32_t, 64> constants{
        0x428A2F98U, 0x71374491U, 0xB5C0FBCFU, 0xE9B5DBA5U, 0x3956C25BU, 0x59F111F1U, 0x923F82A4U,
        0xAB1C5ED5U, 0xD807AA98U, 0x12835B01U, 0x243185BEU, 0x550C7DC3U, 0x72BE5D74U, 0x80DEB1FEU,
        0x9BDC06A7U, 0xC19BF174U, 0xE49B69C1U, 0xEFBE4786U, 0x0FC19DC6U, 0x240CA1CCU, 0x2DE92C6FU,
        0x4A7484AAU, 0x5CB0A9DCU, 0x76F988DAU, 0x983E5152U, 0xA831C66DU, 0xB00327C8U, 0xBF597FC7U,
        0xC6E00BF3U, 0xD5A79147U, 0x06CA6351U, 0x14292967U, 0x27B70A85U, 0x2E1B2138U, 0x4D2C6DFCU,
        0x53380D13U, 0x650A7354U, 0x766A0ABBU, 0x81C2C92EU, 0x92722C85U, 0xA2BFE8A1U, 0xA81A664BU,
        0xC24B8B70U, 0xC76C51A3U, 0xD192E819U, 0xD6990624U, 0xF40E3585U, 0x106AA070U, 0x19A4C116U,
        0x1E376C08U, 0x2748774CU, 0x34B0BCB5U, 0x391C0CB3U, 0x4ED8AA4AU, 0x5B9CCA4FU, 0x682E6FF3U,
        0x748F82EEU, 0x78A5636FU, 0x84C87814U, 0x8CC70208U, 0x90BEFFFAU, 0xA4506CEBU, 0xBEF9A3F7U,
        0xC67178F2U};
    std::array<std::uint32_t, 8> state{0x6A09E667U, 0xBB67AE85U, 0x3C6EF372U, 0xA54FF53AU,
                                       0x510E527FU, 0x9B05688CU, 0x1F83D9ABU, 0x5BE0CD19U};
    std::vector<std::uint8_t> bytes;
    bytes.reserve(input.size() + 72U);
    for (const char value : input) {
        bytes.push_back(static_cast<std::uint8_t>(static_cast<unsigned char>(value)));
    }
    const auto bit_length = static_cast<std::uint64_t>(input.size()) * 8U;
    bytes.push_back(0x80U);
    while ((bytes.size() % 64U) != 56U) {
        bytes.push_back(0U);
    }
    for (int shift = 56; shift >= 0; shift -= 8) {
        bytes.push_back(static_cast<std::uint8_t>((bit_length >> static_cast<unsigned int>(shift)) & 0xFFU));
    }
    for (std::size_t offset = 0U; offset < bytes.size(); offset += 64U) {
        std::array<std::uint32_t, 64> schedule{};
        for (std::size_t word = 0U; word < 16U; ++word) {
            const auto base = offset + word * 4U;
            schedule[word] = (static_cast<std::uint32_t>(bytes[base]) << 24U) |
                             (static_cast<std::uint32_t>(bytes[base + 1U]) << 16U) |
                             (static_cast<std::uint32_t>(bytes[base + 2U]) << 8U) |
                             static_cast<std::uint32_t>(bytes[base + 3U]);
        }
        for (std::size_t word = 16U; word < 64U; ++word) {
            const auto a = schedule[word - 15U];
            const auto b = schedule[word - 2U];
            const auto sigma0 = std::rotr(a, 7) ^ std::rotr(a, 18) ^ (a >> 3U);
            const auto sigma1 = std::rotr(b, 17) ^ std::rotr(b, 19) ^ (b >> 10U);
            schedule[word] = schedule[word - 16U] + sigma0 + schedule[word - 7U] + sigma1;
        }
        auto a = state[0];
        auto b = state[1];
        auto c = state[2];
        auto d = state[3];
        auto e = state[4];
        auto f = state[5];
        auto g = state[6];
        auto h = state[7];
        for (std::size_t round = 0U; round < 64U; ++round) {
            const auto sum1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
            const auto choice = (e & f) ^ (~e & g);
            const auto first = h + sum1 + choice + constants[round] + schedule[round];
            const auto sum0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
            const auto majority = (a & b) ^ (a & c) ^ (b & c);
            const auto second = sum0 + majority;
            h = g;
            g = f;
            f = e;
            e = d + first;
            d = c;
            c = b;
            b = a;
            a = first + second;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    }
    std::string output;
    output.reserve(64U);
    for (const auto word : state) {
        output += lower_hex(word);
    }
    return output;
}

[[nodiscard]] std::string report_signature(const DependencySbomReport& report) {
    Json signature = Json::object();
    signature["project"] = Json{{"name", report.project_name},
                                {"version", report.project_version.value_or("")},
                                {"license", report.project_license_expression.value_or("")}};
    signature["components"] = Json::array();
    for (const auto& component : report.components) {
        signature["components"].push_back(Json{{"id", component.id},
                                               {"type", component.ecosystem},
                                               {"name", component.name},
                                               {"version", component.version.value_or("")},
                                               {"constraint", component.version_constraint.value_or("")},
                                               {"license", component.license_expression.value_or("")}});
    }
    signature["relationships"] = Json::array();
    for (const auto& relationship : report.relationships) {
        signature["relationships"].push_back(Json{
            {"from", relationship.from_id}, {"to", relationship.to_id}, {"resolved", relationship.resolved}});
    }
    return signature.dump();
}

[[nodiscard]] std::string spdx_id(std::string_view component_id) {
    return component_id == "root" ? "SPDXRef-Root" : "SPDXRef-" + std::string(component_id);
}

[[nodiscard]] bool valid_created_timestamp(std::string_view timestamp) noexcept {
    if (timestamp.size() != 20U || timestamp[4] != '-' || timestamp[7] != '-' || timestamp[10] != 'T' ||
        timestamp[13] != ':' || timestamp[16] != ':' || timestamp[19] != 'Z') {
        return false;
    }
    for (std::size_t index = 0U; index < timestamp.size(); ++index) {
        if (index == 4U || index == 7U || index == 10U || index == 13U || index == 16U || index == 19U) {
            continue;
        }
        if (timestamp[index] < '0' || timestamp[index] > '9') {
            return false;
        }
    }
    const auto parse_pair = [timestamp](std::size_t offset) {
        return static_cast<unsigned int>(timestamp[offset] - '0') * 10U +
               static_cast<unsigned int>(timestamp[offset + 1U] - '0');
    };
    const auto year = static_cast<unsigned int>(timestamp[0] - '0') * 1'000U +
                      static_cast<unsigned int>(timestamp[1] - '0') * 100U +
                      static_cast<unsigned int>(timestamp[2] - '0') * 10U +
                      static_cast<unsigned int>(timestamp[3] - '0');
    const auto month = parse_pair(5U);
    const auto day = parse_pair(8U);
    const auto hour = parse_pair(11U);
    const auto minute = parse_pair(14U);
    const auto second = parse_pair(17U);
    if (year == 0U || month == 0U || month > 12U || hour > 23U || minute > 59U || second > 59U) {
        return false;
    }
    constexpr std::array<unsigned int, 12U> days_per_month{31U, 28U, 31U, 30U, 31U, 30U,
                                                           31U, 31U, 30U, 31U, 30U, 31U};
    const bool leap_year = year % 4U == 0U && (year % 100U != 0U || year % 400U == 0U);
    const auto maximum_day = days_per_month[month - 1U] + (month == 2U && leap_year ? 1U : 0U);
    return day >= 1U && day <= maximum_day;
}

[[nodiscard]] std::size_t estimated_report_bytes(const DependencySbomReport& report) noexcept {
    std::size_t bytes = report.project_name.size() + report.project_version.value_or("").size() + 256U;
    for (const auto& component : report.components) {
        bytes += component.id.size() + component.ecosystem.size() + component.name.size() +
                 component.version.value_or("").size() + component.version_constraint.value_or("").size() +
                 component.purl.value_or("").size() + component.source_file.size() +
                 component.source_locator.size() + component.license_expression.value_or("").size() +
                 component.license_source_file.value_or("").size() +
                 component.license_source_locator.value_or("").size() + 256U;
    }
    for (const auto& relationship : report.relationships) {
        bytes += relationship.from_id.size() + relationship.to_id.size() + relationship.source_file.size() +
                 relationship.source_locator.size() + 128U;
    }
    for (const auto& finding : report.findings) {
        bytes += finding.source_file.size() + finding.source_locator.size() + finding.component_id.size() +
                 finding.related_component_id.size() + finding.message.size() + 128U;
    }
    for (const auto& license : report.license_inventory) {
        bytes += license.expression.size() + 64U;
    }
    return bytes;
}

[[nodiscard]] bool add_export_text_size(std::size_t& estimate, std::string_view text) noexcept {
    constexpr std::size_t maximum_field_bytes = 4'096U;
    if (text.size() > maximum_field_bytes || !valid_utf8(text)) {
        return false;
    }
    for (const unsigned char byte : text) {
        const std::size_t escaped_size = byte == '"' || byte == '\\' || byte == '\b' || byte == '\f' ||
                                                 byte == '\n' || byte == '\r' || byte == '\t'
                                             ? 2U
                                         : byte < 0x20U ? 6U
                                                        : 1U;
        if (escaped_size >
            kDependencySbomMaximumResultBytes - std::min(estimate, kDependencySbomMaximumResultBytes)) {
            return false;
        }
        estimate += escaped_size;
    }
    if (estimate > kDependencySbomMaximumResultBytes - 2U) {
        return false;
    }
    estimate += 2U;
    return true;
}

[[nodiscard]] bool bounded_export_estimate(const DependencySbomReport& report) noexcept {
    constexpr std::size_t component_structure_estimate = 1'024U;
    constexpr std::size_t relationship_structure_estimate = 256U;
    std::size_t estimate = 4'096U;
    const auto reserve_structure = [&estimate](std::size_t bytes) {
        if (bytes >
            kDependencySbomMaximumResultBytes - std::min(estimate, kDependencySbomMaximumResultBytes)) {
            return false;
        }
        estimate += bytes;
        return true;
    };
    const auto add_optional = [&estimate](const std::optional<std::string>& value) {
        return !value.has_value() || add_export_text_size(estimate, *value);
    };
    if (!add_export_text_size(estimate, report.project_name) || !add_optional(report.project_version) ||
        !add_optional(report.project_license_expression) ||
        !add_optional(report.project_license_source_file) ||
        !add_optional(report.project_license_source_locator)) {
        return false;
    }
    for (const auto& component : report.components) {
        if (!reserve_structure(component_structure_estimate) ||
            !add_export_text_size(estimate, component.id) ||
            !add_export_text_size(estimate, component.ecosystem) ||
            !add_export_text_size(estimate, component.name) || !add_optional(component.version) ||
            !add_optional(component.version_constraint) || !add_optional(component.purl) ||
            !add_optional(component.license_expression) ||
            !add_export_text_size(estimate, component.source_file) ||
            !add_export_text_size(estimate, component.source_locator) ||
            !add_optional(component.license_source_file) || !add_optional(component.license_source_locator)) {
            return false;
        }
    }
    for (const auto& relationship : report.relationships) {
        if (!reserve_structure(relationship_structure_estimate) ||
            !add_export_text_size(estimate, relationship.from_id) ||
            !add_export_text_size(estimate, relationship.to_id) ||
            !add_export_text_size(estimate, relationship.source_file) ||
            !add_export_text_size(estimate, relationship.source_locator)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] OperationError cancelled_error() {
    return OperationError{OperationErrorCode::cancelled, "Dependency inventory inspection was cancelled."};
}

[[nodiscard]] OperationError resource_error() {
    return OperationError{OperationErrorCode::invalid_input,
                          "Dependency inventory exceeds a documented processing limit."};
}

} // namespace

OperationResult<DependencySbomReport> audit_dependency_sbom(std::span<const DependencySbomDocument> documents,
                                                            const DependencySbomOptions& options,
                                                            std::stop_token cancellation) {
    if (documents.size() > kDependencySbomMaximumDocuments ||
        options.maximum_components > kDependencySbomMaximumComponents ||
        options.maximum_relationships > kDependencySbomMaximumRelationships ||
        options.maximum_findings > kDependencySbomMaximumFindings ||
        options.maximum_result_bytes > kDependencySbomMaximumResultBytes ||
        options.maximum_result_bytes == 0U) {
        return invalid_input("Dependency audit limits exceed their documented bounds.");
    }
    std::size_t total_input_bytes = 0U;
    std::vector<std::size_t> order(documents.size());
    for (std::size_t index = 0U; index < documents.size(); ++index) {
        const auto& document = documents[index];
        if (!safe_relative_path(document.relative_path)) {
            return invalid_input("Dependency document paths must be safe project-relative paths.");
        }
        if (document.contents.size() > kDependencySbomMaximumDocumentBytes ||
            document.contents.size() >
                kDependencySbomMaximumTotalInputBytes -
                    std::min(kDependencySbomMaximumTotalInputBytes, total_input_bytes)) {
            return invalid_input("Dependency audit input exceeds a documented byte limit.");
        }
        total_input_bytes += document.contents.size();
        order[index] = index;
    }
    std::sort(order.begin(), order.end(), [&documents](std::size_t left, std::size_t right) {
        return std::tie(documents[left].relative_path, documents[left].format) <
               std::tie(documents[right].relative_path, documents[right].format);
    });
    for (std::size_t index = 1U; index < order.size(); ++index) {
        const auto& previous = documents[order[index - 1U]];
        const auto& current = documents[order[index]];
        if (previous.relative_path == current.relative_path && previous.format == current.format) {
            return invalid_input("Dependency document paths and formats must be unique.");
        }
    }

    try {
        if (cancellation.stop_requested()) {
            return cancelled_error();
        }
        ParsedInput parsed;
        std::size_t node_budget = 0U;
        for (const auto index : order) {
            if (cancellation.stop_requested()) {
                return cancelled_error();
            }
            parse_document(documents[index], parsed, node_budget, cancellation);
            if (parsed.packages.size() > kDependencySbomMaximumComponents ||
                parsed.manifest_dependencies.size() > kDependencySbomMaximumRelationships ||
                parsed.findings.size() > kDependencySbomMaximumFindings) {
                throw ResourceLimit{};
            }
        }

        DependencySbomReport report;
        report.documents_inspected = documents.size();
        report.input_bytes = total_input_bytes;
        report.findings_truncated = parsed.findings_truncated;
        report.findings = std::move(parsed.findings);
        for (auto project = parsed.projects.begin(); project != parsed.projects.end(); ++project) {
            if (project->name != "project" && report.project_name == "project") {
                report.project_name = project->name;
            }
            if (!report.project_version.has_value() && project->version.has_value()) {
                report.project_version = project->version;
            }
            if (!report.project_license_expression.has_value() && project->license_expression.has_value()) {
                report.project_license_expression = project->license_expression;
                report.project_license_status = DependencySbomLicenseStatus::declared_spdx_expression;
                report.project_license_source_file = project->license_source_file;
                report.project_license_source_locator = project->license_source_locator;
            } else if (!project->license_expression.has_value() && project->license_invalid &&
                       !report.project_license_source_file.has_value()) {
                report.project_license_status = DependencySbomLicenseStatus::unresolved;
                report.project_license_source_file = project->license_source_file;
                report.project_license_source_locator = project->license_source_locator;
            }
        }

        std::map<std::string, PackageDraft, std::less<>> drafts;
        for (auto& package : parsed.packages) {
            const auto found = drafts.find(package.key);
            if (found == drafts.end()) {
                drafts.emplace(package.key, std::move(package));
            } else {
                auto& existing = found->second;
                if (!existing.license_expression.has_value() && package.license_expression.has_value()) {
                    existing.license_expression = std::move(package.license_expression);
                    existing.license_invalid = false;
                    existing.license_source_file = std::move(package.license_source_file);
                    existing.license_source_locator = std::move(package.license_source_locator);
                }
                if (package.scope == DependencySbomScope::direct) {
                    existing.scope = DependencySbomScope::direct;
                    existing.usage = package.usage;
                }
                existing.edges.insert(existing.edges.end(), std::make_move_iterator(package.edges.begin()),
                                      std::make_move_iterator(package.edges.end()));
            }
        }

        using PackageLookupKey = std::tuple<std::string_view, std::string_view, std::string_view>;
        using VersionLookupKey =
            std::tuple<std::string_view, std::string_view, std::string_view, std::string_view>;
        std::map<PackageLookupKey, CandidateBucket> by_package_name;
        std::map<PackageLookupKey, CandidateBucket> by_install_path;
        std::map<VersionLookupKey, CandidateBucket> by_package_name_and_version;
        std::size_t indexed_packages = 0U;
        for (auto& [key, package] : drafts) {
            static_cast<void>(key);
            if ((indexed_packages++ & 0x3FFU) == 0U && cancellation.stop_requested()) {
                return cancelled_error();
            }
            if (package.resolution != DependencySbomResolution::lockfile_resolved) {
                continue;
            }
            by_package_name[{package.graph_group, package.ecosystem, package.name}].add(&package);
            if (!package.install_path.empty()) {
                by_install_path[{package.graph_group, package.ecosystem, package.install_path}].add(&package);
            }
            if (package.version.has_value()) {
                by_package_name_and_version[{package.graph_group, package.ecosystem, package.name,
                                             *package.version}]
                    .add(&package);
            }
        }

        std::vector<std::pair<std::string, DraftEdge>> root_edges;
        std::set<std::string, std::less<>> missing_manifest_keys;
        for (const auto& dependency : parsed.manifest_dependencies) {
            if (cancellation.stop_requested()) {
                return cancelled_error();
            }
            const bool exact_version = dependency.exact_version_reference &&
                                       dependency.constraint.has_value() &&
                                       dependency.constraint->find_first_of("^~<>*| ") == std::string::npos;
            const CandidateBucket* candidates = nullptr;
            if (!dependency.install_path.empty()) {
                const auto found =
                    by_install_path.find({dependency.group, dependency.ecosystem, dependency.install_path});
                if (found != by_install_path.end()) {
                    candidates = &found->second;
                    if (exact_version && candidates->count == 1U && candidates->unique_candidate != nullptr &&
                        candidates->unique_candidate->version != dependency.constraint) {
                        candidates = nullptr;
                    }
                }
            } else if (exact_version) {
                const auto found = by_package_name_and_version.find(
                    {dependency.group, dependency.ecosystem, dependency.name, *dependency.constraint});
                if (found != by_package_name_and_version.end()) {
                    candidates = &found->second;
                }
            } else {
                const auto found =
                    by_package_name.find({dependency.group, dependency.ecosystem, dependency.name});
                if (found != by_package_name.end()) {
                    candidates = &found->second;
                }
            }
            const std::size_t candidate_count = candidates == nullptr ? 0U : candidates->count;
            PackageDraft* target = candidate_count == 1U ? candidates->unique_candidate : nullptr;
            if (target != nullptr) {
                target->scope = DependencySbomScope::direct;
                target->usage = dependency.usage;
                if (dependency.constraint.has_value()) {
                    target->version_constraint = dependency.constraint;
                }
                root_edges.emplace_back(target->key, DraftEdge{target->key, dependency.source_file,
                                                               dependency.source_locator, true});
                continue;
            }

            std::string missing_key = "manifest:" + dependency.ecosystem + ":" + dependency.group + ":" +
                                      dependency.name + ":" + dependency.install_path + ":" +
                                      dependency.constraint.value_or("");
            auto missing = drafts.find(missing_key);
            if (missing == drafts.end()) {
                PackageDraft declaration;
                declaration.key = missing_key;
                declaration.graph_group = dependency.group;
                declaration.ecosystem = dependency.ecosystem;
                declaration.name = dependency.name;
                declaration.version_constraint = dependency.constraint;
                declaration.install_path = dependency.install_path;
                declaration.resolution = candidate_count == 0U ? DependencySbomResolution::manifest_only
                                                               : DependencySbomResolution::unresolved;
                declaration.scope = DependencySbomScope::direct;
                declaration.usage = dependency.usage;
                declaration.source_file = dependency.source_file;
                declaration.source_locator = dependency.source_locator;
                missing = drafts.emplace(missing_key, std::move(declaration)).first;
            }
            missing->second.scope = DependencySbomScope::direct;
            root_edges.emplace_back(missing_key, DraftEdge{missing_key, dependency.source_file,
                                                           dependency.source_locator, false});
            if (missing_manifest_keys.insert(missing_key).second) {
                if (report.findings.size() < kDependencySbomMaximumFindings) {
                    report.findings.push_back(DependencySbomFinding{
                        DependencySbomFindingKind::unresolved_dependency,
                        DependencySbomFindingSeverity::warning,
                        dependency.source_file,
                        dependency.source_locator,
                        {},
                        {},
                        candidate_count == 0U ? "A direct manifest declaration has no matching locked "
                                                "package; its installed version is unresolved."
                                              : "A direct manifest declaration matches multiple locked "
                                                "packages; the target is unresolved."});
                } else {
                    report.findings_truncated = true;
                }
            }
        }

        std::map<std::string, std::size_t, std::less<>> incoming_count;
        for (const auto& [key, package] : drafts) {
            static_cast<void>(key);
            for (const auto& edge : package.edges) {
                if (edge.resolved) {
                    ++incoming_count[edge.target_key];
                }
            }
        }
        for (auto& [key, package] : drafts) {
            if (package.scope == DependencySbomScope::unknown && incoming_count[key] > 0U) {
                package.scope = DependencySbomScope::transitive;
            }
        }

        std::vector<std::string> component_keys;
        component_keys.reserve(drafts.size());
        for (const auto& [key, package] : drafts) {
            static_cast<void>(package);
            component_keys.push_back(key);
        }
        std::sort(component_keys.begin(), component_keys.end(),
                  [&drafts](const auto& left, const auto& right) {
                      const auto& first = drafts.at(left);
                      const auto& second = drafts.at(right);
                      return std::tie(first.ecosystem, first.name, first.version, first.graph_group,
                                      first.install_path, left) < std::tie(second.ecosystem, second.name,
                                                                           second.version, second.graph_group,
                                                                           second.install_path, right);
                  });
        const auto retained_components = std::min(options.maximum_components, component_keys.size());
        if (retained_components < component_keys.size()) {
            report.components_truncated = true;
            report.result_truncated = true;
            component_keys.resize(retained_components);
        }
        std::map<std::string, std::string, std::less<>> id_by_key;
        for (std::size_t index = 0U; index < component_keys.size(); ++index) {
            id_by_key.emplace(component_keys[index], "component-" + std::to_string(index + 1U));
        }

        std::set<std::string, std::less<>> retained_keys(component_keys.begin(), component_keys.end());
        for (const auto& key : component_keys) {
            const auto& package = drafts.at(key);
            DependencySbomComponent component;
            component.id = id_by_key.at(key);
            component.ecosystem = package.ecosystem;
            component.name = package.name;
            component.version = package.version;
            component.version_constraint = package.version_constraint;
            if (package.ecosystem == "npm" || package.ecosystem == "cargo" || package.ecosystem == "vcpkg") {
                component.purl = make_purl(package.ecosystem, package.name, package.version);
            }
            component.resolution = package.resolution;
            component.scope = package.scope;
            component.usage = package.usage;
            component.license_status = package.license_expression.has_value()
                                           ? DependencySbomLicenseStatus::declared_spdx_expression
                                           : DependencySbomLicenseStatus::unresolved;
            component.license_expression = package.license_expression;
            component.source_file = package.source_file;
            component.source_locator = package.source_locator;
            component.license_source_file = package.license_source_file;
            component.license_source_locator = package.license_source_locator;
            report.components.push_back(std::move(component));
        }

        std::vector<DependencySbomRelationship> relationships;
        for (const auto& [key, package] : drafts) {
            if (!retained_keys.contains(key)) {
                continue;
            }
            for (const auto& edge : package.edges) {
                const auto target = id_by_key.find(edge.target_key);
                if (target == id_by_key.end()) {
                    report.relationships_truncated = true;
                    report.result_truncated = true;
                    continue;
                }
                relationships.push_back(DependencySbomRelationship{
                    id_by_key.at(key), target->second, edge.resolved, edge.source_file, edge.source_locator});
            }
        }
        for (const auto& [target_key, edge] : root_edges) {
            const auto target = id_by_key.find(target_key);
            if (target == id_by_key.end()) {
                report.relationships_truncated = true;
                report.result_truncated = true;
                continue;
            }
            relationships.push_back(DependencySbomRelationship{"root", target->second, edge.resolved,
                                                               edge.source_file, edge.source_locator});
        }
        std::sort(relationships.begin(), relationships.end(), [](const auto& left, const auto& right) {
            return std::tie(left.from_id, left.to_id, left.source_file, left.source_locator, left.resolved) <
                   std::tie(right.from_id, right.to_id, right.source_file, right.source_locator,
                            right.resolved);
        });
        relationships.erase(std::unique(relationships.begin(), relationships.end(),
                                        [](const auto& left, const auto& right) {
                                            return left.from_id == right.from_id &&
                                                   left.to_id == right.to_id &&
                                                   left.source_file == right.source_file &&
                                                   left.source_locator == right.source_locator &&
                                                   left.resolved == right.resolved;
                                        }),
                            relationships.end());
        if (relationships.size() > options.maximum_relationships) {
            relationships.resize(options.maximum_relationships);
            report.relationships_truncated = true;
            report.result_truncated = true;
        }
        report.relationships = std::move(relationships);

        std::map<std::string, std::size_t, std::less<>> license_counts;
        std::optional<LicenseNode> project_license;
        if (report.project_license_expression.has_value()) {
            project_license = LicenseExpressionParser(*report.project_license_expression).parse();
        }
        for (const auto& component : report.components) {
            if (component.license_expression.has_value()) {
                ++license_counts[*component.license_expression];
                if (project_license.has_value()) {
                    const auto dependency_license =
                        LicenseExpressionParser(*component.license_expression).parse();
                    if (dependency_license.has_value() &&
                        license_expressions_may_conflict(*project_license, *dependency_license)) {
                        if (report.findings.size() < kDependencySbomMaximumFindings) {
                            report.findings.push_back(DependencySbomFinding{
                                DependencySbomFindingKind::potential_license_compatibility_conflict,
                                DependencySbomFindingSeverity::warning,
                                component.license_source_file.value_or(component.source_file),
                                component.license_source_locator.value_or(component.source_locator),
                                component.id, "root",
                                "The supplied project and dependency license expressions match a narrow "
                                "potential-compatibility rule; review distribution terms manually."});
                        } else {
                            report.findings_truncated = true;
                        }
                        ++report.potential_compatibility_conflict_count;
                    }
                }
            } else {
                ++report.unresolved_license_count;
                if (report.findings.size() < kDependencySbomMaximumFindings) {
                    report.findings.push_back(DependencySbomFinding{
                        DependencySbomFindingKind::unresolved_license,
                        DependencySbomFindingSeverity::information,
                        component.license_source_file.value_or(component.source_file),
                        component.license_source_locator.value_or(component.source_locator),
                        component.id,
                        {},
                        "No recognized SPDX license expression is available for this component."});
                } else {
                    report.findings_truncated = true;
                }
            }
        }
        for (const auto& [expression, count] : license_counts) {
            report.license_inventory.push_back(DependencySbomLicenseInventoryEntry{expression, count});
        }

        // Preserve parse findings while translating their internal package keys into public component IDs.
        std::set<std::tuple<DependencySbomFindingKind, std::string, std::string, std::string>> seen_findings;
        std::vector<DependencySbomFinding> normalized_findings;
        normalized_findings.reserve(report.findings.size());
        for (auto& finding : report.findings) {
            if (drafts.contains(finding.component_id)) {
                const auto found_id = id_by_key.find(finding.component_id);
                finding.component_id = found_id == id_by_key.end() ? std::string{} : found_id->second;
            }
            const auto signature =
                std::tuple{finding.kind, finding.source_file, finding.source_locator, finding.component_id};
            if (seen_findings.insert(signature).second) {
                normalized_findings.push_back(std::move(finding));
            }
        }
        report.findings = std::move(normalized_findings);
        if (report.findings.size() > options.maximum_findings) {
            report.findings.resize(options.maximum_findings);
            report.findings_truncated = true;
            report.result_truncated = true;
        }

        // Apply the byte budget as a deterministic prefix of sorted components and their graph.
        report.result_bytes = estimated_report_bytes(report);
        if (report.result_bytes > options.maximum_result_bytes) {
            report.result_truncated = true;
            while (!report.components.empty() && report.result_bytes > options.maximum_result_bytes) {
                const auto removed_id = report.components.back().id;
                report.components.pop_back();
                report.relationships.erase(
                    std::remove_if(report.relationships.begin(), report.relationships.end(),
                                   [&removed_id](const auto& edge) {
                                       return edge.from_id == removed_id || edge.to_id == removed_id;
                                   }),
                    report.relationships.end());
                report.result_bytes = estimated_report_bytes(report);
                report.components_truncated = true;
                report.relationships_truncated = true;
            }
            while (!report.findings.empty() && report.result_bytes > options.maximum_result_bytes) {
                report.findings.pop_back();
                report.result_bytes = estimated_report_bytes(report);
                report.findings_truncated = true;
            }
            if (report.result_bytes > options.maximum_result_bytes) {
                return resource_error();
            }
        }
        if (cancellation.stop_requested()) {
            return cancelled_error();
        }
        return report;
    } catch (const Cancelled&) {
        return cancelled_error();
    } catch (const ResourceLimit&) {
        return resource_error();
    } catch (const std::bad_alloc&) {
        return resource_error();
    }
}

OperationResult<std::string> generate_spdx_json(const DependencySbomReport& report,
                                                std::string_view created_utc) {
    if (!valid_created_timestamp(created_utc)) {
        return invalid_input(
            "SPDX creation time must be a valid UTC timestamp in YYYY-MM-DDTHH:MM:SSZ form.");
    }
    if (report.components.size() > kDependencySbomMaximumComponents ||
        report.relationships.size() > kDependencySbomMaximumRelationships ||
        !safe_identifier(report.project_name)) {
        return invalid_input("The dependency report is outside the supported SPDX export bounds.");
    }
    std::set<std::string, std::less<>> known_ids{"root"};
    for (const auto& component : report.components) {
        if (!safe_identifier(component.id) || !safe_identifier(component.name) ||
            !known_ids.insert(component.id).second || component.ecosystem.empty() ||
            (component.license_expression.has_value() &&
             !LicenseExpressionParser(*component.license_expression).parse().has_value())) {
            return invalid_input("The dependency report contains an invalid component for SPDX export.");
        }
    }
    for (const auto& relationship : report.relationships) {
        if (!known_ids.contains(relationship.from_id) || !known_ids.contains(relationship.to_id)) {
            return invalid_input("The dependency report contains a relationship with a missing component.");
        }
    }
    if (!bounded_export_estimate(report)) {
        return resource_error();
    }

    Json document = Json::object();
    document["spdxVersion"] = "SPDX-2.3";
    document["dataLicense"] = "CC0-1.0";
    document["SPDXID"] = "SPDXRef-DOCUMENT";
    document["name"] = report.project_name + " dependency inventory";
    document["documentNamespace"] =
        "https://spdx.org/spdxdocs/nudglet-" + sha256_hex(report_signature(report)) + "-1";
    document["creationInfo"] = Json{{"creators", Json::array({"Tool: Nudglet"})}, {"created", created_utc}};
    document["packages"] = Json::array();
    const auto make_package =
        [](std::string_view id, std::string_view name, const std::optional<std::string>& version,
           const std::optional<std::string>& license, const std::optional<std::string>& purl,
           std::string_view source_file, std::string_view source_locator, bool project) {
            Json package = Json::object();
            package["name"] = name;
            package["SPDXID"] = spdx_id(id);
            if (version.has_value()) {
                package["versionInfo"] = *version;
            }
            package["downloadLocation"] = "NOASSERTION";
            package["filesAnalyzed"] = false;
            package["licenseConcluded"] = "NOASSERTION";
            package["licenseDeclared"] = license.value_or("NOASSERTION");
            package["copyrightText"] = "NOASSERTION";
            if (purl.has_value()) {
                package["externalRefs"] = Json::array({Json{{"referenceCategory", "PACKAGE-MANAGER"},
                                                            {"referenceType", "purl"},
                                                            {"referenceLocator", *purl}}});
            }
            if (!source_file.empty()) {
                package["sourceInfo"] = std::string(source_file) + "#" + std::string(source_locator);
            }
            if (project) {
                package["primaryPackagePurpose"] = "APPLICATION";
            }
            return package;
        };
    document["packages"].push_back(make_package("root", report.project_name, report.project_version,
                                                report.project_license_expression, std::nullopt,
                                                report.project_license_source_file.value_or(""),
                                                report.project_license_source_locator.value_or(""), true));
    for (const auto& component : report.components) {
        document["packages"].push_back(make_package(component.id, component.name, component.version,
                                                    component.license_expression, component.purl,
                                                    component.source_file, component.source_locator, false));
    }
    document["relationships"] = Json::array();
    document["relationships"].push_back(Json{{"spdxElementId", "SPDXRef-DOCUMENT"},
                                             {"relationshipType", "DESCRIBES"},
                                             {"relatedSpdxElement", "SPDXRef-Root"}});
    for (const auto& relationship : report.relationships) {
        document["relationships"].push_back(Json{{"spdxElementId", spdx_id(relationship.from_id)},
                                                 {"relationshipType", "DEPENDS_ON"},
                                                 {"relatedSpdxElement", spdx_id(relationship.to_id)}});
    }
    if (report.components_truncated || report.relationships_truncated || report.findings_truncated ||
        report.result_truncated) {
        document["comment"] = "The dependency inventory was truncated by configured resource limits.";
    }
    const auto output = document.dump(2) + "\n";
    if (output.size() > kDependencySbomMaximumResultBytes) {
        return resource_error();
    }
    return output;
}

OperationResult<std::string> generate_cyclonedx_json(const DependencySbomReport& report) {
    if (report.components.size() > kDependencySbomMaximumComponents ||
        report.relationships.size() > kDependencySbomMaximumRelationships ||
        !safe_identifier(report.project_name)) {
        return invalid_input("The dependency report is outside the supported CycloneDX export bounds.");
    }
    std::set<std::string, std::less<>> known_ids{"root"};
    for (const auto& component : report.components) {
        if (!safe_identifier(component.id) || !safe_identifier(component.name) ||
            !known_ids.insert(component.id).second || component.ecosystem.empty() ||
            (component.license_expression.has_value() &&
             !LicenseExpressionParser(*component.license_expression).parse().has_value())) {
            return invalid_input("The dependency report contains an invalid component for CycloneDX export.");
        }
    }
    for (const auto& relationship : report.relationships) {
        if (!known_ids.contains(relationship.from_id) || !known_ids.contains(relationship.to_id)) {
            return invalid_input("The dependency report contains a relationship with a missing component.");
        }
    }
    if (!bounded_export_estimate(report)) {
        return resource_error();
    }
    Json bom = Json::object();
    bom["bomFormat"] = "CycloneDX";
    bom["specVersion"] = "1.5";
    bom["version"] = 1;
    Json root = Json{{"type", "application"}, {"bom-ref", "root"}, {"name", report.project_name}};
    if (report.project_version.has_value()) {
        root["version"] = *report.project_version;
    }
    if (report.project_license_expression.has_value()) {
        root["licenses"] = Json::array({Json{{"expression", *report.project_license_expression}}});
    } else {
        root["properties"] = Json::array({Json{{"name", "nudglet:license-status"}, {"value", "unresolved"}}});
    }
    bom["metadata"] = Json{{"component", std::move(root)}};
    bom["components"] = Json::array();
    for (const auto& component : report.components) {
        Json value = Json{{"type", "library"}, {"bom-ref", component.id}, {"name", component.name}};
        if (component.version.has_value()) {
            value["version"] = *component.version;
        }
        if (component.purl.has_value()) {
            value["purl"] = *component.purl;
        }
        if (component.license_expression.has_value()) {
            value["licenses"] = Json::array({Json{{"expression", *component.license_expression}}});
        }
        std::string scope = "required";
        if (component.usage == DependencySbomUsage::optional) {
            scope = "optional";
        } else if (component.usage == DependencySbomUsage::development) {
            scope = "excluded";
        }
        value["scope"] = scope;
        Json properties = Json::array();
        properties.push_back(Json{{"name", "nudglet:ecosystem"}, {"value", component.ecosystem}});
        properties.push_back(
            Json{{"name", "nudglet:dependency-scope"}, {"value", std::string(to_string(component.scope))}});
        properties.push_back(
            Json{{"name", "nudglet:resolution"}, {"value", std::string(to_string(component.resolution))}});
        properties.push_back(Json{{"name", "nudglet:license-status"},
                                  {"value", std::string(to_string(component.license_status))}});
        properties.push_back(Json{{"name", "nudglet:source"},
                                  {"value", component.source_file + "#" + component.source_locator}});
        if (component.version_constraint.has_value()) {
            properties.push_back(
                Json{{"name", "nudglet:version-constraint"}, {"value", *component.version_constraint}});
        }
        if (component.license_source_file.has_value()) {
            properties.push_back(Json{{"name", "nudglet:license-source"},
                                      {"value", *component.license_source_file + "#" +
                                                    component.license_source_locator.value_or("")}});
        }
        value["properties"] = std::move(properties);
        bom["components"].push_back(std::move(value));
    }
    std::map<std::string, std::set<std::string, std::less<>>, std::less<>> graph;
    for (const auto& relationship : report.relationships) {
        graph[relationship.from_id].insert(relationship.to_id);
        graph.try_emplace(relationship.to_id);
    }
    if (!graph.contains("root")) {
        graph.emplace("root", std::set<std::string, std::less<>>{});
    }
    bom["dependencies"] = Json::array();
    for (const auto& [from, targets] : graph) {
        Json dependency = Json{{"ref", from}, {"dependsOn", Json::array()}};
        for (const auto& target : targets) {
            dependency["dependsOn"].push_back(target);
        }
        bom["dependencies"].push_back(std::move(dependency));
    }
    if (report.components_truncated || report.relationships_truncated || report.findings_truncated ||
        report.result_truncated) {
        bom["metadata"]["properties"] =
            Json::array({Json{{"name", "nudglet:inventory-truncated"}, {"value", "true"}}});
    }
    const auto output = bom.dump(2) + "\n";
    if (output.size() > kDependencySbomMaximumResultBytes) {
        return resource_error();
    }
    return output;
}

std::string_view to_string(DependencySbomFormat value) noexcept {
    switch (value) {
    case DependencySbomFormat::npm_package_json:
        return "npm_package_json";
    case DependencySbomFormat::npm_package_lock:
        return "npm_package_lock";
    case DependencySbomFormat::cargo_manifest:
        return "cargo_manifest";
    case DependencySbomFormat::cargo_lock:
        return "cargo_lock";
    case DependencySbomFormat::vcpkg_manifest:
        return "vcpkg_manifest";
    }
    return "unknown";
}

std::string_view to_string(DependencySbomLicenseStatus value) noexcept {
    switch (value) {
    case DependencySbomLicenseStatus::declared_spdx_expression:
        return "declared_spdx_expression";
    case DependencySbomLicenseStatus::unresolved:
        return "unresolved";
    }
    return "unknown";
}

std::string_view to_string(DependencySbomResolution value) noexcept {
    switch (value) {
    case DependencySbomResolution::lockfile_resolved:
        return "lockfile_resolved";
    case DependencySbomResolution::manifest_only:
        return "manifest_only";
    case DependencySbomResolution::unresolved:
        return "unresolved";
    }
    return "unknown";
}

std::string_view to_string(DependencySbomScope value) noexcept {
    switch (value) {
    case DependencySbomScope::direct:
        return "direct";
    case DependencySbomScope::transitive:
        return "transitive";
    case DependencySbomScope::unknown:
        return "unknown";
    }
    return "unknown";
}

std::string_view to_string(DependencySbomUsage value) noexcept {
    switch (value) {
    case DependencySbomUsage::required:
        return "required";
    case DependencySbomUsage::optional:
        return "optional";
    case DependencySbomUsage::development:
        return "development";
    case DependencySbomUsage::peer:
        return "peer";
    case DependencySbomUsage::unknown:
        return "unknown";
    }
    return "unknown";
}

std::string_view to_string(DependencySbomFindingKind value) noexcept {
    switch (value) {
    case DependencySbomFindingKind::malformed_document:
        return "malformed_document";
    case DependencySbomFindingKind::duplicate_key:
        return "duplicate_key";
    case DependencySbomFindingKind::unresolved_dependency:
        return "unresolved_dependency";
    case DependencySbomFindingKind::unresolved_license:
        return "unresolved_license";
    case DependencySbomFindingKind::potential_license_compatibility_conflict:
        return "potential_license_compatibility_conflict";
    case DependencySbomFindingKind::unsupported_lockfile_feature:
        return "unsupported_lockfile_feature";
    }
    return "unknown";
}

std::string_view to_string(DependencySbomFindingSeverity value) noexcept {
    switch (value) {
    case DependencySbomFindingSeverity::information:
        return "information";
    case DependencySbomFindingSeverity::warning:
        return "warning";
    case DependencySbomFindingSeverity::error:
        return "error";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
