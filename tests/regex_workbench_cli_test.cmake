file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(text_path "${TEST_DIRECTORY}/input.txt")
file(WRITE "${text_path}" "Alpha=12\nbeta=34\n")
file(SHA256 "${text_path}" source_hash_before)

execute_process(
    COMMAND "${NUDGLET_CLI}" data regex-workbench "([A-Za-z]+)=(\\d+)"
        --file "${text_path}" --ignore-case --replacement "\\2:\\1" --json
    RESULT_VARIABLE regex_status
    OUTPUT_VARIABLE regex_output
    ERROR_VARIABLE regex_error
)
if(NOT regex_status EQUAL 0)
    message(FATAL_ERROR "RE2 should match and preview replacements: ${regex_error}; ${regex_output}")
endif()
string(JSON pattern_valid GET "${regex_output}" pattern_valid)
string(JSON match_count GET "${regex_output}" match_count)
string(JSON replacement GET "${regex_output}" replacement_preview)
string(JSON first_capture_group GET "${regex_output}" matches 0 captures 0 group)
string(REPLACE "\r\n" "\n" normalized_replacement "${replacement}")
if(NOT pattern_valid OR NOT match_count EQUAL 2 OR NOT first_capture_group EQUAL 1 OR
   NOT normalized_replacement STREQUAL "12:Alpha\n34:beta\n")
    message(FATAL_ERROR "Regex Workbench omitted match ranges, captures, or replacement preview: ${regex_output}")
endif()
file(SHA256 "${text_path}" source_hash_after)
if(NOT source_hash_after STREQUAL source_hash_before)
    message(FATAL_ERROR "Regex Workbench modified its source text")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" data regex-escape "a+b (c)" --json
    RESULT_VARIABLE escape_status
    OUTPUT_VARIABLE escape_output
    ERROR_VARIABLE escape_error
)
if(NOT escape_status EQUAL 0)
    message(FATAL_ERROR "Regex escaping failed: ${escape_error}; ${escape_output}")
endif()
string(JSON escaped GET "${escape_output}" escaped_pattern)
if(NOT escaped STREQUAL "a\\+b\\ \\(c\\)")
    message(FATAL_ERROR "Regex escaping produced an unexpected literal expression: ${escape_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" data regex-workbench "(unfinished" "text" --json
    RESULT_VARIABLE invalid_status
    OUTPUT_VARIABLE invalid_output
    ERROR_VARIABLE invalid_error
)
if(NOT invalid_status EQUAL 1)
    message(FATAL_ERROR "Malformed RE2 syntax should be returned as a report: ${invalid_error}; ${invalid_output}")
endif()
string(JSON invalid_pattern_valid GET "${invalid_output}" pattern_valid)
if(invalid_pattern_valid)
    message(FATAL_ERROR "Regex Workbench marked malformed syntax as valid: ${invalid_output}")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
