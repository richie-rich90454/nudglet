if(NOT DEFINED NUDGLET_CLI OR NOT DEFINED TEST_DIRECTORY)
    message(FATAL_ERROR "The CLI executable and test directory are required.")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(inline_text "In order to make a decision, the result is the the same.")
execute_process(
    COMMAND "${NUDGLET_CLI}" text rewrite "${inline_text}" --json
    RESULT_VARIABLE json_result
    OUTPUT_VARIABLE json_output
    ERROR_VARIABLE json_error
)
if(NOT "${json_result}" STREQUAL "0")
    message(FATAL_ERROR "Natural Rewrite JSON returned ${json_result}.\n${json_output}\n${json_error}")
endif()
string(FIND "${json_output}" [=["rewritten_text": "To decide, the result is the same."]=] rewrite_offset)
string(FIND "${json_output}" [=["flesch_reading_ease"]=] readability_offset)
string(FIND "${json_output}" [=["findings"]=] findings_offset)
if(rewrite_offset EQUAL -1 OR readability_offset EQUAL -1 OR findings_offset EQUAL -1)
    message(FATAL_ERROR "Natural Rewrite JSON omitted its deterministic preview, readability, or findings.\n${json_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" text rewrite "We begin. we continue. Another starts. Finally it ends." --json
    RESULT_VARIABLE style_result
    OUTPUT_VARIABLE style_output
    ERROR_VARIABLE style_error
)
if(NOT "${style_result}" STREQUAL "0")
    message(FATAL_ERROR "Natural Rewrite style analysis returned ${style_result}.\n${style_output}\n${style_error}")
endif()
string(FIND "${style_output}" [=["kind": "style_consistency"]=] style_finding_offset)
if(style_finding_offset EQUAL -1)
    message(FATAL_ERROR "Natural Rewrite JSON omitted its style consistency finding.\n${style_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" text rewrite "${inline_text}" --text-only
    RESULT_VARIABLE text_only_result
    OUTPUT_VARIABLE text_only_output
    ERROR_VARIABLE text_only_error
)
if(NOT "${text_only_result}" STREQUAL "0")
    message(FATAL_ERROR "Natural Rewrite text-only mode returned ${text_only_result}.\n${text_only_output}\n${text_only_error}")
endif()
string(STRIP "${text_only_output}" text_only_output)
if(NOT "${text_only_output}" STREQUAL "To decide, the result is the same.")
    message(FATAL_ERROR "Natural Rewrite text-only mode returned an unexpected preview.\n${text_only_output}")
endif()

set(source_file "${TEST_DIRECTORY}/source.txt")
file(WRITE "${source_file}" "In order to continue, we are ready.")
execute_process(
    COMMAND "${NUDGLET_CLI}" text rewrite --file "${source_file}" --json
    RESULT_VARIABLE file_result
    OUTPUT_VARIABLE file_output
    ERROR_VARIABLE file_error
)
if(NOT "${file_result}" STREQUAL "0")
    message(FATAL_ERROR "Natural Rewrite file input returned ${file_result}.\n${file_output}\n${file_error}")
endif()
string(FIND "${file_output}" [=["rewritten_text": "To continue, we are ready."]=] file_preview_offset)
file(READ "${source_file}" file_after)
if(file_preview_offset EQUAL -1 OR NOT "${file_after}" STREQUAL "In order to continue, we are ready.")
    message(FATAL_ERROR "Natural Rewrite did not produce the file preview or it modified its source.\n${file_output}")
endif()

set(stdin_file "${TEST_DIRECTORY}/stdin.txt")
file(WRITE "${stdin_file}" "In order to proceed.")
execute_process(
    COMMAND "${NUDGLET_CLI}" text rewrite --stdin --text-only
    INPUT_FILE "${stdin_file}"
    RESULT_VARIABLE stdin_result
    OUTPUT_VARIABLE stdin_output
    ERROR_VARIABLE stdin_error
)
if(NOT "${stdin_result}" STREQUAL "0")
    message(FATAL_ERROR "Natural Rewrite standard input returned ${stdin_result}.\n${stdin_output}\n${stdin_error}")
endif()
string(STRIP "${stdin_output}" stdin_output)
if(NOT "${stdin_output}" STREQUAL "To proceed.")
    message(FATAL_ERROR "Natural Rewrite standard input returned an unexpected preview.\n${stdin_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" text rewrite "example text" --json --text-only
    RESULT_VARIABLE conflicting_output_result
    OUTPUT_VARIABLE conflicting_output
    ERROR_VARIABLE conflicting_error
)
if(NOT "${conflicting_output_result}" STREQUAL "2")
    message(FATAL_ERROR
        "Natural Rewrite accepted mutually exclusive output modes (${conflicting_output_result}).\n"
        "${conflicting_output}\n${conflicting_error}")
endif()
string(FIND "${conflicting_error}${conflicting_output}" "Choose either --json or --text-only"
       conflict_message_offset)
if(conflict_message_offset EQUAL -1)
    message(FATAL_ERROR
        "Natural Rewrite did not explain the conflicting output modes.\n"
        "${conflicting_error}${conflicting_output}")
endif()
