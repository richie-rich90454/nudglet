file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(input_file "${TEST_DIRECTORY}/sample.md")
file(WRITE "${input_file}" "#Title\n\n```txt\ncode\n")

execute_process(
    COMMAND "${NUDGLET_CLI}" text markdown-repair --file "${input_file}" --json
    RESULT_VARIABLE repair_status
    OUTPUT_VARIABLE repair_output
    ERROR_VARIABLE repair_error
)
if(NOT repair_status EQUAL 1)
    message(FATAL_ERROR "Expected lint findings to return status 1, got ${repair_status}: ${repair_error}")
endif()
string(FIND "${repair_output}" "# Title" heading_position)
string(FIND "${repair_output}" "\"repair_count\": 2" repair_count_position)
string(JSON repaired_preview GET "${repair_output}" repaired_text)
string(REGEX MATCHALL "```" fence_markers "${repaired_preview}")
list(LENGTH fence_markers fence_marker_count)
if(heading_position EQUAL -1 OR fence_marker_count LESS 2 OR repair_count_position EQUAL -1)
    message(FATAL_ERROR "Markdown repair JSON did not include the repaired preview and count: ${repair_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" text markdown-repair --file "${input_file}" --lint-only --text-only
    RESULT_VARIABLE lint_status
    OUTPUT_VARIABLE lint_output
    ERROR_VARIABLE lint_error
)
if(NOT lint_status EQUAL 1)
    message(FATAL_ERROR "Expected lint-only findings to return status 1, got ${lint_status}: ${lint_error}")
endif()
string(REPLACE "\r\n" "\n" lint_output_normalized "${lint_output}")
if(NOT lint_output_normalized STREQUAL "#Title\n\n```txt\ncode\n")
    message(FATAL_ERROR "Lint-only mode changed the preview: ${lint_output}")
endif()

file(READ "${input_file}" original_after)
string(REPLACE "\r\n" "\n" original_after_normalized "${original_after}")
if(NOT original_after_normalized STREQUAL "#Title\n\n```txt\ncode\n")
    message(FATAL_ERROR "Markdown repair unexpectedly modified the source file.")
endif()
