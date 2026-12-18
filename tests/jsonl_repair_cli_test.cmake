file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(jsonl_path "${TEST_DIRECTORY}/events.jsonl")
set(jsonl_text "{\"id\":1}\n{\"id\":2},\nnot-json\n\n{\"id\":4}\n")
# Force LF on every platform: file(WRITE) uses text mode on Windows and would store CRLF,
# while file(READ) hands back translated line endings.
file(CONFIGURE OUTPUT "${jsonl_path}" CONTENT "${jsonl_text}" NEWLINE_STYLE UNIX)
# The preview must match the bytes actually written.
file(READ "${jsonl_path}" jsonl_source_text)
file(SHA256 "${jsonl_path}" source_hash_before)

execute_process(
    COMMAND "${NUDGLET_CLI}" data jsonl-repair --file "${jsonl_path}" --json
    RESULT_VARIABLE repair_status
    OUTPUT_VARIABLE repair_output
    ERROR_VARIABLE repair_error
)
if(NOT repair_status EQUAL 1)
    message(FATAL_ERROR "JSONL Repair should report malformed records and blank lines: ${repair_error}; ${repair_output}")
endif()
string(JSON source_preview GET "${repair_output}" source_preview)
string(JSON record_count LENGTH "${repair_output}" records)
string(JSON valid_count GET "${repair_output}" valid_record_count)
string(JSON invalid_count GET "${repair_output}" invalid_record_count)
string(JSON candidate_count GET "${repair_output}" candidate_count)
string(JSON candidate_text GET "${repair_output}" records 1 candidate_text)
string(REPLACE "\r\n" "\n" normalized_candidate_text "${candidate_text}")
string(JSON third_state GET "${repair_output}" records 2 state)
string(JSON fourth_state GET "${repair_output}" records 3 state)
string(JSON fifth_state GET "${repair_output}" records 4 state)
if(NOT source_preview STREQUAL jsonl_source_text OR NOT record_count EQUAL 5 OR NOT valid_count EQUAL 2 OR
   NOT invalid_count EQUAL 3 OR NOT candidate_count EQUAL 1 OR
   NOT normalized_candidate_text STREQUAL "{\"id\":2}\n" OR NOT third_state STREQUAL "invalid_json" OR
   NOT fourth_state STREQUAL "empty" OR NOT fifth_state STREQUAL "valid")
    message(FATAL_ERROR "JSONL Repair omitted independent record states, exact source, or safe delimiter candidate: ${repair_output}")
endif()
file(SHA256 "${jsonl_path}" source_hash_after)
if(NOT source_hash_after STREQUAL source_hash_before)
    message(FATAL_ERROR "JSONL Repair modified its source file")
endif()

set(stdin_path "${TEST_DIRECTORY}/stdin.jsonl")
# Consistent top-level type and key set: the documented exit status is 0 only
# when no findings are retained, and mixed types produce an inconsistent_schema finding.
file(WRITE "${stdin_path}" "{\"ok\":true}\n{\"ok\":false}\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" data jsonl-repair --stdin --json
    INPUT_FILE "${stdin_path}"
    RESULT_VARIABLE stdin_status
    OUTPUT_VARIABLE stdin_output
    ERROR_VARIABLE stdin_error
)
if(NOT stdin_status EQUAL 0)
    message(FATAL_ERROR "JSONL Repair stdin workflow failed: ${stdin_error}; ${stdin_output}")
endif()
string(JSON stdin_valid_count GET "${stdin_output}" valid_record_count)
if(NOT stdin_valid_count EQUAL 2)
    message(FATAL_ERROR "JSONL Repair did not independently accept valid stdin records: ${stdin_output}")
endif()

string(ASCII 255 invalid_byte)
set(invalid_path "${TEST_DIRECTORY}/invalid-utf8.jsonl")
file(WRITE "${invalid_path}" "${invalid_byte}")
execute_process(
    COMMAND "${NUDGLET_CLI}" data jsonl-repair --file "${invalid_path}" --json
    RESULT_VARIABLE invalid_status
    OUTPUT_VARIABLE invalid_output
    ERROR_VARIABLE invalid_error
)
if(NOT invalid_status EQUAL 1)
    message(FATAL_ERROR "JSONL Repair should report invalid source bytes in valid JSON output: ${invalid_error}; ${invalid_output}")
endif()
string(JSON invalid_source_type TYPE "${invalid_output}" source_preview)
string(JSON invalid_source_base64 GET "${invalid_output}" source_preview_base64)
string(JSON invalid_record_type TYPE "${invalid_output}" records 0 original_text)
string(JSON invalid_record_base64 GET "${invalid_output}" records 0 original_text_base64)
if(NOT invalid_source_type STREQUAL "NULL" OR NOT invalid_record_type STREQUAL "NULL" OR
   NOT invalid_source_base64 STREQUAL "/w==" OR NOT invalid_record_base64 STREQUAL "/w==")
    message(FATAL_ERROR "JSONL Repair did not preserve invalid source and record bytes losslessly: ${invalid_output}")
endif()

set(ambiguous_path "${TEST_DIRECTORY}/ambiguous-delimiters.jsonl")
file(WRITE "${ambiguous_path}" "{\"a\":1, , \"b\":2}\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" data jsonl-repair --file "${ambiguous_path}" --json
    RESULT_VARIABLE ambiguous_status
    OUTPUT_VARIABLE ambiguous_output
    ERROR_VARIABLE ambiguous_error
)
if(NOT ambiguous_status EQUAL 1)
    message(FATAL_ERROR "JSONL Repair should report ambiguous delimiters as a finding: ${ambiguous_error}; ${ambiguous_output}")
endif()
string(JSON ambiguous_candidate_count GET "${ambiguous_output}" candidate_count)
string(JSON ambiguous_candidate_type TYPE "${ambiguous_output}" records 0 candidate_text)
if(NOT ambiguous_candidate_count EQUAL 0 OR NOT ambiguous_candidate_type STREQUAL "NULL")
    message(FATAL_ERROR "JSONL Repair should withhold distinct ambiguous delimiter candidates: ${ambiguous_output}")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
