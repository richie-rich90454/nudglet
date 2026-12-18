file(REMOVE_RECURSE "${TEST_DIRECTORY}")
file(MAKE_DIRECTORY "${TEST_DIRECTORY}")

set(csv_path "${TEST_DIRECTORY}/localized.csv")
set(csv_text "customer_id;amount;date;active\n000123;1.234,50;31.12.2024;wahr\n")
# Force LF on every platform: file(WRITE) uses text mode on Windows and would store CRLF,
# while file(READ) hands back translated line endings.
file(CONFIGURE OUTPUT "${csv_path}" CONTENT "${csv_text}" NEWLINE_STYLE UNIX)
# Compare against the bytes actually on disk.
file(READ "${csv_path}" csv_source_text)
file(SHA256 "${csv_path}" source_hash_before)

execute_process(
    COMMAND "${NUDGLET_CLI}" data csv-normalize --file "${csv_path}"
        --source-locale de-DE --target-locale en-US --boolean-format lowercase
        --column 0:number --column 1:number --column 2:date:dmy --column 3:boolean --json
    RESULT_VARIABLE normalize_status
    OUTPUT_VARIABLE normalize_output
    ERROR_VARIABLE normalize_error
)
if(NOT normalize_status EQUAL 1)
    message(FATAL_ERROR "CSV Locale Normalizer should report the preserved identifier warning: ${normalize_error}; ${normalize_output}")
endif()
string(JSON preview GET "${normalize_output}" preview_text)
string(JSON row_count LENGTH "${normalize_output}" rows)
string(JSON candidate_count GET "${normalize_output}" candidate_count)
string(JSON candidate_text GET "${normalize_output}" rows 1 suggested_text)
string(JSON identifier_kind GET "${normalize_output}" findings 0 kind)
string(REPLACE "\r\n" "\n" normalized_candidate_text "${candidate_text}")
if(NOT preview STREQUAL csv_source_text OR NOT row_count EQUAL 2 OR NOT candidate_count EQUAL 1 OR
   NOT identifier_kind STREQUAL "identifier_preserved" OR
   NOT normalized_candidate_text STREQUAL "000123;1,234.50;2024-12-31;true\n")
    message(FATAL_ERROR "CSV Locale Normalizer omitted the exact source, identifier warning, or typed candidates: ${normalize_output}")
endif()
file(SHA256 "${csv_path}" source_hash_after)
if(NOT source_hash_after STREQUAL source_hash_before)
    message(FATAL_ERROR "CSV Locale Normalizer modified its source file")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" data csv-normalize --file "${csv_path}"
        --source-locale de-DE --column 0:number --allow-identifier-conversion 0 --json
    RESULT_VARIABLE allow_identifier_status
    OUTPUT_VARIABLE allow_identifier_output
    ERROR_VARIABLE allow_identifier_error
)
if(NOT allow_identifier_status EQUAL 0)
    message(FATAL_ERROR "Explicit identifier conversion should complete without findings: ${allow_identifier_error}; ${allow_identifier_output}")
endif()
string(JSON allowed_candidate GET "${allow_identifier_output}" rows 1 suggested_text)
string(REPLACE "\r\n" "\n" normalized_allowed_candidate "${allowed_candidate}")
if(NOT normalized_allowed_candidate STREQUAL "123;1.234,50;31.12.2024;wahr\n")
    message(FATAL_ERROR "Explicit identifier conversion did not apply the requested numeric policy: ${allow_identifier_output}")
endif()

execute_process(
    COMMAND "${NUDGLET_CLI}" data csv-normalize --file "${csv_path}" --column 1:date:sideways --json
    RESULT_VARIABLE invalid_policy_status
    OUTPUT_VARIABLE invalid_policy_output
    ERROR_VARIABLE invalid_policy_error
)
if(NOT invalid_policy_status EQUAL 2)
    message(FATAL_ERROR "CSV Locale Normalizer accepted an unsupported date order: ${invalid_policy_error}; ${invalid_policy_output}")
endif()

file(REMOVE_RECURSE "${TEST_DIRECTORY}")
