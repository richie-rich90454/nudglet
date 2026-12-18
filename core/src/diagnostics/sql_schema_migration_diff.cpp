// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/sql_schema_migration_diff.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <map>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

enum class TokenKind { word, quoted_identifier, string_literal, number, symbol, invalid };

struct Token {
    TokenKind kind{TokenKind::invalid};
    std::string value;
    std::size_t line{1U};
    std::size_t column{1U};
};

using Statement = std::vector<Token>;

struct LexResult {
    std::vector<Statement> statements;
    std::vector<SqlSchemaMigrationFinding> findings;
    std::size_t token_count{};
};

struct ParseIssue {
    SqlSchemaFindingKind kind{SqlSchemaFindingKind::unsupported_statement};
    std::size_t line{1U};
    std::size_t column{1U};
};

struct Column {
    std::string name;
    std::string type;
    std::optional<std::string> default_value;
    bool nullable{true};
    std::size_t line{1U};
    std::size_t column_number{1U};
};

struct Constraint {
    std::string key;
    std::string signature;
    std::size_t line{1U};
    std::size_t column_number{1U};
};

struct Table {
    std::string name;
    std::map<std::string, Column, std::less<>> columns;
    std::map<std::string, Constraint, std::less<>> constraints;
    std::size_t line{1U};
    std::size_t column_number{1U};
};

struct Index {
    std::string name;
    std::string table;
    std::string definition;
    std::size_t line{1U};
    std::size_t column_number{1U};
};

struct Schema {
    std::map<std::string, Table, std::less<>> tables;
    std::map<std::string, Index, std::less<>> indexes;
};

enum class ActionKind {
    create_table,
    drop_table,
    create_index,
    drop_index,
    add_column,
    drop_column,
    alter_type,
    set_not_null,
    drop_not_null,
    set_default,
    drop_default,
    add_constraint,
    drop_constraint
};

struct Action {
    ActionKind kind{ActionKind::create_table};
    std::string table_name;
    std::string object_name;
    std::string detail;
    bool if_exists{};
    Table table;
    Index index;
    Column column;
    Constraint constraint;
    std::size_t line{1U};
    std::size_t column_number{1U};
};

struct ParsedAction {
    std::optional<Action> action;
    std::optional<ParseIssue> issue;
};

struct TokenRange {
    std::size_t first{};
    std::size_t last{};
};

[[nodiscard]] OperationError invalid_input(std::string message) {
    return OperationError{OperationErrorCode::invalid_input, std::move(message)};
}

[[nodiscard]] OperationError cancelled_error() {
    return OperationError{OperationErrorCode::cancelled, "SQL schema analysis was cancelled."};
}

[[nodiscard]] bool valid_utf8(std::string_view text) noexcept {
    for (std::size_t index = 0U; index < text.size();) {
        const auto first = static_cast<unsigned char>(text[index]);
        if (first <= 0x7FU) {
            ++index;
            continue;
        }
        std::size_t width = 0U;
        std::uint32_t value = 0U;
        if (first >= 0xC2U && first <= 0xDFU) {
            width = 2U;
            value = first & 0x1FU;
        } else if (first >= 0xE0U && first <= 0xEFU) {
            width = 3U;
            value = first & 0x0FU;
        } else if (first >= 0xF0U && first <= 0xF4U) {
            width = 4U;
            value = first & 0x07U;
        } else {
            return false;
        }
        if (width > text.size() - index) {
            return false;
        }
        for (std::size_t offset = 1U; offset < width; ++offset) {
            const auto byte = static_cast<unsigned char>(text[index + offset]);
            if ((byte & 0xC0U) != 0x80U) {
                return false;
            }
            value = (value << 6U) | (byte & 0x3FU);
        }
        if ((width == 3U && value < 0x800U) || (width == 4U && value < 0x10000U) ||
            (value >= 0xD800U && value <= 0xDFFFU) || value > 0x10FFFFU) {
            return false;
        }
        index += width;
    }
    return true;
}

[[nodiscard]] char ascii_lower(char value) noexcept {
    if (value >= 'A' && value <= 'Z') {
        return static_cast<char>(value - 'A' + 'a');
    }
    return value;
}

[[nodiscard]] std::string lower_ascii(std::string_view value) {
    std::string result(value);
    std::transform(result.begin(), result.end(), result.begin(), ascii_lower);
    return result;
}

