if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "The CLI executable and test directory are required.")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
string(ASCII 226 128 139 zero_width_space)
set(input_file "${TEST_DIRECTORY}/unicode-sample.txt")
set(private_marker "private-sample-marker")
set(sample "before${zero_width_space}after ${private_marker}")
file(WRITE "${input_file}" "${sample}")

execute_process(
    COMMAND "${NUDGLET_CLI}" text unicode-detect --file "${input_file}" --json
    RESULT_VARIABLE inspect_result
    OUTPUT_VARIABLE inspect_output
    ERROR_VARIABLE inspect_error
)
if(NOT inspect_result EQUAL 1)
    message(FATAL_ERROR "Unicode Detective returned ${inspect_result}, expected a findings status of 1.\n${inspect_output}\n${inspect_error}")
endif()

foreach(expected "zero_width_character" "U+200B" "ZERO WIDTH SPACE" "\"byte_offset\": 6"
                 "\"byte_length\": 3" "\"character_index\": 6")
    string(FIND "${inspect_output}" "${expected}" expected_offset)
    if(expected_offset EQUAL -1)
        message(FATAL_ERROR "Unicode Detective omitted ${expected}.\n${inspect_output}")
    endif()
endforeach()
string(FIND "${inspect_output}" "${private_marker}" private_marker_offset)
if(NOT private_marker_offset EQUAL -1)
    message(FATAL_ERROR "Unicode Detective disclosed ordinary input text in its report.\n${inspect_output}")
endif()

set(ascii_file "${TEST_DIRECTORY}/plain-ascii.txt")
file(WRITE "${ascii_file}" "Ordinary normalized text")
execute_process(
    COMMAND "${NUDGLET_CLI}" text unicode-detect --file "${ascii_file}" --json
    RESULT_VARIABLE clean_result
    OUTPUT_VARIABLE clean_output
    ERROR_VARIABLE clean_error
)
if(NOT clean_result EQUAL 0)
    message(FATAL_ERROR "Ordinary normalized text returned ${clean_result}.\n${clean_output}\n${clean_error}")
endif()
string(FIND "${clean_output}" "\"finding_count\": 0" no_findings_offset)
if(no_findings_offset EQUAL -1)
    message(FATAL_ERROR "Unicode Detective did not report a clean ASCII input.\n${clean_output}")
endif()
