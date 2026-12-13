if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "The CLI executable and test directory are required.")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(input_file "${TEST_DIRECTORY}/source.txt")
set(original "   Hello   “world”\r\nSecond  line")
file(WRITE "${input_file}" "${original}")

execute_process(
    COMMAND "${NUDGLET_CLI}" text cleanup --file "${input_file}" --json
    RESULT_VARIABLE cleanup_result
    OUTPUT_VARIABLE cleanup_output
    ERROR_VARIABLE cleanup_error
)
if(NOT cleanup_result EQUAL 0)
    message(FATAL_ERROR "Text Cleanup failed (${cleanup_result}).\n${cleanup_output}\n${cleanup_error}")
endif()

string(FIND "${cleanup_output}" "Hello" hello_offset)
string(FIND "${cleanup_output}" "Second line" second_line_offset)
string(FIND "${cleanup_output}" "\\\"world\\\"" straight_quote_offset)
string(FIND "${cleanup_output}" "\"changes\":" changes_field_offset)
string(FIND "${cleanup_output}" "\"changes\": 0" unchanged_offset)
if(hello_offset EQUAL -1 OR second_line_offset EQUAL -1 OR straight_quote_offset EQUAL -1 OR
   changes_field_offset EQUAL -1 OR NOT unchanged_offset EQUAL -1)
    message(FATAL_ERROR "Text Cleanup did not report normalized spacing, straight quotes, and a change count.\n${cleanup_output}")
endif()

file(READ "${input_file}" after)
if(NOT "${after}" STREQUAL "${original}")
    message(FATAL_ERROR "Text Cleanup modified its input file.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" text cleanup --file "${input_file}" --quotes preserve --no-join-wrapped-lines
    RESULT_VARIABLE preserve_result
    OUTPUT_VARIABLE preserve_output
    ERROR_VARIABLE preserve_error
)
if(NOT preserve_result EQUAL 0)
    message(FATAL_ERROR "Text Cleanup preserve mode failed (${preserve_result}).\n${preserve_output}\n${preserve_error}")
endif()
string(FIND "${preserve_output}" "“world”" preserved_quote_offset)
string(FIND "${preserve_output}" "\nSecond line" preserved_line_break_offset)
if(preserved_quote_offset EQUAL -1 OR preserved_line_break_offset EQUAL -1)
    message(FATAL_ERROR "Text Cleanup did not honor quote-preservation and wrapped-line options.\n${preserve_output}")
endif()
