// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/jsonl_repair.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

using Json = nlohmann::json;

struct LineSlice {
    std::size_t start{};
    std::size_t content_end{};
    std::size_t end{};
};

struct Utf8Issue {
    std::size_t offset{};
};

struct ParseFailure {
    std::size_t offset{};
    bool truncated{};
    bool nesting_limit{};
};

struct ParseAttempt {
    std::optional<Json> value;
    std::optional<ParseFailure> failure;
    bool cancelled{};
};

struct ParseCancelled final {};

[[nodiscard]] bool is_json_space(char value) noexcept;

[[nodiscard]] bool is_incomplete_json_literal(std::string_view text) noexcept {
    constexpr std::array<std::string_view, 3> kLiterals{"true", "false", "null"};
    for (const auto literal : kLiterals) {
        for (std::size_t length = 1U; length < literal.size(); ++length) {
            if (!text.ends_with(literal.substr(0U, length))) {
                continue;
            }
            const auto start = text.size() - length;
            if (start == 0U || is_json_space(text[start - 1U]) || text[start - 1U] == ':' ||
                text[start - 1U] == ',' || text[start - 1U] == '[' || text[start - 1U] == '{') {
                return true;
            }
        }
    }
    return false;
}

[[nodiscard]] bool is_incomplete_json_number(std::string_view text) noexcept {
    std::size_t offset = 0U;
    if (offset < text.size() && text[offset] == '-') {
        ++offset;
        if (offset == text.size()) {
            return true;
        }
    }
    if (offset == text.size()) {
        return false;
    }
    if (text[offset] == '0') {
        ++offset;
    } else if (text[offset] >= '1' && text[offset] <= '9') {
        do {
            ++offset;
        } while (offset < text.size() && text[offset] >= '0' && text[offset] <= '9');
    } else {
        return false;
    }

    if (offset == text.size()) {
        return false;
    }
    if (text[offset] == '.') {
        ++offset;
        if (offset == text.size()) {
            return true;
        }
        if (text[offset] < '0' || text[offset] > '9') {
            return false;
        }
        do {
            ++offset;
        } while (offset < text.size() && text[offset] >= '0' && text[offset] <= '9');
    }

    if (offset == text.size()) {
        return false;
    }
    if (text[offset] != 'e' && text[offset] != 'E') {
        return false;
    }
    ++offset;
    if (offset == text.size()) {
        return true;
    }
    if (text[offset] == '+' || text[offset] == '-') {
        ++offset;
    }
    if (offset == text.size()) {
        return true;
    }
    if (text[offset] < '0' || text[offset] > '9') {
        return false;
    }
    do {
        ++offset;
    } while (offset < text.size() && text[offset] >= '0' && text[offset] <= '9');
    return false;
}

[[nodiscard]] bool is_json_space(char value) noexcept {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n';
}

[[nodiscard]] std::size_t trim_right(std::string_view text) noexcept {
    auto end = text.size();
    while (end > 0U && is_json_space(text[end - 1U])) {
        --end;
    }
    return end;
}

[[nodiscard]] bool is_continuation(unsigned char value) noexcept { return value >= 0x80U && value <= 0xBFU; }

[[nodiscard]] std::optional<Utf8Issue> first_invalid_utf8(std::string_view text,
                                                          std::stop_token cancellation) noexcept {
    for (std::size_t offset = 0U; offset < text.size();) {
        if ((offset & 0xFFFU) == 0U && cancellation.stop_requested()) {
            return std::nullopt;
        }
        const auto first = static_cast<unsigned char>(text[offset]);
        if (first <= 0x7FU) {
            ++offset;
            continue;
        }

        std::size_t width = 0U;
        if (first >= 0xC2U && first <= 0xDFU) {
            width = 2U;
        } else if (first >= 0xE0U && first <= 0xEFU) {
            width = 3U;
        } else if (first >= 0xF0U && first <= 0xF4U) {
            width = 4U;
        } else {
            return Utf8Issue{offset};
        }
        if (width > text.size() - offset) {
            return Utf8Issue{offset};
        }
        const auto second = static_cast<unsigned char>(text[offset + 1U]);
        if (!is_continuation(second) || (first == 0xE0U && second < 0xA0U) ||
            (first == 0xEDU && second > 0x9FU) || (first == 0xF0U && second < 0x90U) ||
            (first == 0xF4U && second > 0x8FU)) {
            return Utf8Issue{offset};
        }
        for (std::size_t index = 2U; index < width; ++index) {
            if (!is_continuation(static_cast<unsigned char>(text[offset + index]))) {
                return Utf8Issue{offset + index};
            }
        }
        offset += width;
    }
    return std::nullopt;
}

