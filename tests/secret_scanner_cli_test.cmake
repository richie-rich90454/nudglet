file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}/project/src")

set(source_file "${TEST_DIRECTORY}/project/src/settings.env")
set(token "sk_live_abcdefghijklmnop123456")
file(WRITE "${source_file}" "api_key=${token}\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" data scan-secrets "${TEST_DIRECTORY}/project" --json
    RESULT_VARIABLE status
    OUTPUT_VARIABLE output
    ERROR_VARIABLE error
)
if(NOT status EQUAL 1)
    message(FATAL_ERROR "Secret scanner did not report a likely secret: ${error}; ${output}")
endif()
string(JSON finding_count LENGTH "${output}" findings)
string(JSON path GET "${output}" findings 0 path)
string(JSON snippet GET "${output}" findings 0 redacted_snippet)
if(finding_count LESS 1 OR NOT path STREQUAL "src/settings.env")
    message(FATAL_ERROR "Secret scanner omitted its relative-path finding: ${output}")
endif()
string(FIND "${output}" "${token}" token_position)
string(FIND "${snippet}" "REDACTED" redacted_position)
if(NOT token_position EQUAL -1 OR redacted_position EQUAL -1)
    message(FATAL_ERROR "Secret scanner did not redact the candidate in its output: ${output}")
endif()

file(MAKE_DIRECTORY "${TEST_DIRECTORY}/entropy-project")
set(entropy_file "${TEST_DIRECTORY}/entropy-project/payload.txt")
set(entropy_value "Q7vN4mX9cR2kL8pT5wB3hD6zJ1==")
file(WRITE "${entropy_file}" "payload=${entropy_value}\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" data scan-secrets "${TEST_DIRECTORY}/entropy-project" --all-token-shapes --json
    RESULT_VARIABLE entropy_status
    OUTPUT_VARIABLE entropy_output
    ERROR_VARIABLE entropy_error
)
if(NOT entropy_status EQUAL 1)
    message(FATAL_ERROR "Secret scanner did not identify a context-free token shape: ${entropy_error}; ${entropy_output}")
endif()
string(JSON entropy_kind GET "${entropy_output}" findings 0 kind)
string(JSON entropy_path GET "${entropy_output}" findings 0 path)
string(JSON entropy_snippet GET "${entropy_output}" findings 0 redacted_snippet)
string(FIND "${entropy_output}" "${entropy_value}" entropy_token_position)
string(FIND "${entropy_snippet}" "REDACTED" entropy_redacted_position)
if(NOT entropy_kind STREQUAL "high_entropy" OR NOT entropy_path STREQUAL "payload.txt" OR
   NOT entropy_token_position EQUAL -1 OR entropy_redacted_position EQUAL -1)
    message(FATAL_ERROR "Secret scanner returned an unexpected or unredacted entropy finding: ${entropy_output}")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
