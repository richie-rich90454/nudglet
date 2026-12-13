// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/email_authentication_analyzer.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

struct HeaderField {
    std::string name;
    std::string value;
    std::size_t line{};
};

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return OperationError{code, std::move(message)};
}

[[nodiscard]] char lower_ascii(char value) noexcept {
    const auto byte = static_cast<unsigned char>(value);
    return byte >= 'A' && byte <= 'Z' ? static_cast<char>(byte + ('a' - 'A')) : value;
}

[[nodiscard]] std::string lower(std::string_view value) {
    std::string result{value};
    std::transform(result.begin(), result.end(), result.begin(), lower_ascii);
    return result;
}

[[nodiscard]] std::string_view trim(std::string_view value) noexcept {
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1U);
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1U);
    return value;
}

[[nodiscard]] bool valid_field_name(std::string_view value) noexcept {
    if (value.empty()) return false;
    for (const char ch : value) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte <= 0x20U || byte >= 0x7fU || ch == ':' || ch == '(' || ch == ')' || ch == '<' || ch == '>' ||
            ch == '@' || ch == ',' || ch == ';' || ch == '\\' || ch == '"' || ch == '[' || ch == ']') return false;
    }
    return true;
}

[[nodiscard]] bool valid_domain(std::string_view domain) noexcept {
    if (domain.empty() || domain.size() > 253U || domain.front() == '.' || domain.back() == '.') return false;
    std::size_t label_length = 0U;
    for (const char ch : domain) {
        if (ch == '.') {
            if (label_length == 0U || label_length > 63U) return false;
            label_length = 0U;
            continue;
        }
        const auto byte = static_cast<unsigned char>(ch);
        const bool accepted = (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') || ch == '-';
        if (!accepted) return false;
        ++label_length;
    }
    return label_length > 0U && label_length <= 63U;
}

[[nodiscard]] std::string domain_from_identity(std::string_view identity) {
    identity = trim(identity);
    while (!identity.empty() && (identity.front() == '<' || identity.front() == '"' || identity.front() == '('))
        identity.remove_prefix(1U);
    const auto at = identity.rfind('@');
    if (at != std::string_view::npos) identity.remove_prefix(at + 1U);
    while (!identity.empty() && (identity.back() == '>' || identity.back() == '"' || identity.back() == ')' ||
                                 identity.back() == ';' || identity.back() == ',' || identity.back() == '.'))
        identity.remove_suffix(1U);
    auto result = lower(identity);
    return valid_domain(result) ? result : std::string{};
}

[[nodiscard]] std::vector<std::string> domains_from_from_header(std::string_view value) {
    std::vector<std::string> domains;
    bool in_quote = false;
    bool escaped = false;
    std::size_t comment_depth = 0U;
    for (std::size_t cursor = 0U; cursor < value.size(); ++cursor) {
        const char ch = value[cursor];
        if (escaped) {
            escaped = false;
            continue;
        }
        if ((in_quote || comment_depth != 0U) && ch == '\\') {
            escaped = true;
            continue;
        }
        if (comment_depth != 0U) {
            if (ch == '(') ++comment_depth;
            else if (ch == ')') --comment_depth;
            continue;
        }
        if (in_quote) {
            if (ch == '"') in_quote = false;
            continue;
        }
        if (ch == '"') {
            in_quote = true;
            continue;
        }
        if (ch == '(') {
            comment_depth = 1U;
            continue;
        }
        if (ch == '<') {
            continue;
        }
        if (ch == '>') {
            continue;
        }
        if (ch != '@') continue;

        // Quoted display names, quoted local-parts, and comments were skipped
        // above, so this @ sign belongs to an unquoted address candidate.
        auto end = cursor + 1U;
        while (end < value.size()) {
            const char domain_byte = value[end];
            if (domain_byte == '>' || domain_byte == ',' || domain_byte == ';' || domain_byte == ' ' ||
                domain_byte == '\t' || domain_byte == ')' || domain_byte == '(' || domain_byte == '"' ||
                domain_byte == '[' || domain_byte == ']') break;
            ++end;
        }
        auto domain = lower(value.substr(cursor + 1U, end - cursor - 1U));
        if (valid_domain(domain) && std::find(domains.begin(), domains.end(), domain) == domains.end()) {
            domains.push_back(std::move(domain));
        }
        cursor = end == cursor + 1U ? cursor : end - 1U;
    }
    return domains;
}

[[nodiscard]] std::string status_value(std::string_view value) {
    value = trim(value);
    while (!value.empty() && (value.front() == '(' || value.front() == '"')) value.remove_prefix(1U);
    auto end = value.find_first_of(");,\t ");
    if (end != std::string_view::npos) value = value.substr(0U, end);
    auto result = lower(value);
    if (result == "pass" || result == "fail" || result == "softfail" || result == "neutral" ||
        result == "none" || result == "temperror" || result == "permerror" || result == "policy" ||
        result == "bestguesspass") return result;
    return "unknown";
}

[[nodiscard]] EmailDomainAlignment compare_domains(std::string_view identity,
                                                    const std::vector<std::string>& from_domains) noexcept {
    if (identity.empty() || from_domains.empty()) return EmailDomainAlignment::unknown;
    for (const auto& from : from_domains) {
        if (identity == from) return EmailDomainAlignment::exact;
        const bool identity_is_subdomain = identity.size() > from.size() && identity.ends_with(from) &&
            identity[identity.size() - from.size() - 1U] == '.';
        const bool from_is_subdomain = from.size() > identity.size() && from.ends_with(identity) &&
            from[from.size() - identity.size() - 1U] == '.';
        if (identity_is_subdomain || from_is_subdomain) return EmailDomainAlignment::subdomain_candidate;
    }
    return EmailDomainAlignment::nonmatching;
}

void add_finding(EmailAuthenticationReport& report, const EmailAuthenticationOptions& options,
                 std::string_view code, std::string_view message, EmailAuthenticationSeverity severity,
                 std::size_t line) {
    if (report.findings.size() >= options.maximum_findings) {
        ++report.findings_truncated;
        return;
    }
    report.findings.push_back(EmailAuthenticationFinding{std::string{code}, std::string{message}, severity, line});
}

[[nodiscard]] std::vector<std::string_view> split_semicolons(std::string_view value) {
    std::vector<std::string_view> result;
    std::size_t start = 0U;
    while (start <= value.size()) {
        const auto end = value.find(';', start);
        result.push_back(value.substr(start, end == std::string_view::npos ? value.size() - start : end - start));
        if (end == std::string_view::npos) break;
        start = end + 1U;
    }
    return result;
}

[[nodiscard]] std::vector<std::string_view> split_whitespace(std::string_view value) {
    std::vector<std::string_view> result;
    std::size_t cursor = 0U;
    while (cursor < value.size()) {
        while (cursor < value.size() && (value[cursor] == ' ' || value[cursor] == '\t' || value[cursor] == '\r')) ++cursor;
        const auto start = cursor;
        while (cursor < value.size() && value[cursor] != ' ' && value[cursor] != '\t' && value[cursor] != '\r') ++cursor;
        if (cursor > start) result.push_back(value.substr(start, cursor - start));
    }
    return result;
}

[[nodiscard]] std::string parse_host_after(std::string_view value, std::string_view keyword) {
    const auto lowered = lower(value);
    const auto position = lowered.find(keyword);
    if (position == std::string::npos) return {};
    auto remainder = value.substr(position + keyword.size());
    remainder = trim(remainder);
    if (remainder.empty()) return {};
    std::size_t length = 0U;
    while (length < remainder.size()) {
        const char ch = remainder[length];
        if (ch == ' ' || ch == '\t' || ch == '(' || ch == ')' || ch == '[' || ch == ']' || ch == ';' || ch == ',') break;
        ++length;
    }
    auto host = lower(remainder.substr(0U, length));
    if (host.size() > 1U && host.back() == '.') host.pop_back();
    if (!host.empty() && host.front() == '[') return {};
    return valid_domain(host) ? host : std::string{};
}

void parse_authentication_results(EmailAuthenticationReport& report, const EmailAuthenticationOptions& options,
                                 std::string_view value, std::size_t line) {
    const auto clauses = split_semicolons(value);
    const auto authserv_id = clauses.empty() ? std::string{} : domain_from_identity(trim(clauses.front()));
    for (std::size_t clause_index = 1U; clause_index < clauses.size(); ++clause_index) {
        const auto tokens = split_whitespace(clauses[clause_index]);
        std::optional<EmailAuthenticationResult> current;
        for (const auto token : tokens) {
            const auto equals = token.find('=');
            if (equals == std::string_view::npos || equals == 0U) continue;
            auto key = lower(token.substr(0U, equals));
            auto value_part = token.substr(equals + 1U);
            if (key == "spf" || key == "dkim" || key == "dmarc") {
                if (current.has_value()) {
                    current->from_alignment = compare_domains(current->identity_domain, report.from_domains);
                    if (report.reported_results.size() < options.maximum_results) report.reported_results.push_back(*current);
                    else ++report.results_truncated;
                }
                current = EmailAuthenticationResult{key, status_value(value_part), authserv_id, {},
                                                    EmailDomainAlignment::unknown, line};
                continue;
            }
            if (!current.has_value()) continue;
            if ((current->mechanism == "spf" && (key == "smtp.mailfrom" || key == "smtp.helo" || key == "identity")) ||
                (current->mechanism == "dkim" && (key == "header.d" || key == "header.i")) ||
                (current->mechanism == "dmarc" && key == "header.from")) {
                current->identity_domain = domain_from_identity(value_part);
            }
        }
        if (current.has_value()) {
            current->from_alignment = compare_domains(current->identity_domain, report.from_domains);
            if (report.reported_results.size() < options.maximum_results) report.reported_results.push_back(std::move(*current));
            else ++report.results_truncated;
        }
    }
}

[[nodiscard]] std::optional<std::pair<std::string, std::string>> parse_received_spf(std::string_view value) {
    const auto tokens = split_whitespace(value);
    if (tokens.empty()) return std::nullopt;
    const auto result = status_value(tokens.front());
    std::string domain;
    for (const auto token : tokens) {
        const auto equals = token.find('=');
        if (equals == std::string_view::npos) continue;
        const auto key = lower(token.substr(0U, equals));
        if (key == "envelope-from" || key == "identity") {
            domain = domain_from_identity(token.substr(equals + 1U));
            if (!domain.empty()) break;
        }
    }
    return std::pair{result, domain};
}

[[nodiscard]] OperationResult<std::vector<HeaderField>> parse_headers(std::string_view input,
                                                                      const EmailAuthenticationOptions& options,
                                                                      EmailAuthenticationReport& report,
                                                                      std::stop_token cancellation) {
    std::vector<HeaderField> headers;
    std::size_t start = 0U;
    std::size_t line_number = 0U;
    bool discard_continuations = false;
    while (start < input.size()) {
        if (cancellation.stop_requested()) return error(OperationErrorCode::cancelled, "Email header analysis was cancelled.");
        const auto end = input.find('\n', start);
        auto line = input.substr(start, end == std::string_view::npos ? input.size() - start : end - start);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1U);
        ++line_number;
        if (line.size() > options.maximum_header_line_bytes) {
            return error(OperationErrorCode::invalid_input, "An email header line exceeds the configured size limit.");
        }
        if (line.empty()) break;
        if (std::any_of(line.begin(), line.end(), [](unsigned char byte) {
                return (byte < 0x20U && byte != '\t') || byte == 0x7fU;
            })) {
            add_finding(report, options, "control_character_in_header", "A header line contains a prohibited control byte.",
                        EmailAuthenticationSeverity::error, line_number);
            discard_continuations = true;
            if (end == std::string_view::npos) break;
            start = end + 1U;
            continue;
        }
        if (line.front() == ' ' || line.front() == '\t') {
            if (headers.empty() || discard_continuations) {
                add_finding(report, options, "orphan_header_continuation", "A folded header line has no preceding field.",
                            EmailAuthenticationSeverity::error, line_number);
            } else {
                headers.back().value.push_back(' ');
                headers.back().value.append(trim(line));
                if (headers.back().value.size() > options.maximum_header_line_bytes) {
                    return error(OperationErrorCode::invalid_input, "An unfolded email header exceeds the configured size limit.");
                }
            }
        } else {
            const auto colon = line.find(':');
            if (colon == std::string_view::npos || !valid_field_name(line.substr(0U, colon))) {
                add_finding(report, options, "malformed_header_field", "A header line has no valid field name and colon.",
                            EmailAuthenticationSeverity::warning, line_number);
                discard_continuations = true;
            } else {
                if (headers.size() >= options.maximum_headers) {
                    return error(OperationErrorCode::invalid_input, "The email message exceeds the configured header count.");
                }
                headers.push_back(HeaderField{lower(line.substr(0U, colon)), std::string{trim(line.substr(colon + 1U))},
                                              line_number});
                discard_continuations = false;
            }
        }
        if (end == std::string_view::npos) break;
        start = end + 1U;
    }
    report.header_count = headers.size();
    return headers;
}

} // namespace