[[nodiscard]] ParseAttempt parse_strict(std::string_view text, std::stop_token cancellation) {
    std::size_t depth = 0U;
    bool in_string = false;
    bool escaped = false;
    for (std::size_t offset = 0U; offset < text.size(); ++offset) {
        if ((offset & 0xFFFU) == 0U && cancellation.stop_requested()) {
            return ParseAttempt{std::nullopt, std::nullopt, true};
        }
        const char value = text[offset];
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (value == '\\') {
                escaped = true;
            } else if (value == '"') {
                in_string = false;
            }
            continue;
        }
        if (value == '"') {
            in_string = true;
        } else if (value == '{' || value == '[') {
            ++depth;
            if (depth > kJsonlRepairMaximumJsonDepth) {
                return ParseAttempt{std::nullopt, ParseFailure{offset, false, true}, false};
            }
        } else if ((value == '}' || value == ']') && depth > 0U) {
            --depth;
        }
    }
    try {
        const auto callback = [cancellation](int, Json::parse_event_t, Json&) {
            if (cancellation.stop_requested()) {
                throw ParseCancelled{};
            }
            return true;
        };
        return ParseAttempt{Json::parse(text.begin(), text.end(), callback), std::nullopt, false};
    } catch (const ParseCancelled&) {
        return ParseAttempt{std::nullopt, std::nullopt, true};
    } catch (const Json::parse_error& error) {
        const auto offset = error.byte == 0U ? 0U : std::min(error.byte - 1U, text.size());
        const std::string_view message{error.what()};
        const auto significant_end = trim_right(text);
        const auto suffix = text.substr(0U, significant_end);
        const bool parser_reached_end =
            offset >= significant_end || (significant_end > 0U && offset + 1U >= significant_end);
        const bool partial_literal = parser_reached_end && is_incomplete_json_literal(suffix);
        auto number_start = significant_end;
        while (number_start > 0U) {
            const auto value = text[number_start - 1U];
            if ((value >= '0' && value <= '9') || value == '-' || value == '+' || value == '.' ||
                value == 'e' || value == 'E') {
                --number_start;
            } else {
                break;
            }
        }
        const bool number_boundary = number_start == 0U || is_json_space(text[number_start - 1U]) ||
                                     text[number_start - 1U] == ':' || text[number_start - 1U] == ',' ||
                                     text[number_start - 1U] == '[' || text[number_start - 1U] == '{';
        const auto number_prefix = text.substr(number_start, significant_end - number_start);
        const bool partial_number =
            parser_reached_end && number_boundary && is_incomplete_json_number(number_prefix);
        const bool truncated = message.find("unexpected end of input") != std::string_view::npos ||
                               message.find("unexpected end of file") != std::string_view::npos ||
                               message.find("missing closing quote") != std::string_view::npos ||
                               partial_literal || partial_number;
        return ParseAttempt{std::nullopt, ParseFailure{offset, truncated}, false};
    }
}

[[nodiscard]] std::optional<std::size_t> unsupported_encoding_bom(std::string_view input) noexcept {
    if (input.size() >= 4U &&
        ((static_cast<unsigned char>(input[0]) == 0x00U && static_cast<unsigned char>(input[1]) == 0x00U &&
          static_cast<unsigned char>(input[2]) == 0xFEU && static_cast<unsigned char>(input[3]) == 0xFFU) ||
         (static_cast<unsigned char>(input[0]) == 0xFFU && static_cast<unsigned char>(input[1]) == 0xFEU &&
          static_cast<unsigned char>(input[2]) == 0x00U && static_cast<unsigned char>(input[3]) == 0x00U))) {
        return 4U;
    }
    if (input.size() >= 2U &&
        ((static_cast<unsigned char>(input[0]) == 0xFFU && static_cast<unsigned char>(input[1]) == 0xFEU) ||
         (static_cast<unsigned char>(input[0]) == 0xFEU && static_cast<unsigned char>(input[1]) == 0xFFU))) {
        return 2U;
    }
    return std::nullopt;
}

