if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "The CLI executable and test directory are required.")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")
set(input_file "${TEST_DIRECTORY}/source.txt")
set(original "   Hello   “world”\r\nSecond  line")
file(WRITE "${input_file}" "${original}")
file(READ "${input_file}" original_on_disk)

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
if(NOT "${after}" STREQUAL "${original_on_disk}")
    message(FATAL_ERROR "Text Cleanup modified its input file.")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" text cleanup --file "${input_file}" --no-join-wrapped-lines --json
    RESULT_VARIABLE convert_result
    OUTPUT_VARIABLE convert_output
    ERROR_VARIABLE convert_error
)
if(NOT convert_result EQUAL 0)
    message(FATAL_ERROR "Text Cleanup conversion mode failed (${convert_result}).\n${convert_output}\n${convert_error}")
endif()
string(JSON convert_bytes GET "${convert_output}" output_bytes)

execute_process(
    COMMAND "${NUDGLET_CLI}" text cleanup --file "${input_file}" --quotes preserve --no-join-wrapped-lines --json
    RESULT_VARIABLE preserve_result
    OUTPUT_VARIABLE preserve_output
    ERROR_VARIABLE preserve_error
)
if(NOT preserve_result EQUAL 0)
    message(FATAL_ERROR "Text Cleanup preserve mode failed (${preserve_result}).\n${preserve_output}\n${preserve_error}")
endif()
# execute_process re-encodes non-ASCII child output on Windows, so compare byte counts:
# two preserved three-byte quotes instead of two one-byte straight quotes.
math(EXPR expected_preserved_bytes "${convert_bytes} + 4")
string(JSON preserved_bytes GET "${preserve_output}" output_bytes)
if(NOT preserved_bytes EQUAL expected_preserved_bytes)
    message(FATAL_ERROR "Text Cleanup did not preserve the multi-byte quotes: ${preserve_output}")
endif()
string(FIND "${preserve_output}" "\\nSecond line" preserved_line_break_offset)
if(preserved_line_break_offset EQUAL -1)
    message(FATAL_ERROR "Text Cleanup joined wrapped lines.\n${preserve_output}")
endif()
