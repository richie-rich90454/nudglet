// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/sql_schema_migration_diff.h"

#include <catch2/catch_test_macros.hpp>

#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::analyze_sql_migration;
using nudglet::diagnostics::diff_sql_schema_snapshots;
using nudglet::diagnostics::SqlSchemaDialect;
using nudglet::diagnostics::SqlSchemaFindingKind;
using nudglet::diagnostics::SqlSchemaFindingSeverity;
using nudglet::diagnostics::SqlSchemaMigrationDiffReport;

SqlSchemaMigrationDiffReport report_of(const OperationResult<SqlSchemaMigrationDiffReport>& result) {
    REQUIRE(std::holds_alternative<SqlSchemaMigrationDiffReport>(result));
    return std::get<SqlSchemaMigrationDiffReport>(result);
}

OperationError error_of(const OperationResult<SqlSchemaMigrationDiffReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

bool has_kind(const SqlSchemaMigrationDiffReport& report, SqlSchemaFindingKind kind) {
    for (const auto& finding : report.findings) {
        if (finding.kind == kind) {
            return true;
        }
    }
    return false;
}

bool has_severity(const SqlSchemaMigrationDiffReport& report, SqlSchemaFindingSeverity severity) {
    for (const auto& finding : report.findings) {
        if (finding.severity == severity) {
            return true;
        }
    }
    return false;
}

TEST_CASE("SQL Schema Diff reports table, column, constraint, and index changes") {
    constexpr std::string_view previous =
        "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER DEFAULT 0);\n"
        "CREATE INDEX idx_users_name ON users(name);\n";
    constexpr std::string_view current =
        "CREATE TABLE users (id BIGINT PRIMARY KEY, name TEXT, active BOOLEAN NOT NULL DEFAULT TRUE);\n"
        "CREATE INDEX idx_users_name ON users(name);\n"
        "CREATE TABLE audit (id INTEGER PRIMARY KEY);\n";

    const auto report = report_of(diff_sql_schema_snapshots(previous, current, SqlSchemaDialect::postgresql));
    CHECK(report.dialect == SqlSchemaDialect::postgresql);
    CHECK(report.previous_table_count == 1U);
    CHECK(report.current_table_count == 2U);
    CHECK(report.previous_index_count == 1U);
    CHECK(report.current_index_count == 1U);
    CHECK(has_kind(report, SqlSchemaFindingKind::column_type_changed));
    CHECK(has_kind(report, SqlSchemaFindingKind::column_removed));
    CHECK(has_kind(report, SqlSchemaFindingKind::column_added));
    CHECK(has_kind(report, SqlSchemaFindingKind::column_nullability_changed));
    CHECK(has_kind(report, SqlSchemaFindingKind::table_added));
    CHECK(has_severity(report, SqlSchemaFindingSeverity::potentially_destructive));
}

TEST_CASE("SQL migration analysis highlights destructive operations without executing SQL") {
    constexpr std::string_view migration = "ALTER TABLE users ADD COLUMN required_name TEXT NOT NULL;\n"
                                           "ALTER TABLE users ALTER COLUMN amount TYPE BIGINT;\n"
                                           "ALTER TABLE users ALTER COLUMN active SET NOT NULL;\n"
                                           "DROP TABLE old_events;\n"
                                           "CREATE INDEX idx_users_name ON users(name);\n";
    const auto report = report_of(analyze_sql_migration(migration, SqlSchemaDialect::postgresql));
    CHECK(has_kind(report, SqlSchemaFindingKind::column_added));
    CHECK(has_kind(report, SqlSchemaFindingKind::column_type_changed));
    CHECK(has_kind(report, SqlSchemaFindingKind::column_nullability_changed));
    CHECK(has_kind(report, SqlSchemaFindingKind::table_removed));
    CHECK(has_kind(report, SqlSchemaFindingKind::index_added));
    CHECK(report.potentially_destructive_count >= 4U);
    CHECK(report.current_index_count == 1U);
    CHECK_FALSE(has_kind(report, SqlSchemaFindingKind::malformed_statement));
}

TEST_CASE("SQL Schema Diff handles SQLite syntax and sanitizes unsupported or malformed statements") {
    SECTION("SQLite primary key and default declarations are modeled") {
        constexpr std::string_view previous =
            "CREATE TABLE items (id INTEGER PRIMARY KEY, quantity INTEGER DEFAULT 2);";
        constexpr std::string_view current =
            "CREATE TABLE items (id INTEGER PRIMARY KEY, quantity INTEGER DEFAULT 3);";
        const auto report = report_of(diff_sql_schema_snapshots(previous, current, SqlSchemaDialect::sqlite));
        CHECK(has_kind(report, SqlSchemaFindingKind::column_default_changed));
        CHECK_FALSE(has_kind(report, SqlSchemaFindingKind::malformed_statement));
    }

    SECTION("SQL string literals support doubled quote escapes") {
        constexpr std::string_view previous =
            "CREATE TABLE messages (id INTEGER PRIMARY KEY, body TEXT DEFAULT 'it''s ready');";
        constexpr std::string_view current =
            "CREATE TABLE messages (id INTEGER PRIMARY KEY, body TEXT DEFAULT 'they''re ready');";
        const auto report = report_of(diff_sql_schema_snapshots(previous, current, SqlSchemaDialect::sqlite));
        CHECK(has_kind(report, SqlSchemaFindingKind::column_default_changed));
        CHECK_FALSE(has_kind(report, SqlSchemaFindingKind::unsupported_statement));
        CHECK_FALSE(has_kind(report, SqlSchemaFindingKind::malformed_statement));
    }

    SECTION("DROP IF EXISTS is accepted and dropping a table clears its indexes") {
        constexpr std::string_view migration = "CREATE TABLE transient (id INTEGER PRIMARY KEY);"
                                               "CREATE INDEX transient_id ON transient(id);"
                                               "DROP TABLE IF EXISTS transient;"
                                               "DROP INDEX IF EXISTS already_gone;";
        const auto report = report_of(analyze_sql_migration(migration, SqlSchemaDialect::sqlite));
        CHECK(report.current_table_count == 0U);
        CHECK(report.current_index_count == 0U);
        CHECK_FALSE(has_kind(report, SqlSchemaFindingKind::malformed_statement));
    }

    SECTION("unsupported statements produce a bounded issue without echoing source") {
        constexpr std::string_view input =
            "CREATE VIEW private_view AS SELECT 'DO_NOT_ECHO_THIS_LITERAL' AS value;";
        const auto report = report_of(analyze_sql_migration(input, SqlSchemaDialect::sqlite));
        CHECK(has_kind(report, SqlSchemaFindingKind::unsupported_statement));
        for (const auto& finding : report.findings) {
            CHECK(finding.message.find("DO_NOT_ECHO_THIS_LITERAL") == std::string::npos);
        }
    }

    SECTION("malformed SQL is reported") {
        const auto report =
            report_of(analyze_sql_migration("CREATE TABLE items (id INTEGER", SqlSchemaDialect::sqlite));
        CHECK(has_kind(report, SqlSchemaFindingKind::malformed_statement));
    }
}

TEST_CASE("SQL Schema Diff enforces input bounds, deterministic output, and cancellation") {
    SECTION("pre-cancelled requests return cancellation") {
        std::stop_source cancellation;
        cancellation.request_stop();
        CHECK(error_of(analyze_sql_migration("DROP TABLE items;", SqlSchemaDialect::sqlite,
                                             cancellation.get_token()))
                  .code == OperationErrorCode::cancelled);
    }

    SECTION("input over the documented limit is rejected") {
        const std::string too_large(nudglet::diagnostics::kSqlSchemaDiffMaximumInputBytes + 1U, ' ');
        CHECK(error_of(analyze_sql_migration(too_large, SqlSchemaDialect::sqlite)).code ==
              OperationErrorCode::invalid_input);
    }

    SECTION("identical input produces stable finding order and locations") {
        constexpr std::string_view migration =
            "DROP TABLE accounts;\nALTER TABLE users DROP COLUMN obsolete;\n";
        const auto first = report_of(analyze_sql_migration(migration, SqlSchemaDialect::sqlite));
        const auto second = report_of(analyze_sql_migration(migration, SqlSchemaDialect::sqlite));
        REQUIRE(first.findings.size() == second.findings.size());
        for (std::size_t index = 0U; index < first.findings.size(); ++index) {
            CHECK(first.findings[index].kind == second.findings[index].kind);
            CHECK(first.findings[index].source == second.findings[index].source);
            CHECK(first.findings[index].line == second.findings[index].line);
            CHECK(first.findings[index].column == second.findings[index].column);
            CHECK(first.findings[index].location == second.findings[index].location);
        }
    }
}

} // namespace
