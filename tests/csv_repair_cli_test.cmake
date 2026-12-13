file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(csv_path "${TEST_DIRECTORY}/contacts.csv")
set(csv_text "name,value\nalpha,1\nbeta\n")
file(WRITE "${csv_path}" "${csv_text}")
file(SHA256 "${csv_path}" source_hash_before)

execute_process(
    COMMAND "${NUDGLET_CLI}" data csv-repair --file "${csv_path}" --json
    RESULT_VARIABLE repair_status
    OUTPUT_VARIABLE repair_output
    ERROR_VARIABLE repair_error
)
if(NOT repair_status EQUAL 1)
    message(FATAL_ERROR "CSV Repair should report the inconsistent row with exit code 1: ${repair_error}; ${repair_output}")
endif()
string(JSON delimiter GET "${repair_output}" delimiter)
string(JSON row_count LENGTH "${repair_output}" rows)
string(JSON finding_kind GET "${repair_output}" findings 0 kind)
string(JSON candidate_count GET "${repair_output}" candidate_count)
string(JSON candidate_text GET "${repair_output}" rows 2 suggested_text)
string(REPLACE "\r\n" "\n" normalized_candidate_text "${candidate_text}")
if(NOT delimiter STREQUAL "," OR NOT row_count EQUAL 3 OR
   NOT finding_kind STREQUAL "incorrect_field_count" OR NOT candidate_count EQUAL 1 OR
   NOT normalized_candidate_text STREQUAL "beta,\n")
    message(FATAL_ERROR "CSV Repair omitted delimiter, row, finding, or candidate details: ${repair_output}")
endif()
file(SHA256 "${csv_path}" source_hash_after)
if(NOT source_hash_after STREQUAL source_hash_before)
    message(FATAL_ERROR "CSV Repair modified its source file")
endif()

set(stdin_path "${TEST_DIRECTORY}/stdin.csv")
file(WRITE "${stdin_path}" "name;value\nalpha;1\n")
execute_process(
    COMMAND "${NUDGLET_CLI}" data csv-repair --stdin --delimiter semicolon --no-header --json
    INPUT_FILE "${stdin_path}"
    RESULT_VARIABLE stdin_status
    OUTPUT_VARIABLE stdin_output
    ERROR_VARIABLE stdin_error
)
if(NOT stdin_status EQUAL 0)
    message(FATAL_ERROR "CSV Repair stdin workflow failed: ${stdin_error}; ${stdin_output}")
endif()
string(JSON stdin_delimiter GET "${stdin_output}" delimiter)
string(JSON stdin_rows LENGTH "${stdin_output}" rows)
if(NOT stdin_delimiter STREQUAL ";" OR NOT stdin_rows EQUAL 2)
    message(FATAL_ERROR "CSV Repair did not honor the explicit delimiter and stdin options: ${stdin_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" data csv-repair "conflicting input" --stdin
    RESULT_VARIABLE conflict_status
    OUTPUT_VARIABLE conflict_output
    ERROR_VARIABLE conflict_error
)
if(conflict_status EQUAL 0)
    message(FATAL_ERROR "CSV Repair accepted conflicting argument and stdin inputs: ${conflict_error}; ${conflict_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" data csv-repair "a,b\n1,2\n" --delimiter "::"
    RESULT_VARIABLE delimiter_status
    OUTPUT_VARIABLE delimiter_output
    ERROR_VARIABLE delimiter_error
)
if(delimiter_status EQUAL 0)
    message(FATAL_ERROR "CSV Repair accepted an invalid multi-character delimiter: ${delimiter_error}; ${delimiter_output}")
endif()

string(ASCII 255 invalid_byte)
set(invalid_path "${TEST_DIRECTORY}/invalid-utf8.csv")
file(WRITE "${invalid_path}" "${invalid_byte}")
execute_process(
    COMMAND "${NUDGLET_CLI}" data csv-repair --file "${invalid_path}" --json
    RESULT_VARIABLE invalid_status
    OUTPUT_VARIABLE invalid_output
    ERROR_VARIABLE invalid_error
)
if(NOT invalid_status EQUAL 1)
    message(FATAL_ERROR "CSV Repair should serialize invalid source bytes safely: ${invalid_error}; ${invalid_output}")
endif()
string(JSON preview_type TYPE "${invalid_output}" preview_text)
string(JSON preview_base64 GET "${invalid_output}" preview_text_base64)
if(NOT preview_type STREQUAL "NULL" OR NOT preview_base64 STREQUAL "/w==")
    message(FATAL_ERROR "CSV Repair did not preserve malformed bytes losslessly in JSON: ${invalid_output}")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
