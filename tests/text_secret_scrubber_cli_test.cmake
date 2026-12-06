file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(input_path "${TEST_DIRECTORY}/sensitive-notes.txt")
set(input_text "api_key=sk-live-0123456789abcdefghijklmnop\nAuthorization: Bearer abcdefghijklmnop1234\npassword=correct-horse-battery\ncontact alice@example.org +1 (415) 555-2671\nemployee EMP-42-SECRET\n")
file(WRITE "${input_path}" "${input_text}")
file(SHA256 "${input_path}" source_hash_before)

execute_process(
    COMMAND "${NUDGLET_CLI}" text scrub-secrets --file "${input_path}"
        --pattern EMP-42-SECRET --pattern alice@example.org --json
    RESULT_VARIABLE scrub_status
    OUTPUT_VARIABLE scrub_output
    ERROR_VARIABLE scrub_error
)
if(NOT scrub_status EQUAL 0)
    message(FATAL_ERROR "Secret Scrubber failed: ${scrub_error}")
endif()
string(JSON preview GET "${scrub_output}" redacted_preview)
string(JSON finding_count GET "${scrub_output}" finding_count)
if(finding_count LESS 6)
    message(FATAL_ERROR "Secret Scrubber did not report all configured and built-in findings: ${scrub_output}")
endif()
foreach(secret_value
        "sk-live-0123456789abcdefghijklmnop"
        "abcdefghijklmnop1234"
        "correct-horse-battery"
        "alice@example.org"
        "+1 (415) 555-2671"
        "EMP-42-SECRET")
    string(FIND "${scrub_output}" "${secret_value}" leaked_secret_position)
    if(NOT leaked_secret_position EQUAL -1)
        message(FATAL_ERROR "Secret Scrubber JSON exposed matched text: ${secret_value}")
    endif()
endforeach()
string(FIND "${preview}" "[REDACTED]" marker_position)
if(marker_position EQUAL -1)
    message(FATAL_ERROR "Secret Scrubber preview omitted redaction markers: ${preview}")
endif()
file(SHA256 "${input_path}" source_hash_after)
if(NOT source_hash_after STREQUAL source_hash_before)
    message(FATAL_ERROR "Secret Scrubber modified its source file")
endif()

set(stdin_path "${TEST_DIRECTORY}/stdin.txt")
file(WRITE "${stdin_path}" "identifier Q7\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" text scrub-secrets --stdin --pattern Q7
    INPUT_FILE "${stdin_path}"
    RESULT_VARIABLE stdin_status
    OUTPUT_VARIABLE stdin_output
    ERROR_VARIABLE stdin_error
)
if(NOT stdin_status EQUAL 0 OR NOT stdin_output STREQUAL "identifier [REDACTED]\n")
    message(FATAL_ERROR "Secret Scrubber stdin or short custom pattern workflow failed: ${stdin_error}; ${stdin_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" text scrub-secrets "conflicting input" --stdin
    RESULT_VARIABLE input_conflict_status
    OUTPUT_VARIABLE input_conflict_output
    ERROR_VARIABLE input_conflict_error
)
if(input_conflict_status EQUAL 0)
    message(FATAL_ERROR "Secret Scrubber accepted conflicting text and stdin inputs")
endif()
