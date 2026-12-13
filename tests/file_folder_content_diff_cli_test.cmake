# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}/left/nested" "${TEST_DIRECTORY}/right/nested")
file(WRITE "${TEST_DIRECTORY}/left/changed.txt" "old contents")
file(WRITE "${TEST_DIRECTORY}/right/changed.txt" "new contents")
file(WRITE "${TEST_DIRECTORY}/left/removed.txt" "removed input")
file(WRITE "${TEST_DIRECTORY}/right/added.txt" "added input")
file(WRITE "${TEST_DIRECTORY}/left/rename-before.bin" "unchanged rename payload")
file(WRITE "${TEST_DIRECTORY}/right/rename-after.bin" "unchanged rename payload")
file(WRITE "${TEST_DIRECTORY}/left/nested/left-only.txt" "nested removed")
file(WRITE "${TEST_DIRECTORY}/right/nested/right-only.txt" "nested added")

execute_process(
    COMMAND "${NUDGLET_CLI}" files diff "${TEST_DIRECTORY}/left" "${TEST_DIRECTORY}/right" --json
    RESULT_VARIABLE diff_result
    OUTPUT_VARIABLE diff_output
    ERROR_VARIABLE diff_error
)
if(NOT diff_result EQUAL 1)
    message(FATAL_ERROR "The comparison should report changes with exit code 1 (${diff_result}): ${diff_error}\n${diff_output}")
endif()

string(JSON added_count ERROR_VARIABLE added_json_error GET "${diff_output}" added_count)
string(JSON removed_count ERROR_VARIABLE removed_json_error GET "${diff_output}" removed_count)
string(JSON changed_count ERROR_VARIABLE changed_json_error GET "${diff_output}" changed_count)
string(JSON renamed_count ERROR_VARIABLE renamed_json_error GET "${diff_output}" renamed_count)
string(JSON change_count ERROR_VARIABLE changes_json_error LENGTH "${diff_output}" changes)
if(added_json_error OR removed_json_error OR changed_json_error OR renamed_json_error OR
   changes_json_error OR NOT added_count EQUAL 2 OR NOT removed_count EQUAL 2 OR
   NOT changed_count EQUAL 1 OR NOT renamed_count EQUAL 1 OR NOT change_count EQUAL 6)
    message(FATAL_ERROR "The bounded tree diff should classify additions, removals, content changes, and exact-content renames: ${added_json_error} ${removed_json_error} ${changed_json_error} ${renamed_json_error} ${changes_json_error}\n${diff_output}")
endif()

string(JSON first_kind GET "${diff_output}" changes 0 kind)
string(JSON first_path GET "${diff_output}" changes 0 path)
if(NOT first_kind STREQUAL "added" OR NOT first_path STREQUAL "added.txt")
    message(FATAL_ERROR "Changes should be deterministically sorted by reported relative path.\n${diff_output}")
endif()
string(JSON changed_kind GET "${diff_output}" changes 1 kind)
string(JSON changed_path GET "${diff_output}" changes 1 path)
string(JSON contents_changed GET "${diff_output}" changes 1 contents_changed)
string(JSON rename_kind GET "${diff_output}" changes 5 kind)
string(JSON rename_path GET "${diff_output}" changes 5 path)
string(JSON rename_previous GET "${diff_output}" changes 5 previous_path)
if(NOT changed_kind STREQUAL "changed" OR NOT changed_path STREQUAL "changed.txt" OR
   NOT contents_changed OR NOT rename_kind STREQUAL "renamed" OR
   NOT rename_path STREQUAL "rename-after.bin" OR NOT rename_previous STREQUAL "rename-before.bin")
    message(FATAL_ERROR "Changed-content and rename evidence should include the expected paths and prior path.\n${diff_output}")
endif()
string(FIND "${diff_output}" "${TEST_DIRECTORY}/left" absolute_root_position)
string(FIND "${diff_output}" "old contents" content_position)
if(NOT absolute_root_position EQUAL -1 OR NOT content_position EQUAL -1)
    message(FATAL_ERROR "The JSON report exposed an absolute root path or file contents.\n${diff_output}")
endif()
if(NOT EXISTS "${TEST_DIRECTORY}/left/changed.txt" OR
   NOT EXISTS "${TEST_DIRECTORY}/left/removed.txt" OR
   NOT EXISTS "${TEST_DIRECTORY}/left/rename-before.bin" OR
   NOT EXISTS "${TEST_DIRECTORY}/right/changed.txt" OR
   NOT EXISTS "${TEST_DIRECTORY}/right/added.txt" OR
   NOT EXISTS "${TEST_DIRECTORY}/right/rename-after.bin")
    message(FATAL_ERROR "The comparison modified or removed a source entry.")
endif()
file(READ "${TEST_DIRECTORY}/left/changed.txt" unchanged_left_content)
file(READ "${TEST_DIRECTORY}/right/changed.txt" unchanged_right_content)
if(NOT unchanged_left_content STREQUAL "old contents" OR
   NOT unchanged_right_content STREQUAL "new contents")
    message(FATAL_ERROR "The read-only comparison changed source file contents.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" files diff "${TEST_DIRECTORY}/left" "${TEST_DIRECTORY}/right"
        --max-entries 1 --json
    RESULT_VARIABLE limited_result
    OUTPUT_VARIABLE limited_output
    ERROR_VARIABLE limited_error
)
if(NOT limited_result EQUAL 2 OR NOT limited_output MATCHES "\"error\"")
    message(FATAL_ERROR "Exceeding the configured entry limit should return a structured incomplete-operation error (${limited_result}): ${limited_error}\n${limited_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" files diff "${TEST_DIRECTORY}/missing-left" "${TEST_DIRECTORY}/right" --json
    RESULT_VARIABLE missing_result
    OUTPUT_VARIABLE missing_output
    ERROR_VARIABLE missing_error
)
if(NOT missing_result EQUAL 2 OR NOT missing_output MATCHES "\"error\"")
    message(FATAL_ERROR "A missing local root should return a structured input error (${missing_result}): ${missing_error}\n${missing_output}")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}/equal-left" "${TEST_DIRECTORY}/equal-right")
file(WRITE "${TEST_DIRECTORY}/equal-left/same.txt" "same")
file(WRITE "${TEST_DIRECTORY}/equal-right/same.txt" "same")
execute_process(
    COMMAND "${NUDGLET_CLI}" files diff "${TEST_DIRECTORY}/equal-left" "${TEST_DIRECTORY}/equal-right" --json
    RESULT_VARIABLE equal_result
    OUTPUT_VARIABLE equal_output
    ERROR_VARIABLE equal_error
)
string(JSON equal_changes ERROR_VARIABLE equal_json_error LENGTH "${equal_output}" changes)
if(NOT equal_result EQUAL 0 OR equal_json_error OR NOT equal_changes EQUAL 0)
    message(FATAL_ERROR "Identical trees should yield a complete empty report (${equal_result}): ${equal_error}\n${equal_output}")
endif()