[[nodiscard]] bool is_identifier_start(unsigned char value) noexcept {
    return (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z') || value == '_' || value >= 0x80U;
}

[[nodiscard]] bool is_identifier_continue(unsigned char value) noexcept {
    return is_identifier_start(value) || (value >= '0' && value <= '9') || value == '$';
}

[[nodiscard]] bool is_number_start(unsigned char value) noexcept { return value >= '0' && value <= '9'; }

[[nodiscard]] bool is_space(char value) noexcept {
    return value == ' ' || value == '\t' || value == '\r' || value == '\n' || value == '\f';
}

class Lexer final {
  public:
    Lexer(std::string_view input, SqlSchemaDialect dialect, std::stop_token cancellation)
        : input_(input), dialect_(dialect), cancellation_(cancellation) {}

    [[nodiscard]] OperationResult<LexResult> run() {
        LexResult result;
        Statement current;
        while (position_ < input_.size()) {
            if ((position_ & 0xFFU) == 0U && cancellation_.stop_requested()) {
                return cancelled_error();
            }
            const auto value = static_cast<unsigned char>(input_[position_]);
            if (is_space(static_cast<char>(value))) {
                advance_one();
                continue;
            }
            if (value == '-' && peek(1U) == '-') {
                advance_one();
                advance_one();
                while (position_ < input_.size() && input_[position_] != '\n' && input_[position_] != '\r') {
                    advance_one();
                }
                continue;
            }
            if (value == '/' && peek(1U) == '*') {
                const auto comment_line = line_;
                const auto comment_column = column_;
                advance_one();
                advance_one();
                bool closed = false;
                while (position_ < input_.size()) {
                    if ((position_ & 0xFFU) == 0U && cancellation_.stop_requested()) {
                        return cancelled_error();
                    }
                    if (input_[position_] == '*' && peek(1U) == '/') {
                        advance_one();
                        advance_one();
                        closed = true;
                        break;
                    }
                    advance_one();
                }
                if (!closed) {
                    add_lex_issue(result, SqlSchemaFindingKind::malformed_statement, comment_line,
                                  comment_column);
                    current.clear();
                    break;
                }
                continue;
            }
            if (value == ';') {
                advance_one();
                finish_statement(result, current);
                continue;
            }
            const auto token_line = line_;
            const auto token_column = column_;
            if (value == '\'') {
                auto token = scan_quoted('\'', '\'', TokenKind::string_literal, true);
                if (!token.has_value()) {
                    if (cancellation_.stop_requested()) {
                        return cancelled_error();
                    }
                    add_lex_issue(result, SqlSchemaFindingKind::malformed_statement, token_line,
                                  token_column);
                    current.clear();
                    break;
                }
                if (cancellation_.stop_requested()) {
                    return cancelled_error();
                }
                if (!push_token(current, std::move(*token), result)) {
                    return invalid_input("SQL input exceeds the supported token limit.");
                }
                continue;
            }
            if (value == '"' || (value == '`' && dialect_ == SqlSchemaDialect::sqlite) ||
                (value == '[' && dialect_ == SqlSchemaDialect::sqlite)) {
                const char close = value == '[' ? ']' : static_cast<char>(value);
                auto token = scan_quoted(static_cast<char>(value), close, TokenKind::quoted_identifier, true);
                if (!token.has_value()) {
                    if (cancellation_.stop_requested()) {
                        return cancelled_error();
                    }
                    add_lex_issue(result, SqlSchemaFindingKind::malformed_statement, token_line,
                                  token_column);
                    current.clear();
                    break;
                }
                if (cancellation_.stop_requested()) {
                    return cancelled_error();
                }
                if (!push_token(current, std::move(*token), result)) {
                    return invalid_input("SQL input exceeds the supported token limit.");
                }
                continue;
            }
            if ((value == 'E' || value == 'e') && peek(1U) == '\'' &&
                (position_ == 0U ||
                 !is_identifier_continue(static_cast<unsigned char>(input_[position_ - 1U])))) {
                advance_one();
                auto token = scan_quoted('\'', '\'', TokenKind::string_literal, true, true);
                if (!token.has_value()) {
                    if (cancellation_.stop_requested()) {
                        return cancelled_error();
                    }
                    add_lex_issue(result, SqlSchemaFindingKind::malformed_statement, token_line,
                                  token_column);
                    current.clear();
                    break;
                }
                if (cancellation_.stop_requested()) {
                    return cancelled_error();
                }
                if (!push_token(current, std::move(*token), result)) {
                    return invalid_input("SQL input exceeds the supported token limit.");
                }
                continue;
            }
            if (value == '$' && dialect_ == SqlSchemaDialect::postgresql) {
                const auto dollar_start = position_;
                if (const auto dollar = scan_dollar_string(token_line, token_column); dollar.has_value()) {
                    if (cancellation_.stop_requested()) {
                        return cancelled_error();
                    }
                    if (!push_token(current, *dollar, result)) {
                        return invalid_input("SQL input exceeds the supported token limit.");
                    }
                    continue;
                } else if (position_ != dollar_start) {
                    if (cancellation_.stop_requested()) {
                        return cancelled_error();
                    }
                    add_lex_issue(result, SqlSchemaFindingKind::malformed_statement, token_line,
                                  token_column);
                    current.clear();
                    break;
                }
            }
            if (is_identifier_start(value)) {
                std::string word;
                while (position_ < input_.size() &&
                       is_identifier_continue(static_cast<unsigned char>(input_[position_]))) {
                    if ((position_ & 0xFFU) == 0U && cancellation_.stop_requested()) {
                        return cancelled_error();
                    }
                    word.push_back(input_[position_]);
                    advance_one();
                }
                if (!push_token(current, Token{TokenKind::word, std::move(word), token_line, token_column},
                                result)) {
                    return invalid_input("SQL input exceeds the supported token limit.");
                }
                continue;
            }
            if (is_number_start(value)) {
                std::string number;
                while (position_ < input_.size()) {
                    if ((position_ & 0xFFU) == 0U && cancellation_.stop_requested()) {
                        return cancelled_error();
                    }
                    const auto next = static_cast<unsigned char>(input_[position_]);
                    if (!((next >= '0' && next <= '9') || (next >= 'A' && next <= 'Z') ||
                          (next >= 'a' && next <= 'z') || next == '.' || next == '_')) {
                        break;
                    }
                    number.push_back(input_[position_]);
                    advance_one();
                }
                if (!push_token(current,
                                Token{TokenKind::number, std::move(number), token_line, token_column},
                                result)) {
                    return invalid_input("SQL input exceeds the supported token limit.");
                }
                continue;
            }
            std::string symbol(1U, static_cast<char>(value));
            advance_one();
            if (!push_token(current, Token{TokenKind::symbol, std::move(symbol), token_line, token_column},
                            result)) {
                return invalid_input("SQL statement exceeds the supported token limit.");
            }
        }
        finish_statement(result, current);
        return result;
    }

  private:
    [[nodiscard]] unsigned char peek(std::size_t offset) const noexcept {
        if (offset > input_.size() - position_ || position_ + offset >= input_.size()) {
            return 0U;
        }
        return static_cast<unsigned char>(input_[position_ + offset]);
    }

    void advance_one() noexcept {
        if (input_[position_] == '\n') {
            ++line_;
            column_ = 1U;
        } else {
            ++column_;
        }
        ++position_;
    }

    [[nodiscard]] static bool push_token(Statement& statement, Token token, LexResult& result) {
        if (result.token_count >= kSqlSchemaDiffMaximumTokens) {
            return false;
        }
        statement.push_back(std::move(token));
        ++result.token_count;
        return true;
    }

    [[nodiscard]] std::optional<Token> scan_quoted(char open, char close, TokenKind kind, bool doubled,
                                                   bool backslash_escape = false) {
        const auto start_line = line_;
        const auto start_column = column_;
        advance_one();
        std::string content;
        while (position_ < input_.size()) {
            if ((position_ & 0xFFU) == 0U && cancellation_.stop_requested()) {
                return std::nullopt;
            }
            const char value = input_[position_];
            if (backslash_escape && value == '\\' && position_ + 1U < input_.size()) {
                content.push_back(value);
                advance_one();
                content.push_back(input_[position_]);
                advance_one();
                continue;
            }
            if (value == close) {
                advance_one();
                if (doubled && position_ < input_.size() && input_[position_] == close) {
                    content.push_back(close);
                    advance_one();
                    continue;
                }
                if (kind == TokenKind::quoted_identifier &&
                    std::any_of(content.begin(), content.end(),
                                [](unsigned char byte) { return byte < 0x20U || byte == 0x7FU; })) {
                    return std::nullopt;
                }
                return Token{kind, std::move(content), start_line, start_column};
            }
            content.push_back(value);
            advance_one();
        }
        static_cast<void>(open);
        return std::nullopt;
    }

    [[nodiscard]] std::optional<Token> scan_dollar_string(std::size_t token_line, std::size_t token_column) {
        const auto tag_start = position_;
        std::size_t cursor = position_ + 1U;
        while (
            cursor < input_.size() &&
            (is_identifier_continue(static_cast<unsigned char>(input_[cursor])) && input_[cursor] != '$')) {
            if ((cursor & 0xFFU) == 0U && cancellation_.stop_requested()) {
                return std::nullopt;
            }
            ++cursor;
        }
        if (cursor >= input_.size() || input_[cursor] != '$') {
            return std::nullopt;
        }
        const auto tag_length = cursor - tag_start + 1U;
        const auto tag = input_.substr(tag_start, tag_length);
        for (std::size_t offset = 0U; offset < tag_length; ++offset) {
            if ((position_ & 0xFFU) == 0U && cancellation_.stop_requested()) {
                return std::nullopt;
            }
            advance_one();
        }
        const auto content_start = position_;
        const auto end = input_.find(tag, position_);
        if (end == std::string_view::npos) {
            return std::nullopt;
        }
        while (position_ < end + tag_length) {
            if ((position_ & 0xFFU) == 0U && cancellation_.stop_requested()) {
                return std::nullopt;
            }
            advance_one();
        }
        return Token{TokenKind::string_literal,
                     std::string(input_.substr(content_start, end - content_start)), token_line,
                     token_column};
    }

    static void finish_statement(LexResult& result, Statement& statement) {
        if (statement.empty()) {
            return;
        }
        result.statements.push_back(std::move(statement));
        statement = {};
    }

    static void add_lex_issue(LexResult& result, SqlSchemaFindingKind kind, std::size_t line,
                              std::size_t column) {
        SqlSchemaMigrationFinding finding;
        finding.kind = kind;
        finding.severity = SqlSchemaFindingSeverity::error;
        finding.line = line;
        finding.column = column;
        finding.location = "/statements";
        finding.message = "A quoted value or comment is not terminated.";
        result.findings.push_back(std::move(finding));
    }

    std::string_view input_;
    SqlSchemaDialect dialect_;
    std::stop_token cancellation_;
    std::size_t position_{};
    std::size_t line_{1U};
    std::size_t column_{1U};
};

[[nodiscard]] bool is_keyword(const Token& token, std::string_view keyword) noexcept {
    return token.kind == TokenKind::word && lower_ascii(token.value) == keyword;
}

[[nodiscard]] std::string normalized_identifier(const Token& token, SqlSchemaDialect dialect) {
    if (token.kind == TokenKind::quoted_identifier) {
        return dialect == SqlSchemaDialect::sqlite ? lower_ascii(token.value) : token.value;
    }
    if (token.kind != TokenKind::word || token.value.size() > 256U) {
        return {};
    }
    if (dialect == SqlSchemaDialect::sqlite || dialect == SqlSchemaDialect::postgresql) {
        return lower_ascii(token.value);
    }
    return token.value;
}

[[nodiscard]] bool is_name_token(const Token& token) noexcept {
    return token.kind == TokenKind::word || token.kind == TokenKind::quoted_identifier;
}

[[nodiscard]] bool is_symbol(const Token& token, std::string_view symbol) noexcept {
    return token.kind == TokenKind::symbol && token.value == symbol;
}

[[nodiscard]] std::string canonical_token(const Token& token, SqlSchemaDialect dialect) {
    std::string value;
    switch (token.kind) {
    case TokenKind::word:
        value = lower_ascii(token.value);
        value.insert(0U, "w");
        break;
    case TokenKind::quoted_identifier:
        value = dialect == SqlSchemaDialect::sqlite ? lower_ascii(token.value) : token.value;
        value.insert(0U, "q");
        break;
    case TokenKind::string_literal:
        value = token.value;
        value.insert(0U, "s");
        break;
    case TokenKind::number:
        value = token.value;
        value.insert(0U, "n");
        break;
    case TokenKind::symbol:
        value = token.value;
        value.insert(0U, "p");
        break;
    case TokenKind::invalid:
        value = "invalid";
        break;
    }
    return std::to_string(value.size()) + ":" + value + ";";
}

[[nodiscard]] std::string canonical_tokens(const std::vector<Token>& tokens, TokenRange range,
                                           SqlSchemaDialect dialect) {
    std::string result;
    for (std::size_t index = range.first; index < range.last; ++index) {
        result += canonical_token(tokens[index], dialect);
    }
    return result;
}

[[nodiscard]] bool is_clause_boundary(const Token& token) noexcept {
    return is_keyword(token, "constraint") || is_keyword(token, "primary") || is_keyword(token, "unique") ||
           is_keyword(token, "check") || is_keyword(token, "default") || is_keyword(token, "not") ||
           is_keyword(token, "null") || is_keyword(token, "references") || is_keyword(token, "collate") ||
           is_keyword(token, "autoincrement") || is_keyword(token, "generated") || is_keyword(token, "as");
}

[[nodiscard]] bool valid_balanced(const std::vector<Token>& tokens, TokenRange range) noexcept {
    std::size_t depth = 0U;
    for (std::size_t index = range.first; index < range.last; ++index) {
        if (is_symbol(tokens[index], "(")) {
            ++depth;
            if (depth > kSqlSchemaDiffMaximumDepth) {
                return false;
            }
        } else if (is_symbol(tokens[index], ")")) {
            if (depth == 0U) {
                return false;
            }
            --depth;
        }
    }
    return depth == 0U;
}

[[nodiscard]] std::optional<std::vector<TokenRange>> split_top_level(const std::vector<Token>& tokens,
                                                                     TokenRange range) {
    std::vector<TokenRange> result;
    std::size_t depth = 0U;
    std::size_t start = range.first;
    for (std::size_t index = range.first; index < range.last; ++index) {
        if (is_symbol(tokens[index], "(")) {
            ++depth;
            if (depth > kSqlSchemaDiffMaximumDepth) {
                return std::nullopt;
            }
        } else if (is_symbol(tokens[index], ")")) {
            if (depth == 0U) {
                return std::nullopt;
            }
            --depth;
        } else if (is_symbol(tokens[index], ",") && depth == 0U) {
            if (start == index) {
                return std::nullopt;
            }
            result.push_back(TokenRange{start, index});
            start = index + 1U;
        }
    }
    if (depth != 0U || start == range.last) {
        return std::nullopt;
    }
    result.push_back(TokenRange{start, range.last});
    return result;
}

class StatementParser final {
  public:
    StatementParser(const Statement& statement, SqlSchemaDialect dialect)
        : statement_(statement), dialect_(dialect) {}

    [[nodiscard]] ParsedAction parse() {
        if (statement_.empty()) {
            return {};
        }
        if (consume_keyword("create")) {
            return parse_create();
        }
        if (consume_keyword("drop")) {
            return parse_drop();
        }
        if (consume_keyword("alter")) {
            return parse_alter();
        }
        return unsupported();
    }

  private:
    [[nodiscard]] bool at_end() const noexcept { return position_ == statement_.size(); }

    [[nodiscard]] const Token* peek() const noexcept { return at_end() ? nullptr : &statement_[position_]; }

    [[nodiscard]] bool consume_keyword(std::string_view keyword) noexcept {
        if (peek() != nullptr && is_keyword(*peek(), keyword)) {
            ++position_;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool expect_keyword(std::string_view keyword) noexcept { return consume_keyword(keyword); }

    [[nodiscard]] std::optional<std::string> take_name() {
        if (peek() == nullptr || !is_name_token(*peek())) {
            return std::nullopt;
        }
        auto value = normalized_identifier(*peek(), dialect_);
        if (value.empty() || value.size() > 256U ||
            std::any_of(value.begin(), value.end(),
                        [](unsigned char byte) { return byte < 0x20U || byte == 0x7FU; })) {
            return std::nullopt;
        }
        ++position_;
        return value;
    }

    [[nodiscard]] bool consume_symbol(std::string_view symbol) noexcept {
        if (peek() != nullptr && is_symbol(*peek(), symbol)) {
            ++position_;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool optional_if_not_exists() noexcept {
        const auto saved = position_;
        if (consume_keyword("if") && consume_keyword("not") && consume_keyword("exists")) {
            return true;
        }
        position_ = saved;
        return false;
    }

    [[nodiscard]] bool optional_if_exists() noexcept {
        const auto saved = position_;
        if (consume_keyword("if") && consume_keyword("exists")) {
            return true;
        }
        position_ = saved;
        return false;
    }

    [[nodiscard]] bool parse_qualified_name(std::string& result) {
        const auto name = take_name();
        if (!name.has_value()) {
            return false;
        }
        result = *name;
        if (consume_symbol(".")) {
            return false;
        }
        return true;
    }

    [[nodiscard]] ParsedAction parse_create() {
        Action action;
        action.line = statement_.front().line;
        action.column_number = statement_.front().column;
        if (consume_keyword("unique")) {
            if (!consume_keyword("index")) {
                return unsupported();
            }
            action.index.definition = "unique:";
            return parse_create_index(std::move(action));
        }
        if (consume_keyword("index")) {
            return parse_create_index(std::move(action));
        }
        if (!consume_keyword("table")) {
            return unsupported();
        }
        action.kind = ActionKind::create_table;
        action.if_exists = optional_if_not_exists();
        if (!parse_qualified_name(action.table_name) || !consume_symbol("(")) {
            return malformed();
        }
        const auto contents_start = position_;
        std::size_t depth = 1U;
        std::size_t close_index = statement_.size();
        for (std::size_t index = position_; index < statement_.size(); ++index) {
            if (is_symbol(statement_[index], "(")) {
                ++depth;
                if (depth > kSqlSchemaDiffMaximumDepth) {
                    return malformed();
                }
            } else if (is_symbol(statement_[index], ")")) {
                --depth;
                if (depth == 0U) {
                    close_index = index;
                    break;
                }
            }
        }
        if (close_index == statement_.size() || close_index + 1U != statement_.size()) {
            return close_index == statement_.size() ? malformed() : unsupported();
        }
        const auto entries = split_top_level(statement_, TokenRange{contents_start, close_index});
        if (!entries.has_value() || entries->empty()) {
            return malformed();
        }
        action.table.name = action.table_name;
        action.table.line = action.line;
        action.table.column_number = action.column_number;
        std::size_t unnamed_constraint = 0U;
        for (const auto& entry : *entries) {
            if (entry.first >= entry.last) {
                return malformed();
            }
            if (is_table_constraint(entry)) {
                auto constraint = parse_table_constraint(entry);
                if (!constraint.has_value()) {
                    return unsupported();
                }
                if (constraint->key.empty()) {
                    constraint->key = "unnamed:" + std::to_string(unnamed_constraint++);
                }
                if (!action.table.constraints.emplace(constraint->key, std::move(*constraint)).second) {
                    return malformed();
                }
                continue;
            }
            auto parsed_column = parse_column(entry);
            if (!parsed_column.has_value()) {
                return unsupported();
            }
            const auto column_name = parsed_column->first.name;
            if (!action.table.columns.emplace(column_name, parsed_column->first).second) {
                return malformed();
            }
            for (auto& constraint : parsed_column->second) {
                if (constraint.key.empty()) {
                    constraint.key = "column:" + column_name + ":" + std::to_string(unnamed_constraint++);
                }
                if (!action.table.constraints.emplace(constraint.key, std::move(constraint)).second) {
                    return malformed();
                }
            }
        }
        return ParsedAction{std::move(action), std::nullopt};
    }

    [[nodiscard]] ParsedAction parse_create_index(Action action) {
        action.kind = ActionKind::create_index;
        action.index.line = action.line;
        action.index.column_number = action.column_number;
        action.index.definition += "columns:";
        action.index.name = {};
        if (optional_if_not_exists()) {
            action.if_exists = true;
        }
        const auto index_name = take_name();
        if (!index_name.has_value() || !expect_keyword("on") || !parse_qualified_name(action.table_name) ||
            !consume_symbol("(")) {
            return malformed();
        }
        const auto contents_start = position_;
        std::size_t depth = 1U;
        std::size_t close_index = statement_.size();
        for (std::size_t index = position_; index < statement_.size(); ++index) {
            if (is_symbol(statement_[index], "(")) {
                ++depth;
                if (depth > kSqlSchemaDiffMaximumDepth) {
                    return malformed();
                }
            } else if (is_symbol(statement_[index], ")")) {
                --depth;
                if (depth == 0U) {
                    close_index = index;
                    break;
                }
            }
        }
        if (close_index == statement_.size() || close_index + 1U != statement_.size()) {
            return close_index == statement_.size() ? malformed() : unsupported();
        }
        const auto entries = split_top_level(statement_, TokenRange{contents_start, close_index});
        if (!entries.has_value() || entries->empty()) {
            return malformed();
        }
        for (const auto& entry : *entries) {
            if (entry.first >= entry.last || !is_name_token(statement_[entry.first])) {
                return unsupported();
            }
            std::size_t cursor = entry.first + 1U;
            if (cursor < entry.last && is_keyword(statement_[cursor], "collate")) {
                ++cursor;
                if (cursor >= entry.last || !is_name_token(statement_[cursor])) {
                    return malformed();
                }
                ++cursor;
            }
            if (cursor < entry.last &&
                (is_keyword(statement_[cursor], "asc") || is_keyword(statement_[cursor], "desc"))) {
                ++cursor;
            }
            if (cursor != entry.last) {
                return unsupported();
            }
            action.index.definition += canonical_tokens(statement_, entry, dialect_);
        }
        action.object_name = *index_name;
        action.index.name = *index_name;
        action.index.table = action.table_name;
        action.index.definition += "table:" + action.table_name;
        return ParsedAction{std::move(action), std::nullopt};
    }

    [[nodiscard]] bool is_table_constraint(TokenRange entry) const noexcept {
        std::size_t index = entry.first;
        if (is_keyword(statement_[index], "constraint")) {
            return true;
        }
        return is_keyword(statement_[index], "primary") || is_keyword(statement_[index], "unique") ||
               is_keyword(statement_[index], "check") || is_keyword(statement_[index], "foreign");
    }

    [[nodiscard]] std::optional<Constraint> parse_table_constraint(TokenRange entry) {
        Constraint constraint;
        constraint.line = statement_[entry.first].line;
        constraint.column_number = statement_[entry.first].column;
        std::size_t index = entry.first;
        if (is_keyword(statement_[index], "constraint")) {
            if (++index >= entry.last || !is_name_token(statement_[index])) {
                return std::nullopt;
            }
            constraint.key = "named:" + normalized_identifier(statement_[index], dialect_);
            ++index;
        }
        if (index >= entry.last) {
            return std::nullopt;
        }
        const bool recognized =
            is_keyword(statement_[index], "primary") || is_keyword(statement_[index], "unique") ||
            is_keyword(statement_[index], "check") || is_keyword(statement_[index], "foreign");
        if (!recognized || !valid_balanced(statement_, TokenRange{index, entry.last})) {
            return std::nullopt;
        }
        if (is_keyword(statement_[index], "primary") &&
            (index + 1U >= entry.last || !is_keyword(statement_[index + 1U], "key"))) {
            return std::nullopt;
        }
        if (is_keyword(statement_[index], "foreign") &&
            (index + 1U >= entry.last || !is_keyword(statement_[index + 1U], "key"))) {
            return std::nullopt;
        }
        const auto category = is_keyword(statement_[index], "primary")  ? "primary_key"
                              : is_keyword(statement_[index], "unique") ? "unique"
                              : is_keyword(statement_[index], "check")  ? "check"
                                                                        : "foreign_key";
        if (is_keyword(statement_[index], "primary") || is_keyword(statement_[index], "unique") ||
            is_keyword(statement_[index], "foreign")) {
            const auto open = index + (is_keyword(statement_[index], "unique") ? 1U : 2U);
            if (open >= entry.last || !is_symbol(statement_[open], "(")) {
                return std::nullopt;
            }
        } else if (is_keyword(statement_[index], "check")) {
            if (index + 1U >= entry.last || !is_symbol(statement_[index + 1U], "(")) {
                return std::nullopt;
            }
        }
        if (is_keyword(statement_[index], "foreign")) {
            bool references_found = false;
            for (std::size_t position = index + 2U; position < entry.last; ++position) {
                references_found = references_found || is_keyword(statement_[position], "references");
            }
            if (!references_found) {
                return std::nullopt;
            }
        }
        if (constraint.key.empty()) {
            constraint.key = std::string("unnamed:") + category + ":" +
                             canonical_tokens(statement_, TokenRange{index, entry.last}, dialect_);
        }
        constraint.signature = canonical_tokens(statement_, TokenRange{index, entry.last}, dialect_);
        return constraint;
    }

    [[nodiscard]] std::optional<std::pair<Column, std::vector<Constraint>>> parse_column(TokenRange entry) {
        if (!is_name_token(statement_[entry.first])) {
            return std::nullopt;
        }
        Column column;
        column.name = normalized_identifier(statement_[entry.first], dialect_);
        column.line = statement_[entry.first].line;
        column.column_number = statement_[entry.first].column;
        std::size_t type_end = entry.first + 1U;
        std::size_t depth = 0U;
        for (; type_end < entry.last; ++type_end) {
            const auto& token = statement_[type_end];
            if (depth == 0U && token.kind == TokenKind::word && is_clause_boundary(token)) {
                break;
            }
            if (is_symbol(token, "(")) {
                ++depth;
                if (depth > kSqlSchemaDiffMaximumDepth) {
                    return std::nullopt;
                }
            } else if (is_symbol(token, ")")) {
                if (depth == 0U) {
                    return std::nullopt;
                }
                --depth;
            }
        }
        if (depth != 0U || !valid_type_tokens(TokenRange{entry.first + 1U, type_end})) {
            return std::nullopt;
        }
        if (type_end > entry.first + 1U) {
            column.type = canonical_tokens(statement_, TokenRange{entry.first + 1U, type_end}, dialect_);
        } else if (dialect_ == SqlSchemaDialect::postgresql) {
            return std::nullopt;
        }

        std::vector<TokenRange> clauses;
        std::size_t clause_start = type_end;
        depth = 0U;
        for (std::size_t index = type_end; index < entry.last; ++index) {
            const auto& token = statement_[index];
            const bool continues_previous_clause =
                is_keyword(token, "null") && index > clause_start &&
                (is_keyword(statement_[index - 1U], "not") || is_keyword(statement_[index - 1U], "default") ||
                 is_keyword(statement_[index - 1U], "set"));
            if (depth == 0U && index > clause_start && token.kind == TokenKind::word &&
                is_clause_boundary(token) && !continues_previous_clause) {
                clauses.push_back(TokenRange{clause_start, index});
                clause_start = index;
            }
            if (is_symbol(token, "(")) {
                ++depth;
                if (depth > kSqlSchemaDiffMaximumDepth) {
                    return std::nullopt;
                }
            } else if (is_symbol(token, ")")) {
                if (depth == 0U) {
                    return std::nullopt;
                }
                --depth;
            }
        }
        if (depth != 0U) {
            return std::nullopt;
        }
        if (clause_start < entry.last) {
            clauses.push_back(TokenRange{clause_start, entry.last});
        }
        std::vector<Constraint> constraints;
        std::size_t unnamed_index = 0U;
        for (const auto& clause : clauses) {
            std::size_t begin = clause.first;
            std::string explicit_name;
            if (is_keyword(statement_[begin], "constraint")) {
                if (begin + 2U >= clause.last || !is_name_token(statement_[begin + 1U])) {
                    return std::nullopt;
                }
                explicit_name = normalized_identifier(statement_[begin + 1U], dialect_);
                begin += 2U;
            }
            if (begin >= clause.last) {
                return std::nullopt;
            }
            const auto& keyword = statement_[begin];
            if (is_keyword(keyword, "not")) {
                if (begin + 1U >= clause.last || !is_keyword(statement_[begin + 1U], "null")) {
                    return std::nullopt;
                }
                column.nullable = false;
                if (!valid_constraint_tail(TokenRange{begin + 2U, clause.last})) {
                    return std::nullopt;
                }
                constraints.push_back(
                    make_column_constraint(column, "not_null", clause, explicit_name, unnamed_index++));
            } else if (is_keyword(keyword, "null")) {
                column.nullable = true;
                if (!valid_constraint_tail(TokenRange{begin + 1U, clause.last})) {
                    return std::nullopt;
                }
                constraints.push_back(
                    make_column_constraint(column, "null", clause, explicit_name, unnamed_index++));
            } else if (is_keyword(keyword, "primary")) {
                if (begin + 1U >= clause.last || !is_keyword(statement_[begin + 1U], "key") ||
                    !valid_constraint_tail(TokenRange{begin + 2U, clause.last})) {
                    return std::nullopt;
                }
                constraints.push_back(
                    make_column_constraint(column, "primary_key", clause, explicit_name, unnamed_index++));
            } else if (is_keyword(keyword, "unique")) {
                if (!valid_constraint_tail(TokenRange{begin + 1U, clause.last})) {
                    return std::nullopt;
                }
                constraints.push_back(
                    make_column_constraint(column, "unique", clause, explicit_name, unnamed_index++));
            } else if (is_keyword(keyword, "check")) {
                if (begin + 1U >= clause.last || !is_symbol(statement_[begin + 1U], "(") ||
                    !valid_balanced(statement_, TokenRange{begin + 1U, clause.last})) {
                    return std::nullopt;
                }
                constraints.push_back(
                    make_column_constraint(column, "check", clause, explicit_name, unnamed_index++));
            } else if (is_keyword(keyword, "references")) {
                if (begin + 1U >= clause.last || !is_name_token(statement_[begin + 1U]) ||
                    !valid_balanced(statement_, TokenRange{begin + 1U, clause.last})) {
                    return std::nullopt;
                }
                constraints.push_back(
                    make_column_constraint(column, "references", clause, explicit_name, unnamed_index++));
            } else if (is_keyword(keyword, "default")) {
                const auto value_range = TokenRange{begin + 1U, clause.last};
                if (!is_safe_default(value_range) || column.default_value.has_value()) {
                    return std::nullopt;
                }
                column.default_value = canonical_tokens(statement_, value_range, dialect_);
            } else if (is_keyword(keyword, "collate")) {
                if (begin + 1U >= clause.last || !is_name_token(statement_[begin + 1U]) ||
                    !valid_constraint_tail(TokenRange{begin + 2U, clause.last})) {
                    return std::nullopt;
                }
                constraints.push_back(
                    make_column_constraint(column, "collate", clause, explicit_name, unnamed_index++));
            } else if (is_keyword(keyword, "autoincrement")) {
                if (begin + 1U != clause.last || dialect_ != SqlSchemaDialect::sqlite) {
                    return std::nullopt;
                }
                constraints.push_back(
                    make_column_constraint(column, "autoincrement", clause, explicit_name, unnamed_index++));
            } else {
                return std::nullopt;
            }
        }
        return std::pair<Column, std::vector<Constraint>>{std::move(column), std::move(constraints)};
    }

    [[nodiscard]] bool valid_type_tokens(TokenRange range) const noexcept {
        for (std::size_t index = range.first; index < range.last; ++index) {
            const auto& token = statement_[index];
            if (token.kind == TokenKind::word || token.kind == TokenKind::quoted_identifier ||
                token.kind == TokenKind::number) {
                continue;
            }
            if (token.kind == TokenKind::symbol &&
                (token.value == "." || token.value == "(" || token.value == ")" || token.value == "," ||
                 token.value == "[" || token.value == "]")) {
                continue;
            }
            return false;
        }
        return valid_balanced(statement_, range);
    }

    [[nodiscard]] bool valid_constraint_tail(TokenRange range) const noexcept {
        if (range.first == range.last) {
            return true;
        }
        // Conflict clauses are a small, value-free SQLite extension accepted after column constraints.
        return range.last - range.first == 2U && is_keyword(statement_[range.first], "on") &&
               is_keyword(statement_[range.first + 1U], "conflict");
    }

    [[nodiscard]] bool is_safe_default(TokenRange range) const noexcept {
        if (range.first >= range.last) {
            return false;
        }
        if (range.last - range.first == 1U) {
            const auto& token = statement_[range.first];
            if (token.kind == TokenKind::string_literal || token.kind == TokenKind::number) {
                return true;
            }
            return is_keyword(token, "null") || is_keyword(token, "true") || is_keyword(token, "false") ||
                   is_keyword(token, "current_date") || is_keyword(token, "current_time") ||
                   is_keyword(token, "current_timestamp");
        }
        return range.last - range.first == 2U && statement_[range.first].kind == TokenKind::symbol &&
               (statement_[range.first].value == "+" || statement_[range.first].value == "-") &&
               statement_[range.first + 1U].kind == TokenKind::number;
    }

    [[nodiscard]] Constraint make_column_constraint(const Column& column, std::string_view category,
                                                    TokenRange range, const std::string& explicit_name,
                                                    std::size_t unnamed_index) const {
        Constraint constraint;
        constraint.signature = canonical_tokens(statement_, range, dialect_);
        constraint.line = statement_[range.first].line;
        constraint.column_number = statement_[range.first].column;
        constraint.key = explicit_name.empty() ? "column:" + column.name + ":" + std::string(category) + ":" +
                                                     std::to_string(unnamed_index)
                                               : "named:" + explicit_name;
        return constraint;
    }

    [[nodiscard]] ParsedAction parse_drop() {
        Action action;
        action.line = statement_.front().line;
        action.column_number = statement_.front().column;
        if (consume_keyword("table")) {
            action.kind = ActionKind::drop_table;
        } else if (consume_keyword("index")) {
            action.kind = ActionKind::drop_index;
        } else {
            return unsupported();
        }
        action.if_exists = optional_if_exists();
        if (!parse_qualified_name(action.object_name) || !optional_cascade_restrict() || !at_end()) {
            return malformed();
        }
        if (action.kind == ActionKind::drop_table) {
            action.table_name = action.object_name;
        }
        return ParsedAction{std::move(action), std::nullopt};
    }

    [[nodiscard]] bool optional_cascade_restrict() noexcept {
        if (consume_keyword("cascade") || consume_keyword("restrict")) {
            return true;
        }
        return true;
    }

    [[nodiscard]] ParsedAction parse_alter() {
        Action action;
        action.line = statement_.front().line;
        action.column_number = statement_.front().column;
        if (!consume_keyword("table") || !parse_qualified_name(action.table_name)) {
            return malformed();
        }
        if (consume_keyword("add")) {
            if (consume_keyword("column")) {
                const auto parsed = parse_column(TokenRange{position_, statement_.size()});
                if (!parsed.has_value()) {
                    return unsupported();
                }
                action.kind = ActionKind::add_column;
                action.column = parsed->first;
                action.object_name = action.column.name;
                action.table.name = action.table_name;
                action.table.columns.emplace(action.column.name, action.column);
                for (const auto& constraint : parsed->second) {
                    action.table.constraints.emplace(constraint.key, constraint);
                }
                return ParsedAction{std::move(action), std::nullopt};
            }
            if (is_keyword(statement_[position_], "constraint") ||
                is_keyword(statement_[position_], "primary") || is_keyword(statement_[position_], "unique") ||
                is_keyword(statement_[position_], "check") || is_keyword(statement_[position_], "foreign")) {
                if (dialect_ == SqlSchemaDialect::sqlite) {
                    return unsupported();
                }
                const auto constraint = parse_table_constraint(TokenRange{position_, statement_.size()});
                if (!constraint.has_value()) {
                    return unsupported();
                }
                action.kind = ActionKind::add_constraint;
                action.constraint = *constraint;
                action.object_name = constraint->key;
                return ParsedAction{std::move(action), std::nullopt};
            }
            const auto parsed = parse_column(TokenRange{position_, statement_.size()});
            if (!parsed.has_value()) {
                return unsupported();
            }
            action.kind = ActionKind::add_column;
            action.column = parsed->first;
            action.object_name = action.column.name;
            action.table.name = action.table_name;
            action.table.columns.emplace(action.column.name, action.column);
            return ParsedAction{std::move(action), std::nullopt};
        }
        if (consume_keyword("drop")) {
            if (consume_keyword("column")) {
                action.kind = ActionKind::drop_column;
                const auto name = take_name();
                if (!name.has_value() || !optional_cascade_restrict() || !at_end()) {
                    return malformed();
                }
                action.object_name = *name;
                return ParsedAction{std::move(action), std::nullopt};
            }
            if (consume_keyword("constraint")) {
                if (dialect_ == SqlSchemaDialect::sqlite) {
                    return unsupported();
                }
                action.kind = ActionKind::drop_constraint;
                const auto name = take_name();
                if (!name.has_value() || !optional_cascade_restrict() || !at_end()) {
                    return malformed();
                }
                action.object_name = *name;
                return ParsedAction{std::move(action), std::nullopt};
            }
            const auto name = take_name();
            if (dialect_ != SqlSchemaDialect::sqlite || !name.has_value() || !optional_cascade_restrict() ||
                !at_end()) {
                return unsupported();
            }
            action.kind = ActionKind::drop_column;
            action.object_name = *name;
            return ParsedAction{std::move(action), std::nullopt};
        }
        if (consume_keyword("alter")) {
            if (dialect_ != SqlSchemaDialect::postgresql) {
                return unsupported();
            }
            static_cast<void>(consume_keyword("column"));
            const auto name = take_name();
            if (!name.has_value()) {
                return malformed();
            }
            action.object_name = *name;
            if (consume_keyword("type") || consume_keyword("set_data_type")) {
                if (position_ >= statement_.size() ||
                    !valid_type_tokens(TokenRange{position_, statement_.size()})) {
                    return malformed();
                }
                action.kind = ActionKind::alter_type;
                action.detail =
                    canonical_tokens(statement_, TokenRange{position_, statement_.size()}, dialect_);
                return ParsedAction{std::move(action), std::nullopt};
            }
            if (consume_keyword("set")) {
                if (consume_keyword("not")) {
                    if (!consume_keyword("null") || !at_end()) {
                        return malformed();
                    }
                    action.kind = ActionKind::set_not_null;
                    return ParsedAction{std::move(action), std::nullopt};
                }
                if (!consume_keyword("default") ||
                    !is_safe_default(TokenRange{position_, statement_.size()})) {
                    return unsupported();
                }
                action.kind = ActionKind::set_default;
                action.detail =
                    canonical_tokens(statement_, TokenRange{position_, statement_.size()}, dialect_);
                return ParsedAction{std::move(action), std::nullopt};
            }
            if (consume_keyword("drop")) {
                if (consume_keyword("not")) {
                    if (!consume_keyword("null") || !at_end()) {
                        return malformed();
                    }
                    action.kind = ActionKind::drop_not_null;
                    return ParsedAction{std::move(action), std::nullopt};
                }
                if (!consume_keyword("default") || !at_end()) {
                    return malformed();
                }
                action.kind = ActionKind::drop_default;
                return ParsedAction{std::move(action), std::nullopt};
            }
            return unsupported();
        }
        return unsupported();
    }

    [[nodiscard]] ParsedAction unsupported() const {
        const auto* token = peek();
        const auto& location = token == nullptr ? statement_.front() : *token;
        return ParsedAction{std::nullopt, ParseIssue{SqlSchemaFindingKind::unsupported_statement,
                                                     location.line, location.column}};
    }

    [[nodiscard]] ParsedAction malformed() const {
        const auto* token = peek();
        const auto& location = token == nullptr ? statement_.front() : *token;
        return ParsedAction{std::nullopt, ParseIssue{SqlSchemaFindingKind::malformed_statement, location.line,
                                                     location.column}};
    }

    const Statement& statement_;
    SqlSchemaDialect dialect_;
    std::size_t position_{};
};

[[nodiscard]] std::string escape_pointer(std::string_view value) {
    std::string result;
    for (const char character : value) {
        if (character == '~') {
            result += "~0";
        } else if (character == '/') {
            result += "~1";
        } else {
            result.push_back(character);
        }
    }
    return result;
}

void add_finding(SqlSchemaMigrationDiffReport& report, SqlSchemaFindingKind kind,
                 SqlSchemaFindingSeverity severity, SqlSchemaInputSource source, std::size_t line,
                 std::size_t column, std::string location, std::string message) {
    if (report.findings.size() >= kSqlSchemaDiffMaximumFindings ||
        location.size() + message.size() + 64U >
            kSqlSchemaDiffMaximumResultBytes -
                std::min(report.result_bytes, kSqlSchemaDiffMaximumResultBytes)) {
        report.findings_truncated = true;
        return;
    }
    report.result_bytes += location.size() + message.size() + 64U;
    ++report.finding_count;
    if (severity == SqlSchemaFindingSeverity::potentially_destructive) {
        ++report.potentially_destructive_count;
    }
    if (kind == SqlSchemaFindingKind::unsupported_statement) {
        ++report.unsupported_statement_count;
    }
    if (kind == SqlSchemaFindingKind::malformed_statement) {
        ++report.malformed_statement_count;
    }
    report.findings.push_back(SqlSchemaMigrationFinding{kind, severity, source, line, column,
                                                        std::move(location), std::move(message)});
}

[[nodiscard]] std::string table_location(std::string_view table) {
    return "/tables/" + escape_pointer(table);
}

[[nodiscard]] bool apply_action(Schema& schema, const Action& action, SqlSchemaInputSource source,
                                SqlSchemaMigrationDiffReport& report, std::stop_token cancellation,
                                bool allow_external_references = false) {
    if (cancellation.stop_requested()) {
        return false;
    }
    const auto table_position = schema.tables.find(action.table_name);
    switch (action.kind) {
    case ActionKind::create_table: {
        if (schema.tables.contains(action.table_name)) {
            if (!action.if_exists) {
                add_finding(report, SqlSchemaFindingKind::malformed_statement,
                            SqlSchemaFindingSeverity::error, source, action.line, action.column_number,
                            "/tables", "A table definition is duplicated in this input.");
            }
            return true;
        }
        schema.tables.emplace(action.table_name, action.table);
        return true;
    }
    case ActionKind::drop_table:
        if (table_position == schema.tables.end()) {
            if (!action.if_exists && !allow_external_references) {
                add_finding(report, SqlSchemaFindingKind::malformed_statement,
                            SqlSchemaFindingSeverity::error, source, action.line, action.column_number,
                            "/tables", "A table removal refers to a table that is absent from this input.");
            }
        } else {
            schema.tables.erase(table_position);
            for (auto index = schema.indexes.begin(); index != schema.indexes.end();) {
                if (index->second.table == action.table_name) {
                    index = schema.indexes.erase(index);
                } else {
                    ++index;
                }
            }
        }
        return true;
    case ActionKind::create_index: {
        if (schema.indexes.contains(action.index.name)) {
            if (!action.if_exists) {
                add_finding(report, SqlSchemaFindingKind::malformed_statement,
                            SqlSchemaFindingSeverity::error, source, action.line, action.column_number,
                            "/indexes", "An index definition is duplicated in this input.");
            }
            return true;
        }
        schema.indexes.emplace(action.index.name, action.index);
        return true;
    }
    case ActionKind::drop_index: {
        const auto index = schema.indexes.find(action.object_name);
        if (index == schema.indexes.end()) {
            if (!action.if_exists && !allow_external_references) {
                add_finding(report, SqlSchemaFindingKind::malformed_statement,
                            SqlSchemaFindingSeverity::error, source, action.line, action.column_number,
                            "/indexes",
                            "An index removal refers to an index that is absent from this input.");
            }
        } else {
            schema.indexes.erase(index);
        }
        return true;
    }
    case ActionKind::add_column:
        if (table_position == schema.tables.end()) {
            if (!allow_external_references) {
                add_finding(report, SqlSchemaFindingKind::malformed_statement,
                            SqlSchemaFindingSeverity::error, source, action.line, action.column_number,
                            table_location(action.table_name),
                            "A column addition refers to a table that is absent from this input.");
            }
            return true;
        }
        if (!table_position->second.columns.emplace(action.column.name, action.column).second) {
            add_finding(report, SqlSchemaFindingKind::malformed_statement, SqlSchemaFindingSeverity::error,
                        source, action.line, action.column_number,
                        table_location(action.table_name) + "/columns",
                        "A column definition is duplicated in this input.");
        }
        return true;
    case ActionKind::drop_column:
        if (table_position == schema.tables.end()) {
            if (!allow_external_references) {
                add_finding(report, SqlSchemaFindingKind::malformed_statement,
                            SqlSchemaFindingSeverity::error, source, action.line, action.column_number,
                            table_location(action.table_name) + "/columns",
                            "A column removal refers to a table or column that is absent from this input.");
            }
        } else if (table_position->second.columns.erase(action.object_name) == 0U) {
            add_finding(report, SqlSchemaFindingKind::malformed_statement, SqlSchemaFindingSeverity::error,
                        source, action.line, action.column_number,
                        table_location(action.table_name) + "/columns",
                        "A column removal refers to a table or column that is absent from this input.");
        }
        return true;
    case ActionKind::alter_type:
    case ActionKind::set_not_null:
    case ActionKind::drop_not_null:
    case ActionKind::set_default:
    case ActionKind::drop_default: {
        if (table_position == schema.tables.end()) {
            if (!allow_external_references) {
                add_finding(report, SqlSchemaFindingKind::malformed_statement,
                            SqlSchemaFindingSeverity::error, source, action.line, action.column_number,
                            table_location(action.table_name),
                            "A column alteration refers to a table that is absent from this input.");
            }
            return true;
        }
        auto column = table_position->second.columns.find(action.object_name);
        if (column == table_position->second.columns.end()) {
            add_finding(report, SqlSchemaFindingKind::malformed_statement, SqlSchemaFindingSeverity::error,
                        source, action.line, action.column_number,
                        table_location(action.table_name) + "/columns",
                        "A column alteration refers to a column that is absent from this input.");
            return true;
        }
        if (action.kind == ActionKind::alter_type) {
            column->second.type = action.detail;
        } else if (action.kind == ActionKind::set_not_null) {
            column->second.nullable = false;
        } else if (action.kind == ActionKind::drop_not_null) {
            column->second.nullable = true;
        } else if (action.kind == ActionKind::set_default) {
            column->second.default_value = action.detail;
        } else {
            column->second.default_value.reset();
        }
        return true;
    }
    case ActionKind::add_constraint:
        if (table_position == schema.tables.end()) {
            if (!allow_external_references) {
                add_finding(report, SqlSchemaFindingKind::malformed_statement,
                            SqlSchemaFindingSeverity::error, source, action.line, action.column_number,
                            table_location(action.table_name),
                            "A constraint addition refers to a table that is absent from this input.");
            }
            return true;
        }
        table_position->second.constraints.emplace(action.constraint.key, action.constraint);
        return true;
    case ActionKind::drop_constraint:
        if (table_position == schema.tables.end()) {
            if (!allow_external_references) {
                add_finding(report, SqlSchemaFindingKind::malformed_statement,
                            SqlSchemaFindingSeverity::error, source, action.line, action.column_number,
                            table_location(action.table_name) + "/constraints",
                            "A constraint removal refers to a table or named constraint that is absent from "
                            "this input.");
            }
        } else if (table_position->second.constraints.erase("named:" + action.object_name) == 0U) {
            add_finding(
                report, SqlSchemaFindingKind::malformed_statement, SqlSchemaFindingSeverity::error, source,
                action.line, action.column_number, table_location(action.table_name) + "/constraints",
                "A constraint removal refers to a table or named constraint that is absent from this input.");
        }
        return true;
    }
    return true;
}

struct ParsedSchema {
    Schema schema;
    std::vector<Action> actions;
};

[[nodiscard]] OperationResult<ParsedSchema> parse_schema(std::string_view input, SqlSchemaDialect dialect,
                                                         SqlSchemaInputSource source,
                                                         SqlSchemaMigrationDiffReport& report,
                                                         std::stop_token cancellation,
                                                         bool allow_external_references = false) {
    auto lexed = Lexer(input, dialect, cancellation).run();
    if (std::holds_alternative<OperationError>(lexed)) {
        return std::get<OperationError>(std::move(lexed));
    }
    auto result = std::get<LexResult>(std::move(lexed));
    for (auto& finding : result.findings) {
        add_finding(report, finding.kind, finding.severity, source, finding.line, finding.column,
                    std::move(finding.location), std::move(finding.message));
    }
    ParsedSchema parsed;
    for (std::size_t index = 0U; index < result.statements.size(); ++index) {
        if ((index & 0xFFU) == 0U && cancellation.stop_requested()) {
            return cancelled_error();
        }
        auto outcome = StatementParser(result.statements[index], dialect).parse();
        if (outcome.issue.has_value()) {
            const auto& issue = *outcome.issue;
            const bool malformed = issue.kind == SqlSchemaFindingKind::malformed_statement;
            add_finding(
                report, issue.kind,
                malformed ? SqlSchemaFindingSeverity::error : SqlSchemaFindingSeverity::warning, source,
                issue.line, issue.column, "/statements",
                malformed ? "A statement does not match the supported SQL grammar."
                          : "A statement uses a SQL construct outside the supported subset and was skipped.");
            continue;
        }
        if (outcome.action.has_value()) {
            if (!apply_action(parsed.schema, *outcome.action, source, report, cancellation,
                              allow_external_references)) {
                return cancelled_error();
            }
            parsed.actions.push_back(std::move(*outcome.action));
        }
    }
    return parsed;
}

void compare_constraints(const Table& previous, const Table& current, std::string_view table_name,
                         SqlSchemaMigrationDiffReport& report) {
    const auto location = table_location(table_name) + "/constraints/";
    for (const auto& [key, old_constraint] : previous.constraints) {
        const auto found = current.constraints.find(key);
        if (found == current.constraints.end() || found->second.signature != old_constraint.signature) {
            const std::string path = location + escape_pointer(key);
            add_finding(report, SqlSchemaFindingKind::constraint_removed, SqlSchemaFindingSeverity::warning,
                        SqlSchemaInputSource::previous_schema, old_constraint.line,
                        old_constraint.column_number, path,
                        "A constraint from the previous schema is absent or has a changed definition.");
        }
    }
    for (const auto& [key, new_constraint] : current.constraints) {
        const auto found = previous.constraints.find(key);
        if (found == previous.constraints.end() || found->second.signature != new_constraint.signature) {
            const std::string path = location + escape_pointer(key);
            add_finding(report, SqlSchemaFindingKind::constraint_added,
                        SqlSchemaFindingSeverity::potentially_destructive,
                        SqlSchemaInputSource::current_schema, new_constraint.line,
                        new_constraint.column_number, path,
                        "A new or changed constraint may reject rows that already exist.");
        }
    }
}

void compare_schemas(const Schema& previous, const Schema& current, SqlSchemaMigrationDiffReport& report,
                     std::stop_token cancellation) {
    report.previous_table_count = previous.tables.size();
    report.current_table_count = current.tables.size();
    report.previous_index_count = previous.indexes.size();
    report.current_index_count = current.indexes.size();
    for (const auto& [name, old_table] : previous.tables) {
        if (cancellation.stop_requested()) {
            return;
        }
        const auto found = current.tables.find(name);
        if (found == current.tables.end()) {
            add_finding(report, SqlSchemaFindingKind::table_removed,
                        SqlSchemaFindingSeverity::potentially_destructive,
                        SqlSchemaInputSource::previous_schema, old_table.line, old_table.column_number,
                        table_location(name),
                        "A table was removed; its stored rows may become inaccessible.");
            continue;
        }
        const auto& new_table = found->second;
        for (const auto& [column_name, old_column] : old_table.columns) {
            const auto new_column_position = new_table.columns.find(column_name);
            const auto path = table_location(name) + "/columns/" + escape_pointer(column_name);
            if (new_column_position == new_table.columns.end()) {
                add_finding(report, SqlSchemaFindingKind::column_removed,
                            SqlSchemaFindingSeverity::potentially_destructive,
                            SqlSchemaInputSource::previous_schema, old_column.line, old_column.column_number,
                            path,
                            "A column was removed; its stored values may be lost or become inaccessible.");
                continue;
            }
            const auto& new_column = new_column_position->second;
            if (old_column.type != new_column.type) {
                add_finding(report, SqlSchemaFindingKind::column_type_changed,
                            SqlSchemaFindingSeverity::potentially_destructive,
                            SqlSchemaInputSource::current_schema, new_column.line, new_column.column_number,
                            path,
                            "A column type changed; conversion and truncation safety cannot be inferred.");
            }
            if (old_column.nullable != new_column.nullable) {
                const bool tightened = old_column.nullable && !new_column.nullable;
                add_finding(
                    report, SqlSchemaFindingKind::column_nullability_changed,
                    tightened ? SqlSchemaFindingSeverity::potentially_destructive
                              : SqlSchemaFindingSeverity::non_breaking,
                    SqlSchemaInputSource::current_schema, new_column.line, new_column.column_number, path,
                    tightened ? "The column now rejects null values and existing rows may violate the rule."
                              : "The column now permits null values.");
            }
            if (old_column.default_value != new_column.default_value) {
                add_finding(
                    report, SqlSchemaFindingKind::column_default_changed, SqlSchemaFindingSeverity::warning,
                    SqlSchemaInputSource::current_schema, new_column.line, new_column.column_number, path,
                    "A column default changed; the default expression is not included in this report.");
            }
        }
        for (const auto& [column_name, new_column] : new_table.columns) {
            if (!old_table.columns.contains(column_name)) {
                const bool risky = !new_column.nullable && !new_column.default_value.has_value();
                add_finding(
                    report, SqlSchemaFindingKind::column_added,
                    risky ? SqlSchemaFindingSeverity::potentially_destructive
                          : SqlSchemaFindingSeverity::non_breaking,
                    SqlSchemaInputSource::current_schema, new_column.line, new_column.column_number,
                    table_location(name) + "/columns/" + escape_pointer(column_name),
                    risky ? "A required column has no default and may prevent migration of existing rows."
                          : "A column was added to the table.");
            }
        }
        compare_constraints(old_table, new_table, name, report);
    }
    for (const auto& [name, new_table] : current.tables) {
        if (!previous.tables.contains(name)) {
            add_finding(report, SqlSchemaFindingKind::table_added, SqlSchemaFindingSeverity::non_breaking,
                        SqlSchemaInputSource::current_schema, new_table.line, new_table.column_number,
                        table_location(name), "A table was added to the schema.");
        }
    }
    for (const auto& [name, old_index] : previous.indexes) {
        const auto found = current.indexes.find(name);
        const auto path = "/indexes/" + escape_pointer(name);
        if (found == current.indexes.end()) {
            add_finding(report, SqlSchemaFindingKind::index_removed, SqlSchemaFindingSeverity::warning,
                        SqlSchemaInputSource::previous_schema, old_index.line, old_index.column_number, path,
                        "An index was removed; query performance may change.");
        } else if (found->second.definition != old_index.definition) {
            add_finding(report, SqlSchemaFindingKind::index_definition_changed,
                        SqlSchemaFindingSeverity::warning, SqlSchemaInputSource::current_schema,
                        found->second.line, found->second.column_number, path,
                        "An index definition changed; query performance may change.");
        }
    }
    for (const auto& [name, new_index] : current.indexes) {
        if (!previous.indexes.contains(name)) {
            add_finding(report, SqlSchemaFindingKind::index_added, SqlSchemaFindingSeverity::non_breaking,
                        SqlSchemaInputSource::current_schema, new_index.line, new_index.column_number,
                        "/indexes/" + escape_pointer(name), "An index was added to the schema.");
        }
    }
}

void add_migration_action_findings(const Action& action, SqlSchemaMigrationDiffReport& report) {
    const auto table_path = table_location(action.table_name);
    const auto column_path = table_path + "/columns/" + escape_pointer(action.object_name);
    switch (action.kind) {
    case ActionKind::create_table:
        add_finding(report, SqlSchemaFindingKind::table_added, SqlSchemaFindingSeverity::non_breaking,
                    SqlSchemaInputSource::migration, action.line, action.column_number,
                    table_location(action.table_name), "The migration creates a table.");
        for (const auto& [name, column] : action.table.columns) {
            const bool risky = !column.nullable && !column.default_value.has_value();
            add_finding(report, SqlSchemaFindingKind::column_added,
                        risky ? SqlSchemaFindingSeverity::potentially_destructive
                              : SqlSchemaFindingSeverity::non_breaking,
                        SqlSchemaInputSource::migration, column.line, column.column_number,
                        table_path + "/columns/" + escape_pointer(name),
                        risky ? "The migration creates a required column without a default."
                              : "The migration creates a column.");
        }
        for (const auto& [name, constraint] : action.table.constraints) {
            add_finding(report, SqlSchemaFindingKind::constraint_added,
                        SqlSchemaFindingSeverity::potentially_destructive, SqlSchemaInputSource::migration,
                        constraint.line, constraint.column_number,
                        table_path + "/constraints/" + escape_pointer(name),
                        "The migration creates a constraint that may reject future or existing rows.");
        }
        break;
    case ActionKind::drop_table:
        add_finding(report, SqlSchemaFindingKind::table_removed,
                    SqlSchemaFindingSeverity::potentially_destructive, SqlSchemaInputSource::migration,
                    action.line, action.column_number, table_location(action.table_name),
                    "The migration drops a table and may make its stored rows inaccessible.");
        break;
    case ActionKind::create_index:
        add_finding(report, SqlSchemaFindingKind::index_added, SqlSchemaFindingSeverity::non_breaking,
                    SqlSchemaInputSource::migration, action.line, action.column_number,
                    "/indexes/" + escape_pointer(action.index.name), "The migration creates an index.");
        break;
    case ActionKind::drop_index:
        add_finding(report, SqlSchemaFindingKind::index_removed, SqlSchemaFindingSeverity::warning,
                    SqlSchemaInputSource::migration, action.line, action.column_number,
                    "/indexes/" + escape_pointer(action.object_name),
                    "The migration drops an index; query performance may change.");
        break;
    case ActionKind::add_column: {
        const bool risky = !action.column.nullable && !action.column.default_value.has_value();
        add_finding(
            report, SqlSchemaFindingKind::column_added,
            risky ? SqlSchemaFindingSeverity::potentially_destructive
                  : SqlSchemaFindingSeverity::non_breaking,
            SqlSchemaInputSource::migration, action.column.line, action.column.column_number, column_path,
            risky ? "The migration adds a required column without a default; existing rows may block it."
                  : "The migration adds a column.");
        break;
    }
    case ActionKind::drop_column:
        add_finding(report, SqlSchemaFindingKind::column_removed,
                    SqlSchemaFindingSeverity::potentially_destructive, SqlSchemaInputSource::migration,
                    action.line, action.column_number, column_path,
                    "The migration drops a column and may discard its stored values.");
        break;
    case ActionKind::alter_type:
        add_finding(
            report, SqlSchemaFindingKind::column_type_changed,
            SqlSchemaFindingSeverity::potentially_destructive, SqlSchemaInputSource::migration, action.line,
            action.column_number, column_path,
            "The migration changes a column type; conversion and truncation safety cannot be inferred.");
        break;
    case ActionKind::set_not_null:
        add_finding(report, SqlSchemaFindingKind::column_nullability_changed,
                    SqlSchemaFindingSeverity::potentially_destructive, SqlSchemaInputSource::migration,
                    action.line, action.column_number, column_path,
                    "The migration enforces NOT NULL and existing rows may violate the rule.");
        break;
    case ActionKind::drop_not_null:
        add_finding(report, SqlSchemaFindingKind::column_nullability_changed,
                    SqlSchemaFindingSeverity::non_breaking, SqlSchemaInputSource::migration, action.line,
                    action.column_number, column_path, "The migration permits null values.");
        break;
    case ActionKind::set_default:
    case ActionKind::drop_default:
        add_finding(report, SqlSchemaFindingKind::column_default_changed, SqlSchemaFindingSeverity::warning,
                    SqlSchemaInputSource::migration, action.line, action.column_number, column_path,
                    "The migration changes a column default; the expression is not included in this report.");
        break;
    case ActionKind::add_constraint:
        add_finding(report, SqlSchemaFindingKind::constraint_added,
                    SqlSchemaFindingSeverity::potentially_destructive, SqlSchemaInputSource::migration,
                    action.line, action.column_number,
                    table_path + "/constraints/" + escape_pointer(action.constraint.key),
                    "The migration adds a constraint that may reject rows already in the table.");
        break;
    case ActionKind::drop_constraint:
        add_finding(report, SqlSchemaFindingKind::constraint_removed, SqlSchemaFindingSeverity::warning,
                    SqlSchemaInputSource::migration, action.line, action.column_number,
                    table_path + "/constraints/" + escape_pointer(action.object_name),
                    "The migration removes a constraint and may weaken data integrity checks.");
        break;
    }
}

[[nodiscard]] OperationResult<bool> validate_input(std::string_view input) {
    if (input.size() > kSqlSchemaDiffMaximumInputBytes) {
        return invalid_input("SQL input exceeds the one-megabyte limit.");
    }
    if (!valid_utf8(input)) {
        return invalid_input("SQL input must be valid UTF-8.");
    }
    return true;
}

} // namespace

OperationResult<SqlSchemaMigrationDiffReport> diff_sql_schema_snapshots(std::string_view previous_schema,
                                                                        std::string_view current_schema,
                                                                        SqlSchemaDialect dialect,
                                                                        std::stop_token cancellation) {
    if (auto valid = validate_input(previous_schema); std::holds_alternative<OperationError>(valid)) {
        return std::get<OperationError>(std::move(valid));
    }
    if (auto valid = validate_input(current_schema); std::holds_alternative<OperationError>(valid)) {
        return std::get<OperationError>(std::move(valid));
    }
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    try {
        SqlSchemaMigrationDiffReport report;
        report.dialect = dialect;
        auto previous = parse_schema(previous_schema, dialect, SqlSchemaInputSource::previous_schema, report,
                                     cancellation);
        if (std::holds_alternative<OperationError>(previous)) {
            return std::get<OperationError>(std::move(previous));
        }
        auto current =
            parse_schema(current_schema, dialect, SqlSchemaInputSource::current_schema, report, cancellation);
        if (std::holds_alternative<OperationError>(current)) {
            return std::get<OperationError>(std::move(current));
        }
        const auto& old_schema = std::get<ParsedSchema>(previous).schema;
        const auto& new_schema = std::get<ParsedSchema>(current).schema;
        compare_schemas(old_schema, new_schema, report, cancellation);
        if (cancellation.stop_requested()) {
            return cancelled_error();
        }
        return report;
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error,
                              "SQL schema analysis could not allocate bounded working memory."};
    }
}

OperationResult<SqlSchemaMigrationDiffReport>
analyze_sql_migration(std::string_view migration, SqlSchemaDialect dialect, std::stop_token cancellation) {
    if (auto valid = validate_input(migration); std::holds_alternative<OperationError>(valid)) {
        return std::get<OperationError>(std::move(valid));
    }
    if (cancellation.stop_requested()) {
        return cancelled_error();
    }
    try {
        SqlSchemaMigrationDiffReport report;
        report.dialect = dialect;
        auto parsed =
            parse_schema(migration, dialect, SqlSchemaInputSource::migration, report, cancellation, true);
        if (std::holds_alternative<OperationError>(parsed)) {
            return std::get<OperationError>(std::move(parsed));
        }
        const auto& actions = std::get<ParsedSchema>(parsed).actions;
        for (std::size_t index = 0U; index < actions.size(); ++index) {
            if ((index & 0xFFU) == 0U && cancellation.stop_requested()) {
                return cancelled_error();
            }
            add_migration_action_findings(actions[index], report);
        }
        report.current_table_count = std::get<ParsedSchema>(parsed).schema.tables.size();
        report.current_index_count = std::get<ParsedSchema>(parsed).schema.indexes.size();
        if (cancellation.stop_requested()) {
            return cancelled_error();
        }
        return report;
    } catch (const std::bad_alloc&) {
        return OperationError{OperationErrorCode::internal_error,
                              "SQL migration analysis could not allocate bounded working memory."};
    }
}

std::string_view to_string(SqlSchemaDialect dialect) noexcept {
    switch (dialect) {
    case SqlSchemaDialect::sqlite:
        return "sqlite";
    case SqlSchemaDialect::postgresql:
        return "postgresql";
    }
    return "unknown";
}

std::string_view to_string(SqlSchemaFindingKind kind) noexcept {
    switch (kind) {
    case SqlSchemaFindingKind::table_added:
        return "table_added";
    case SqlSchemaFindingKind::table_removed:
        return "table_removed";
    case SqlSchemaFindingKind::column_added:
        return "column_added";
    case SqlSchemaFindingKind::column_removed:
        return "column_removed";
    case SqlSchemaFindingKind::column_type_changed:
        return "column_type_changed";
    case SqlSchemaFindingKind::column_nullability_changed:
        return "column_nullability_changed";
    case SqlSchemaFindingKind::column_default_changed:
        return "column_default_changed";
    case SqlSchemaFindingKind::index_added:
        return "index_added";
    case SqlSchemaFindingKind::index_removed:
        return "index_removed";
    case SqlSchemaFindingKind::index_definition_changed:
        return "index_definition_changed";
    case SqlSchemaFindingKind::constraint_added:
        return "constraint_added";
    case SqlSchemaFindingKind::constraint_removed:
        return "constraint_removed";
    case SqlSchemaFindingKind::migration_potentially_destructive:
        return "migration_potentially_destructive";
    case SqlSchemaFindingKind::unsupported_statement:
        return "unsupported_statement";
    case SqlSchemaFindingKind::malformed_statement:
        return "malformed_statement";
    }
    return "unknown";
}

std::string_view to_string(SqlSchemaFindingSeverity severity) noexcept {
    switch (severity) {
    case SqlSchemaFindingSeverity::informational:
        return "informational";
    case SqlSchemaFindingSeverity::non_breaking:
        return "non_breaking";
    case SqlSchemaFindingSeverity::warning:
        return "warning";
    case SqlSchemaFindingSeverity::potentially_destructive:
        return "potentially_destructive";
    case SqlSchemaFindingSeverity::error:
        return "error";
    }
    return "unknown";
}

std::string_view to_string(SqlSchemaInputSource source) noexcept {
    switch (source) {
    case SqlSchemaInputSource::previous_schema:
        return "previous_schema";
    case SqlSchemaInputSource::current_schema:
        return "current_schema";
    case SqlSchemaInputSource::migration:
        return "migration";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
