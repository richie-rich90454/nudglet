# SPDX-License-Identifier: GPL-3.0-only
if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "NUDGLET_CLI and TEST_DIRECTORY are required")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}/size" "${TEST_DIRECTORY}/bounded")
file(WRITE "${TEST_DIRECTORY}/size/payload.bin" "123456")
file(WRITE "${TEST_DIRECTORY}/bounded/one.txt" "one")
file(WRITE "${TEST_DIRECTORY}/bounded/two.txt" "two")

execute_process(
    COMMAND "${NUDGLET_CLI}" files portability-check "${TEST_DIRECTORY}/size"
        --target fat32 --max-file-size 3 --json
    RESULT_VARIABLE size_result
    OUTPUT_VARIABLE size_output
    ERROR_VARIABLE size_error
)
if(NOT size_result EQUAL 1 OR NOT size_output MATCHES "fat32_file_too_large" OR
   NOT size_output MATCHES "\"entries_scanned\": 1" OR
   NOT size_output MATCHES "\"source_filesystem\"" OR
   NOT size_output MATCHES "\"destination_volume_features\"")
    message(FATAL_ERROR "FAT32 size findings should appear in a complete structured report (${size_result}): ${size_error}\n${size_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" files portability-check "${TEST_DIRECTORY}/bounded"
        --target windows --destination "${TEST_DIRECTORY}/size" --json
    RESULT_VARIABLE destination_result
    OUTPUT_VARIABLE destination_output
    ERROR_VARIABLE destination_error
)
if(NOT destination_result EQUAL 0 OR
   NOT destination_output MATCHES "\"destination_path_selected\": true" OR
   NOT destination_output MATCHES "\"destination_filesystem\"" OR
   NOT destination_output MATCHES "\"destination_volume\"" OR
   NOT destination_output MATCHES "\"destination_read_only\"")
    message(FATAL_ERROR "An explicitly selected destination must report mounted-volume evidence (${destination_result}): ${destination_error}\n${destination_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" files portability-check "${TEST_DIRECTORY}/bounded"
        --target windows --max-entries 1 --json
    RESULT_VARIABLE bounded_result
    OUTPUT_VARIABLE bounded_output
    ERROR_VARIABLE bounded_error
)
if(NOT bounded_result EQUAL 1 OR NOT bounded_output MATCHES "entry_limit_reached" OR
   NOT bounded_output MATCHES "\"scan_incomplete\": true")
    message(FATAL_ERROR "An entry-bounded scan must report incomplete coverage (${bounded_result}): ${bounded_error}\n${bounded_output}")
endif()