[[nodiscard]] std::vector<LineSlice> split_lines(std::string_view input, std::stop_token cancellation,
                                                 std::optional<OperationError>& error) {
    std::vector<LineSlice> lines;
    std::size_t start = 0U;
    while (start < input.size()) {
        if (cancellation.stop_requested()) {
            error = OperationError{OperationErrorCode::cancelled, "The JSONL repair preview was cancelled."};
            return {};
        }
        auto content_end = start;
        while (content_end < input.size() && input[content_end] != '\r' && input[content_end] != '\n') {
            if ((content_end & 0xFFFU) == 0U && cancellation.stop_requested()) {
                error =
                    OperationError{OperationErrorCode::cancelled, "The JSONL repair preview was cancelled."};
                return {};
            }
            ++content_end;
        }
        auto end = content_end;
        if (end < input.size()) {
            if (input[end] == '\r' && end + 1U < input.size() && input[end + 1U] == '\n') {
                end += 2U;
            } else {
                ++end;
            }
        }
        if (end - start > kJsonlRepairMaximumLineBytes) {
            error = OperationError{OperationErrorCode::invalid_input,
                                   "JSONL Repair accepts at most 256 KiB per physical line."};
            return {};
        }
        lines.push_back(LineSlice{start, content_end, end});
        if (lines.size() > kJsonlRepairMaximumRecords) {
            error = OperationError{OperationErrorCode::invalid_input,
                                   "JSONL Repair accepts at most 100,000 physical records."};
            return {};
        }
        start = end;
    }
    return lines;
}

void add_finding(JsonlRepairReport& report, JsonlFinding finding) {
    if (report.findings.size() >= kJsonlRepairMaximumFindings) {
        report.findings_truncated = true;
        return;
    }
    report.findings.push_back(std::move(finding));
}

[[nodiscard]] std::vector<std::size_t> delimiter_candidate_positions(std::string_view text,
                                                                     std::size_t error_offset) {
    std::vector<std::size_t> positions;
    const auto add = [&](std::size_t position) {
        if (position < text.size() &&
            (text[position] == ',' || text[position] == ';' || text[position] == '|') &&
            std::find(positions.begin(), positions.end(), position) == positions.end()) {
            positions.push_back(position);
        }
    };

    add(error_offset);
    if (error_offset > 0U) {
        auto previous = error_offset;
        while (previous > 0U && is_json_space(text[previous - 1U])) {
            --previous;
        }
        if (previous > 0U) {
            add(previous - 1U);
        }
    }

    const auto end = trim_right(text);
    if (end > 0U) {
        add(end - 1U);
    }

    if (positions.size() < 3U && error_offset < text.size() &&
        (text[error_offset] == '}' || text[error_offset] == ']')) {
        auto previous = error_offset;
        while (previous > 0U && is_json_space(text[previous - 1U])) {
            --previous;
        }
        if (previous > 0U) {
            add(previous - 1U);
        }
    }

    if (positions.size() < 3U && error_offset >= text.size() && end > 0U) {
        auto previous = end - 1U;
        while (previous > 0U && is_json_space(text[previous])) {
            --previous;
        }
        if (previous > 0U && (text[previous] == '}' || text[previous] == ']')) {
            --previous;
            while (previous > 0U && is_json_space(text[previous])) {
                --previous;
            }
            if (text[previous] == ',' && positions.size() < 3U) {
                add(previous);
            }
        }
    }

    if (positions.size() > 3U) {
        positions.resize(3U);
    }
    return positions;
}

[[nodiscard]] bool prefix_is_complete_json(std::string_view text, std::size_t delimiter_offset,
                                           std::stop_token cancellation) {
    const auto prefix = text.substr(0U, delimiter_offset);
    const auto end = trim_right(prefix);
    if (end == 0U) {
        return false;
    }
    return parse_strict(prefix.substr(0U, end), cancellation).value.has_value();
}

[[nodiscard]] std::string top_level_type(const Json& value) { return std::string(value.type_name()); }

} // namespace

