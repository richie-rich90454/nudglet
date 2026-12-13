if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(previous_file "${TEST_DIRECTORY}/previous.sql")
set(current_file "${TEST_DIRECTORY}/current.sql")
set(migration_file "${TEST_DIRECTORY}/migration.sql")
set(previous_text "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL);\n")
set(current_text "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT, active BOOLEAN NOT NULL);\nCREATE TABLE audit (id INTEGER PRIMARY KEY);\n")
set(migration_text "ALTER TABLE users ALTER COLUMN active SET NOT NULL;\nDROP TABLE old_events;\nCREATE VIEW private_view AS SELECT 'DO_NOT_ECHO_THIS_LITERAL' AS value;\n")
file(WRITE "${previous_file}" "${previous_text}")
file(WRITE "${current_file}" "${current_text}")
file(WRITE "${migration_file}" "${migration_text}")

execute_process(
    COMMAND "${NUDGLET_CLI}" project sql-diff
        --previous-file "${previous_file}"
        --current-file "${current_file}"
        --dialect postgresql
        --json
    RESULT_VARIABLE diff_result
    OUTPUT_VARIABLE diff_output
    ERROR_VARIABLE diff_error)
if(NOT diff_result EQUAL 1 OR NOT diff_output MATCHES "column_nullability_changed" OR
   NOT diff_output MATCHES "table_added" OR NOT diff_output MATCHES "potentially_destructive")
    message(FATAL_ERROR "SQL schema diff omitted expected changes (${diff_result}): ${diff_error}\n${diff_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project sql-migration
        --file "${migration_file}"
        --dialect postgresql
        --json
    RESULT_VARIABLE migration_result
    OUTPUT_VARIABLE migration_output
    ERROR_VARIABLE migration_error)
if(NOT migration_result EQUAL 1 OR NOT migration_output MATCHES "table_removed" OR
   NOT migration_output MATCHES "unsupported_statement" OR
   migration_output MATCHES "DO_NOT_ECHO_THIS_LITERAL")
    message(FATAL_ERROR "SQL migration analysis omitted changes or exposed SQL text (${migration_result}): ${migration_error}\n${migration_output}")
endif()

file(READ "${previous_file}" previous_after)
file(READ "${current_file}" current_after)
file(READ "${migration_file}" migration_after)
if(NOT previous_after STREQUAL previous_text OR NOT current_after STREQUAL current_text OR
   NOT migration_after STREQUAL migration_text)
    message(FATAL_ERROR "SQL analysis modified one of its selected input files.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" project sql-diff
        --previous-file "${previous_file}"
        --current-file "${current_file}"
        --dialect mysql
        --json
    RESULT_VARIABLE dialect_result
    OUTPUT_VARIABLE dialect_output
    ERROR_VARIABLE dialect_error)
if(NOT dialect_result EQUAL 2 OR NOT dialect_output MATCHES "Choose sqlite or postgresql")
    message(FATAL_ERROR "SQL diff should reject an unsupported dialect (${dialect_result}): ${dialect_error}\n${dialect_output}")
endif()
