if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "The CLI executable and test directory are required.")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(base_file "${TEST_DIRECTORY}/base.txt")
set(revision_file "${TEST_DIRECTORY}/revision.txt")
set(local_file "${TEST_DIRECTORY}/local.txt")
set(incoming_file "${TEST_DIRECTORY}/incoming.txt")

file(WRITE "${base_file}" "I like cats.\n")
file(WRITE "${revision_file}" "I like dogs.\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" text compare --base-file "${base_file}" --revision-file "${revision_file}" --json
    RESULT_VARIABLE compare_result
    OUTPUT_VARIABLE compare_output
    ERROR_VARIABLE compare_error
)
if(NOT "${compare_result}" STREQUAL "1")
    message(FATAL_ERROR "text compare returned ${compare_result}, expected 1.\n${compare_output}\n${compare_error}")
endif()
string(FIND "${compare_output}" "\"granularity\": \"word\"" granularity_offset)
string(FIND "${compare_output}" "\"original_text\": \"cats\"" original_offset)
if(granularity_offset EQUAL -1 OR original_offset EQUAL -1)
    message(FATAL_ERROR "text compare did not report the expected word change.\n${compare_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" text merge-preview --base-file "${base_file}" --revision-file "${revision_file}"
            --accept-change 1 --json
    RESULT_VARIABLE preview_result
    OUTPUT_VARIABLE preview_output
    ERROR_VARIABLE preview_error
)
if(NOT "${preview_result}" STREQUAL "0")
    message(FATAL_ERROR "text merge-preview returned ${preview_result}, expected 0.\n${preview_output}\n${preview_error}")
endif()
string(FIND "${preview_output}" "\"accepted_change_count\": 1" accepted_offset)
string(FIND "${preview_output}" "I like dogs." revision_offset)
if(accepted_offset EQUAL -1 OR revision_offset EQUAL -1)
    message(FATAL_ERROR "text merge-preview did not apply the selected change.\n${preview_output}")
endif()

file(WRITE "${local_file}" "I like dogs.\n")
file(WRITE "${incoming_file}" "I like birds.\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" text merge-three-way --base-file "${base_file}" --local-file "${local_file}"
            --incoming-file "${incoming_file}" --json
    RESULT_VARIABLE merge_result
    OUTPUT_VARIABLE merge_output
    ERROR_VARIABLE merge_error
)
if(NOT "${merge_result}" STREQUAL "1")
    message(FATAL_ERROR "text merge-three-way returned ${merge_result}, expected 1.\n${merge_output}\n${merge_error}")
endif()
string(FIND "${merge_output}" "\"conflict_count\": 1" conflict_offset)
if(conflict_offset EQUAL -1)
    message(FATAL_ERROR "text merge-three-way did not report its overlapping edit.\n${merge_output}")
endif()