OperationResult<JsonlRepairReport> repair_jsonl(std::string_view input, std::stop_token cancellation) {
    if (input.size() > kJsonlRepairMaximumInputBytes) {
        return OperationError{OperationErrorCode::invalid_input,
                              "JSONL Repair accepts at most 1 MiB of source input."};
    }
    if (cancellation.stop_requested()) {
        return OperationError{OperationErrorCode::cancelled, "The JSONL repair preview was cancelled."};
    }

    JsonlRepairReport report;
    report.source_preview.assign(input);
    report.input_bytes = input.size();

    if (const auto bom_length = unsupported_encoding_bom(input); bom_length.has_value()) {
        report.parsing_skipped = true;
        add_finding(report,
                    JsonlFinding{JsonlFindingKind::unsupported_encoding, JsonlFindingSeverity::error, 0U, 0U,
                                 *bom_length,
                                 "The source begins with a UTF-16 or UTF-32 byte-order mark; no decoding or "
                                 "repair is attempted."});
        return report;
    }

    const bool has_utf8_bom = input.size() >= 3U && static_cast<unsigned char>(input[0]) == 0xEFU &&
                              static_cast<unsigned char>(input[1]) == 0xBBU &&
                              static_cast<unsigned char>(input[2]) == 0xBFU;
    if (has_utf8_bom) {
        add_finding(report,
                    JsonlFinding{JsonlFindingKind::utf8_bom, JsonlFindingSeverity::information, 1U, 0U, 3U,
                                 "A UTF-8 byte-order mark is present. It is ignored for parsing and retained "
                                 "unchanged in the source preview."});
    }

    std::optional<OperationError> split_error;
    const auto lines = split_lines(input, cancellation, split_error);
    if (split_error.has_value()) {
        return *split_error;
    }

    std::optional<std::string> schema_type;
    std::vector<std::string> schema_object_keys;
    std::size_t total_candidate_bytes = 0U;

    for (std::size_t index = 0U; index < lines.size(); ++index) {
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "The JSONL repair preview was cancelled."};
        }
        const auto& line = lines[index];
        const auto line_number = index + 1U;
        const auto line_text = input.substr(line.start, line.content_end - line.start);
        const auto ending = input.substr(line.content_end, line.end - line.content_end);

        JsonlRecordPreview record;
        record.line_number = line_number;
        record.byte_offset = line.start;
        record.content_byte_length = line_text.size();
        record.byte_length = line.end - line.start;
        record.original_text.assign(input.substr(line.start, record.byte_length));

        auto parse_text = line_text;
        std::size_t parse_offset = line.start;
        std::size_t skipped_prefix_bytes = 0U;
        if (line_number == 1U && has_utf8_bom) {
            parse_text.remove_prefix(3U);
            parse_offset += 3U;
            skipped_prefix_bytes = 3U;
        }

        const auto invalid_utf8 = first_invalid_utf8(parse_text, cancellation);
        if (cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "The JSONL repair preview was cancelled."};
        }
        if (invalid_utf8.has_value()) {
            record.state = JsonlRecordState::invalid_encoding;
            ++report.invalid_record_count;
            for (std::size_t offset = 0U; offset < parse_text.size();) {
                if ((offset & 0xFFFU) == 0U && cancellation.stop_requested()) {
                    return OperationError{OperationErrorCode::cancelled,
                                          "The JSONL repair preview was cancelled."};
                }
                const auto issue = first_invalid_utf8(parse_text.substr(offset), cancellation);
                if (cancellation.stop_requested()) {
                    return OperationError{OperationErrorCode::cancelled,
                                          "The JSONL repair preview was cancelled."};
                }
                if (!issue.has_value()) {
                    break;
                }
                const auto absolute_offset = parse_offset + offset + issue->offset;
                add_finding(report,
                            JsonlFinding{JsonlFindingKind::invalid_utf8, JsonlFindingSeverity::error,
                                         line_number, absolute_offset, 1U,
                                         "This byte sequence is not valid UTF-8. The record is skipped and "
                                         "the original bytes are preserved."});
                offset += issue->offset + 1U;
            }
            report.records.push_back(std::move(record));
            continue;
        }

        const auto first_non_space = parse_text.find_first_not_of(" \t\r\n");
        if (first_non_space == std::string_view::npos) {
            record.state = JsonlRecordState::empty;
            ++report.invalid_record_count;
            add_finding(report,
                        JsonlFinding{JsonlFindingKind::missing_record, JsonlFindingSeverity::warning,
                                     line_number, line.start, line_text.size(),
                                     "This blank JSONL line may represent a missing record. Its contents "
                                     "cannot be inferred."});
            report.records.push_back(std::move(record));
            continue;
        }

        auto parsed = parse_strict(parse_text, cancellation);
        if (parsed.cancelled || cancellation.stop_requested()) {
            return OperationError{OperationErrorCode::cancelled, "The JSONL repair preview was cancelled."};
        }
        if (!parsed.value.has_value()) {
            const auto failure = parsed.failure.value_or(ParseFailure{});
            if (failure.nesting_limit) {
                record.state = JsonlRecordState::resource_limit;
                ++report.invalid_record_count;
                add_finding(report, JsonlFinding{
                                        JsonlFindingKind::nesting_limit, JsonlFindingSeverity::error,
                                        line_number, parse_offset + failure.offset, 1U,
                                        "The JSON value exceeds the 256-level nesting limit and was not "
                                        "passed to the recursive parser. Later records remain inspectable."});
                report.records.push_back(std::move(record));
                continue;
            }
            record.state = failure.truncated ? JsonlRecordState::truncated : JsonlRecordState::invalid_json;
            ++report.invalid_record_count;

            bool classified_as_delimiter = false;
            std::optional<std::size_t> candidate_position;
            std::optional<std::size_t> first_candidate_position;
            std::optional<std::string> candidate_value;
            bool ambiguous_candidate = false;
            const auto positions = delimiter_candidate_positions(parse_text, failure.offset);
            for (const auto position : positions) {
                std::string candidate;
                candidate.reserve(parse_text.size() - 1U);
                candidate.append(parse_text.substr(0U, position));
                candidate.append(parse_text.substr(position + 1U));
                const auto candidate_parse = parse_strict(candidate, cancellation);
                if (candidate_parse.cancelled || cancellation.stop_requested()) {
                    return OperationError{OperationErrorCode::cancelled,
                                          "The JSONL repair preview was cancelled."};
                }
                if (candidate_parse.value.has_value()) {
                    if (!first_candidate_position.has_value()) {
                        first_candidate_position = position;
                        candidate_position = position;
                        candidate_value = std::move(candidate);
                    } else if (!ambiguous_candidate && candidate_value.has_value() &&
                               *candidate_value != candidate) {
                        ambiguous_candidate = true;
                        candidate_position.reset();
                        candidate_value.reset();
                    }
                    classified_as_delimiter = true;
                }
            }

            if (!candidate_position.has_value() && failure.offset < parse_text.size() &&
                (parse_text[failure.offset] == ',' || parse_text[failure.offset] == ';' ||
                 parse_text[failure.offset] == '|') &&
                prefix_is_complete_json(parse_text, failure.offset, cancellation)) {
                if (cancellation.stop_requested()) {
                    return OperationError{OperationErrorCode::cancelled,
                                          "The JSONL repair preview was cancelled."};
                }
                classified_as_delimiter = true;
            }

            const auto error_offset = std::min(failure.offset, parse_text.size());
            if (classified_as_delimiter) {
                const auto candidate_size = candidate_position.has_value() ? record.byte_length - 1U : 0U;
                const bool can_store_candidate =
                    candidate_position.has_value() &&
                    report.candidate_count < kJsonlRepairMaximumCandidates &&
                    candidate_size <= kJsonlRepairMaximumCandidateBytes - total_candidate_bytes;
                const auto finding_offset = first_candidate_position.has_value()
                                                ? parse_offset + *first_candidate_position
                                                : parse_offset + error_offset;
                add_finding(report,
                            JsonlFinding{JsonlFindingKind::extra_delimiter, JsonlFindingSeverity::warning,
                                         line_number, finding_offset, 1U,
                                         can_store_candidate
                                             ? "A single delimiter can be removed to produce strict JSON. "
                                               "Review the candidate; it has not been applied."
                                         : candidate_position.has_value()
                                             ? "A single delimiter can be removed safely, but the candidate "
                                               "was omitted because a preview limit was reached."
                                             : ambiguous_candidate
                                             ? "More than one distinct single-delimiter removal produces strict "
                                               "JSON. No candidate is offered because the repair is ambiguous."
                                             : "A delimiter follows a complete JSON value, but additional "
                                               "content makes automatic candidate selection unsafe."});
                if (candidate_position.has_value()) {
                    const auto line_candidate_position = *candidate_position + skipped_prefix_bytes;
                    if (can_store_candidate) {
                        std::string candidate_line;
                        candidate_line.reserve(candidate_size);
                        candidate_line.append(line_text.substr(0U, line_candidate_position));
                        candidate_line.append(line_text.substr(line_candidate_position + 1U));
                        candidate_line.append(ending);
                        record.candidate_text = std::move(candidate_line);
                        record.candidate_reason =
                            "Removing one explicit delimiter yields a value accepted by strict JSON parsing; "
                            "review before applying.";
                        ++report.candidate_count;
                        total_candidate_bytes += candidate_size;
                        report.candidate_preview_bytes = total_candidate_bytes;
                    } else {
                        report.candidates_truncated = true;
                    }
                }
            } else {
                const auto kind =
                    failure.truncated ? JsonlFindingKind::truncated_record : JsonlFindingKind::invalid_json;
                const auto explanation =
                    failure.truncated ? "The line ends before a complete JSON value is available. No missing "
                                        "characters or record data are synthesized."
                                      : "This line is not one strict JSON value. Later physical lines are "
                                        "checked independently.";
                const auto byte_length = error_offset < parse_text.size() ? 1U : 0U;
                add_finding(report, JsonlFinding{kind, JsonlFindingSeverity::error, line_number,
                                                 parse_offset + error_offset, byte_length, explanation});
            }
            report.records.push_back(std::move(record));
            continue;
        }

        record.state = JsonlRecordState::valid;
        ++report.valid_record_count;
        record.top_level_type = top_level_type(*parsed.value);
        if (parsed.value->is_object()) {
            record.object_keys.reserve(parsed.value->size());
            for (auto item = parsed.value->begin(); item != parsed.value->end(); ++item) {
                if ((record.object_keys.size() & 0x3FFU) == 0U && cancellation.stop_requested()) {
                    return OperationError{OperationErrorCode::cancelled,
                                          "The JSONL repair preview was cancelled."};
                }
                record.object_keys.push_back(item.key());
            }
        }

        if (!schema_type.has_value()) {
            schema_type = record.top_level_type;
            if (parsed.value->is_object()) {
                schema_object_keys = record.object_keys;
            }
        } else if (*schema_type != record.top_level_type) {
            add_finding(report,
                        JsonlFinding{JsonlFindingKind::inconsistent_schema, JsonlFindingSeverity::warning,
                                     line_number, parse_offset, parse_text.size(),
                                     "The top-level JSON value type differs from the first valid record. "
                                     "No conversion is suggested."});
        } else if (parsed.value->is_object() && record.object_keys != schema_object_keys) {
            add_finding(report,
                        JsonlFinding{JsonlFindingKind::inconsistent_schema, JsonlFindingSeverity::warning,
                                     line_number, parse_offset, parse_text.size(),
                                     "This object has a different top-level field set from the first valid "
                                     "object. Field values and missing fields are not inferred."});
        }

        report.records.push_back(std::move(record));
    }

    return report;
}

