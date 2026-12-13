// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kSqlSchemaDiffMaximumInputBytes = 1U << 20U;
inline constexpr std::size_t kSqlSchemaDiffMaximumTokens = 100'000U;
inline constexpr std::size_t kSqlSchemaDiffMaximumDepth = 64U;
inline constexpr std::size_t kSqlSchemaDiffMaximumFindings = 5'000U;
inline constexpr std::size_t kSqlSchemaDiffMaximumResultBytes = 4U << 20U;

enum class SqlSchemaDialect { sqlite, postgresql };

enum class SqlSchemaFindingKind {
    table_added,
    table_removed,
    column_added,
    column_removed,
    column_type_changed,
    column_nullability_changed,
    column_default_changed,
    index_added,
    index_removed,
    index_definition_changed,
    constraint_added,
    constraint_removed,
    migration_potentially_destructive,
    unsupported_statement,
    malformed_statement
};

enum class SqlSchemaFindingSeverity { informational, non_breaking, warning, potentially_destructive, error };

enum class SqlSchemaInputSource { previous_schema, current_schema, migration };

struct SqlSchemaMigrationFinding {
    SqlSchemaFindingKind kind{SqlSchemaFindingKind::unsupported_statement};
    SqlSchemaFindingSeverity severity{SqlSchemaFindingSeverity::warning};
    SqlSchemaInputSource source{SqlSchemaInputSource::current_schema};
    std::size_t line{1U};
    std::size_t column{1U};
    std::string location;
    // Messages describe impact without echoing SQL, literals, comments, or default values.
    std::string message;
};

struct SqlSchemaMigrationDiffReport {
    SqlSchemaDialect dialect{SqlSchemaDialect::sqlite};
    std::size_t previous_table_count{};
    std::size_t current_table_count{};
    std::size_t previous_index_count{};
    std::size_t current_index_count{};
    std::size_t finding_count{};
    std::size_t potentially_destructive_count{};
    std::size_t unsupported_statement_count{};
    std::size_t malformed_statement_count{};
    std::size_t result_bytes{};
    std::vector<SqlSchemaMigrationFinding> findings;
    bool findings_truncated{};
};

// Compares bounded DDL snapshots from a conservative SQLite/PostgreSQL subset. It parses SQL only;
// statements are never executed. Supported statements are CREATE TABLE, CREATE [UNIQUE] INDEX,
// DROP TABLE/INDEX, and a limited ALTER TABLE form. Table definitions support named columns,
// simple types, literal defaults, nullability, primary/unique/check/foreign-key constraints, and
// indexes over named columns. It does not expand schema-qualified object names, execute functions,
// infer data-conversion safety, or parse vendor extensions. Unsupported or malformed statements
// are reported, and unsupported statements are skipped without partial application.
[[nodiscard]] OperationResult<SqlSchemaMigrationDiffReport>
diff_sql_schema_snapshots(std::string_view previous_schema, std::string_view current_schema,
                          SqlSchemaDialect dialect, std::stop_token cancellation = {});

// Inspects a migration script without applying it. The same DDL subset is recognized. Dropping
// tables/columns, changing a column type, enforcing NOT NULL, or adding constraints is reported as
// potentially destructive; this is a conservative risk signal, not a database execution plan.
[[nodiscard]] OperationResult<SqlSchemaMigrationDiffReport>
analyze_sql_migration(std::string_view migration, SqlSchemaDialect dialect,
                      std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(SqlSchemaDialect dialect) noexcept;
[[nodiscard]] std::string_view to_string(SqlSchemaFindingKind kind) noexcept;
[[nodiscard]] std::string_view to_string(SqlSchemaFindingSeverity severity) noexcept;
[[nodiscard]] std::string_view to_string(SqlSchemaInputSource source) noexcept;

} // namespace nudglet::diagnostics
