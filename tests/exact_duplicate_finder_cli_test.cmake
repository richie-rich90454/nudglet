# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}/source/subdir" "${TEST_DIRECTORY}/unique")
file(WRITE "${TEST_DIRECTORY}/source/first.bin" "identical payload")
file(WRITE "${TEST_DIRECTORY}/source/subdir/copy.bin" "identical payload")
file(WRITE "${TEST_DIRECTORY}/source/same-size-different.bin" "different payload")
file(WRITE "${TEST_DIRECTORY}/source/empty-a" "")
file(WRITE "${TEST_DIRECTORY}/source/empty-b" "")
file(WRITE "${TEST_DIRECTORY}/unique/only.txt" "one unique file")

execute_process(
    COMMAND "${NUDGLET_CLI}" files duplicates "${TEST_DIRECTORY}/source" --json
    RESULT_VARIABLE duplicate_result
    OUTPUT_VARIABLE duplicate_output
    ERROR_VARIABLE duplicate_error
)
if(NOT duplicate_result EQUAL 1)
    message(FATAL_ERROR "Duplicate groups should produce a complete finding report (exit 1), got ${duplicate_result}: ${duplicate_error}\n${duplicate_output}")
endif()
string(JSON group_count ERROR_VARIABLE json_error LENGTH "${duplicate_output}" groups)
if(json_error OR NOT group_count EQUAL 2)
    message(FATAL_ERROR "Expected two exact duplicate groups in parseable JSON: ${json_error}\n${duplicate_output}")
endif()
string(JSON duplicate_file_count GET "${duplicate_output}" duplicate_file_count)
string(JSON reclaimable_bytes GET "${duplicate_output}" duplicate_bytes_reclaimable)
string(JSON first_group_file_count LENGTH "${duplicate_output}" groups 0 files)
string(JSON first_group_sha GET "${duplicate_output}" groups 0 sha256)
if(NOT duplicate_file_count EQUAL 4 OR NOT reclaimable_bytes EQUAL 17 OR
   NOT first_group_file_count EQUAL 2 OR NOT first_group_sha MATCHES "^[0-9a-f]+$")
    message(FATAL_ERROR "The report should include stable group, hash, and reclaimable-byte evidence.\n${duplicate_output}")
endif()
string(FIND "${duplicate_output}" "${TEST_DIRECTORY}/source" absolute_source_position)
if(duplicate_output MATCHES "identical payload" OR duplicate_output MATCHES "different payload" OR
   NOT absolute_source_position EQUAL -1)
    message(FATAL_ERROR "The report exposed file contents or the absolute source path.\n${duplicate_output}")
endif()
if(NOT EXISTS "${TEST_DIRECTORY}/source/first.bin" OR
   NOT EXISTS "${TEST_DIRECTORY}/source/subdir/copy.bin" OR
   NOT EXISTS "${TEST_DIRECTORY}/source/same-size-different.bin" OR
   NOT EXISTS "${TEST_DIRECTORY}/source/empty-a" OR
   NOT EXISTS "${TEST_DIRECTORY}/source/empty-b")
    message(FATAL_ERROR "The duplicate finder changed or removed a source file.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" files duplicates "${TEST_DIRECTORY}/unique" --json
    RESULT_VARIABLE unique_result
    OUTPUT_VARIABLE unique_output
    ERROR_VARIABLE unique_error
)
if(NOT unique_result EQUAL 0)
    message(FATAL_ERROR "A unique-file scan should succeed with no findings (${unique_result}): ${unique_error}\n${unique_output}")
endif()
string(JSON unique_group_count ERROR_VARIABLE unique_json_error LENGTH "${unique_output}" groups)
if(unique_json_error OR NOT unique_group_count EQUAL 0 OR NOT EXISTS "${TEST_DIRECTORY}/unique/only.txt")
    message(FATAL_ERROR "A clean duplicate report should be empty and read-only: ${unique_json_error}\n${unique_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" files duplicates "${TEST_DIRECTORY}/missing" --json
    RESULT_VARIABLE missing_result
    OUTPUT_VARIABLE missing_output
    ERROR_VARIABLE missing_error
)
if(NOT missing_result EQUAL 2 OR NOT missing_output MATCHES "\"error\"")
    message(FATAL_ERROR "A missing root should return a structured operation error (${missing_result}): ${missing_error}\n${missing_output}")
endif()
