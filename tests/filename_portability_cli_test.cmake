# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}/clean" "${TEST_DIRECTORY}/limited")
file(WRITE "${TEST_DIRECTORY}/clean/good.txt" "unchanged")
file(WRITE "${TEST_DIRECTORY}/limited/longfilename" "unchanged")

execute_process(
    COMMAND "${NUDGLET_CLI}" files filename-preview "${TEST_DIRECTORY}/clean" --target linux --json
    RESULT_VARIABLE clean_result
    OUTPUT_VARIABLE clean_output
    ERROR_VARIABLE clean_error
)
if(NOT clean_result EQUAL 0 OR NOT clean_output MATCHES "\"change_count\": 0")
    message(FATAL_ERROR "A portable directory should produce a clean preview (${clean_result}): ${clean_error}\n${clean_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" files filename-preview "${TEST_DIRECTORY}/limited" --target linux --max-component 4 --json
    RESULT_VARIABLE preview_result
    OUTPUT_VARIABLE preview_output
    ERROR_VARIABLE preview_error
)
if(NOT preview_result EQUAL 1 OR NOT preview_output MATCHES "\"change_count\": 1" OR
   NOT preview_output MATCHES "longfilename" OR NOT preview_output MATCHES "long")
    message(FATAL_ERROR "The constrained preview should report a deterministic safe name (${preview_result}): ${preview_error}\n${preview_output}")
endif()
if(NOT EXISTS "${TEST_DIRECTORY}/limited/longfilename" OR EXISTS "${TEST_DIRECTORY}/limited/long")
    message(FATAL_ERROR "Filename preview changed an input name instead of remaining read-only.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" files filename-preview "${TEST_DIRECTORY}/missing" --json
    RESULT_VARIABLE missing_result
    OUTPUT_VARIABLE missing_output
    ERROR_VARIABLE missing_error
)
if(NOT missing_result EQUAL 2 OR NOT missing_output MATCHES "\"error\"")
    message(FATAL_ERROR "A missing scan root should fail with a structured input error (${missing_result}): ${missing_error}\n${missing_output}")
endif()