std::string_view to_string(JsonlFindingKind kind) noexcept {
    switch (kind) {
    case JsonlFindingKind::utf8_bom:
        return "utf8_bom";
    case JsonlFindingKind::unsupported_encoding:
        return "unsupported_encoding";
    case JsonlFindingKind::invalid_utf8:
        return "invalid_utf8";
    case JsonlFindingKind::nesting_limit:
        return "nesting_limit";
    case JsonlFindingKind::invalid_json:
        return "invalid_json";
    case JsonlFindingKind::truncated_record:
        return "truncated_record";
    case JsonlFindingKind::extra_delimiter:
        return "extra_delimiter";
    case JsonlFindingKind::missing_record:
        return "missing_record";
    case JsonlFindingKind::inconsistent_schema:
        return "inconsistent_schema";
    }
    return "unknown";
}

std::string_view to_string(JsonlFindingSeverity severity) noexcept {
    switch (severity) {
    case JsonlFindingSeverity::information:
        return "information";
    case JsonlFindingSeverity::warning:
        return "warning";
    case JsonlFindingSeverity::error:
        return "error";
    }
    return "unknown";
}

std::string_view to_string(JsonlRecordState state) noexcept {
    switch (state) {
    case JsonlRecordState::valid:
        return "valid";
    case JsonlRecordState::empty:
        return "empty";
    case JsonlRecordState::invalid_encoding:
        return "invalid_encoding";
    case JsonlRecordState::invalid_json:
        return "invalid_json";
    case JsonlRecordState::truncated:
        return "truncated";
    case JsonlRecordState::resource_limit:
        return "resource_limit";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