OperationResult<EmailAuthenticationReport>
analyze_email_authentication_headers(std::string_view input, const EmailAuthenticationOptions& options,
                                     std::stop_token cancellation) {
    if (options.maximum_input_bytes == 0U || options.maximum_input_bytes > kEmailAuthenticationMaximumInputBytes ||
        options.maximum_headers == 0U || options.maximum_headers > kEmailAuthenticationMaximumHeaders ||
        options.maximum_findings == 0U || options.maximum_findings > kEmailAuthenticationMaximumFindings ||
        options.maximum_header_line_bytes == 0U || options.maximum_header_line_bytes > options.maximum_input_bytes ||
        options.maximum_results == 0U || options.maximum_results > kEmailAuthenticationMaximumResults) {
        return error(OperationErrorCode::invalid_input, "Email header analysis limits are invalid or exceed hard bounds.");
    }
    if (input.size() > options.maximum_input_bytes) {
        return error(OperationErrorCode::invalid_input, "The supplied email headers exceed the configured byte limit.");
    }
    if (input.find('\0') != std::string_view::npos) {
        return error(OperationErrorCode::invalid_input, "Email header input contains a NUL byte.");
    }
    if (cancellation.stop_requested()) return error(OperationErrorCode::cancelled, "Email header analysis was cancelled.");

    EmailAuthenticationReport report;
    report.evidence_scope = "Authentication-Results and Received-SPF are reported claims from the supplied message; "
                            "no DNS lookup, SPF evaluation, DKIM signature verification, or DMARC evaluation was performed. "
                            "Domain alignment labels are syntactic candidates and do not use a Public Suffix List.";
    auto parsed = parse_headers(input, options, report, cancellation);
    if (const auto* failure = std::get_if<OperationError>(&parsed)) return *failure;
    const auto& headers = std::get<std::vector<HeaderField>>(parsed);

    std::size_t from_field_count = 0U;
    for (const auto& field : headers) {
        if (field.name == "from") {
            ++from_field_count;
            auto domains = domains_from_from_header(field.value);
            for (auto& domain : domains) {
                if (std::find(report.from_domains.begin(), report.from_domains.end(), domain) == report.from_domains.end()) {
                    if (report.from_domains.size() < kEmailAuthenticationMaximumFromDomains)
                        report.from_domains.push_back(std::move(domain));
                    else
                        ++report.from_domains_truncated;
                }
            }
        }
    }
    for (const auto& field : headers) {
        if (field.name == "authentication-results") {
            parse_authentication_results(report, options, field.value, field.line);
        } else if (field.name == "received-spf") {
            const auto parsed_spf = parse_received_spf(field.value);
            if (parsed_spf.has_value()) {
                if (report.reported_results.size() < options.maximum_results) {
                    report.reported_results.push_back(EmailAuthenticationResult{
                        "spf", parsed_spf->first, {}, parsed_spf->second,
                        compare_domains(parsed_spf->second, report.from_domains), field.line});
                } else {
                    ++report.results_truncated;
                }
            }
        } else if (field.name == "received") {
            const auto from_host = parse_host_after(field.value, "from ");
            const auto by_host = parse_host_after(field.value, " by ");
            report.received_hops.push_back(EmailReceivedHop{from_host, by_host, field.line});
        }
    }
    if (from_field_count == 0U) {
        add_finding(report, options, "from_header_missing", "No From header was supplied.",
                    EmailAuthenticationSeverity::warning, 0U);
    } else if (from_field_count > 1U) {
        add_finding(report, options, "multiple_from_headers", "The message contains multiple From fields.",
                    EmailAuthenticationSeverity::error, 0U);
    }
    if (report.from_domains.empty() && from_field_count != 0U) {
        add_finding(report, options, "from_domain_unavailable", "No valid sender domain could be extracted from the From field.",
                    EmailAuthenticationSeverity::warning, 0U);
    }
    if (report.reported_results.empty()) {
        add_finding(report, options, "authentication_results_missing", "No Authentication-Results or Received-SPF claim was found.",
                    EmailAuthenticationSeverity::info, 0U);
    } else {
        add_finding(report, options, "reported_results_unverified",
                    "Authentication results are message-supplied claims and have not been independently verified.",
                    EmailAuthenticationSeverity::info, 0U);
    }

    for (std::size_t index = 0U; index + 1U < report.received_hops.size(); ++index) {
        const auto& newer = report.received_hops[index];
        const auto& older = report.received_hops[index + 1U];
        if (!newer.from_host.empty() && !older.by_host.empty() && newer.from_host != older.by_host) {
            report.received_chain_has_inconsistencies = true;
            add_finding(report, options, "received_chain_mismatch",
                        "Adjacent Received fields have host names that do not match in newest-to-oldest order.",
                        EmailAuthenticationSeverity::warning, newer.line);
        }
    }
    if (report.results_truncated != 0U) {
        add_finding(report, options, "reported_results_truncated", "The configured result limit omitted authentication claims.",
                    EmailAuthenticationSeverity::warning, 0U);
    }
    if (report.from_domains_truncated != 0U) {
        add_finding(report, options, "from_domains_truncated", "The sender-domain limit omitted additional From identities.",
                    EmailAuthenticationSeverity::warning, 0U);
    }
    std::array<std::optional<std::string>, 3U> first_result{};
    for (const auto& result : report.reported_results) {
        const std::size_t method_index = result.mechanism == "spf" ? 0U : result.mechanism == "dkim" ? 1U : 2U;
        if (!first_result[method_index].has_value()) {
            first_result[method_index] = result.result;
        } else if (*first_result[method_index] != result.result) {
            add_finding(report, options, "conflicting_authentication_claims",
                        "The supplied headers report different outcomes for the same authentication mechanism.",
                        EmailAuthenticationSeverity::warning, result.line);
            first_result[method_index] = result.result;
        }
    }
    return report;
}

std::string_view to_string(EmailAuthenticationSeverity severity) noexcept {
    switch (severity) {
    case EmailAuthenticationSeverity::info: return "info";
    case EmailAuthenticationSeverity::warning: return "warning";
    case EmailAuthenticationSeverity::error: return "error";
    }
    return "unknown";
}

std::string_view to_string(EmailDomainAlignment alignment) noexcept {
    switch (alignment) {
    case EmailDomainAlignment::exact: return "exact";
    case EmailDomainAlignment::subdomain_candidate: return "subdomain_candidate";
    case EmailDomainAlignment::nonmatching: return "nonmatching";
    case EmailDomainAlignment::unknown: return "unknown";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
