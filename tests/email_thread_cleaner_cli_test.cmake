file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(email_path "${TEST_DIRECTORY}/copied-email.txt")
set(email_text "Hello from the latest message.\n\nOn Tue, 2 Dec 2026, Pat Example wrote:\n> Earlier message\n> More history\n")
file(WRITE "${email_path}" "${email_text}")
file(SHA256 "${email_path}" source_hash_before)

execute_process(
    COMMAND "${NUDGLET_CLI}" text email-clean --file "${email_path}" --json
    RESULT_VARIABLE clean_status
    OUTPUT_VARIABLE clean_output
    ERROR_VARIABLE clean_error
)
if(NOT clean_status EQUAL 0)
    message(FATAL_ERROR "Email Thread Cleaner failed: ${clean_error}")
endif()
string(JSON cleaned_text GET "${clean_output}" cleaned_text)
string(REPLACE "\r\n" "\n" normalized_cleaned_text "${cleaned_text}")
if(NOT normalized_cleaned_text STREQUAL "Hello from the latest message.\n\n")
    message(FATAL_ERROR "Email cleanup did not preserve the latest message: ${clean_output}")
endif()
string(JSON removed_count GET "${clean_output}" removed_lines)
string(JSON removal_kind GET "${clean_output}" removals 0 kind)
if(NOT removed_count EQUAL 3 OR NOT removal_kind STREQUAL "quoted_history")
    message(FATAL_ERROR "Email cleanup JSON omitted removal details: ${clean_output}")
endif()
file(SHA256 "${email_path}" source_hash_after)
if(NOT source_hash_after STREQUAL source_hash_before)
    message(FATAL_ERROR "Email cleanup modified the source file")
endif()

set(stdin_path "${TEST_DIRECTORY}/stdin-email.txt")
file(WRITE "${stdin_path}" "Hi\n\nSent from my iPhone\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" text email-clean --stdin --keep-signatures
    INPUT_FILE "${stdin_path}"
    RESULT_VARIABLE stdin_status
    OUTPUT_VARIABLE stdin_output
    ERROR_VARIABLE stdin_error
)
if(NOT stdin_status EQUAL 0)
    message(FATAL_ERROR "Email Thread Cleaner stdin workflow failed: ${stdin_error}")
endif()
string(REPLACE "\r\n" "\n" normalized_stdin_output "${stdin_output}")
if(NOT normalized_stdin_output STREQUAL "Hi\n\nSent from my iPhone\n")
    message(FATAL_ERROR "Email cleanup did not honor --keep-signatures: ${stdin_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" text email-clean "Hello" --stdin
    RESULT_VARIABLE input_conflict_status
    OUTPUT_VARIABLE input_conflict_output
    ERROR_VARIABLE input_conflict_error
)
if(input_conflict_status EQUAL 0)
    message(FATAL_ERROR "Email cleanup accepted conflicting text and stdin inputs")
endif()
